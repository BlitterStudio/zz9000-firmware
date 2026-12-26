/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The few vector operations the batched triangle renderer uses.  The NEON
 * forms run on the card; the plain C forms let the host tests run the same
 * renderer.  Only an estimate (vf_recip) may differ between the two. */
#ifndef MINIGL_VEC_H
#define MINIGL_VEC_H

#include <math.h>
#include <stdint.h>
#include <string.h>

/* vf: four floats.  vi: four int32.  vh: eight int16, two pixels of four
 * channels, 1.0 = 32767, lanes 0 and 4 the alpha.  px: four uint16, one pixel
 * with eight fraction bits (0 .. 65280). */
#if defined(__ARM_NEON)
#include <arm_neon.h>

typedef float32x4_t vf;
typedef int32x4_t vi;
typedef int16x8_t vh;
typedef uint16x4_t px;
typedef uint32x4_t pxsum;

static inline vf vf_load(const float *p) { return vld1q_f32(p); }
static inline void vf_store(float *p, vf a) { vst1q_f32(p, a); }
static inline void vf_store2(float *p, vf a, vf b)
{
    float32x4x2_t t = { { a, b } };
    vst2q_f32(p, t);
}
static inline vf vf_dup(float a) { return vdupq_n_f32(a); }
static inline vf vf_dup_load(const float *p) { return vld1q_dup_f32(p); }
static inline vf vf_add(vf a, vf b) { return vaddq_f32(a, b); }
static inline vf vf_sub(vf a, vf b) { return vsubq_f32(a, b); }
static inline vf vf_mul(vf a, vf b) { return vmulq_f32(a, b); }
static inline vf vf_mla(vf a, vf b, vf c) { return vmlaq_f32(a, b, c); }
static inline vf vf_min(vf a, vf b) { return vminq_f32(a, b); }
static inline vf vf_max(vf a, vf b) { return vmaxq_f32(a, b); }
static inline vf vf_abs(vf a) { return vabsq_f32(a); }
static inline vf vf_recip(vf a)
{
    vf r = vrecpeq_f32(a);
    r = vmulq_f32(r, vrecpsq_f32(a, r));
    return vmulq_f32(r, vrecpsq_f32(a, r));
}
/* 1 / sqrt(a) for a > 0. */
static inline vf vf_recip_sqrt(vf a)
{
    vf r = vrsqrteq_f32(a);
    r = vmulq_f32(r, vrsqrtsq_f32(vmulq_f32(a, r), r));
    return vmulq_f32(r, vrsqrtsq_f32(vmulq_f32(a, r), r));
}
/* All ones where a > b.  GCC compares vcgtq_f32 lanes in the VFP without
 * unsafe math flags; the sign of a difference stays in the NEON unit. */
static inline vi vf_gt(vf a, vf b)
{
    return vshrq_n_s32(vreinterpretq_s32_f32(vsubq_f32(b, a)), 31);
}
static inline vf vf_and(vi m, vf a)
{
    return vreinterpretq_f32_s32(vandq_s32(m, vreinterpretq_s32_f32(a)));
}
static inline vf vf_select(vi m, vf a, vf b)
{
    return vbslq_f32(vreinterpretq_u32_s32(m), a, b);
}
static inline vi vf_bits(vf a) { return vreinterpretq_s32_f32(a); }
static inline vf vf_from_bits(vi a) { return vreinterpretq_f32_s32(a); }
static inline vi vf_trunc(vf a) { return vcvtq_s32_f32(a); }
static inline vf vi_float(vi a) { return vcvtq_f32_s32(a); }
static inline void vi_store(int32_t *p, vi a) { vst1q_s32(p, a); }
static inline vi vi_dup(int32_t a) { return vdupq_n_s32(a); }
static inline vi vi_add(vi a, vi b) { return vaddq_s32(a, b); }
static inline vi vi_sub(vi a, vi b) { return vsubq_s32(a, b); }
static inline vi vi_and(vi a, vi b) { return vandq_s32(a, b); }
static inline vi vi_or(vi a, vi b) { return vorrq_s32(a, b); }
static inline vi vi_load(const int32_t *p) { return vld1q_s32(p); }
/* a where m is clear, otherwise 0. */
static inline vi vi_andnot(vi a, vi m) { return vbicq_s32(a, m); }
static inline vi vi_min(vi a, vi b) { return vminq_s32(a, b); }
static inline vi vi_max(vi a, vi b) { return vmaxq_s32(a, b); }
static inline vi vi_gt(vi a, vi b) { return vreinterpretq_s32_u32(vcgtq_s32(a, b)); }
static inline vi vi_eq(vi a, vi b) { return vreinterpretq_s32_u32(vceqq_s32(a, b)); }
/* Shifts by a count per lane: left, and right with the sign. */
static inline vi vi_shlv(vi a, vi n) { return vshlq_s32(a, n); }
static inline vi vi_sarv(vi a, vi n) { return vshlq_s32(a, vnegq_s32(n)); }
/* s * alpha + d * (1 - alpha) for two pixels of bytes, alpha the low byte. */
static inline void blend_alpha_pair(uint32_t *out, const uint32_t *s, const uint32_t *d)
{
    static const uint8_t alphas[8] = { 0, 0, 0, 0, 4, 4, 4, 4 };
    const uint8x8_t source = vld1_u8((const uint8_t *)s);
    const uint8x8_t a = vtbl1_u8(source, vld1_u8(alphas));
    uint16x8_t sum = vmull_u8(source, a);

    sum = vmlal_u8(sum, vld1_u8((const uint8_t *)d), vmvn_u8(a));
    vst1_u8((uint8_t *)out, vraddhn_u16(sum, vrshrq_n_u16(sum, 8)));
}
#define vi_shl(a, n) vshlq_n_s32((a), (n))
#define vi_sar(a, n) vshrq_n_s32((a), (n))

static inline vh vh_load(const int16_t *p) { return vld1q_s16(p); }
static inline void vh_store(int16_t *p, vh a) { vst1q_s16(p, a); }
static inline vh vh_dup(int16_t a) { return vdupq_n_s16(a); }
static inline vh vh_adds(vh a, vh b) { return vqaddq_s16(a, b); }
static inline vh vh_subs(vh a, vh b) { return vqsubq_s16(a, b); }
static inline vh vh_avg(vh a, vh b) { return vhaddq_s16(a, b); }
static inline vh vh_mul(vh a, vh b) { return vqrdmulhq_s16(a, b); }
static inline vh vh_max(vh a, vh b) { return vmaxq_s16(a, b); }
static inline vh vh_and(vh a, vh b) { return vandq_s16(a, b); }
static inline vh vh_or(vh a, vh b) { return vorrq_s16(a, b); }
static inline vh vh_select(vh m, vh a, vh b)
{
    return vbslq_s16(vreinterpretq_u16_s16(m), a, b);
}
static inline vh vh_shls(vh a, int n) { return vqshlq_s16(a, vdupq_n_s16((int16_t)n)); }
static inline vh vh_alpha(vh a)
{
    return vcombine_s16(vdup_lane_s16(vget_low_s16(a), 0), vdup_lane_s16(vget_high_s16(a), 0));
}
/* 4 * the dot product of the colour lanes of two pixels, times 1 << shift, in
 * every lane; the arguments are already less one half. */
static inline vh vh_dot3(vh a, vh b, int shift)
{
    static const int32_t color[4] = { 0, -1, -1, -1 };
    const int32x4_t mask = vld1q_s32(color);
    int32x4_t lo = vandq_s32(vmull_s16(vget_low_s16(a), vget_low_s16(b)), mask);
    int32x4_t hi = vandq_s32(vmull_s16(vget_high_s16(a), vget_high_s16(b)), mask);
    int32x2_t s = vpadd_s32(vpadd_s32(vget_low_s32(lo), vget_high_s32(lo)),
                            vpadd_s32(vget_low_s32(hi), vget_high_s32(hi)));
    int16x4_t d;

    s = vqshl_s32(s, vdup_n_s32(shift));
    d = vqrshrn_n_s32(vcombine_s32(s, s), 13);
    return vcombine_s16(vdup_lane_s16(d, 0), vdup_lane_s16(d, 1));
}
/* Four floats 0 .. 32767, rounded, as one pixel. */
static inline void vh_store_float(int16_t *p, vf a)
{
    vst1_s16(p, vqmovn_s32(vcvtq_s32_f32(vaddq_f32(a, vdupq_n_f32(0.5f)))));
}
/* Two pixels. */
static inline void vh_store_float2(int16_t *p, vf a, vf b)
{
    const vf half = vdupq_n_f32(0.5f);

    vst1q_s16(p, vcombine_s16(vqmovn_s32(vcvtq_s32_f32(vaddq_f32(a, half))),
                              vqmovn_s32(vcvtq_s32_f32(vaddq_f32(b, half)))));
}
/* Two pixels as bytes.  The product divides by 32768, 1.0 is 32767. */
static inline void vh_store_bytes(uint32_t *p, vh a)
{
    a = vqaddq_s16(a, vshrq_n_s16(a, 14));
    vst1_u8((uint8_t *)p, vqmovun_s16(vqrdmulhq_n_s16(a, 255)));
}

static inline px px_texel(const uint32_t *t)
{
    return vget_low_u16(vshlq_n_u16(vmovl_u8(vreinterpret_u8_u32(vld1_dup_u32(t))), 8));
}
/* The bilinear mix of rows `r0` and `r1` at columns x0 and x1, the weights in
 * 1/256. */
static inline px px_bilinear(const uint32_t *r0, const uint32_t *r1, int32_t x0, int32_t x1,
                             uint32_t fx, uint32_t fy)
{
    uint32x2_t a, b;
    uint16x8_t v;
    uint32x4_t h;

    if (x1 == x0 + 1) {
        a = vld1_u32(r0 + x0);
        b = vld1_u32(r1 + x0);
    } else {
        a = vld1_lane_u32(r0 + x1, vld1_dup_u32(r0 + x0), 1);
        b = vld1_lane_u32(r1 + x1, vld1_dup_u32(r1 + x0), 1);
    }
    v = vmulq_n_u16(vmovl_u8(vreinterpret_u8_u32(a)), (uint16_t)(256U - fy));
    v = vmlaq_n_u16(v, vmovl_u8(vreinterpret_u8_u32(b)), (uint16_t)fy);
    h = vmull_n_u16(vget_low_u16(v), (uint16_t)(256U - fx));
    h = vmlal_n_u16(h, vget_high_u16(v), (uint16_t)fx);
    return vrshrn_n_u32(h, 8);
}
static inline px px_mix(px a, px b, uint32_t w)
{
    return vrshrn_n_u32(vmlal_n_u16(vmull_n_u16(a, (uint16_t)(256U - w)), b, (uint16_t)w), 8);
}
static inline void px_store(int16_t *p, px a)
{
    vst1_s16(p, vqadd_s16(vreinterpret_s16_u16(vshr_n_u16(a, 1)),
                          vreinterpret_s16_u16(vrshr_n_u16(a, 9))));
}
static inline pxsum pxsum_zero(void) { return vdupq_n_u32(0U); }
static inline pxsum pxsum_add(pxsum s, px a) { return vaddw_u16(s, a); }
/* `scale` is 65536 / n for a sum of n pixels, n > 1. */
static inline px pxsum_scale(pxsum s, uint32_t scale)
{
    return vrshrn_n_u32(vmulq_n_u32(s, scale), 16);
}

#else /* plain C */

typedef struct { float v[4]; } vf;
typedef struct { int32_t v[4]; } vi;
typedef struct { int16_t v[8]; } vh;
typedef struct { uint16_t v[4]; } px;
typedef struct { uint32_t v[4]; } pxsum;

#define VEC_MAP(type, n, expr) \
    type out; int i; for (i = 0; i < (n); ++i) out.v[i] = (expr); return out

static inline int32_t vec_int(float a)
{
    return !(a > -2147483648.0f) ? (a == a ? INT32_MIN : 0) :
           a >= 2147483648.0f ? INT32_MAX : (int32_t)a;
}
static inline int16_t vec_sat16(int32_t a)
{
    return (int16_t)(a > 32767 ? 32767 : a < -32768 ? -32768 : a);
}
static inline vf vf_load(const float *p) { VEC_MAP(vf, 4, p[i]); }
static inline void vf_store(float *p, vf a) { memcpy(p, a.v, sizeof(a.v)); }
static inline void vf_store2(float *p, vf a, vf b)
{
    int i;
    for (i = 0; i < 4; ++i) { p[2 * i] = a.v[i]; p[2 * i + 1] = b.v[i]; }
}
static inline vf vf_dup(float a) { VEC_MAP(vf, 4, a); }
static inline vf vf_dup_load(const float *p) { return vf_dup(*p); }
static inline vf vf_add(vf a, vf b) { VEC_MAP(vf, 4, a.v[i] + b.v[i]); }
static inline vf vf_sub(vf a, vf b) { VEC_MAP(vf, 4, a.v[i] - b.v[i]); }
static inline vf vf_mul(vf a, vf b) { VEC_MAP(vf, 4, a.v[i] * b.v[i]); }
static inline vf vf_mla(vf a, vf b, vf c) { VEC_MAP(vf, 4, a.v[i] + b.v[i] * c.v[i]); }
static inline vf vf_min(vf a, vf b) { VEC_MAP(vf, 4, a.v[i] < b.v[i] ? a.v[i] : b.v[i]); }
static inline vf vf_max(vf a, vf b) { VEC_MAP(vf, 4, a.v[i] > b.v[i] ? a.v[i] : b.v[i]); }
static inline vf vf_abs(vf a) { VEC_MAP(vf, 4, a.v[i] < 0.0f ? -a.v[i] : a.v[i]); }
static inline vf vf_recip(vf a) { VEC_MAP(vf, 4, a.v[i] != 0.0f ? 1.0f / a.v[i] : 0.0f); }
static inline vf vf_recip_sqrt(vf a) { VEC_MAP(vf, 4, 1.0f / sqrtf(a.v[i])); }
static inline vi vf_gt(vf a, vf b) { VEC_MAP(vi, 4, a.v[i] > b.v[i] ? -1 : 0); }
static inline vi vf_bits(vf a) { vi out; memcpy(&out, &a, sizeof(out)); return out; }
static inline vf vf_from_bits(vi a) { vf out; memcpy(&out, &a, sizeof(out)); return out; }
static inline vf vf_and(vi m, vf a) { VEC_MAP(vf, 4, m.v[i] ? a.v[i] : 0.0f); }
static inline vf vf_select(vi m, vf a, vf b) { VEC_MAP(vf, 4, m.v[i] ? a.v[i] : b.v[i]); }
static inline vi vf_trunc(vf a) { VEC_MAP(vi, 4, vec_int(a.v[i])); }
static inline vf vi_float(vi a) { VEC_MAP(vf, 4, (float)a.v[i]); }
static inline void vi_store(int32_t *p, vi a) { memcpy(p, a.v, sizeof(a.v)); }
static inline vi vi_dup(int32_t a) { VEC_MAP(vi, 4, a); }
static inline vi vi_add(vi a, vi b)
{
    VEC_MAP(vi, 4, (int32_t)((uint32_t)a.v[i] + (uint32_t)b.v[i]));
}
static inline vi vi_sub(vi a, vi b)
{
    VEC_MAP(vi, 4, (int32_t)((uint32_t)a.v[i] - (uint32_t)b.v[i]));
}
static inline vi vi_and(vi a, vi b) { VEC_MAP(vi, 4, a.v[i] & b.v[i]); }
static inline vi vi_or(vi a, vi b) { VEC_MAP(vi, 4, a.v[i] | b.v[i]); }
static inline vi vi_andnot(vi a, vi m) { VEC_MAP(vi, 4, a.v[i] & ~m.v[i]); }
static inline vi vi_load(const int32_t *p) { VEC_MAP(vi, 4, p[i]); }
static inline vi vi_min(vi a, vi b) { VEC_MAP(vi, 4, a.v[i] < b.v[i] ? a.v[i] : b.v[i]); }
static inline vi vi_max(vi a, vi b) { VEC_MAP(vi, 4, a.v[i] > b.v[i] ? a.v[i] : b.v[i]); }
static inline vi vi_gt(vi a, vi b) { VEC_MAP(vi, 4, a.v[i] > b.v[i] ? -1 : 0); }
static inline vi vi_eq(vi a, vi b) { VEC_MAP(vi, 4, a.v[i] == b.v[i] ? -1 : 0); }
static inline vi vi_shlv(vi a, vi n) { VEC_MAP(vi, 4, (int32_t)((uint32_t)a.v[i] << n.v[i])); }
static inline vi vi_sarv(vi a, vi n) { VEC_MAP(vi, 4, a.v[i] >> n.v[i]); }
static inline void blend_alpha_pair(uint32_t *out, const uint32_t *s, const uint32_t *d)
{
    unsigned k, shift;

    for (k = 0U; k < 2U; ++k) {
        const uint32_t a = s[k] & 255U;
        uint32_t pixel = 0U;

        for (shift = 0U; shift < 32U; shift += 8U) {
            uint32_t sum = ((s[k] >> shift) & 255U) * a + ((d[k] >> shift) & 255U) * (255U - a);

            pixel |= ((sum + ((sum + 128U) >> 8) + 128U) >> 8) << shift;
        }
        out[k] = pixel;
    }
}
static inline vi vi_shl(vi a, int n) { VEC_MAP(vi, 4, (int32_t)((uint32_t)a.v[i] << n)); }
static inline vi vi_sar(vi a, int n) { VEC_MAP(vi, 4, a.v[i] >> n); }

static inline vh vh_load(const int16_t *p) { VEC_MAP(vh, 8, p[i]); }
static inline void vh_store(int16_t *p, vh a) { memcpy(p, a.v, sizeof(a.v)); }
static inline vh vh_dup(int16_t a) { VEC_MAP(vh, 8, a); }
static inline vh vh_adds(vh a, vh b) { VEC_MAP(vh, 8, vec_sat16(a.v[i] + b.v[i])); }
static inline vh vh_subs(vh a, vh b) { VEC_MAP(vh, 8, vec_sat16(a.v[i] - b.v[i])); }
static inline vh vh_avg(vh a, vh b) { VEC_MAP(vh, 8, (int16_t)((a.v[i] + b.v[i]) >> 1)); }
static inline vh vh_mul(vh a, vh b)
{
    VEC_MAP(vh, 8, vec_sat16((a.v[i] * b.v[i] + 0x4000) >> 15));
}
static inline vh vh_max(vh a, vh b) { VEC_MAP(vh, 8, a.v[i] > b.v[i] ? a.v[i] : b.v[i]); }
static inline vh vh_and(vh a, vh b) { VEC_MAP(vh, 8, (int16_t)(a.v[i] & b.v[i])); }
static inline vh vh_or(vh a, vh b) { VEC_MAP(vh, 8, (int16_t)(a.v[i] | b.v[i])); }
static inline vh vh_select(vh m, vh a, vh b)
{
    VEC_MAP(vh, 8, (int16_t)((a.v[i] & m.v[i]) | (b.v[i] & ~m.v[i])));
}
static inline vh vh_shls(vh a, int n) { VEC_MAP(vh, 8, vec_sat16(a.v[i] * (1 << n))); }
static inline vh vh_alpha(vh a) { VEC_MAP(vh, 8, a.v[i & 4]); }
static inline vh vh_dot3(vh a, vh b, int shift)
{
    int64_t dot[2];
    int half;

    for (half = 0; half < 2; ++half) {
        const int16_t *p = a.v + 4 * half, *q = b.v + 4 * half;
        dot[half] = ((int64_t)p[1] * q[1] + (int64_t)p[2] * q[2] + (int64_t)p[3] * q[3]) *
                    (1 << shift);
        dot[half] = (dot[half] + 0x1000) >> 13;
        dot[half] = dot[half] > 32767 ? 32767 : dot[half] < -32768 ? -32768 : dot[half];
    }
    { VEC_MAP(vh, 8, (int16_t)dot[i >> 2]); }
}
static inline void vh_store_float(int16_t *p, vf a)
{
    int i;
    for (i = 0; i < 4; ++i) p[i] = vec_sat16(vec_int(a.v[i] + 0.5f));
}
static inline void vh_store_float2(int16_t *p, vf a, vf b)
{
    vh_store_float(p, a);
    vh_store_float(p + 4, b);
}
static inline void vh_store_bytes(uint32_t *p, vh a)
{
    uint8_t b[8];
    int i;

    for (i = 0; i < 8; ++i) {
        int32_t v = (vec_sat16(a.v[i] + (a.v[i] >> 14)) * 255 + 0x4000) >> 15;
        b[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
    memcpy(p, b, sizeof(b));
}

static inline uint32_t px_channel(uint32_t texel, int i)
{
    return (texel >> (8 * i)) & 0xffU;
}
static inline px px_texel(const uint32_t *t)
{
    VEC_MAP(px, 4, (uint16_t)(px_channel(*t, i) << 8));
}
static inline px px_bilinear(const uint32_t *r0, const uint32_t *r1, int32_t x0, int32_t x1,
                             uint32_t fx, uint32_t fy)
{
    VEC_MAP(px, 4, (uint16_t)(
        ((px_channel(r0[x0], i) * (256U - fy) + px_channel(r1[x0], i) * fy) * (256U - fx) +
         (px_channel(r0[x1], i) * (256U - fy) + px_channel(r1[x1], i) * fy) * fx + 128U) >> 8));
}
static inline px px_mix(px a, px b, uint32_t w)
{
    VEC_MAP(px, 4, (uint16_t)((a.v[i] * (256U - w) + b.v[i] * w + 128U) >> 8));
}
static inline void px_store(int16_t *p, px a)
{
    int i;
    for (i = 0; i < 4; ++i) p[i] = vec_sat16((a.v[i] >> 1) + ((a.v[i] + 256) >> 9));
}
static inline pxsum pxsum_zero(void) { VEC_MAP(pxsum, 4, 0U); }
static inline pxsum pxsum_add(pxsum s, px a) { VEC_MAP(pxsum, 4, s.v[i] + a.v[i]); }
static inline px pxsum_scale(pxsum s, uint32_t scale)
{
    VEC_MAP(px, 4, (uint16_t)((s.v[i] * scale + 0x8000U) >> 16));
}

#undef VEC_MAP
#endif

/* floor(a) for |a| below 2^23. */
static inline vf vf_floor(vf a)
{
    vf whole = vi_float(vf_trunc(a));

    return vf_sub(whole, vf_and(vf_gt(whole, a), vf_dup(1.0f)));
}

/* log2 of a positive value, within 2e-5 and exact at powers of two. */
static inline vf vf_log2(vf a)
{
    vi bits = vf_bits(a);
    vf whole = vi_float(vi_sub(vi_and(vi_sar(bits, 23), vi_dup(0xff)), vi_dup(127)));
    vf x = vf_sub(vf_from_bits(vi_or(vi_and(bits, vi_dup(0x7fffff)), vi_dup(0x3f800000))),
                  vf_dup(1.0f));
    vf p = vf_mla(vf_dup(-0.193575000f), vf_dup(0.045148772f), x);

    p = vf_mla(vf_dup(0.415605444f), p, x);
    p = vf_mla(vf_dup(-0.709096232f), p, x);
    p = vf_mla(vf_dup(1.441917016f), p, x);
    return vf_mla(whole, p, x);
}

/* exp(-a) for a >= 0, within 1e-5. */
static inline vf vf_exp_neg(vf a)
{
    vf y = vf_min(vf_mul(a, vf_dup(1.44269504f)), vf_dup(60.0f));
    vi whole = vf_trunc(y);
    vf x = vf_sub(y, vi_float(whole));
    vf p = vf_mla(vf_dup(-0.053276123f), vf_dup(0.006850997f), x);

    p = vf_mla(vf_dup(0.239497292f), p, x);
    p = vf_mla(vf_dup(-0.693072166f), p, x);
    p = vf_mla(vf_dup(1.0f), p, x);
    return vf_from_bits(vi_sub(vf_bits(p), vi_shl(whole, 23)));
}

#endif
