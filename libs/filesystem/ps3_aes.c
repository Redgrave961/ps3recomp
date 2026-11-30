#include "ps3_aes.h"

#include <cpuid.h>
#include <string.h>

int ps3_aes_hw;

static uint8_t s_sbox[256], s_inv[256];
static uint32_t s_te[4][256], s_td[4][256];

static uint8_t xt(uint8_t x)
{
    return (uint8_t)(x << 1 ^ (x >> 7) * 0x1B);
}

static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    for (; b; b >>= 1, a = xt(a))
        if (b & 1) p ^= a;
    return p;
}

static uint8_t rotl8(uint8_t x, int n)
{
    return (uint8_t)(x << n | x >> (8 - n));
}

static uint32_t rotl(uint32_t x, int n)
{
    return x << n | x >> (32 - n);
}

__attribute__((constructor)) static void ps3_aes_setup(void)
{
    unsigned a, b, c, d;
    ps3_aes_hw = __get_cpuid(1, &a, &b, &c, &d) && (c >> 25 & 1);
    uint8_t p = 1, q = 1;
    do {
        p ^= xt(p);
        q ^= (uint8_t)(q << 1);
        q ^= (uint8_t)(q << 2);
        q ^= (uint8_t)(q << 4);
        if (q & 0x80) q ^= 0x09;
        s_sbox[p] = q ^ rotl8(q, 1) ^ rotl8(q, 2) ^ rotl8(q, 3) ^ rotl8(q, 4) ^ 0x63;
    } while (p != 1);
    s_sbox[0] = 0x63;
    for (int i = 0; i < 256; i++) s_inv[s_sbox[i]] = (uint8_t)i;
    for (int i = 0; i < 256; i++) {
        const uint8_t s = s_sbox[i], v = s_inv[i];
        const uint32_t te = xt(s) | (uint32_t)s << 8 | (uint32_t)s << 16 | (uint32_t)(xt(s) ^ s) << 24;
        const uint32_t td = gmul(v, 14) | (uint32_t)gmul(v, 9) << 8 | (uint32_t)gmul(v, 13) << 16 | (uint32_t)gmul(v, 11) << 24;
        for (int r = 0; r < 4; r++) {
            s_te[r][i] = r ? rotl(te, 8 * r) : te;
            s_td[r][i] = r ? rotl(td, 8 * r) : td;
        }
    }
}

static uint32_t sub_word(uint32_t w)
{
    return s_sbox[w & 0xFF] | (uint32_t)s_sbox[w >> 8 & 0xFF] << 8 | (uint32_t)s_sbox[w >> 16 & 0xFF] << 16 | (uint32_t)s_sbox[w >> 24] << 24;
}

static uint32_t inv_mix(uint32_t w)
{
    return s_td[0][s_sbox[w & 0xFF]] ^ s_td[1][s_sbox[w >> 8 & 0xFF]] ^ s_td[2][s_sbox[w >> 16 & 0xFF]] ^ s_td[3][s_sbox[w >> 24]];
}

void ps3_aes_soft_init(ps3_aes_key* k, const uint8_t* key, int rounds)
{
    const int nk = rounds - 6, words = 4 * (rounds + 1);
    uint32_t* w = k->ew;
    memcpy(w, key, (size_t)nk * 4);
    uint8_t rc = 1;
    for (int i = nk; i < words; i++) {
        uint32_t t = w[i - 1];
        if (i % nk == 0) {
            t = sub_word(t >> 8 | t << 24) ^ rc;
            rc = xt(rc);
        } else if (nk > 6 && i % nk == 4) {
            t = sub_word(t);
        }
        w[i] = w[i - nk] ^ t;
    }
    k->rounds = rounds;
    memcpy(k->dw, w + 4 * rounds, 16);
    for (int r = 1; r < rounds; r++)
        for (int j = 0; j < 4; j++) k->dw[4 * r + j] = inv_mix(w[4 * (rounds - r) + j]);
    memcpy(k->dw + 4 * rounds, w, 16);
}

#define PS3_AES_T(t, a, b, c, d) (t[0][(a) & 0xFF] ^ t[1][(b) >> 8 & 0xFF] ^ t[2][(c) >> 16 & 0xFF] ^ t[3][(d) >> 24])
#define PS3_AES_S(s, a, b, c, d) (s[(a) & 0xFF] | (uint32_t)s[(b) >> 8 & 0xFF] << 8 | (uint32_t)s[(c) >> 16 & 0xFF] << 16 | (uint32_t)s[(d) >> 24] << 24)

__m128i ps3_aes_soft_enc(const ps3_aes_key* k, __m128i x)
{
    const uint32_t* rk = k->ew;
    uint32_t s[4];
    memcpy(s, &x, 16);
    uint32_t s0 = s[0] ^ rk[0], s1 = s[1] ^ rk[1], s2 = s[2] ^ rk[2], s3 = s[3] ^ rk[3];
    for (int r = 1; r < k->rounds; r++) {
        rk += 4;
        const uint32_t t0 = PS3_AES_T(s_te, s0, s1, s2, s3) ^ rk[0], t1 = PS3_AES_T(s_te, s1, s2, s3, s0) ^ rk[1];
        const uint32_t t2 = PS3_AES_T(s_te, s2, s3, s0, s1) ^ rk[2], t3 = PS3_AES_T(s_te, s3, s0, s1, s2) ^ rk[3];
        s0 = t0, s1 = t1, s2 = t2, s3 = t3;
    }
    rk += 4;
    return _mm_set_epi32((int)(PS3_AES_S(s_sbox, s3, s0, s1, s2) ^ rk[3]), (int)(PS3_AES_S(s_sbox, s2, s3, s0, s1) ^ rk[2]),
                         (int)(PS3_AES_S(s_sbox, s1, s2, s3, s0) ^ rk[1]), (int)(PS3_AES_S(s_sbox, s0, s1, s2, s3) ^ rk[0]));
}

__m128i ps3_aes_soft_dec(const ps3_aes_key* k, __m128i x)
{
    const uint32_t* rk = k->dw;
    uint32_t s[4];
    memcpy(s, &x, 16);
    uint32_t s0 = s[0] ^ rk[0], s1 = s[1] ^ rk[1], s2 = s[2] ^ rk[2], s3 = s[3] ^ rk[3];
    for (int r = 1; r < k->rounds; r++) {
        rk += 4;
        const uint32_t t0 = PS3_AES_T(s_td, s0, s3, s2, s1) ^ rk[0], t1 = PS3_AES_T(s_td, s1, s0, s3, s2) ^ rk[1];
        const uint32_t t2 = PS3_AES_T(s_td, s2, s1, s0, s3) ^ rk[2], t3 = PS3_AES_T(s_td, s3, s2, s1, s0) ^ rk[3];
        s0 = t0, s1 = t1, s2 = t2, s3 = t3;
    }
    rk += 4;
    return _mm_set_epi32((int)(PS3_AES_S(s_inv, s3, s2, s1, s0) ^ rk[3]), (int)(PS3_AES_S(s_inv, s2, s1, s0, s3) ^ rk[2]),
                         (int)(PS3_AES_S(s_inv, s1, s0, s3, s2) ^ rk[1]), (int)(PS3_AES_S(s_inv, s0, s3, s2, s1) ^ rk[0]));
}
