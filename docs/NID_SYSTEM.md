# PS3 NID (Name Identifier) System

Complete reference for how PS3 function linking works, how NIDs are computed, and how ps3recomp resolves them.

---

## Table of Contents

1. [What Is a NID?](#what-is-a-nid)
2. [NID Computation](#nid-computation)
3. [How PS3 Linking Works](#how-ps3-linking-works)
4. [ps3recomp NID Resolution](#ps3recomp-nid-resolution)
5. [NID Lookup Table Implementation](#nid-lookup-table-implementation)
6. [Module Registration](#module-registration)
7. [NID Database Tools](#nid-database-tools)
8. [Custom NID Suffixes](#custom-nid-suffixes)
9. [Troubleshooting Unresolved NIDs](#troubleshooting-unresolved-nids)

---

## What Is a NID?

A **NID (Name IDentifier)** is a 32-bit value that uniquely identifies a function or variable exported from a PS3 system library (PRX module). Instead of linking by symbol name (like ELF does on Linux), the PS3 uses NIDs as a compact, obfuscated form of symbolic linking.

**Why NIDs?**
- **Space efficiency** — 4 bytes instead of a full function name string
- **Obfuscation** — makes reverse engineering harder (slightly)
- **Fast lookup** — integer comparison vs. string comparison
- **Versioning** — different firmware versions can use different NID suffixes to change the mapping

**Example:**
```
Function name:  cellFsOpen
NID:            0x718BF5F8  (first 4 bytes of SHA-1("cellFsOpen" + suffix))
```

---

## NID Computation

### Algorithm

```
NID = first 4 bytes of SHA-1(function_name + suffix), interpreted as big-endian uint32
```

### Default Suffix

The standard NID suffix is a 4-byte sequence:

```c
#define PS3_NID_SUFFIX      "\x67\x59\x65\x99"
#define PS3_NID_SUFFIX_LEN  4
```

This suffix is used by most firmware libraries. Its origin: these are simply the first 4 bytes of a specific hash — Sony chose them as the "salt" for NID computation.

### Step-by-Step Example

Computing the NID for `cellSysutilGetSystemParamInt`:

1. **Concatenate**: `"cellSysutilGetSystemParamInt" + "\x67\x59\x65\x99"`
2. **SHA-1 hash** the concatenated bytes (32 bytes total)
3. **Extract** the first 4 bytes of the 20-byte digest
4. **Interpret** as a big-endian 32-bit unsigned integer

### Implementation

```c
static inline uint32_t ps3_compute_nid(const char* name)
{
    ps3_sha1_ctx ctx;
    uint8_t digest[20];

    ps3_sha1_init(&ctx);
    ps3_sha1_update(&ctx, name, strlen(name));
    ps3_sha1_update(&ctx, PS3_NID_SUFFIX, PS3_NID_SUFFIX_LEN);
    ps3_sha1_final(&ctx, digest);

    return ((uint32_t)digest[0] << 24) |
           ((uint32_t)digest[1] << 16) |
           ((uint32_t)digest[2] << 8)  |
           ((uint32_t)digest[3]);
}
```

ps3recomp includes a **minimal SHA-1 implementation** (RFC 3174) embedded in `nid.h` — just enough for NID computation, not intended for cryptographic use. This avoids external dependencies for a core operation.

---

## How PS3 Linking Works

### On Real Hardware

1. **Game ELF** contains import stubs for each library function it calls
2. Each import stub is tagged with a `(module_name, NID)` pair
3. When the PS3 OS loads a PRX module, it populates an **export table** mapping NIDs to function addresses
4. The OS **resolves imports** by matching each import's `(module, NID)` against loaded module exports
5. The import stub is patched to jump directly to the resolved function address

### Import Table Structure (ELF)

In the PS3 ELF, each imported module has a structure like:

```
Module: "cellFs"
  Imports:
    NID 0x718BF5F8 → cellFsOpen
    NID 0x4D5FF8E2 → cellFsRead
    NID 0x6D3BB15B → cellFsWrite
    NID 0x8ACAC8B6 → cellFsClose
    ...
```

The `tools/elf_parser.py` extracts these import tables during the analysis phase.

### In Static Recompilation

Since we're compiling everything ahead of time, the NID resolution happens during the recompilation phase:

1. **Parse** the ELF to extract all `(module, NID)` import pairs
2. **Look up** each NID in the precomputed database to get the function name
3. **Replace** the import call site with a direct call to the HLE implementation
4. **Unresolved NIDs** become calls to a fallback that logs a warning and returns `CELL_ENOSYS`

---

## ps3recomp NID Resolution

### Architecture

```
┌──────────────────────────┐
│     Recompiled Code      │
│                          │
│  call_import(NID)        │
│         │                │
│         ▼                │
│  ps3_resolve_func_nid()  │
│         │                │
│         ▼                │
│  ┌──────────────────┐    │
│  │  Module Registry  │    │
│  │  ┌──────────────┐ │    │
│  │  │  cellFs       │ │    │
│  │  │  func_table:  │ │    │
│  │  │  NID → handler│ │    │
│  │  └──────────────┘ │    │
│  │  ┌──────────────┐ │    │
│  │  │  cellPad      │ │    │
│  │  │  func_table:  │ │    │
│  │  │  NID → handler│ │    │
│  │  └──────────────┘ │    │
│  │  ...              │    │
│  └──────────────────┘    │
│         │                │
│         ▼                │
│  HLE function pointer    │
└──────────────────────────┘
```

### Resolution Function

```c
static inline void* ps3_resolve_func_nid(uint32_t nid)
{
    for (uint32_t i = 0; i < g_ps3_module_registry.count; i++) {
        ps3_module* m = g_ps3_module_registry.modules[i];
        if (!m->loaded) continue;
        ps3_nid_entry* e = ps3_nid_table_find(&m->func_table, nid);
        if (e) return e->handler;
    }
    return NULL;  // Not found — caller should log warning
}
```

Resolution walks all loaded modules' NID tables until a match is found. This is a linear scan — fine for the module counts we deal with (< 128 modules, < 512 functions each).

There's also `ps3_resolve_var_nid()` for resolving variable imports (exported global variables).

---

## NID Lookup Table Implementation

### Data Structures

```c
typedef struct ps3_nid_entry {
    uint32_t    nid;        // The 32-bit NID
    const char* name;       // Human-readable name (e.g., "cellFsOpen")
    void*       handler;    // HLE function pointer
} ps3_nid_entry;

typedef struct ps3_nid_table {
    ps3_nid_entry*  entries;    // Array of entries
    uint32_t        count;      // Current number of entries
    uint32_t        capacity;   // Maximum entries
} ps3_nid_table;
```

### Operations

```c
// Initialize a table with pre-allocated storage
ps3_nid_table_init(&table, storage_array, capacity);

// Add an entry
ps3_nid_table_add(&table, nid, "funcName", (void*)handler_fn);

// Find an entry by NID (linear scan)
ps3_nid_entry* entry = ps3_nid_table_find(&table, nid);
if (entry) {
    // entry->handler is the HLE function pointer
    // entry->name is the function name string
}
```

### Table Sizes

Each module is statically allocated with:
- **512 function slots** (`PS3_MODULE_MAX_FUNCS`) — overridable with `-DPS3_MODULE_MAX_FUNCS=N`
- **64 variable slots** (`PS3_MODULE_MAX_VARS`)

The global registry holds up to **128 modules** (`PS3_MAX_MODULES`).

---

## Module Registration

`tools/gen_hle_nids.py` (run by the build) registers every non-static `cell*`/`sce*`/`sys*` function in `libs/*/` under its NID; there is no per-module registration code.

---

## NID Database Tools

### `tools/nid_database.py`

The Python NID database tool provides:

1. **About 940 precomputed NID-to-name mappings** derived from RPCS3's function tables and Sony SDK headers
2. **NID computation** for new function names
3. **Reverse lookup** from NID to function name
4. **Module classification** — which NIDs belong to which modules

### Usage

```bash
# Look up a NID
python tools/nid_database.py --lookup 0x718BF5F8
# Output: 0x718BF5F8 -> cellFs::cellFsOpen

# Compute a NID from a function name
python tools/nid_database.py --compute cellFsOpen
# Output: cellFsOpen -> 0x718BF5F8

# List all NIDs for a module
python tools/nid_database.py --dump-module cellFs
# Output: Module: cellFs  (19 entries)
#           0x99406D0B  cellFsChmod
#         ...
```

### Database Sources

The NID database is compiled from:

1. **RPCS3 source code** — the most comprehensive source, with module-by-module NID tables
2. **Sony SDK headers** — official function declarations with NID annotations
3. **Community research** — reverse-engineered NIDs from homebrew and analysis tools
4. **ps3recomp discoveries** — NIDs found during game analysis

---

## Custom NID Suffixes

Some PS3 libraries use a non-default suffix for NID computation. This was used as a form of library versioning — changing the suffix changes all NIDs, preventing old code from linking against new versions.

```c
// Compute NID with a custom suffix
uint32_t nid = ps3_compute_nid_ex("functionName",
                                    custom_suffix, suffix_length);
```

In practice, the vast majority of game-facing libraries use the default suffix (`\x67\x59\x65\x99`). Custom suffixes are mainly found in:
- Internal Sony debug/development libraries
- Certain firmware-version-specific system modules
- Some encryption-related libraries

---

## Troubleshooting Unresolved NIDs

### Symptom

```
[WARNING] Unimplemented NID 0xABCDEF01 in module cellFoo
```

### Steps to Resolve

1. **Look up the NID** in the database:
   ```bash
   python tools/nid_database.py --lookup 0xABCDEF01
   ```
   If found, you now know the function name.

2. **Check if it's already implemented** under a different module name (some functions are registered in unexpected modules).

3. **Check RPCS3** for a reference implementation:
   - Search for the NID or function name in RPCS3's `rpcs3/Emu/Cell/Modules/` directory
   - Adapt the implementation to ps3recomp's standalone C runtime

4. **Add a stub** if the function is non-critical:
   ```c
   // In stubs.cpp (game-specific)
   int32_t cellFooBarBaz(/* args */)
   {
       printf("[STUB] cellFooBarBaz called\n");
       return CELL_OK;
   }
   ```

5. **Add a full implementation** if the function is needed:
   ```c
   // In libs/misc/cellFoo.c
   int32_t cellFooBarBaz(uint32_t param1, uint32_t param2)
   {
       // Real implementation here
       return CELL_OK;
   }
   ```

### Common Patterns

- **NID 0x00000000** — usually means the import table was parsed incorrectly; check ELF integrity
- **NID not in database** — function may be from a debug/dev library or a very niche module; check RPCS3 first, then consider stubbing

---

## Game-Side HLE Bridge Pattern

In a recompiled game project, import stubs dispatch NID calls through `nid_dispatch()`. The handler receives a `ppu_context*` and must:

1. **Extract arguments** from GPRs per the PPC64 ABI (r3-r10 = integer/pointer args, f1-f13 = float args)
2. **Translate pointers** — guest addresses become `vm_base + (uint32_t)addr`
3. **Call the real implementation** with explicit C parameters
4. **Write output structs** to guest memory in big-endian (each field via `vm_write32/16/8`)
5. **Store return value** in `ctx->gpr[3]`

```c
// Example: bridge for cellFooGetInfo(u32 id, CellFooInfo* info)
static int64_t bridge_cellFooGetInfo(ppu_context* ctx) {
    uint32_t id        = (uint32_t)ctx->gpr[3];  // arg 1 from r3
    uint32_t info_addr = (uint32_t)ctx->gpr[4];  // arg 2 from r4 (guest ptr)

    CellFooInfo host_info;
    s32 rc = cellFooGetInfo(id, &host_info);

    if (rc == CELL_OK && info_addr) {
        vm_write32(info_addr,     host_info.field1); // big-endian write
        vm_write32(info_addr + 4, host_info.field2);
    }

    ctx->gpr[3] = (uint64_t)(int64_t)rc;
    return rc;
}
```

**Critical: TOC save.** The `nid_dispatch()` function must save the TOC register (r2) to `sp+40` before calling any handler. The PPC64 ELF ABI requires callers to restore TOC after inter-module calls, but the lifter does not emit the save instruction. Without this, the caller reads garbage from the stack when it restores r2, corrupting all subsequent TOC-relative loads:

```c
static void nid_dispatch(ppu_context* ctx, uint32_t nid, const char* name) {
    vm_write64((uint32_t)ctx->gpr[1] + 0x28, ctx->gpr[2]); // save TOC
    void* handler = ps3_resolve_func_nid(nid);
    if (handler) ((int64_t(*)(ppu_context*))handler)(ctx);
}
```


