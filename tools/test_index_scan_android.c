#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include "../letsgo-recomp-main/runtime/nvn/vulkan/index_scan_neon.h"

int main(void) {
    uint16_t a[272];
    uint32_t b[272], seed = 1;
    unsigned cases = 0;
    const uint32_t restarts[] = {0, 1, 32768, 65535, 0x80000000u, 0xffffffffu};
    for (unsigned mode = 0; mode < 4; mode++) {
        for (unsigned r = 0; r < sizeof restarts / sizeof restarts[0]; r++) {
            uint32_t rs = restarts[r];
            for (unsigned i = 0; i < 272; i++) {
                seed = seed * 1664525u + 1013904223u;
                b[i] = mode == 0 ? seed : mode == 1 ? rs : mode == 2 ? 0 : (i & 1 ? rs : UINT32_MAX);
                a[i] = (uint16_t)b[i];
            }
            for (unsigned off = 0; off < 8; off++) {
                for (unsigned n = 0; n <= 257; n++) {
                    uint32_t m16 = 0, m32 = 0;
                    for (unsigned i = 0; i < n; i++) {
                        uint16_t x = a[off + i];
                        uint32_t y = b[off + i];
                        if (x != (uint16_t)rs && x > m16) m16 = x;
                        if (y != rs && y > m32) m32 = y;
                    }
                    assert(scan_max16_neon(a + off, n, (uint16_t)rs) == m16);
                    assert(scan_max32_neon(b + off, n, rs) == m32);
                    cases += 2;
                }
            }
        }
    }
    printf("PASS: %u index scans (random, restart-only, zero, maxima, tails and offsets)\n", cases);
    return 0;
}
