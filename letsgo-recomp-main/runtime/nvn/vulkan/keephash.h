// A 128-bit content hash for the vertex data kept from frame to frame (exec.c keep_copy, hash mode): a kept copy is used again
// while the game's bytes hash the same as when it was made. The shape of XXH3's long-input loop with a key table of our own:
// 8 lanes of 64 bits; each 64-byte stripe adds every word to its lane's sum and the product of the two halves of (word ^ key)
// to its lane's product. The key changes per stripe within a block of 16 stripes (so reordered stripes hash differently), and
// all 16 accumulators are scrambled after every block. The tail is zero-padded and the length mixed in at the end; two
// different foldings of the accumulators give the two halves. NEON on AArch64 (4 bytes per vector instruction: ~2x the C
// version's speed), plain C elsewhere. Values only compare within one process run: the NEON and C versions are the same
// function (tools/keephash_test.c checks it).
#ifndef KEEPHASH_H
#define KEEPHASH_H
#include <stdint.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define KH_STRIPES 16
static uint64_t kh_key[KH_STRIPES][8], kh_scr[16], kh_fa[16], kh_fb[16], kh_seed[16];
static int kh_ready;

static uint64_t kh_splitmix(uint64_t *s) {
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static void kh_init(void) {
    if (kh_ready) return;
    uint64_t s = 0x4C47504556545843ull;
    for (int i = 0; i < KH_STRIPES; i++)
        for (int l = 0; l < 8; l++) kh_key[i][l] = kh_splitmix(&s);
    for (int l = 0; l < 16; l++) kh_scr[l] = kh_splitmix(&s), kh_fa[l] = kh_splitmix(&s), kh_fb[l] = kh_splitmix(&s), kh_seed[l] = kh_splitmix(&s);
    kh_ready = 1;
}
static inline uint64_t kh_rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint64_t kh_mul128_fold(uint64_t a, uint64_t b) {
    __uint128_t r = (__uint128_t)a * b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
}
static inline uint64_t kh_avalanche(uint64_t h) {
    h ^= h >> 37;
    h *= 0x165667919E3779F9ull;
    return h ^ (h >> 32);
}
// (acc[0..7]: the products, acc[8..15]: the sums)
static inline void kh_stripe_c(uint64_t acc[16], const uint8_t *p, const uint64_t *key) {
    for (int l = 0; l < 8; l++) {
        uint64_t d = kh_rd64(p + 8 * l), dk = d ^ key[l];
        acc[l] += (uint64_t)(uint32_t)dk * (dk >> 32);
        acc[8 + l] += d;
    }
}
static inline void kh_scramble(uint64_t acc[16]) {
    for (int l = 0; l < 16; l++) {
        uint64_t a = acc[l];
        a ^= a >> 47;
        a ^= kh_scr[l];
        acc[l] = a * 0x9E3779B1ull;
    }
}
static void kh_finish(const uint64_t acc[16], uint64_t len, uint64_t out[2]) {
    uint64_t a = len * 0x9E3779B185EBCA87ull, b = ~len * 0xC2B2AE3D27D4EB4Full;
    for (int l = 0; l < 16; l += 2) {
        a += kh_mul128_fold(acc[l] ^ kh_fa[l], acc[l + 1] ^ kh_fa[l + 1]);
        b += kh_mul128_fold(acc[l] ^ kh_fb[(l + 2) & 15], acc[l + 1] ^ kh_fb[(l + 3) & 15]);
    }
    out[0] = kh_avalanche(a);
    out[1] = kh_avalanche(b);
}

// The plain C version (the reference, and the hash everywhere but AArch64)
static void kh_hash_c(const void *src, uint64_t len, uint64_t out[2]) {
    kh_init();
    const uint8_t *p = src;
    uint64_t acc[16];
    memcpy(acc, kh_seed, sizeof acc);
    uint64_t n = len, s = 0;
    for (; n >= 64; n -= 64, p += 64) {
        kh_stripe_c(acc, p, kh_key[s]);
        if (++s == KH_STRIPES) kh_scramble(acc), s = 0;
    }
    if (n) {
        uint8_t t[64] = {0};
        memcpy(t, p, n);
        kh_stripe_c(acc, t, kh_key[s]);
    }
    kh_finish(acc, len, out);
}

#if defined(__aarch64__)
// pr[j]: the products of lanes 2j, 2j+1; sm[j]: their sums. Two 32-byte halves per stripe: unzip splits (word ^ key) of four
// lanes into their low and high halves at once, and the widening multiply-adds add the products.
static inline void kh_stripe_neon(uint64x2_t pr[4], uint64x2_t sm[4], const uint8_t *p, const uint64_t *key) {
    for (int j = 0; j < 4; j += 2) {
        uint64x2_t d0 = vreinterpretq_u64_u8(vld1q_u8(p + 16 * j)), d1 = vreinterpretq_u64_u8(vld1q_u8(p + 16 * j + 16));
        uint32x4_t k0 = vreinterpretq_u32_u64(veorq_u64(d0, vld1q_u64(key + 2 * j)));
        uint32x4_t k1 = vreinterpretq_u32_u64(veorq_u64(d1, vld1q_u64(key + 2 * j + 2)));
        uint32x4_t lo = vuzp1q_u32(k0, k1), hi = vuzp2q_u32(k0, k1);
        pr[j] = vmlal_u32(pr[j], vget_low_u32(lo), vget_low_u32(hi));
        pr[j + 1] = vmlal_high_u32(pr[j + 1], lo, hi);
        sm[j] = vaddq_u64(sm[j], d0);
        sm[j + 1] = vaddq_u64(sm[j + 1], d1);
    }
}
static inline void kh_load(uint64x2_t pr[4], uint64x2_t sm[4], const uint64_t a[16]) {
    for (int j = 0; j < 4; j++) pr[j] = vld1q_u64(a + 2 * j), sm[j] = vld1q_u64(a + 8 + 2 * j);
}
static inline void kh_store(uint64x2_t pr[4], uint64x2_t sm[4], uint64_t a[16]) {
    for (int j = 0; j < 4; j++) vst1q_u64(a + 2 * j, pr[j]), vst1q_u64(a + 8 + 2 * j, sm[j]);
}
static void kh_hash(const void *src, uint64_t len, uint64_t out[2]) {
    kh_init();
    const uint8_t *p = src;
    uint64_t a[16];
    uint64x2_t pr[4], sm[4];
    kh_load(pr, sm, kh_seed);
    uint64_t n = len;
    while (n >= 64 * KH_STRIPES) {  // (whole blocks)
        for (int s = 0; s < KH_STRIPES; s++, p += 64) kh_stripe_neon(pr, sm, p, kh_key[s]);
        n -= 64 * KH_STRIPES;
        kh_store(pr, sm, a);
        kh_scramble(a);
        kh_load(pr, sm, a);
    }
    int s = 0;
    for (; n >= 64; n -= 64, p += 64, s++) kh_stripe_neon(pr, sm, p, kh_key[s]);
    if (n) {
        uint8_t t[64] = {0};
        memcpy(t, p, n);
        kh_stripe_neon(pr, sm, t, kh_key[s]);
    }
    kh_store(pr, sm, a);
    kh_finish(a, len, out);
}
#else
#define kh_hash kh_hash_c
#endif
#endif
