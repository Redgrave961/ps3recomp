#include "vk_file.h"

#ifdef _WIN32
#include <windows.h>
#include <vector>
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
