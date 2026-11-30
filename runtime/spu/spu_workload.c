#include "spu_workload.h"
#include "../../include/ps3emu/endian.h"
#include <stdio.h>
#include <string.h>

uint64_t spu_workload_fingerprint(const void* data, size_t n)
{
    const uint8_t* p = (const uint8_t*)data;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

#ifndef SPU_WORKLOAD_MAX
#define SPU_WORKLOAD_MAX 256
#endif

typedef struct {
    uint64_t            fp;
    spu_lifted_entry_fn fn;
    int                 image_id;
    uint32_t            size, var_off, var_len;
} spu_workload_entry;

static spu_workload_entry s_registry[SPU_WORKLOAD_MAX];
static unsigned           s_registry_count = 0;

void spu_workload_register_img(uint64_t fingerprint, spu_lifted_entry_fn fn,
                               int image_id, const char* name)
{
    if (!fn) return;
    for (unsigned i = 0; i < s_registry_count; i++) {
        if (s_registry[i].fp == fingerprint) {
            s_registry[i].fn       = fn;
            s_registry[i].image_id = image_id;
            return;
        }
    }
    if (s_registry_count >= SPU_WORKLOAD_MAX) {
        fprintf(stderr, "[spu_workload] registry full (%u); dropping '%s'\n",
                SPU_WORKLOAD_MAX, name ? name : "?");
        return;
    }
    s_registry[s_registry_count].fp       = fingerprint;
    s_registry[s_registry_count].fn       = fn;
    s_registry[s_registry_count].image_id = image_id;
    s_registry_count++;
}

spu_lifted_entry_fn spu_workload_find(uint64_t fingerprint)
{
    for (unsigned i = 0; i < s_registry_count; i++)
        if (s_registry[i].fp == fingerprint)
            return s_registry[i].fn;
    return NULL;
}

spu_lifted_entry_fn spu_workload_find_img(uint64_t fingerprint, int* image_id_out)
{
    for (unsigned i = 0; i < s_registry_count; i++)
        if (s_registry[i].fp == fingerprint) {
            if (image_id_out) *image_id_out = s_registry[i].image_id;
            return s_registry[i].fn;
        }
    if (image_id_out) *image_id_out = 0;
    return NULL;
}

void spu_workload_register_img_masked(uint64_t fingerprint, spu_lifted_entry_fn fn,
                                      int image_id, const char* name,
                                      uint32_t size, uint32_t var_off,
                                      uint32_t var_len)
{
    if (!fn || !size || !var_len || var_off > size || var_len > size - var_off) {
        fprintf(stderr, "[spu_workload] bad masked registration '%s' "
                        "(size 0x%X, area 0x%X+0x%X)\n",
                name ? name : "?", size, var_off, var_len);
        return;
    }
    spu_workload_register_img(fingerprint, fn, image_id, name);
    for (unsigned i = 0; i < s_registry_count; i++)
        if (s_registry[i].fp == fingerprint) {
            s_registry[i].size    = size;
            s_registry[i].var_off = var_off;
            s_registry[i].var_len = var_len;
            return;
        }
}

spu_lifted_entry_fn spu_workload_find_img_masked(const void* data, size_t n,
                                                 uint64_t* fp_out,
                                                 int* image_id_out)
{
    const uint8_t* p = (const uint8_t*)data;
    for (unsigned i = 0; i < s_registry_count; i++) {
        const spu_workload_entry* e = &s_registry[i];
        if (!e->var_len || e->size != n) continue;
        uint64_t h = 1469598103934665603ULL;
        for (size_t k = 0; k < n; k++) {
            const uint8_t b = (k - e->var_off < e->var_len) ? 0 : p[k];
            h ^= b;
            h *= 1099511628211ULL;
        }
        if (h != e->fp) continue;
        if (fp_out) *fp_out = h;
        if (image_id_out) *image_id_out = e->image_id;
        return e->fn;
    }
    if (image_id_out) *image_id_out = 0;
    return NULL;
}

unsigned spu_workload_count(void) { return s_registry_count; }

int spu_elf_load_to_ls(const uint8_t* image, size_t image_size, uint8_t* ls, uint32_t* entry_out)
{
    if (!image || !ls || image_size < 0x34) return 0;

    if (!(image[0] == 0x7F && image[1] == 'E' && image[2] == 'L' && image[3] == 'F'))
        return 0;
    if (image[4] != 1 || image[5] != 2)
        return 0;

    uint32_t e_entry     = ps3_be32(image + 0x18);
    uint32_t e_phoff     = ps3_be32(image + 0x1C);
    uint16_t e_phentsize = ps3_be16(image + 0x2A);
    uint16_t e_phnum     = ps3_be16(image + 0x2C);
    if (e_phentsize < 0x20) e_phentsize = 0x20;

    for (uint16_t i = 0; i < e_phnum; i++) {
        size_t po = (size_t)e_phoff + (size_t)i * e_phentsize;
        if (po + 0x20 > image_size) break;
        const uint8_t* ph = image + po;

        uint32_t p_type   = ps3_be32(ph + 0x00);
        if (p_type != 1) continue;
        uint32_t p_offset = ps3_be32(ph + 0x04);
        uint32_t p_vaddr  = ps3_be32(ph + 0x08);
        uint32_t p_filesz = ps3_be32(ph + 0x10);
        uint32_t p_memsz  = ps3_be32(ph + 0x14);

        if ((uint64_t)p_vaddr + p_memsz > SPU_LS_SIZE)            return 0;
        if ((uint64_t)p_offset + p_filesz > image_size)          return 0;

        if (p_filesz) memcpy(ls + p_vaddr, image + p_offset, p_filesz);
        if (p_memsz > p_filesz)
            memset(ls + p_vaddr + p_filesz, 0, p_memsz - p_filesz);
    }
    if (entry_out) *entry_out = e_entry;
    return 1;
}

size_t spu_elf_image_size(const uint8_t* image, size_t max_avail)
{
    if (!image || max_avail < 0x34) return 0;
    if (!(image[0] == 0x7F && image[1] == 'E' && image[2] == 'L' && image[3] == 'F'))
        return 0;
    if (image[4] != 1 || image[5] != 2) return 0;

    uint32_t e_phoff     = ps3_be32(image + 0x1C);
    uint32_t e_shoff     = ps3_be32(image + 0x20);
    uint16_t e_phentsize = ps3_be16(image + 0x2A);
    uint16_t e_phnum     = ps3_be16(image + 0x2C);
    uint16_t e_shentsize = ps3_be16(image + 0x2E);
    uint16_t e_shnum     = ps3_be16(image + 0x30);

    uint64_t end = (uint64_t)e_shoff + (uint64_t)e_shnum * e_shentsize;

    for (uint16_t k = 0; k < e_phnum; k++) {
        size_t po = (size_t)e_phoff + (size_t)k * e_phentsize;
        if (po + 0x14 > max_avail) break;
        uint32_t p_offset = ps3_be32(image + po + 0x04);
        uint32_t p_filesz = ps3_be32(image + po + 0x10);
        uint64_t e = (uint64_t)p_offset + p_filesz;
        if (e > end) end = e;
    }
    for (uint16_t k = 0; k < e_shnum; k++) {
        size_t so = (size_t)e_shoff + (size_t)k * e_shentsize;
        if (so + 0x18 > max_avail) break;
        uint32_t sh_type   = ps3_be32(image + so + 0x04);
        uint32_t sh_offset = ps3_be32(image + so + 0x10);
        uint32_t sh_size   = ps3_be32(image + so + 0x14);
        if (sh_type != 8) {
            uint64_t e = (uint64_t)sh_offset + sh_size;
            if (e > end) end = e;
        }
    }
    if (end > max_avail) end = max_avail;
    return (size_t)end;
}
