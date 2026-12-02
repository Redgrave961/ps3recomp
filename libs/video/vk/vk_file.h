#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

FILE* open_utf8(const std::string& path, const char* mode);
bool replace_file_utf8(const std::string& src, const std::string& dst);
void remove_file_utf8(const std::string& path);
bool seek_file(FILE* f, uint64_t offset);
uint64_t file_size(FILE* f);
bool read_file_at(FILE* f, uint64_t offset, void* dst, uint32_t size);
