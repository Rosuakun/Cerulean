#pragma once
#include <arm_neon.h>
#include <stdint.h>

// AArch64 guarantees NEON. Mask primitive-restart indices before reducing,
// and leave the tail scalar so the scan never reads beyond the supplied range.
static inline uint32_t scan_max16_neon(const uint16_t *q, uint32_t n, uint16_t restart) {
    uint16x8_t acc = vdupq_n_u16(0), rs = vdupq_n_u16(restart);
    uint32_t i = 0;
    for (; n - i >= 8; i += 8) {
        uint16x8_t v = vld1q_u16(q + i);
        acc = vmaxq_u16(acc, vbicq_u16(v, vceqq_u16(v, rs)));
    }
    uint32_t m = vmaxvq_u16(acc);
    for (; i < n; i++) if (q[i] != restart && q[i] > m) m = q[i];
    return m;
}

static inline uint32_t scan_max32_neon(const uint32_t *q, uint32_t n, uint32_t restart) {
    uint32x4_t acc = vdupq_n_u32(0), rs = vdupq_n_u32(restart);
    uint32_t i = 0;
    for (; n - i >= 4; i += 4) {
        uint32x4_t v = vld1q_u32(q + i);
        acc = vmaxq_u32(acc, vbicq_u32(v, vceqq_u32(v, rs)));
    }
    uint32_t m = vmaxvq_u32(acc);
    for (; i < n; i++) if (q[i] != restart && q[i] > m) m = q[i];
    return m;
}
