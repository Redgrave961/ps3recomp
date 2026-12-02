#include "vk_file.h"

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <vector>
#else
#include <unistd.h>
#endif

namespace {

#ifdef _WIN32
std::wstring wide(const std::string& s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::vector<wchar_t> w(n > 0 ? (size_t)n : 1u, 0);
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w.data();
}
#endif

}

FILE* open_utf8(const std::string& path, const char* mode)
{
#ifdef _WIN32
    return _wfopen(wide(path).c_str(), wide(mode).c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

bool replace_file_utf8(const std::string& src, const std::string& dst)
{
#ifdef _WIN32
    return MoveFileExW(wide(src).c_str(), wide(dst).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return std::rename(src.c_str(), dst.c_str()) == 0;
#endif
}

void remove_file_utf8(const std::string& path)
{
#ifdef _WIN32
    DeleteFileW(wide(path).c_str());
#else
    std::remove(path.c_str());
#endif
}

bool seek_file(FILE* f, uint64_t offset)
{
#ifdef _WIN32
    return _fseeki64(f, (long long)offset, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)offset, SEEK_SET) == 0;
#endif
}

uint64_t file_size(FILE* f)
{
#ifdef _WIN32
    const long long n = _filelengthi64(_fileno(f));
#else
    const off_t here = ftello(f);
    const off_t n = fseeko(f, 0, SEEK_END) == 0 ? ftello(f) : -1;
    fseeko(f, here, SEEK_SET);
#endif
    return n > 0 ? (uint64_t)n : 0u;
}

bool read_file_at(FILE* f, uint64_t offset, void* dst, uint32_t size)
{
#ifdef _WIN32
    OVERLAPPED at{};
    at.Offset = (DWORD)offset;
    at.OffsetHigh = (DWORD)(offset >> 32);
    DWORD got = 0;
    return ReadFile((HANDLE)_get_osfhandle(_fileno(f)), dst, size, &got, &at) && got == size;
#else
    return pread(fileno(f), dst, size, (off_t)offset) == (ssize_t)size;
#endif
}
