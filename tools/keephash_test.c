// Checks the kept-vertex content hash (runtime/nvn/vulkan/keephash.h): the NEON and C versions agree, every single-bit change
// and the changes a weak hash misses (two top-bit flips in one lane, swapped stripes, a moved tail, zero padding vs. length)
// change both halves, and the speed. Build for the RP6 with the NDK clang (aarch64-linux-android33-clang -O2) and run it from
// /data/local/tmp; on the PC any C compiler checks the C version alone.
#include "../letsgo-recomp-main/runtime/nvn/vulkan/keephash.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int fails;
static void same(const char *what, const uint64_t a[2], const uint64_t b[2]) {
    if (a[0] != b[0] || a[1] != b[1]) { printf("FAIL %s: versions differ\n", what); fails++; }
}
static void differ(const char *what, const uint64_t a[2], const uint64_t b[2]) {
    if (a[0] == b[0] || a[1] == b[1]) { printf("FAIL %s: hash unchanged (%016llx %016llx)\n", what, (unsigned long long)a[0], (unsigned long long)a[1]); fails++; }
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(void) {
    enum { N = 64 << 10 };
    uint8_t *buf = malloc(N + 64), *alt = malloc(N + 64);
    uint64_t s = 1;
    for (int i = 0; i < N + 64; i++) buf[i] = (uint8_t)kh_splitmix(&s);
    uint64_t h[2], c[2], g[2];
    // every length 0 .. 2100 and some big ones, at offsets 0 .. 7: the versions agree, and the length counts
    uint64_t prev[2] = {0, 0};
    for (uint64_t len = 0; len <= N; len = len < 2100 ? len + 1 : len * 2 + 13) {
        if (len > N) break;
        for (int o = 0; o < 8; o++) {
            kh_hash(buf + o, len, h);
            kh_hash_c(buf + o, len, c);
            same("length", h, c);
        }
        if (len) differ("length change", h, prev);
        prev[0] = h[0], prev[1] = h[1];
    }
    // zero data: lengths 1 .. 200 all differ from each other's neighbours (padding vs. length)
    memset(alt, 0, N);
    for (int len = 1; len < 200; len++) { kh_hash(alt, len, h); kh_hash(alt, len + 1, c); differ("zero padding", h, c); }
    // every single-bit flip over 3000 bytes (stripes, a block boundary, the tail)
    const uint64_t L = 3000;
    kh_hash(buf, L, g);
    for (uint64_t bit = 0; bit < L * 8; bit++) {
        buf[bit / 8] ^= (uint8_t)(1u << (bit % 8));
        kh_hash(buf, L, h);
        kh_hash_c(buf, L, c);
        same("bit flip", h, c);
        differ("bit flip", h, g);
        buf[bit / 8] ^= (uint8_t)(1u << (bit % 8));
    }
    // two flips of a word's top bit in the same lane of different stripes (cancel in a plain multiply-xor chain)
    for (int a = 0; a < 40; a++)
        for (int b = a + 1; b < 40; b++) {
            buf[a * 64 + 7] ^= 0x80, buf[b * 64 + 7] ^= 0x80;
            kh_hash(buf, L, h);
            differ("two top bits", h, g);
            buf[a * 64 + 7] ^= 0x80, buf[b * 64 + 7] ^= 0x80;
        }
    // float sign flips in pairs (bit 31 of the same lane of two stripes)
    for (int a = 0; a < 40; a++)
        for (int b = a + 1; b < 40; b++) {
            buf[a * 64 + 3] ^= 0x80, buf[b * 64 + 3] ^= 0x80;
            kh_hash(buf, L, h);
            differ("two sign bits", h, g);
            buf[a * 64 + 3] ^= 0x80, buf[b * 64 + 3] ^= 0x80;
        }
    // two stripes swapped (within a block and across one)
    for (int a = 0; a < 40; a++)
        for (int b = a + 1; b < 40; b++) {
            memcpy(alt, buf, L);
            memcpy(alt + a * 64, buf + b * 64, 64);
            memcpy(alt + b * 64, buf + a * 64, 64);
            kh_hash(alt, L, h);
            differ("swapped stripes", h, g);
        }
    // two 8-byte words swapped within a stripe (neighbour lanes)
    for (int a = 0; a < 46; a++) {
        memcpy(alt, buf, L);
        memcpy(alt + a * 64, buf + a * 64 + 8, 8);
        memcpy(alt + a * 64 + 8, buf + a * 64, 8);
        kh_hash(alt, L, h);
        differ("swapped words", h, g);
    }
    // speed over 16 MB (cold: larger than the caches)
    enum { BIG = 16 << 20 };
    uint8_t *big = malloc(BIG);
    for (int i = 0; i < BIG; i += 8) { uint64_t v = kh_splitmix(&s); memcpy(big + i, &v, 8); }
    uint8_t *dst = malloc(BIG);
    double t0 = now();
    uint64_t x = 0;
    for (int r = 0; r < 20; r++) { kh_hash(big, BIG, h); x ^= h[0]; }
    double t1 = now();
    for (int r = 0; r < 20; r++) { memcpy(dst, big, BIG); x ^= dst[r]; }
    double t2 = now();
    printf("hash %.2f GB/s, memcpy %.2f GB/s (%llx)\n", 20.0 * BIG / (t1 - t0) / 1e9, 20.0 * BIG / (t2 - t1) / 1e9, (unsigned long long)x);
    // and over 256 KB (warm in L2: the hash's own speed)
    t0 = now();
    for (int r = 0; r < 2000; r++) { kh_hash(big, 256 << 10, h); x ^= h[0]; }
    t1 = now();
    printf("hash in L2 %.2f GB/s (%llx)\n", 2000.0 * (256 << 10) / (t1 - t0) / 1e9, (unsigned long long)x);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
