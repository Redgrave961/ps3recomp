#ifndef PS3EMU_ENDIAN_H
#define PS3EMU_ENDIAN_H

#include <stdint.h>

static inline uint16_t ps3_bswap16(uint16_t v) { return __builtin_bswap16(v); }
static inline uint32_t ps3_bswap32(uint32_t v) { return __builtin_bswap32(v); }
static inline uint64_t ps3_bswap64(uint64_t v) { return __builtin_bswap64(v); }

static inline uint16_t ps3_be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t ps3_be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint64_t ps3_be64(const uint8_t* p) { return (uint64_t)ps3_be32(p) << 32 | ps3_be32(p + 4); }

#endif
