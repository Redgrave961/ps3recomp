#ifndef PS3RECOMP_HOST_FS_H
#define PS3RECOMP_HOST_FS_H

#include "../../runtime/platform/ps3_utf8_fs.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static inline void host_mkdirs(const char* path)
{
    const size_t n = strlen(path) + 1;
    char* tmp = n > 1 ? (char*)malloc(n) : NULL;
    if (!tmp) return;
    memcpy(tmp, path, n);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            ps3_utf8_mkdir(tmp);
            *p = saved;
        }
    }
    ps3_utf8_mkdir(tmp);
    free(tmp);
}

static inline int host_path_kind(const char* path)
{
    ps3_host_stat_t st;
    if (ps3_utf8_stat64(path, &st) != 0)
        return -1;
#ifdef _WIN32
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode) != 0;
#endif
}

static inline int host_dir_exists(const char* path)  { return host_path_kind(path) == 1; }
static inline int host_file_exists(const char* path) { return host_path_kind(path) == 0; }

static inline void host_native_slashes(char* path)
{
#ifdef _WIN32
    for (char* p = path; *p; p++)
        if (*p == '/') *p = '\\';
#else
    (void)path;
#endif
}

#endif
