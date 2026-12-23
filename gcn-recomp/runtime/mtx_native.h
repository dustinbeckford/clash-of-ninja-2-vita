/* The SDK's matrix product and inverse-transpose, which a fight calls thousands of times a
   frame, on the host's vector unit. Included by the generated code (optimize_gen.py). The
   console rounds each multiply-add once and this twice, so a last bit may differ. */
#pragma once
#if defined(__ARM_NEON) && !defined(GCN_NO_NATIVE_MTX)
#include <arm_neon.h>
#define GCN_NATIVE_MTX 1
GCN_AI float32x4_t mtx_ld(const uint8_t* p) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p))); }
GCN_AI void mtx_st(uint8_t* p, float32x4_t v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v))); }
__attribute__((unused)) static void native_mtx_concat(CPU* c) {   /* r5 = r3 x r4, 3x4 each */
    const uint8_t *a = HOST(c->r[3]), *b = HOST(c->r[4]);
    uint8_t* d = HOST_W(c->r[5]);
    const float32x4_t b0 = mtx_ld(b), b1 = mtx_ld(b + 16), b2 = mtx_ld(b + 32);
    const float32x4_t a0 = mtx_ld(a), a1 = mtx_ld(a + 16), a2 = mtx_ld(a + 32);
    const float32x4_t w = vreinterpretq_f32_u32(vsetq_lane_u32(~0u, vdupq_n_u32(0), 3));
#define MTX_ROW(r) vaddq_f32(vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(b0, vget_low_f32(r), 0), b1, vget_low_f32(r), 1), \
        b2, vget_high_f32(r), 0), vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(r), vreinterpretq_u32_f32(w))))
    const float32x4_t r0 = MTX_ROW(a0), r1 = MTX_ROW(a1), r2 = MTX_ROW(a2);
#undef MTX_ROW
    mtx_st(d, r0); mtx_st(d + 16, r1); mtx_st(d + 32, r2);
}
__attribute__((unused)) static void native_mtx_inv_xpose(CPU* c) {   /* r4 = inverse(r3) transposed; r3 = whether it has one */
    const uint8_t* s = HOST(c->r[3]);
    const float32x4_t a = mtx_ld(s), b = mtx_ld(s + 16), e = mtx_ld(s + 32);
    float m[3][4];
    vst1q_f32(m[0], a); vst1q_f32(m[1], b); vst1q_f32(m[2], e);
    /* Differences of products: in doubles, which hold each product exactly. */
    float o[3][4];
    for (int i = 0; i < 3; i++) {
        const float *p = m[(i + 1) % 3], *q = m[(i + 2) % 3];
        o[i][0] = (float)((double)p[1] * q[2] - (double)p[2] * q[1]);
        o[i][1] = (float)((double)p[2] * q[0] - (double)p[0] * q[2]);
        o[i][2] = (float)((double)p[0] * q[1] - (double)p[1] * q[0]);
        o[i][3] = 0.0f;
    }
    const float det = (float)((double)m[0][0] * o[0][0] + (double)m[1][0] * o[1][0] + (double)m[2][0] * o[2][0]);
    if (det == 0.0f) { c->r[3] = 0; return; }
    const float inv = 1.0f / det;
    uint8_t* d = HOST_W(c->r[4]);
    for (int i = 0; i < 3; i++) mtx_st(d + 16 * i, vmulq_n_f32(vld1q_f32(o[i]), inv));
    c->r[3] = 1;
}
#endif
