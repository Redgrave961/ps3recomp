#include "cellSaveData.h"
#include "ps3_psf.h"
#include "ps3emu/guest_call.h"
#include "../../runtime/ppu/ppu_memory.h"
#include "../../runtime/memory/vm.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>

#ifdef st_atime
#  undef st_atime
#endif
#ifdef st_mtime
#  undef st_mtime
#endif
#ifdef st_ctime
#  undef st_ctime
#endif

#include "host_fs.h"
#ifndef _WIN32
#  include <dirent.h>
#  include <pthread.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

#ifdef _WIN32
static SRWLOCK s_save_lock = SRWLOCK_INIT;
static void save_lock(void)   { AcquireSRWLockExclusive(&s_save_lock); }
static void save_unlock(void) { ReleaseSRWLockExclusive(&s_save_lock); }
static int save_trylock(void) { return TryAcquireSRWLockExclusive(&s_save_lock); }
static void sleep_ms(unsigned ms) { Sleep(ms); }
static s64 filetime_to_unix(FILETIME ft)
{
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    if (u.QuadPart < 116444736000000000ull) return 0;
    return (s64)((u.QuadPart - 116444736000000000ull) / 10000000ull);
}
#else
static pthread_mutex_t s_save_lock = PTHREAD_MUTEX_INITIALIZER;
static void save_lock(void)   { pthread_mutex_lock(&s_save_lock); }
static void save_unlock(void) { pthread_mutex_unlock(&s_save_lock); }
static int save_trylock(void) { return pthread_mutex_trylock(&s_save_lock) == 0; }
static void sleep_ms(unsigned ms) { usleep(ms * 1000u); }
#endif

static volatile int s_shutting_down = 0;
static const char* s_save_root = "./gamedata/dev_hdd0/home/00000001/savedata";
static ps3_savedata_load_cb s_on_save_load = NULL;

void cellSaveData_set_load_callback(ps3_savedata_load_cb cb)
{
    s_on_save_load = cb;
}

void ps3_savedata_shutdown(void)
{
    __atomic_store_n(&s_shutting_down, 1, __ATOMIC_RELEASE);
    for (unsigned waited = 0; waited < 5000u; waited++) {
        if (save_trylock()) {
            save_unlock();
            return;
        }
        sleep_ms(1);
    }
    fprintf(stderr, "[cellSaveData] exit: a save was still in progress after 5 s\n");
}

static int save_file_path(char* out, size_t cap, const char* save_path, const char* name, const char* suffix)
{
    if (!ps3_path_format(out, cap, "%s/%s%s", save_path, name, suffix)) return 0;
    host_native_slashes(out);
    return 1;
}

static int atomic_write_file(const char* path, const void* data, size_t size)
{
    char tmp_path[PS3_HOST_PATH_MAX];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) return -1;
    FILE* fp = ps3_utf8_fopen(tmp_path, "wb");
    if (!fp) return -1;
    int failed = (size > 0 && fwrite(data, 1, size, fp) != size);
    if (!failed && ps3_file_sync(fp) != 0) failed = 1;
    if (fclose(fp) != 0) failed = 1;
    if (!failed && ps3_utf8_replace_file(tmp_path, path) != 0) failed = 1;
    if (failed) ps3_utf8_remove(tmp_path);
    return failed ? -1 : 0;
}

static void pfd_add(const char* save_path, const char* name);

typedef struct {
    char name[CELL_SAVEDATA_FILENAME_SIZE];
    u32  file_type;
    int  is_delete;
} staged_file;

typedef struct {
    staged_file items[32];
    u32 count;
} save_tx;

static staged_file* tx_find(save_tx* tx, const char* name)
{
    for (u32 i = 0; i < tx->count; i++)
        if (!strcmp(tx->items[i].name, name)) return &tx->items[i];
    return NULL;
}

static int copy_existing_to_tmp(const char* src_path, const char* tmp_path)
{
    FILE* in = ps3_utf8_fopen(src_path, "rb");
    if (!in) return 0;
    FILE* out = ps3_utf8_fopen(tmp_path, "wb");
    if (!out) { fclose(in); return -1; }
    uint8_t buf[16384];
    size_t got;
    int failed = 0;
    while ((got = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, got, out) != got) { failed = 1; break; }
    }
    if (ferror(in)) failed = 1;
    fclose(in);
    if (fclose(out) != 0) failed = 1;
    if (failed) ps3_utf8_remove(tmp_path);
    return failed ? -1 : 0;
}

static void tx_abort(save_tx* tx, const char* save_path)
{
    char tmp_path[PS3_HOST_PATH_MAX];
    for (u32 i = 0; i < tx->count; i++) {
        if (!tx->items[i].is_delete && save_file_path(tmp_path, sizeof(tmp_path), save_path, tx->items[i].name, ".tmp"))
            ps3_utf8_remove(tmp_path);
    }
    tx->count = 0;
}

static int tx_commit(save_tx* tx, const char* save_path)
{
    char final_path[PS3_HOST_PATH_MAX], tmp_path[PS3_HOST_PATH_MAX];
    for (u32 i = 0; i < tx->count; i++) {
        staged_file* sf = &tx->items[i];
        if (!save_file_path(final_path, sizeof(final_path), save_path, sf->name, "") ||
            !save_file_path(tmp_path, sizeof(tmp_path), save_path, sf->name, ".tmp"))
            return -1;
        if (sf->is_delete) {
            ps3_utf8_remove(final_path);
            continue;
        }
        if (ps3_utf8_replace_file(tmp_path, final_path) != 0)
            return -1;
        if (sf->file_type == CELL_SAVEDATA_FILETYPE_SECUREFILE)
            pfd_add(save_path, sf->name);
    }
    tx->count = 0;
    return 0;
}

static void adopt_gamedata_root(void)
{
    static int s_done = 0;
    if (s_done) return;
    s_done = 1;
    const char* env = getenv("PS3_GAMEDATA_ROOT");
    if (!env || !*env) return;
    const size_t n = strlen(env) + sizeof("/dev_hdd0/home/00000001/savedata");
    char* root = (char*)malloc(n);
    if (!root) return;
    snprintf(root, n, "%s/dev_hdd0/home/00000001/savedata", env);
    s_save_root = root;
}

#define SAVEDATA_PATH_SUFFIX_MAX (1 + CELL_SAVEDATA_FILENAME_SIZE + sizeof(".tmp"))

static int build_save_path(char* buf, size_t buf_size, const char* dirName)
{
    adopt_gamedata_root();
    const int n = snprintf(buf, buf_size, "%s/%s", s_save_root, dirName);
    if (n < 0 || (size_t)n + SAVEDATA_PATH_SUFFIX_MAX > buf_size) return 0;
    host_native_slashes(buf);
    return 1;
}

static const char* savedata_host_str(const char* p)
{
    uintptr_t v = (uintptr_t)p;
    if (v && v < 0x100000000ull)
        return (const char*)(vm_base + (uint32_t)v);
    return p;
}

static int dir_has_save(const char* path)
{
    if (!host_dir_exists(path)) return 0;
    char sfo[PS3_HOST_PATH_MAX];
    return save_file_path(sfo, sizeof(sfo), path, "PARAM.SFO", "") && host_path_kind(sfo) >= 0;
}

#define SAVEDATA_SCRATCH_BASE  0x024E0000u
#define SAVEDATA_SCRATCH_SIZE  0x00020000u

static uint32_t s_scratch_next = SAVEDATA_SCRATCH_BASE;

static void scratch_reset(void) { s_scratch_next = SAVEDATA_SCRATCH_BASE; }

static uint32_t scratch_alloc(uint32_t size)
{
    size = (size + 0xF) & ~0xFu;
    if ((u64)s_scratch_next + size > (u64)SAVEDATA_SCRATCH_BASE + SAVEDATA_SCRATCH_SIZE)
        return 0;
    uint32_t addr = s_scratch_next;
    s_scratch_next += size;
    memset(vm_base + addr, 0, size);
    return addr;
}

static void marshal_cbresult_init(uint32_t addr, uint32_t userdata_ea)
{
    vm_write32(addr + 0,  (uint32_t)CELL_SAVEDATA_CBRESULT_OK_NEXT);
    vm_write32(addr + 16, userdata_ea);
}

#define SAVEDATA_STATGET_SIZE   1704u
#define SAVEDATA_STATSET_SIZE   16u
#define SAVEDATA_CBRESULT_SIZE  20u

#define SAVEDATA_FILEGET_SIZE   0x44u
#define SAVEDATA_FILESET_SIZE   0x30u

static s32 dispatch_func_file(uint32_t func_opd, uint32_t* userdata_ea,
                              u32 exc_size, CellSaveDataFileSet* out)
{
    if (!g_ps3_guest_caller) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;
    scratch_reset();
    u32 cb_ea = scratch_alloc(SAVEDATA_CBRESULT_SIZE);
    u32 get_ea = scratch_alloc(SAVEDATA_FILEGET_SIZE);
    u32 set_ea = scratch_alloc(SAVEDATA_FILESET_SIZE);
    if (!cb_ea || !get_ea || !set_ea) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;
    marshal_cbresult_init(cb_ea, *userdata_ea);
    vm_write32(get_ea, exc_size);
    g_ps3_guest_caller(func_opd, cb_ea, get_ea, set_ea, 0, 0, 0, 0, 0);
    *userdata_ea = vm_read32(cb_ea + 16);
    memset(out, 0, sizeof(*out));
    out->fileOperation = vm_read32(set_ea);
    out->fileType = vm_read32(set_ea + 8);
    memcpy(out->secureFileId, vm_base + set_ea + 12, 16);
    u32 name = vm_read32(set_ea + 28), buffer = vm_read32(set_ea + 44);
    out->fileName = name ? (char*)vm_base + name : NULL;
    out->fileOffset = vm_read32(set_ea + 32);
    out->fileSize = vm_read32(set_ea + 36);
    out->fileBufSize = vm_read32(set_ea + 40);
    out->fileBuf = buffer ? vm_base + buffer : NULL;
    if (buffer && out->fileBufSize) vm_commit(buffer, out->fileBufSize);
    return (s32)vm_read32(cb_ea);
}

static s32 dispatch_func_stat(uint32_t func_opd, uint32_t* userdata_ea,
                              const CellSaveDataStatGet* input, CellSaveDataStatSet* output)
{
    if (!g_ps3_guest_caller) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;

    scratch_reset();
    uint32_t cb_ea  = scratch_alloc(SAVEDATA_CBRESULT_SIZE);
    uint32_t get_ea = scratch_alloc(SAVEDATA_STATGET_SIZE);
    uint32_t set_ea = scratch_alloc(SAVEDATA_STATSET_SIZE);
    if (!cb_ea || !get_ea || !set_ea) {
        printf("[cellSaveData] scratch alloc failed\n");
        return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;
    }

    marshal_cbresult_init(cb_ea, *userdata_ea);
    vm_write32(get_ea, (u32)input->hddFreeSizeKB);
    vm_write32(get_ea + 4, input->isNewData);
    vm_write64(get_ea + 8, (u64)input->dir.st_atime);
    vm_write64(get_ea + 16, (u64)input->dir.st_mtime);
    vm_write64(get_ea + 24, (u64)input->dir.st_ctime);
    memcpy(vm_base + get_ea + 32, input->dir.dirName, strnlen(input->dir.dirName, CELL_SAVEDATA_DIRNAME_SIZE - 1));
    memcpy(vm_base + get_ea + 64, &input->getParam, 1552);
    vm_write32(get_ea + 64 + 1280, input->getParam.attribute);
    vm_write32(get_ea + 1616, input->bind);
    vm_write32(get_ea + 1620, (u32)input->sizeKB);
    vm_write32(get_ea + 1624, (u32)input->sysSizeKB);
    vm_write32(get_ea + 1628, input->fileNum);
    vm_write32(get_ea + 1632, input->fileListNum);
    u32 files = input->fileListNum ? scratch_alloc(input->fileListNum * 56) : 0;
    if (input->fileListNum && !files) return CELL_SAVEDATA_CBRESULT_ERR_FAILURE;
    vm_write32(get_ea + 1636, files);
    for (u32 i = 0; i < input->fileListNum; i++) {
        const CellSaveDataFileStat* f = input->fileList + i;
        u32 dst = files + i * 56;
        vm_write32(dst, f->fileType); vm_write64(dst + 8, f->st_size);
        vm_write64(dst + 16, (u64)f->st_atime);
        vm_write64(dst + 24, (u64)f->st_mtime);
        vm_write64(dst + 32, (u64)f->st_ctime);
        memcpy(vm_base + dst + 40, f->fileName, CELL_SAVEDATA_FILENAME_SIZE);
    }

    printf("[cellSaveData] dispatching funcStat OPD=0x%08X (cb=0x%X get=0x%X set=0x%X, isNew=%d, userdata=0x%08X)\n",
           func_opd, cb_ea, get_ea, set_ea, (int)input->isNewData, *userdata_ea);
    g_ps3_guest_caller(func_opd, cb_ea, get_ea, set_ea, 0, 0, 0, 0, 0);

    *userdata_ea = vm_read32(cb_ea + 16);
    u32 params = vm_read32(set_ea);
    output->setParam = params ? (CellSaveDataSystemFileParam*)(vm_base + params) : NULL;
    output->reCreateMode = vm_read32(set_ea + 4);
    output->indicator = NULL;
    s32 result = (s32)vm_read32(cb_ea);
    printf("[cellSaveData] funcStat returned cbResult.result=%d\n", result);
    return result;
}

static int savedata_system_file(const char* name)
{
    if (!strcmp(name, "PARAM.SFO") || !strcmp(name, "PARAM.PFD")) return 1;
    size_t len = strlen(name);
    return len >= 4 && !strcmp(name + len - 4, ".tmp");
}

static u32 savedata_content_type(const char* name)
{
    if (!strcmp(name, "ICON0.PNG")) return CELL_SAVEDATA_FILETYPE_CONTENT_ICON0;
    if (!strcmp(name, "ICON1.PAM")) return CELL_SAVEDATA_FILETYPE_CONTENT_ICON1;
    if (!strcmp(name, "PIC1.PNG")) return CELL_SAVEDATA_FILETYPE_CONTENT_PIC1;
    if (!strcmp(name, "SND0.AT3")) return CELL_SAVEDATA_FILETYPE_CONTENT_SND0;
    return CELL_SAVEDATA_FILETYPE_NORMALFILE;
}

static int pfd_has(const char* save_path, const char* name)
{
    char path[PS3_HOST_PATH_MAX], line[64];
    if (!save_file_path(path, sizeof(path), save_path, "PARAM.PFD", "")) return 0;
    FILE* fp = ps3_utf8_fopen(path, "rb");
    if (!fp) return 0;
    int found = 0;
    while (!found && fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = 0;
        found = !strcmp(line, name);
    }
    fclose(fp);
    return found;
}

static void pfd_add(const char* save_path, const char* name)
{
    char path[PS3_HOST_PATH_MAX];
    if (pfd_has(save_path, name) || !save_file_path(path, sizeof(path), save_path, "PARAM.PFD", "")) return;
    char buf[4096];
    size_t used = 0;
    FILE* fp = ps3_utf8_fopen(path, "rb");
    if (fp) {
        used = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
    }
    if (used > 0 && buf[used - 1] != '\n' && used + 1 < sizeof(buf))
        buf[used++] = '\n';
    size_t nlen = strlen(name);
    if (used + nlen + 1 < sizeof(buf)) {
        memcpy(buf + used, name, nlen);
        used += nlen;
        buf[used++] = '\n';
        atomic_write_file(path, buf, used);
    }
}

static u32 savedata_file_type(const char* save_path, const char* name)
{
    u32 t = savedata_content_type(name);
    return t == CELL_SAVEDATA_FILETYPE_NORMALFILE && pfd_has(save_path, name)
         ? CELL_SAVEDATA_FILETYPE_SECUREFILE : t;
}

static u32 enumerate_save_files(const char* save_path,
                                 CellSaveDataFileStat* fileList, u32 max)
{
    u32 count = 0;

#ifdef _WIN32
    {
        char search[PS3_HOST_PATH_MAX];
        if (!save_file_path(search, sizeof(search), save_path, "*", ""))
            return 0;
        wchar_t sbuf[512];
        wchar_t* wsearch = ps3_utf8_to_wide(search, sbuf, 512);
        if (!wsearch)
            return 0;
        WIN32_FIND_DATAW fd;
        HANDLE hFind = FindFirstFileW(wsearch, &fd);
        ps3_utf8_wide_free(wsearch, sbuf);
        if (hFind == INVALID_HANDLE_VALUE)
            return 0;

        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            char fname[CELL_SAVEDATA_FILENAME_SIZE * 4];
            if (!WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, fname, (int)sizeof(fname), NULL, NULL))
                continue;
            if (savedata_system_file(fname))
                continue;
            if (count < max && fileList) {
                memset(&fileList[count], 0, sizeof(CellSaveDataFileStat));
                fileList[count].fileType = savedata_file_type(save_path, fname);
                strncpy(fileList[count].fileName, fname,
                        CELL_SAVEDATA_FILENAME_SIZE - 1);
                ULARGE_INTEGER sz;
                sz.HighPart = fd.nFileSizeHigh;
                sz.LowPart  = fd.nFileSizeLow;
                fileList[count].st_size  = (u64)sz.QuadPart;
                fileList[count].st_atime = filetime_to_unix(fd.ftLastAccessTime);
                fileList[count].st_mtime = filetime_to_unix(fd.ftLastWriteTime);
                fileList[count].st_ctime = filetime_to_unix(fd.ftCreationTime);
            }
            count++;
        } while (FindNextFileW(hFind, &fd));

        FindClose(hFind);
    }
#else
    {
        DIR* dp = opendir(save_path);
        if (!dp)
            return 0;

        struct dirent* de;
        while ((de = readdir(dp)) != NULL) {
            if (de->d_name[0] == '.' || savedata_system_file(de->d_name))
                continue;
            char full[PS3_HOST_PATH_MAX];
            ps3_host_stat_t st;
            if (!save_file_path(full, sizeof(full), save_path, de->d_name, "") || ps3_utf8_stat64(full, &st) != 0)
                continue;
            if (S_ISDIR(st.st_mode))
                continue;
            if (count < max && fileList) {
                memset(&fileList[count], 0, sizeof(CellSaveDataFileStat));
                fileList[count].fileType = savedata_file_type(save_path, de->d_name);
                strncpy(fileList[count].fileName, de->d_name,
                        CELL_SAVEDATA_FILENAME_SIZE - 1);
                fileList[count].st_size = (u64)st.st_size;
#if defined(__APPLE__)
                fileList[count].st_atime = (s64)st.st_atimespec.tv_sec;
                fileList[count].st_mtime = (s64)st.st_mtimespec.tv_sec;
                fileList[count].st_ctime = (s64)st.st_ctimespec.tv_sec;
#else
                fileList[count].st_atime = (s64)st.st_atim.tv_sec;
                fileList[count].st_mtime = (s64)st.st_mtim.tv_sec;
                fileList[count].st_ctime = (s64)st.st_ctim.tv_sec;
#endif
            }
            count++;
        }
        closedir(dp);
    }
#endif

    return count;
}

static s32 process_file_op(const char* save_path, CellSaveDataFileSet* set, save_tx* tx)
{
    if (!set) return CELL_SAVEDATA_ERROR_PARAM;
    const char* name = set->fileName;
    switch (set->fileType) {
    case CELL_SAVEDATA_FILETYPE_CONTENT_ICON0: name = "ICON0.PNG"; break;
    case CELL_SAVEDATA_FILETYPE_CONTENT_ICON1: name = "ICON1.PAM"; break;
    case CELL_SAVEDATA_FILETYPE_CONTENT_PIC1: name = "PIC1.PNG"; break;
    case CELL_SAVEDATA_FILETYPE_CONTENT_SND0: name = "SND0.AT3"; break;
    case CELL_SAVEDATA_FILETYPE_SECUREFILE:
    case CELL_SAVEDATA_FILETYPE_NORMALFILE: break;
    default: return CELL_SAVEDATA_ERROR_PARAM;
    }
    if (!name || !name[0] || strnlen(name, CELL_SAVEDATA_FILENAME_SIZE) == CELL_SAVEDATA_FILENAME_SIZE ||
        strchr(name, '/') || strchr(name, '\\') || !strcmp(name, ".") || !strcmp(name, "..") ||
        (set->fileOperation != CELL_SAVEDATA_FILEOP_DELETE && !set->fileBuf))
        return CELL_SAVEDATA_ERROR_PARAM;
    char file_path[PS3_HOST_PATH_MAX], tmp_path[PS3_HOST_PATH_MAX];
    if (!save_file_path(file_path, sizeof(file_path), save_path, name, "") ||
        !save_file_path(tmp_path, sizeof(tmp_path), save_path, name, ".tmp"))
        return CELL_SAVEDATA_ERROR_ACCESS_ERROR;

    switch (set->fileOperation) {
    case CELL_SAVEDATA_FILEOP_READ: {
        staged_file* sf = tx ? tx_find(tx, name) : NULL;
        const char* read_path = (sf && !sf->is_delete) ? tmp_path : file_path;
        FILE* fp = ps3_utf8_fopen(read_path, "rb");
        if (!fp) {
            printf("[cellSaveData] file read: cannot open '%s'\n", read_path);
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        if (set->fileOffset > 0) {
#ifdef _WIN32
            _fseeki64(fp, (long long)set->fileOffset, SEEK_SET);
#else
            fseeko(fp, (off_t)set->fileOffset, SEEK_SET);
#endif
        }
        size_t read_size = (size_t)set->fileSize;
        if (read_size > set->fileBufSize) read_size = set->fileBufSize;
        vm_io_begin(set->fileBuf, read_size);
        size_t got = fread(set->fileBuf, 1, read_size, fp);
        vm_io_end(set->fileBuf, read_size);
        int failed = ferror(fp);
        if (fclose(fp) != 0) failed = 1;
        if (!failed && got > 0 && s_on_save_load) s_on_save_load();
        return failed ? CELL_SAVEDATA_ERROR_ACCESS_ERROR : (s32)got;
    }

    case CELL_SAVEDATA_FILEOP_WRITE:
    case CELL_SAVEDATA_FILEOP_WRITE_NOTRUNC: {
        host_mkdirs(save_path);
        size_t write_size = (size_t)set->fileSize;
        if (write_size > set->fileBufSize) write_size = set->fileBufSize;
        staged_file* sf = tx ? tx_find(tx, name) : NULL;
        int first_touch = 0;
        if (!sf) {
            if (!tx || tx->count >= 32u) return CELL_SAVEDATA_ERROR_INTERNAL;
            sf = &tx->items[tx->count++];
            memset(sf, 0, sizeof(*sf));
            strncpy(sf->name, name, sizeof(sf->name) - 1);
            sf->file_type = set->fileType;
            first_touch = 1;
        } else if (sf->is_delete) {
            sf->is_delete = 0;
            sf->file_type = set->fileType;
            first_touch = 1;
        }
        const int truncate = (set->fileOperation == CELL_SAVEDATA_FILEOP_WRITE && set->fileOffset == 0);
        if (first_touch && !truncate) {
            if (copy_existing_to_tmp(file_path, tmp_path) != 0)
                return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        FILE* fp = ps3_utf8_fopen(tmp_path, truncate ? "wb" : "r+b");
        if (!fp && !truncate) fp = ps3_utf8_fopen(tmp_path, "wb");
        if (!fp) {
            printf("[cellSaveData] file write: cannot open '%s'\n", tmp_path);
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        if (set->fileOffset > 0) {
#ifdef _WIN32
            _fseeki64(fp, (long long)set->fileOffset, SEEK_SET);
#else
            fseeko(fp, (off_t)set->fileOffset, SEEK_SET);
#endif
        }
        size_t wrote = write_size ? fwrite(set->fileBuf, 1, write_size, fp) : 0;
        int failed = wrote != write_size;
        if (!failed && ps3_file_sync(fp) != 0) failed = 1;
        if (fclose(fp) != 0) failed = 1;
        return failed ? CELL_SAVEDATA_ERROR_ACCESS_ERROR : (s32)wrote;
    }

    case CELL_SAVEDATA_FILEOP_DELETE: {
        staged_file* sf = tx ? tx_find(tx, name) : NULL;
        if (sf) {
            if (!sf->is_delete) ps3_utf8_remove(tmp_path);
            sf->is_delete = 1;
        } else if (tx && tx->count < 32u) {
            sf = &tx->items[tx->count++];
            memset(sf, 0, sizeof(*sf));
            strncpy(sf->name, name, sizeof(sf->name) - 1);
            sf->is_delete = 1;
        } else {
            ps3_utf8_remove(file_path);
        }
        return 0;
    }

    default:
        return 0;
    }
}

static void write_param_sfo(const char* save_path, const CellSaveDataSystemFileParam* param)
{
    char sfo_path[PS3_HOST_PATH_MAX];
    if (!param || !save_file_path(sfo_path, sizeof(sfo_path), save_path, "PARAM.SFO", "")) return;

    const char* dir = save_path;
    for (const char* q = save_path; *q; q++)
        if ((*q == '/' || *q == '\\') && q[1]) dir = q + 1;

    char title[CELL_SAVEDATA_SYSP_TITLE_SIZE], sub[CELL_SAVEDATA_SYSP_SUBTITLE_SIZE];
    char detail[CELL_SAVEDATA_SYSP_DETAIL_SIZE], lp[CELL_SAVEDATA_SYSP_LPARAM_SIZE];
    snprintf(title, sizeof title, "%.*s", (int)sizeof title - 1, param->title);
    snprintf(sub, sizeof sub, "%.*s", (int)sizeof sub - 1, param->subTitle);
    snprintf(detail, sizeof detail, "%.*s", (int)sizeof detail - 1, param->detail);
    snprintf(lp, sizeof lp, "%.*s", (int)sizeof lp - 1, param->listParam);

    uint8_t buf[4096];
    size_t n = ps3_psf_build(buf, sizeof buf, dir, title, sub, detail, param->attribute, lp);
    if (!n) return;
    atomic_write_file(sfo_path, buf, n);
}

static void read_param_sfo(const char* save_path, CellSaveDataSystemFileParam* param)
{
    if (!param) return;
    memset(param, 0, sizeof(CellSaveDataSystemFileParam));

    char sfo_path[PS3_HOST_PATH_MAX];
    if (!save_file_path(sfo_path, sizeof(sfo_path), save_path, "PARAM.SFO", "")) return;
    FILE* fp = ps3_utf8_fopen(sfo_path, "rb");
    if (!fp) return;

    uint8_t buf[8192];
    size_t got = fread(buf, 1, sizeof buf, fp);
    fclose(fp);
    if (got >= 4 && buf[0] == 0 && buf[1] == 'P' && buf[2] == 'S' && buf[3] == 'F') {
        uint32_t attr = 0;
        if (ps3_psf_parse(buf, got, param->title, sizeof param->title, param->subTitle, sizeof param->subTitle,
                          param->detail, sizeof param->detail, &attr, param->listParam, sizeof param->listParam))
            param->attribute = attr;
        return;
    }

    char text[sizeof buf + 1];
    memcpy(text, buf, got); text[got] = 0;
    for (char* line = text; *line; ) {
        char* nl = line; while (*nl && *nl != '\n') nl++;
        char saved = *nl; *nl = 0;
        size_t len = strlen(line);
        while (len > 0 && line[len-1] == '\r') line[--len] = '\0';

        if (strncmp(line, "TITLE=", 6) == 0)
            strncpy(param->title, line + 6, CELL_SAVEDATA_SYSP_TITLE_SIZE - 1);
        else if (strncmp(line, "SUB_TITLE=", 10) == 0)
            strncpy(param->subTitle, line + 10, CELL_SAVEDATA_SYSP_SUBTITLE_SIZE - 1);
        else if (strncmp(line, "DETAIL=", 7) == 0)
            strncpy(param->detail, line + 7, CELL_SAVEDATA_SYSP_DETAIL_SIZE - 1);
        else if (strncmp(line, "ATTRIBUTE=", 10) == 0)
            param->attribute = (u32)atoi(line + 10);
        else if (strncmp(line, "LIST_PARAM=", 11) == 0)
            strncpy(param->listParam, line + 11, CELL_SAVEDATA_SYSP_LPARAM_SIZE - 1);
        if (!saved) break;
        line = nl + 1;
    }
}

static s32 savedata_execute_locked(const char* dirName, int is_save,
                                   CellSaveDataSetBuf* setBuf,
                                   CellSaveDataStatCallback funcStat,
                                   CellSaveDataFileCallback funcFile,
                                   void* userdata)
{
    char save_path[PS3_HOST_PATH_MAX];
    if (!build_save_path(save_path, sizeof(save_path), dirName)) {
        printf("[cellSaveData] save path for dir='%s' under '%s' is too long\n", dirName, s_save_root);
        return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
    }

    int is_new = !dir_has_save(save_path);

    printf("[cellSaveData] %s dir='%s' (new=%d)\n",
           is_save ? "SAVE" : "LOAD", dirName, is_new);

    u32 file_list_max = vm_read32((u32)(uintptr_t)setBuf + 4);
    if (file_list_max > CELL_SAVEDATA_LISTITEM_MAX) return CELL_SAVEDATA_ERROR_PARAM;
    CellSaveDataFileStat* fileList = NULL;
    u32 fileNum = 0;

    if (file_list_max > 0) {
        fileList = (CellSaveDataFileStat*)calloc(file_list_max, sizeof(CellSaveDataFileStat));
        if (!fileList) return CELL_SAVEDATA_ERROR_INTERNAL;
        if (!is_new) {
            fileNum = enumerate_save_files(save_path, fileList, file_list_max);
        }
    }

    CellSaveDataStatGet statGet;
    memset(&statGet, 0, sizeof(statGet));
    statGet.hddFreeSizeKB = 1024 * 1024;
    statGet.isNewData = is_new ? 1 : 0;
    strncpy(statGet.dir.dirName, dirName, CELL_SAVEDATA_DIRNAME_SIZE - 1);

    if (!is_new) {
        ps3_host_stat_t hst;
        if (ps3_utf8_stat64(save_path, &hst) == 0) {
#ifdef _WIN32
            statGet.dir.st_atime = (s64)hst.st_atime;
            statGet.dir.st_mtime = (s64)hst.st_mtime;
            statGet.dir.st_ctime = (s64)hst.st_ctime;
#elif defined(__APPLE__)
            statGet.dir.st_atime = (s64)hst.st_atimespec.tv_sec;
            statGet.dir.st_mtime = (s64)hst.st_mtimespec.tv_sec;
            statGet.dir.st_ctime = (s64)hst.st_ctimespec.tv_sec;
#else
            statGet.dir.st_atime = (s64)hst.st_atim.tv_sec;
            statGet.dir.st_mtime = (s64)hst.st_mtim.tv_sec;
            statGet.dir.st_ctime = (s64)hst.st_ctim.tv_sec;
#endif
        }
        read_param_sfo(save_path, &statGet.getParam);
    }

    statGet.fileNum = fileNum;
    statGet.fileListNum = fileNum < file_list_max ? fileNum : file_list_max;
    statGet.fileList = fileList;

    CellSaveDataStatSet statSet;
    memset(&statSet, 0, sizeof(statSet));

    u32 callback_userdata = (u32)(uintptr_t)userdata;
    s32 result = dispatch_func_stat((uint32_t)(uintptr_t)funcStat, &callback_userdata, &statGet, &statSet);

    if (result < 0) {
        printf("[cellSaveData] stat callback returned error %d\n", result);
        free(fileList);
        if (result == CELL_SAVEDATA_CBRESULT_ERR_NODATA)
            return CELL_SAVEDATA_ERROR_NODATA;
        return CELL_SAVEDATA_ERROR_CBRESULT;
    }

    int has_param = 0;
    CellSaveDataSystemFileParam saved_params;
    if (is_save && statSet.setParam) {
        memcpy(&saved_params, statSet.setParam, sizeof(saved_params));
        saved_params.attribute = ps3_bswap32(saved_params.attribute);
        has_param = 1;
    }

    save_tx tx;
    tx.count = 0;

    if (funcFile && result == CELL_SAVEDATA_CBRESULT_OK_NEXT) {
        u32 exc_size = 0;
        while (1) {
            CellSaveDataFileSet fileSet;
            result = dispatch_func_file((u32)(uintptr_t)funcFile, &callback_userdata, exc_size, &fileSet);
            if (result != CELL_SAVEDATA_CBRESULT_OK_NEXT) break;
            s32 exc = process_file_op(save_path, &fileSet, &tx);
            printf("[cellSaveData] file op=%u type=%u name='%s' off=%u size=%u buf=%u -> %d\n",
                   fileSet.fileOperation, fileSet.fileType,
                   fileSet.fileName ? fileSet.fileName : "", fileSet.fileOffset,
                   fileSet.fileSize, fileSet.fileBufSize, exc);
            if (exc < 0) { tx_abort(&tx, save_path); free(fileList); return exc; }
            exc_size = (u32)exc;
        }
    }

    free(fileList);

    if (result < 0) {
        tx_abort(&tx, save_path);
        if (result == CELL_SAVEDATA_CBRESULT_ERR_NODATA)
            return CELL_SAVEDATA_ERROR_NODATA;
        return CELL_SAVEDATA_ERROR_CBRESULT;
    }

    if (tx_commit(&tx, save_path) != 0) {
        tx_abort(&tx, save_path);
        return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
    }

    if (has_param) {
        host_mkdirs(save_path);
        write_param_sfo(save_path, &saved_params);
    }

    printf("[cellSaveData] %s complete for '%s'\n",
           is_save ? "SAVE" : "LOAD", dirName);
    return CELL_OK;
}

static s32 savedata_execute(const char* dirName, int is_save,
                            CellSaveDataSetBuf* setBuf,
                            CellSaveDataStatCallback funcStat,
                            CellSaveDataFileCallback funcFile,
                            void* userdata)
{
    if (__atomic_load_n(&s_shutting_down, __ATOMIC_ACQUIRE))
        return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
    save_lock();
    s32 r = __atomic_load_n(&s_shutting_down, __ATOMIC_ACQUIRE)
          ? CELL_SAVEDATA_ERROR_ACCESS_ERROR
          : savedata_execute_locked(dirName, is_save, setBuf, funcStat, funcFile, userdata);
    save_unlock();
    return r;
}

static s32 savedata_auto(const char* op, int is_save, u32 version, const char* dirName,
                         CellSaveDataSetBuf* setBuf, CellSaveDataStatCallback funcStat,
                         CellSaveDataFileCallback funcFile, void* userdata)
{
    dirName = savedata_host_str(dirName);
    printf("[cellSaveData] %s(version=%u, dir='%s')\n", op, version, dirName ? dirName : "<null>");
    if (!dirName || !setBuf || !funcStat)
        return CELL_SAVEDATA_ERROR_PARAM;

    s32 r = savedata_execute(dirName, is_save, setBuf, funcStat, funcFile, userdata);
    return !is_save && r == CELL_SAVEDATA_ERROR_NODATA ? CELL_OK : r;
}

s32 cellSaveDataAutoLoad2(u32 version, const char* dirName,
                           u32 errDialog,
                           CellSaveDataSetBuf* setBuf,
                           CellSaveDataStatCallback funcStat,
                           CellSaveDataFileCallback funcFile,
                           u32 container, void* userdata)
{
    return savedata_auto("AutoLoad2", 0, version, dirName, setBuf, funcStat, funcFile, userdata);
}

s32 cellSaveDataDelete2(u32 container)
{
    printf("[cellSaveData] Delete2(container=%u)\n", container);

    return CELL_OK;
}

s32 cellSaveDataAutoSave(u32 version, const char* dirName,
                          u32 errDialog,
                          CellSaveDataSetBuf* setBuf,
                          CellSaveDataStatCallback funcStat,
                          CellSaveDataFileCallback funcFile,
                          u32 container, void* userdata)
{
    return savedata_auto("AutoSave", 1, version, dirName, setBuf, funcStat, funcFile, userdata);
}

s32 cellSaveDataAutoLoad(u32 version, const char* dirName,
                          u32 errDialog,
                          CellSaveDataSetBuf* setBuf,
                          CellSaveDataStatCallback funcStat,
                          CellSaveDataFileCallback funcFile,
                          u32 container, void* userdata)
{
    return savedata_auto("AutoLoad", 0, version, dirName, setBuf, funcStat, funcFile, userdata);
}

#include "../../runtime/ppu/ppu_context.h"

extern void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));

#define SAVEDATA_ARG9_SP_OFF 112u

static void savedata_user_auto(ppu_context* ctx, const char* op, int is_save)
{
    uint32_t userdata = (uint32_t)vm_read64((uint32_t)ctx->gpr[1] + SAVEDATA_ARG9_SP_OFF);
    printf("[cellSaveData] User%s(user=%u, userdata=0x%08X)\n", op, (u32)ctx->gpr[4], userdata);
    ctx->gpr[3] = (uint64_t)(int64_t)
        savedata_auto(is_save ? "AutoSave" : "AutoLoad2", is_save, (u32)ctx->gpr[3],
                      (const char*)(uintptr_t)(u32)ctx->gpr[5],
                      (CellSaveDataSetBuf*)(uintptr_t)(u32)ctx->gpr[7],
                      (CellSaveDataStatCallback)(uintptr_t)(u32)ctx->gpr[8],
                      (CellSaveDataFileCallback)(uintptr_t)(u32)ctx->gpr[9],
                      (void*)(uintptr_t)userdata);
}

static void hle_cellSaveDataUserAutoLoad(ppu_context* ctx) { savedata_user_auto(ctx, "AutoLoad", 0); }
static void hle_cellSaveDataUserAutoSave(ppu_context* ctx) { savedata_user_auto(ctx, "AutoSave", 1); }

void cellSaveData_register_ctx_handlers(void)
{
    ps3_hle_register_ctx(0xCDC6AEFDu, "cellSaveDataUserAutoLoad",
                         hle_cellSaveDataUserAutoLoad);
    ps3_hle_register_ctx(0x52AAC4FAu, "cellSaveDataUserAutoSave",
                         hle_cellSaveDataUserAutoSave);
}

s32 cellSaveDataUserAutoLoad(u32 version, u32 userId, const char* dirName,
                             u32 errDialog, CellSaveDataSetBuf* setBuf,
                             CellSaveDataStatCallback funcStat,
                             CellSaveDataFileCallback funcFile, u32 container)
{
    printf("[cellSaveData] UserAutoLoad(user=%u) [8-arg path: userdata unavailable]\n", userId);
    return cellSaveDataAutoLoad(version, dirName, errDialog, setBuf,
                                funcStat, funcFile, container, NULL);
}
