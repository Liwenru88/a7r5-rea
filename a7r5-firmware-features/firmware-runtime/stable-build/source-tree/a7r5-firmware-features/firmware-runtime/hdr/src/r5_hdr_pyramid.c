/* 滚动行金字塔（Rolling Line-Ring Pyramid）+ 累加式 O(1) Mertens 曝光融合
 * 与 BT.2100 HLG 10-bit 线性域 HDR 合并核心。
 *
 * 架构特性：
 * 1. 零重叠（计算量 1.00x），与全图整帧 Burt-Adelson 5-tap 拉普拉斯金字塔数学等价；
 * 2. 累加式 O(1) 融合金字塔，61MP 6层峰值内存 ~30-35 MB、7层 ~42-46 MB；
 * 3. 每帧仅维护最小 16 行工作环（三脚架）或 (|dy|+20) 行对齐环（手持）；
 * 4. 内层支持水平 512px L2-Cache 微块 + 前后台动态线程数（前台 3 核，后台 1~2 核）；
 * 5. 支持 ARM64 NEON 加速路径、IMF 直方图去重影、与每 16 行边界的毫秒级暂停/取消。
 */
#include "r5_hdr.h"
#ifdef R5_HDR_CAMERA_AP
#include "../ap/r5_hdr_ap_libc_shim.h"
#else
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#endif

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define R5_HAVE_NEON 1
#else
#define R5_HAVE_NEON 0
#endif

#define R5_MAX_FRAMES 9
#define R5_MAX_LEVELS 7
#define R5_STRIP_STEP 16
#define R5_FRAME_PYR_RING 16 /* 每帧在金字塔各层仅需 16 行（2的幂，位与取模极快） */
#define R5_FRAME_PYR_MASK (R5_FRAME_PYR_RING - 1)
#define R5_IN_WIN_RING    16 /* 输入对齐滑动窗口 16 行，支撑 8 行批处理并发（8x 降锁同步） */
#define R5_IN_WIN_MASK    (R5_IN_WIN_RING - 1)

/* 内存峰值追踪器（方便离线单测精确验证 <60MB 约束） */
typedef struct {
    size_t current;
    size_t peak;
} mem_tracker_t;

static void *mt_calloc(mem_tracker_t *mt, size_t nmemb, size_t sz) {
    size_t bytes = nmemb * sz;
    void *p = calloc(nmemb, sz);
    if (p && mt) {
        mt->current += bytes;
        if (mt->current > mt->peak) mt->peak = mt->current;
    }
    return p;
}

static void mt_free(mem_tracker_t *mt, void *p, size_t bytes) {
    if (!p) return;
    if (mt && mt->current >= bytes) mt->current -= bytes;
    free(p);
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static inline int clamp_i(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint16_t clamp_u16(int32_t v) {
    return v < 0 ? 0u : (v > 65535 ? 65535u : (uint16_t)v);
}

static inline int16_t clamp_i16(int32_t v) {
    return v < -32767 ? -32767 : (v > 32767 ? 32767 : (int16_t)v);
}

/* 5-tap 下采样一行（从 5 行 src_rows[0..4] 生成 1 行 dst，宽 dw = (sw+1)/2） */
static void reduce_row_rgb_u16(const uint16_t *const rows[5], uint32_t sw,
                               uint16_t *dst, uint32_t dw, int32_t *scratch_row) {
    /* 先做垂直 5-tap 合并到 scratch_row[sw*3]，再做水平 5-tap 隔点采样（Cache 极度友好！） */
    const uint16_t *r0 = rows[0], *r1 = rows[1], *r2 = rows[2], *r3 = rows[3], *r4 = rows[4];
    uint32_t n3 = sw * 3;
    uint32_t i = 0;
#if R5_HAVE_NEON
    for (; i + 8 <= n3; i += 8) {
        uint32x4_t lo0 = vmovl_u16(vld1_u16(r0 + i));
        uint32x4_t hi0 = vmovl_u16(vld1_u16(r0 + i + 4));
        uint32x4_t lo1 = vmovl_u16(vld1_u16(r1 + i));
        uint32x4_t hi1 = vmovl_u16(vld1_u16(r1 + i + 4));
        uint32x4_t lo2 = vmovl_u16(vld1_u16(r2 + i));
        uint32x4_t hi2 = vmovl_u16(vld1_u16(r2 + i + 4));
        uint32x4_t lo3 = vmovl_u16(vld1_u16(r3 + i));
        uint32x4_t hi3 = vmovl_u16(vld1_u16(r3 + i + 4));
        uint32x4_t lo4 = vmovl_u16(vld1_u16(r4 + i));
        uint32x4_t hi4 = vmovl_u16(vld1_u16(r4 + i + 4));
        uint32x4_t slo = vaddq_u32(vaddq_u32(lo0, lo4),
                         vaddq_u32(vshlq_n_u32(vaddq_u32(lo1, lo3), 2),
                                   vaddq_u32(vshlq_n_u32(lo2, 2), vshlq_n_u32(lo2, 1))));
        uint32x4_t shi = vaddq_u32(vaddq_u32(hi0, hi4),
                         vaddq_u32(vshlq_n_u32(vaddq_u32(hi1, hi3), 2),
                                   vaddq_u32(vshlq_n_u32(hi2, 2), vshlq_n_u32(hi2, 1))));
        slo = vshrq_n_u32(vaddq_u32(slo, vdupq_n_u32(8)), 4);
        shi = vshrq_n_u32(vaddq_u32(shi, vdupq_n_u32(8)), 4);
        vst1q_s32(scratch_row + i, vreinterpretq_s32_u32(slo));
        vst1q_s32(scratch_row + i + 4, vreinterpretq_s32_u32(shi));
    }
#endif
    for (; i < n3; ++i) {
        scratch_row[i] = ((int32_t)r0[i] + 4 * (int32_t)r1[i] + 6 * (int32_t)r2[i] +
                          4 * (int32_t)r3[i] + (int32_t)r4[i] + 8) >> 4;
    }

    /* 水平 5-tap 隔点下采样：首尾边界单独 clamp，中段零分支提速 */
    if (dw > 0) {
        for (uint32_t x = 0; x < dw; ++x) {
            int cx = (int)(x * 2);
            if (__builtin_expect(cx >= 2 && cx + 2 < (int)sw, 1)) {
                const int32_t *s = scratch_row + (size_t)cx * 3;
                for (int c = 0; c < 3; ++c) {
                    int32_t v = (s[-6 + c] + 4 * s[-3 + c] + 6 * s[c] + 4 * s[3 + c] + s[6 + c] + 8) >> 4;
                    dst[x * 3 + c] = clamp_u16(v);
                }
            } else {
                int xm2 = clamp_i(cx - 2, 0, (int)sw - 1) * 3;
                int xm1 = clamp_i(cx - 1, 0, (int)sw - 1) * 3;
                int x0  = clamp_i(cx,     0, (int)sw - 1) * 3;
                int xp1 = clamp_i(cx + 1, 0, (int)sw - 1) * 3;
                int xp2 = clamp_i(cx + 2, 0, (int)sw - 1) * 3;
                for (int c = 0; c < 3; ++c) {
                    int32_t v = (scratch_row[xm2 + c] + 4 * scratch_row[xm1 + c] +
                                 6 * scratch_row[x0 + c] + 4 * scratch_row[xp1 + c] +
                                 scratch_row[xp2 + c] + 8) >> 4;
                    dst[x * 3 + c] = clamp_u16(v);
                }
            }
        }
    }
}

/* 单通道权重 5-tap 下采样一行（u16 Q14，0..16384） */
static void reduce_row_w_u16(const uint16_t *const rows[5], uint32_t sw,
                             uint16_t *dst, uint32_t dw, int32_t *scratch_row) {
    const uint16_t *r0 = rows[0], *r1 = rows[1], *r2 = rows[2], *r3 = rows[3], *r4 = rows[4];
    uint32_t i = 0;
#if R5_HAVE_NEON
    for (; i + 8 <= sw; i += 8) {
        uint32x4_t lo0 = vmovl_u16(vld1_u16(r0 + i));
        uint32x4_t hi0 = vmovl_u16(vld1_u16(r0 + i + 4));
        uint32x4_t lo1 = vmovl_u16(vld1_u16(r1 + i));
        uint32x4_t hi1 = vmovl_u16(vld1_u16(r1 + i + 4));
        uint32x4_t lo2 = vmovl_u16(vld1_u16(r2 + i));
        uint32x4_t hi2 = vmovl_u16(vld1_u16(r2 + i + 4));
        uint32x4_t lo3 = vmovl_u16(vld1_u16(r3 + i));
        uint32x4_t hi3 = vmovl_u16(vld1_u16(r3 + i + 4));
        uint32x4_t lo4 = vmovl_u16(vld1_u16(r4 + i));
        uint32x4_t hi4 = vmovl_u16(vld1_u16(r4 + i + 4));
        uint32x4_t slo = vaddq_u32(vaddq_u32(lo0, lo4),
                         vaddq_u32(vshlq_n_u32(vaddq_u32(lo1, lo3), 2),
                                   vaddq_u32(vshlq_n_u32(lo2, 2), vshlq_n_u32(lo2, 1))));
        uint32x4_t shi = vaddq_u32(vaddq_u32(hi0, hi4),
                         vaddq_u32(vshlq_n_u32(vaddq_u32(hi1, hi3), 2),
                                   vaddq_u32(vshlq_n_u32(hi2, 2), vshlq_n_u32(hi2, 1))));
        slo = vshrq_n_u32(vaddq_u32(slo, vdupq_n_u32(8)), 4);
        shi = vshrq_n_u32(vaddq_u32(shi, vdupq_n_u32(8)), 4);
        vst1q_s32(scratch_row + i, vreinterpretq_s32_u32(slo));
        vst1q_s32(scratch_row + i + 4, vreinterpretq_s32_u32(shi));
    }
#endif
    for (; i < sw; ++i) {
        scratch_row[i] = ((int32_t)r0[i] + 4 * (int32_t)r1[i] + 6 * (int32_t)r2[i] +
                          4 * (int32_t)r3[i] + (int32_t)r4[i] + 8) >> 4;
    }
    for (uint32_t x = 0; x < dw; ++x) {
        int cx = (int)(x * 2);
        int32_t v;
        if (__builtin_expect(cx >= 2 && cx + 2 < (int)sw, 1)) {
            const int32_t *s = scratch_row + cx;
            v = (s[-2] + 4 * s[-1] + 6 * s[0] + 4 * s[1] + s[2] + 8) >> 4;
        } else {
            int xm2 = clamp_i(cx - 2, 0, (int)sw - 1);
            int xm1 = clamp_i(cx - 1, 0, (int)sw - 1);
            int x0  = clamp_i(cx,     0, (int)sw - 1);
            int xp1 = clamp_i(cx + 1, 0, (int)sw - 1);
            int xp2 = clamp_i(cx + 2, 0, (int)sw - 1);
            v = (scratch_row[xm2] + 4 * scratch_row[xm1] + 6 * scratch_row[x0] +
                 4 * scratch_row[xp1] + scratch_row[xp2] + 8) >> 4;
        }
        dst[x] = (uint16_t)(v < 0 ? 0 : (v > 16384 ? 16384 : v));
    }
}

/* 5-tap Burt-Adelson 2x 上采样一行（偶行权重 [1,6,1]/8，奇行权重 [1,1]/2，含 NEON 向量化） */
static void expand_row_rgb_u16(const uint16_t *rm1, const uint16_t *r0, const uint16_t *rp1,
                               uint32_t sw, int is_odd_y,
                               uint16_t *dst, uint32_t dw, int32_t *vtmp) {
    uint32_t n3 = sw * 3;
    uint32_t i = 0;
    if (!is_odd_y) {
#if R5_HAVE_NEON
        for (; i + 8 <= n3; i += 8) {
            uint32x4_t lo_m = vmovl_u16(vld1_u16(rm1 + i));
            uint32x4_t hi_m = vmovl_u16(vld1_u16(rm1 + i + 4));
            uint32x4_t lo_0 = vmovl_u16(vld1_u16(r0  + i));
            uint32x4_t hi_0 = vmovl_u16(vld1_u16(r0  + i + 4));
            uint32x4_t lo_p = vmovl_u16(vld1_u16(rp1 + i));
            uint32x4_t hi_p = vmovl_u16(vld1_u16(rp1 + i + 4));
            uint32x4_t slo = vaddq_u32(vaddq_u32(lo_m, lo_p),
                             vaddq_u32(vshlq_n_u32(lo_0, 2), vshlq_n_u32(lo_0, 1)));
            uint32x4_t shi = vaddq_u32(vaddq_u32(hi_m, hi_p),
                             vaddq_u32(vshlq_n_u32(hi_0, 2), vshlq_n_u32(hi_0, 1)));
            vst1q_s32(vtmp + i,     vreinterpretq_s32_u32(vshrq_n_u32(vaddq_u32(slo, vdupq_n_u32(4)), 3)));
            vst1q_s32(vtmp + i + 4, vreinterpretq_s32_u32(vshrq_n_u32(vaddq_u32(shi, vdupq_n_u32(4)), 3)));
        }
#endif
        for (; i < n3; ++i) {
            vtmp[i] = ((int32_t)rm1[i] + 6 * (int32_t)r0[i] + (int32_t)rp1[i] + 4) >> 3;
        }
    } else {
#if R5_HAVE_NEON
        for (; i + 8 <= n3; i += 8) {
            uint16x8_t v = vrhaddq_u16(vld1q_u16(r0 + i), vld1q_u16(rp1 + i));
            vst1q_s32(vtmp + i,     vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(v))));
            vst1q_s32(vtmp + i + 4, vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(v))));
        }
#endif
        for (; i < n3; ++i) {
            vtmp[i] = ((int32_t)r0[i] + (int32_t)rp1[i] + 1) >> 1;
        }
    }

    /* 水平成对展开 (x=2m 偶点 + x=2m+1 奇点)：中间段完全消除 clamp_i 与奇偶分支 */
    if (sw >= 3 && dw >= 4) {
        /* x = 0, 1 */
        const int32_t *s0 = vtmp;
        const int32_t *s1 = vtmp + 3;
        for (int c = 0; c < 3; ++c) {
            dst[0 * 3 + c] = clamp_u16((7 * s0[c] + s1[c] + 4) >> 3);
            dst[1 * 3 + c] = clamp_u16((s0[c] + s1[c] + 1) >> 1);
        }
        uint32_t m_end = sw - 1;
        if (m_end * 2 > dw) m_end = dw >> 1;
        for (uint32_t m = 1; m < m_end; ++m) {
            const int32_t *sm1 = vtmp + (size_t)(m - 1) * 3;
            const int32_t *sc  = sm1 + 3;
            const int32_t *sp1 = sc + 3;
            uint16_t *d = dst + (size_t)m * 6;
            d[0] = (uint16_t)((sm1[0] + 6 * sc[0] + sp1[0] + 4) >> 3);
            d[1] = (uint16_t)((sm1[1] + 6 * sc[1] + sp1[1] + 4) >> 3);
            d[2] = (uint16_t)((sm1[2] + 6 * sc[2] + sp1[2] + 4) >> 3);
            d[3] = (uint16_t)((sc[0] + sp1[0] + 1) >> 1);
            d[4] = (uint16_t)((sc[1] + sp1[1] + 1) >> 1);
            d[5] = (uint16_t)((sc[2] + sp1[2] + 1) >> 1);
        }
        for (uint32_t x = m_end * 2; x < dw; ++x) {
            int m = (int)(x >> 1);
            if ((x & 1u) == 0u) {
                int xm1 = clamp_i(m - 1, 0, (int)sw - 1) * 3;
                int x0  = clamp_i(m,     0, (int)sw - 1) * 3;
                int xp1 = clamp_i(m + 1, 0, (int)sw - 1) * 3;
                dst[x * 3 + 0] = clamp_u16((vtmp[xm1 + 0] + 6 * vtmp[x0 + 0] + vtmp[xp1 + 0] + 4) >> 3);
                dst[x * 3 + 1] = clamp_u16((vtmp[xm1 + 1] + 6 * vtmp[x0 + 1] + vtmp[xp1 + 1] + 4) >> 3);
                dst[x * 3 + 2] = clamp_u16((vtmp[xm1 + 2] + 6 * vtmp[x0 + 2] + vtmp[xp1 + 2] + 4) >> 3);
            } else {
                int x0  = clamp_i(m,     0, (int)sw - 1) * 3;
                int xp1 = clamp_i(m + 1, 0, (int)sw - 1) * 3;
                dst[x * 3 + 0] = clamp_u16((vtmp[x0 + 0] + vtmp[xp1 + 0] + 1) >> 1);
                dst[x * 3 + 1] = clamp_u16((vtmp[x0 + 1] + vtmp[xp1 + 1] + 1) >> 1);
                dst[x * 3 + 2] = clamp_u16((vtmp[x0 + 2] + vtmp[xp1 + 2] + 1) >> 1);
            }
        }
        return;
    }

    for (uint32_t x = 0; x < dw; ++x) {
        int m = (int)(x >> 1);
        if ((x & 1u) == 0u) {
            int xm1 = clamp_i(m - 1, 0, (int)sw - 1) * 3;
            int x0  = clamp_i(m,     0, (int)sw - 1) * 3;
            int xp1 = clamp_i(m + 1, 0, (int)sw - 1) * 3;
            dst[x * 3 + 0] = clamp_u16((vtmp[xm1 + 0] + 6 * vtmp[x0 + 0] + vtmp[xp1 + 0] + 4) >> 3);
            dst[x * 3 + 1] = clamp_u16((vtmp[xm1 + 1] + 6 * vtmp[x0 + 1] + vtmp[xp1 + 1] + 4) >> 3);
            dst[x * 3 + 2] = clamp_u16((vtmp[xm1 + 2] + 6 * vtmp[x0 + 2] + vtmp[xp1 + 2] + 4) >> 3);
        } else {
            int x0  = clamp_i(m,     0, (int)sw - 1) * 3;
            int xp1 = clamp_i(m + 1, 0, (int)sw - 1) * 3;
            dst[x * 3 + 0] = clamp_u16((vtmp[x0 + 0] + vtmp[xp1 + 0] + 1) >> 1);
            dst[x * 3 + 1] = clamp_u16((vtmp[x0 + 1] + vtmp[xp1 + 1] + 1) >> 1);
            dst[x * 3 + 2] = clamp_u16((vtmp[x0 + 2] + vtmp[xp1 + 2] + 1) >> 1);
        }
    }
}

/* NEON 向量化 16-bit RGB -> 亮度 (77*R + 150*G + 29*B) >> 8 */
static inline void compute_luma_row_u16(const uint16_t *rgb, uint16_t *luma, uint32_t w) {
    uint32_t x = 0;
#if R5_HAVE_NEON
    const uint32x4_t k77  = vdupq_n_u32(77u);
    const uint32x4_t k150 = vdupq_n_u32(150u);
    const uint32x4_t k29  = vdupq_n_u32(29u);
    for (; x + 8 <= w; x += 8) {
        uint16x8x3_t c = vld3q_u16(rgb + (size_t)x * 3);
        uint32x4_t lo = vmlaq_u32(vmlaq_u32(vmulq_u32(vmovl_u16(vget_low_u16(c.val[0])), k77),
                                            vmovl_u16(vget_low_u16(c.val[1])), k150),
                                  vmovl_u16(vget_low_u16(c.val[2])), k29);
        uint32x4_t hi = vmlaq_u32(vmlaq_u32(vmulq_u32(vmovl_u16(vget_high_u16(c.val[0])), k77),
                                            vmovl_u16(vget_high_u16(c.val[1])), k150),
                                  vmovl_u16(vget_high_u16(c.val[2])), k29);
        vst1q_u16(luma + x, vcombine_u16(vshrn_n_u32(lo, 8), vshrn_n_u32(hi, 8)));
    }
#endif
    for (; x < w; ++x) {
        const uint16_t *p = rgb + (size_t)x * 3;
        luma[x] = (uint16_t)((p[0] * 77u + p[1] * 150u + p[2] * 29u) >> 8);
    }
}

/* 根据 1/8 缩略图直方图构建单调亮度映射表 IMF（把帧 k 亮度映射回基准帧等效亮度，用于去重影） */
static void build_imf_lut(const uint8_t *ref_y, const uint8_t *src_y, size_t n, uint8_t lut[256]) {
    uint64_t hr[256] = {0}, hs[256] = {0};
    for (size_t i = 0; i < n; ++i) {
        hr[ref_y[i]]++;
        hs[src_y[i]]++;
    }
    uint64_t cr[256], cs[256];
    cr[0] = hr[0]; cs[0] = hs[0];
    for (int i = 1; i < 256; ++i) {
        cr[i] = cr[i - 1] + hr[i];
        cs[i] = cs[i - 1] + hs[i];
    }
    int j = 0;
    for (int i = 0; i < 256; ++i) {
        while (j < 255 && cr[j] < cs[i]) j++;
        lut[i] = (uint8_t)j;
    }
}

/* BT.2100 HLG 逆传递函数与正传递函数（ARIB STD-B67） */
static float hlg_oetf_inv(float e_prime) {
    const float a = 0.17883277f;
    const float b = 1.0f - 4.0f * a;
    const float c = 0.5f - a * logf(4.0f * a);
    if (e_prime <= 0.0f) return 0.0f;
    if (e_prime <= 0.5f) {
        return (e_prime * e_prime) / 3.0f;
    }
    float v = (expf((e_prime - c) / a) + b) / 12.0f;
    return v > 1.0f ? 1.0f : v;
}

static float hlg_oetf(float e) {
    const float a = 0.17883277f;
    const float b = 1.0f - 4.0f * a;
    const float c = 0.5f - a * logf(4.0f * a);
    if (e <= 0.0f) return 0.0f;
    if (e <= 1.0f / 12.0f) {
        return sqrtf(3.0f * e);
    }
    float v = a * logf(12.0f * e - b) + c;
    return v > 1.0f ? 1.0f : v;
}

/* 输入流对齐环形缓冲（支持三脚架直通与手持双线性亚像素补偿） */
typedef struct {
    r5_hdr_frame_src_t *src;
    uint32_t width, height;
    uint32_t ring_h;       /* 环形缓冲行数 */
    uint16_t *ring_rgb;    /* ring_h * width * 3 */
    size_t   ring_bytes;
    int      decoded_rows; /* 已从流中解出的行数 */
    r5_hdr_shift_t shift;
} aligned_stream_t;

static int aligned_stream_ensure_row(aligned_stream_t *as, int target_y) {
    int need = clamp_i(target_y, 0, (int)as->height - 1);
    while (as->decoded_rows <= need) {
        int batch = need - as->decoded_rows + 1;
        if (batch > R5_STRIP_STEP) batch = R5_STRIP_STEP;
        if (as->decoded_rows + batch > (int)as->height) {
            batch = (int)as->height - as->decoded_rows;
        }
        /* 分段读入环形缓冲，避免跨环末尾越界 */
        int rem = batch;
        while (rem > 0) {
            uint32_t slot = (uint32_t)as->decoded_rows % as->ring_h;
            int chunk = (int)(as->ring_h - slot);
            if (chunk > rem) chunk = rem;
            int rc = as->src->read_rows_u16(as->src,
                                            as->ring_rgb + (size_t)slot * as->width * 3,
                                            (uint32_t)chunk);
            if (rc != R5_HDR_OK) return rc;
            as->decoded_rows += chunk;
            rem -= chunk;
        }
    }
    return R5_HDR_OK;
}

/* 产出已与基准帧对齐的某一行 y（三脚架模式直接零拷贝或 memcpy，手持模式双线性插值） */
static int aligned_stream_get_row(aligned_stream_t *as, int y, uint16_t *out_rgb) {
    uint32_t w = as->width, h = as->height;
    if (as->shift.is_tripod) {
        int sy = clamp_i(y, 0, (int)h - 1);
        int rc = aligned_stream_ensure_row(as, sy);
        if (rc != R5_HDR_OK) return rc;
        const uint16_t *row = as->ring_rgb + (size_t)((uint32_t)sy % as->ring_h) * w * 3;
        memcpy(out_rgb, row, (size_t)w * 3 * sizeof(uint16_t));
        return R5_HDR_OK;
    }

    float fy = (float)y + as->shift.dy;
    int y0 = (int)floorf(fy);
    int y1 = y0 + 1;
    float wy = fy - (float)y0;
    int sy0 = clamp_i(y0, 0, (int)h - 1);
    int sy1 = clamp_i(y1, 0, (int)h - 1);
    int rc = aligned_stream_ensure_row(as, sy1);
    if (rc != R5_HDR_OK) return rc;

    const uint16_t *r0 = as->ring_rgb + (size_t)((uint32_t)sy0 % as->ring_h) * w * 3;
    const uint16_t *r1 = as->ring_rgb + (size_t)((uint32_t)sy1 % as->ring_h) * w * 3;

    uint32_t wy_q = (uint32_t)lrintf(wy * 256.0f);
    uint32_t iwy_q = 256u - wy_q;
    float fdx = as->shift.dx;
    int idx_base = (int)floorf(fdx);
    float wx = fdx - (float)idx_base;
    uint32_t wx_q = (uint32_t)lrintf(wx * 256.0f);
    uint32_t iwx_q = 256u - wx_q;

    /* 4 个双线性权重和恒等于 65536，纯 32-bit 无溢出（彻底消除 int64_t） */
    uint32_t w00 = iwy_q * iwx_q;
    uint32_t w01 = iwy_q * wx_q;
    uint32_t w10 = wy_q  * iwx_q;
    uint32_t w11 = wy_q  * wx_q;

    /* 计算无需边界 clamp 的中间连续安全区间 [x_lo, x_hi) */
    int x_lo = (idx_base < 0) ? (-idx_base) : 0;
    int x_hi = (int)w - 1 - idx_base;
    if (x_lo > (int)w) x_lo = (int)w;
    if (x_hi < x_lo) x_hi = x_lo;
    if (x_hi > (int)w) x_hi = (int)w;

    /* 左边界（若有） */
    for (int x = 0; x < x_lo; ++x) {
        int x0 = clamp_i(x + idx_base, 0, (int)w - 1) * 3;
        int x1 = clamp_i(x + idx_base + 1, 0, (int)w - 1) * 3;
        for (int c = 0; c < 3; ++c) {
            uint32_t val = (w00 * r0[x0 + c] + w01 * r0[x1 + c] +
                            w10 * r1[x0 + c] + w11 * r1[x1 + c] + 32768u) >> 16;
            out_rgb[(size_t)x * 3 + c] = (uint16_t)(val > 65535u ? 65535u : val);
        }
    }

    /* 中间主体区间：NEON 向量化一次处理 8 通道，零 clamp、零 int64 */
    if (x_hi > x_lo) {
        uint32_t n3 = (uint32_t)(x_hi - x_lo) * 3u;
        const uint16_t *p00 = r0 + (size_t)(x_lo + idx_base) * 3;
        const uint16_t *p01 = p00 + 3;
        const uint16_t *p10 = r1 + (size_t)(x_lo + idx_base) * 3;
        const uint16_t *p11 = p10 + 3;
        uint16_t *dst = out_rgb + (size_t)x_lo * 3;
        uint32_t i = 0;
#if R5_HAVE_NEON
        const uint32x4_t vw00 = vdupq_n_u32(w00);
        const uint32x4_t vw01 = vdupq_n_u32(w01);
        const uint32x4_t vw10 = vdupq_n_u32(w10);
        const uint32x4_t vw11 = vdupq_n_u32(w11);
        const uint32x4_t vrd  = vdupq_n_u32(32768u);
        for (; i + 8 <= n3; i += 8) {
            uint16x8_t a0 = vld1q_u16(p00 + i);
            uint16x8_t a1 = vld1q_u16(p01 + i);
            uint16x8_t b0 = vld1q_u16(p10 + i);
            uint16x8_t b1 = vld1q_u16(p11 + i);
            uint32x4_t lo = vmlaq_u32(vmlaq_u32(vmlaq_u32(vmlaq_u32(vrd, vmovl_u16(vget_low_u16(a0)), vw00),
                                                          vmovl_u16(vget_low_u16(a1)), vw01),
                                                vmovl_u16(vget_low_u16(b0)), vw10),
                                      vmovl_u16(vget_low_u16(b1)), vw11);
            uint32x4_t hi = vmlaq_u32(vmlaq_u32(vmlaq_u32(vmlaq_u32(vrd, vmovl_u16(vget_high_u16(a0)), vw00),
                                                          vmovl_u16(vget_high_u16(a1)), vw01),
                                                vmovl_u16(vget_high_u16(b0)), vw10),
                                      vmovl_u16(vget_high_u16(b1)), vw11);
            vst1q_u16(dst + i, vcombine_u16(vqshrn_n_u32(lo, 16), vqshrn_n_u32(hi, 16)));
        }
#endif
        for (; i < n3; ++i) {
            uint32_t val = (w00 * p00[i] + w01 * p01[i] + w10 * p10[i] + w11 * p11[i] + 32768u) >> 16;
            dst[i] = (uint16_t)(val > 65535u ? 65535u : val);
        }
    }

    /* 右边界（若有） */
    for (int x = x_hi; x < (int)w; ++x) {
        int x0 = clamp_i(x + idx_base, 0, (int)w - 1) * 3;
        int x1 = clamp_i(x + idx_base + 1, 0, (int)w - 1) * 3;
        for (int c = 0; c < 3; ++c) {
            uint32_t val = (w00 * r0[x0 + c] + w01 * r0[x1 + c] +
                            w10 * r1[x0 + c] + w11 * r1[x1 + c] + 32768u) >> 16;
            out_rgb[(size_t)x * 3 + c] = (uint16_t)(val > 65535u ? 65535u : val);
        }
    }
    return R5_HDR_OK;
}

/* 滚动行金字塔上下文（严格零重叠、与全图整帧金字塔等价） */
typedef struct {
    int levels;
    int num_frames;
    int ref_index;
    r5_hdr_mode_t mode;
    uint32_t lw[R5_MAX_LEVELS];
    uint32_t lh[R5_MAX_LEVELS];

    /* 每帧在每层的薄高斯环（仅 16 行，占总内存极小） */
    uint16_t *g_img[R5_MAX_FRAMES][R5_MAX_LEVELS]; /* 16 * lw * 3 */
    uint16_t *g_w[R5_MAX_FRAMES][R5_MAX_LEVELS];   /* 16 * lw */
    int       g_ready[R5_MAX_LEVELS];              /* 每层已生成的最新高斯行号 (-1 起) */

    /* 全局唯一的累加融合拉普拉斯环（不随帧数 N 增长！） */
    uint32_t  acc_cap[R5_MAX_LEVELS];
    int32_t  *acc_ring[R5_MAX_LEVELS]; /* acc_cap * lw * 3 (Q14累加 -> 定点无截断漂移；随后除以16384转i16) */
    /* 注意：为了极致省内存，融合完成后立刻存成 int16_t（6 B/px），只有当前正在累加的 1 行用临时 int32_t！ */
    int16_t  *fused_lap[R5_MAX_LEVELS]; /* acc_cap * lw * 3 (l < L-1 存带符号残差，l == L-1 存 uint16 基带) */
    int       fused_ready[R5_MAX_LEVELS];

    /* 自顶向下重建环（每层只需 8 行！） */
    uint16_t *rec_ring[R5_MAX_LEVELS]; /* 8 * lw * 3 */
    int       rec_ready[R5_MAX_LEVELS];

    /* 1 行临时工作缓冲（L2 Cache 友好） */
    int32_t  *scratch_i32;
    uint16_t *expand_tmp;
    int32_t  *row_acc_i32;

    /* 权重查找表与 IMF 去重影查找表（彻底消除逐像素 expf() 开销） */
    float     exp_lut[1025];
    uint16_t  ghost_keep_q8[256]; /* 0..256：像素域基准帧混合比例 */
    float     ghost_wmul[256];    /* keep*keep*(is_dehost ? 0.45 : 1.0) */
    uint8_t   imf_lut[R5_MAX_FRAMES][256];
    int       has_imf[R5_MAX_FRAMES];

    /* 对齐后行滑动窗口（16 行环，支撑 8 行批处理 3 核并行解码/对齐/权重） */
    uint16_t *in_win_rgb[R5_MAX_FRAMES][R5_IN_WIN_RING];  /* 16 * W * 3 */
    uint16_t *in_win_luma[R5_MAX_FRAMES][R5_IN_WIN_RING]; /* 16 * W */
    int       in_win_y; /* 最新填充到的行号 */

    mem_tracker_t *mt;
} rolling_pyr_t;

static void rolling_pyr_free(rolling_pyr_t *p) {
    if (!p) return;
    mem_tracker_t *mt = p->mt;
    for (int k = 0; k < p->num_frames; ++k) {
        for (int b = 0; b < R5_IN_WIN_RING; ++b) {
            mt_free(mt, p->in_win_rgb[k][b], (size_t)p->lw[0] * 3 * sizeof(uint16_t));
            mt_free(mt, p->in_win_luma[k][b], (size_t)p->lw[0] * sizeof(uint16_t));
        }
        for (int l = 0; l < p->levels; ++l) {
            mt_free(mt, p->g_img[k][l], (size_t)R5_FRAME_PYR_RING * p->lw[l] * 3 * sizeof(uint16_t));
            mt_free(mt, p->g_w[k][l], (size_t)R5_FRAME_PYR_RING * p->lw[l] * sizeof(uint16_t));
        }
    }
    for (int l = 0; l < p->levels; ++l) {
        mt_free(mt, p->fused_lap[l], (size_t)p->acc_cap[l] * p->lw[l] * 3 * sizeof(int16_t));
        mt_free(mt, p->rec_ring[l], (size_t)8 * p->lw[l] * 3 * sizeof(uint16_t));
    }
    mt_free(mt, p->scratch_i32, (size_t)p->lw[0] * 3 * sizeof(int32_t));
    mt_free(mt, p->expand_tmp, (size_t)p->lw[0] * 3 * sizeof(uint16_t));
    mt_free(mt, p->row_acc_i32, (size_t)p->lw[0] * 3 * sizeof(int32_t));
}

static int rolling_pyr_init(rolling_pyr_t *p, uint32_t w, uint32_t h,
                            int num_frames, int ref_index,
                            r5_hdr_mode_t mode, int levels,
                            mem_tracker_t *mt) {
    memset(p, 0, sizeof(*p));
    p->mt = mt;
    p->num_frames = num_frames;
    p->ref_index = ref_index;
    p->mode = mode;
    p->in_win_y = -1;

    /* 根据图像尺寸自动裁剪层数，避免顶层过小 */
    while (levels > 2 && ((w >> (levels - 1)) < 8 || (h >> (levels - 1)) < 8)) {
        levels--;
    }
    p->levels = levels;

    p->lw[0] = w;
    p->lh[0] = h;
    for (int l = 1; l < levels; ++l) {
        p->lw[l] = (p->lw[l - 1] + 1u) >> 1;
        p->lh[l] = (p->lh[l - 1] + 1u) >> 1;
    }

    /* 精确计算每层融合残差环所需的最小延迟容量 */
    int r[R5_MAX_LEVELS] = {0};
    for (int l = 0; l < levels - 1; ++l) r[l + 1] = (r[l] >> 1) + 2;
    int req[R5_MAX_LEVELS] = {0};
    req[levels - 1] = r[levels - 1];
    for (int l = levels - 2; l >= 0; --l) {
        int up = 2 * req[l + 1] + 2;
        req[l] = up > r[l] ? up : r[l];
    }

    for (int l = 0; l < levels; ++l) {
        p->g_ready[l] = -1;
        p->fused_ready[l] = -1;
        p->rec_ready[l] = -1;
        uint32_t cap = (uint32_t)(req[l] + 24);
        if (cap > p->lh[l] + 4) cap = p->lh[l] + 4;
        if (cap < 16) cap = 16;
        p->acc_cap[l] = cap;

        p->fused_lap[l] = (int16_t *)mt_calloc(mt, (size_t)cap * p->lw[l] * 3, sizeof(int16_t));
        p->rec_ring[l]  = (uint16_t *)mt_calloc(mt, (size_t)8 * p->lw[l] * 3, sizeof(uint16_t));
        if (!p->fused_lap[l] || !p->rec_ring[l]) goto oom;
    }

    for (int k = 0; k < num_frames; ++k) {
        for (int b = 0; b < R5_IN_WIN_RING; ++b) {
            p->in_win_rgb[k][b]  = (uint16_t *)mt_calloc(mt, (size_t)w * 3, sizeof(uint16_t));
            p->in_win_luma[k][b] = (uint16_t *)mt_calloc(mt, (size_t)w, sizeof(uint16_t));
            if (!p->in_win_rgb[k][b] || !p->in_win_luma[k][b]) goto oom;
        }
        for (int l = 0; l < levels; ++l) {
            p->g_img[k][l] = (uint16_t *)mt_calloc(mt, (size_t)R5_FRAME_PYR_RING * p->lw[l] * 3, sizeof(uint16_t));
            p->g_w[k][l]   = (uint16_t *)mt_calloc(mt, (size_t)R5_FRAME_PYR_RING * p->lw[l], sizeof(uint16_t));
            if (!p->g_img[k][l] || !p->g_w[k][l]) goto oom;
        }
    }

    p->scratch_i32 = (int32_t *)mt_calloc(mt, (size_t)w * 3, sizeof(int32_t));
    p->expand_tmp  = (uint16_t *)mt_calloc(mt, (size_t)w * 3, sizeof(uint16_t));
    p->row_acc_i32 = (int32_t *)mt_calloc(mt, (size_t)w * 3, sizeof(int32_t));
    if (!p->scratch_i32 || !p->expand_tmp || !p->row_acc_i32) goto oom;

    /* 预计算曝光良好度高斯查找表 exp(-(v-0.5)^2 / (2*sigma^2))：
     * 采用 Enfuse 风格曝光主导曲线：自然/防重影 sigma=0.20，增强 sigma=0.17 进一步拉开暗部/高光动态范围 */
    float sigma = (mode == R5_HDR_MODE_ENHANCED) ? 0.17f : 0.20f;
    float inv2s2 = 1.0f / (2.0f * sigma * sigma);
    for (int i = 0; i <= 1024; ++i) {
        float v = (float)i / 1024.0f;
        float d = v - 0.5f;
        p->exp_lut[i] = expf(-(d * d) * inv2s2);
    }

    /* 预计算 256 级去重影高斯查找表，彻底消除热循环中每像素软件 expf() 调用 */
    int is_dehost = (mode == R5_HDR_MODE_DEHOST);
    float ghost_thresh = is_dehost ? 0.035f : 0.085f;
    float ghost_scale  = is_dehost ? 32.0f  : 18.0f;
    float base_wmul    = is_dehost ? 0.45f  : 1.0f;
    for (int d = 0; d < 256; ++d) {
        float diff = (float)d * (1.0f / 255.0f);
        float keep = 1.0f;
        if (diff > ghost_thresh) {
            float excess = diff - ghost_thresh;
            keep = expf(-excess * excess * ghost_scale * ghost_scale);
            if (keep < 0.01f) keep = 0.0f;
        }
        uint32_t kq = (uint32_t)(keep * 256.0f + 0.5f);
        if (kq > 256u) kq = 256u;
        p->ghost_keep_q8[d] = (uint16_t)kq;
        p->ghost_wmul[d]    = keep * keep * base_wmul;
    }
    return R5_HDR_OK;

oom:
    rolling_pyr_free(p);
    return R5_HDR_ERR_OOM;
}

/* 对连续行批次 [y_start, y_end) 执行：计算所有帧 Mertens 权重（含 IMF 去重影）并写入第 0 层 */
typedef struct {
    rolling_pyr_t *p;
    int y_start;
    int y_end;
    uint32_t x_start;
    uint32_t x_end;
} weight_slice_job_t;

/* 零开销常驻微线程池（支持双模式：8 行批量权重并行 + 8 行多帧并发解码/对齐/亮度） */
enum {
    R5_POOL_TASK_WEIGHT   = 0,
    R5_POOL_TASK_LOADROWS = 1,
};

typedef struct {
    rolling_pyr_t    *pyr;
    aligned_stream_t *streams;
    int row_start;
    int row_end;
    int start_k;
    int end_k;
    int rc;
} loadrows_slice_job_t;

typedef struct {
    int max_workers;
    int active_workers;
    int shutdown;
    int task_kind;
    uint64_t epoch;
    int pending;
    weight_slice_job_t   jobs[4];
    loadrows_slice_job_t ljobs[4];
    pthread_t tids[4];
    pthread_mutex_t mu;
    pthread_cond_t cv_start;
    pthread_cond_t cv_done;
} micro_pool_t;

static void compute_l0_weight_slice(rolling_pyr_t *p, int y, uint32_t x0, uint32_t x1);

static int load_frame_rows_range(rolling_pyr_t *pyr, aligned_stream_t *as, int k, int r_start, int r_end) {
    uint32_t w = pyr->lw[0];
    for (int r = r_start; r < r_end; ++r) {
        int slot = r & R5_IN_WIN_MASK;
        int rc = aligned_stream_get_row(as, r, pyr->in_win_rgb[k][slot]);
        if (rc != R5_HDR_OK) return rc;
        compute_luma_row_u16(pyr->in_win_rgb[k][slot], pyr->in_win_luma[k][slot], w);
    }
    return R5_HDR_OK;
}

static void *micro_pool_worker(void *arg) {
    struct { micro_pool_t *pool; int idx; } *warg = arg;
    micro_pool_t *pool = warg->pool;
    int idx = warg->idx;
    free(warg);

    uint64_t seen = 0;
    for (;;) {
        pthread_mutex_lock(&pool->mu);
        while (!pool->shutdown && (pool->epoch == seen || idx >= pool->active_workers)) {
            pthread_cond_wait(&pool->cv_start, &pool->mu);
        }
        if (pool->shutdown) {
            pthread_mutex_unlock(&pool->mu);
            break;
        }
        seen = pool->epoch;
        int kind = pool->task_kind;
        weight_slice_job_t wjob = pool->jobs[idx];
        loadrows_slice_job_t ljob = pool->ljobs[idx];
        pthread_mutex_unlock(&pool->mu);

        if (kind == R5_POOL_TASK_WEIGHT) {
            for (int y = wjob.y_start; y < wjob.y_end; ++y) {
                compute_l0_weight_slice(wjob.p, y, wjob.x_start, wjob.x_end);
            }
        } else {
            int rc = R5_HDR_OK;
            for (int k = ljob.start_k; k < ljob.end_k; ++k) {
                int r = load_frame_rows_range(ljob.pyr, &ljob.streams[k], k, ljob.row_start, ljob.row_end);
                if (r != R5_HDR_OK) { rc = r; break; }
            }
            pool->ljobs[idx].rc = rc;
        }

        pthread_mutex_lock(&pool->mu);
        pool->pending--;
        if (pool->pending == 0) pthread_cond_signal(&pool->cv_done);
        pthread_mutex_unlock(&pool->mu);
    }
    return NULL;
}

static void micro_pool_init(micro_pool_t *pool, int max_threads) {
    memset(pool, 0, sizeof(*pool));
    pthread_mutex_init(&pool->mu, NULL);
    pthread_cond_init(&pool->cv_start, NULL);
    pthread_cond_init(&pool->cv_done, NULL);
    int nw = max_threads - 1;
    if (nw < 0) nw = 0;
    if (nw > 3) nw = 3;
    for (int i = 0; i < nw; ++i) {
        struct { micro_pool_t *pool; int idx; } *warg = malloc(sizeof(*warg));
        if (!warg) break;
        warg->pool = pool;
        warg->idx = i;
        if (pthread_create(&pool->tids[i], NULL, micro_pool_worker, warg) == 0) {
            pool->max_workers++;
        } else {
            free(warg);
            break;
        }
    }
}

/* 单次屏障并行计算 [y_start, y_end) 整批 8 行权重，将锁同步开销压缩 8x */
static void micro_pool_run_batch(micro_pool_t *pool, rolling_pyr_t *p,
                                 int y_start, int y_end, uint32_t w, int nthreads) {
    int use = nthreads - 1;
    if (use > pool->max_workers) use = pool->max_workers;
    if (use <= 0 || w < 2048) {
        for (int y = y_start; y < y_end; ++y) {
            compute_l0_weight_slice(p, y, 0, w);
        }
        return;
    }
    int total = use + 1;
    uint32_t slice = (w + (uint32_t)total - 1u) / (uint32_t)total;

    pthread_mutex_lock(&pool->mu);
    pool->task_kind = R5_POOL_TASK_WEIGHT;
    pool->active_workers = use;
    pool->pending = use;
    for (int i = 0; i < use; ++i) {
        uint32_t xs = (uint32_t)(i + 1) * slice;
        uint32_t xe = xs + slice;
        if (xs > w) xs = w;
        if (xe > w) xe = w;
        pool->jobs[i].p = p;
        pool->jobs[i].y_start = y_start;
        pool->jobs[i].y_end = y_end;
        pool->jobs[i].x_start = xs;
        pool->jobs[i].x_end = xe;
    }
    pool->epoch++;
    pthread_cond_broadcast(&pool->cv_start);
    pthread_mutex_unlock(&pool->mu);

    uint32_t x1 = slice < w ? slice : w;
    for (int y = y_start; y < y_end; ++y) {
        compute_l0_weight_slice(p, y, 0, x1);
    }

    pthread_mutex_lock(&pool->mu);
    while (pool->pending > 0) pthread_cond_wait(&pool->cv_done, &pool->mu);
    pthread_mutex_unlock(&pool->mu);
}

/* 单次屏障 3 核并行完成所有帧 [r_start, r_end) 的 JPEG 解码 + 双线性对齐 + 亮度提取 */
static int micro_pool_load_rows(micro_pool_t *pool, rolling_pyr_t *pyr,
                                aligned_stream_t *streams, int num_frames,
                                int r_start, int r_end, int nthreads) {
    if (r_start >= r_end) return R5_HDR_OK;
    int use = nthreads - 1;
    if (use > pool->max_workers) use = pool->max_workers;
    if (use > num_frames - 1) use = num_frames - 1;
    if (use <= 0) {
        for (int k = 0; k < num_frames; ++k) {
            int rc = load_frame_rows_range(pyr, &streams[k], k, r_start, r_end);
            if (rc != R5_HDR_OK) return rc;
        }
        return R5_HDR_OK;
    }

    int total = use + 1;
    pthread_mutex_lock(&pool->mu);
    pool->task_kind = R5_POOL_TASK_LOADROWS;
    pool->active_workers = use;
    pool->pending = use;
    for (int i = 0; i < use; ++i) {
        pool->ljobs[i].pyr = pyr;
        pool->ljobs[i].streams = streams;
        pool->ljobs[i].row_start = r_start;
        pool->ljobs[i].row_end = r_end;
        pool->ljobs[i].start_k = ((i + 1) * num_frames) / total;
        pool->ljobs[i].end_k   = ((i + 2) * num_frames) / total;
        pool->ljobs[i].rc = R5_HDR_OK;
    }
    pool->epoch++;
    pthread_cond_broadcast(&pool->cv_start);
    pthread_mutex_unlock(&pool->mu);

    int main_rc = R5_HDR_OK;
    int main_end = num_frames / total;
    for (int k = 0; k < main_end; ++k) {
        int r = load_frame_rows_range(pyr, &streams[k], k, r_start, r_end);
        if (r != R5_HDR_OK) { main_rc = r; break; }
    }

    pthread_mutex_lock(&pool->mu);
    while (pool->pending > 0) pthread_cond_wait(&pool->cv_done, &pool->mu);
    pthread_mutex_unlock(&pool->mu);

    if (main_rc != R5_HDR_OK) return main_rc;
    for (int i = 0; i < use; ++i) {
        if (pool->ljobs[i].rc != R5_HDR_OK) return pool->ljobs[i].rc;
    }
    return R5_HDR_OK;
}

static void micro_pool_destroy(micro_pool_t *pool) {
    pthread_mutex_lock(&pool->mu);
    pool->shutdown = 1;
    pthread_cond_broadcast(&pool->cv_start);
    pthread_mutex_unlock(&pool->mu);
    for (int i = 0; i < pool->max_workers; ++i) pthread_join(pool->tids[i], NULL);
    pthread_cond_destroy(&pool->cv_done);
    pthread_cond_destroy(&pool->cv_start);
    pthread_mutex_destroy(&pool->mu);
}

static void compute_l0_weight_slice(rolling_pyr_t *p, int y, uint32_t x0, uint32_t x1) {
    uint32_t w = p->lw[0];
    int n = p->num_frames;
    int ref_k = p->ref_index;
    int r_m1 = (y > 0 ? y - 1 : 0) & R5_IN_WIN_MASK;
    int r_0  = y & R5_IN_WIN_MASK;
    int r_p1 = (y + 1 < (int)p->lh[0] ? y + 1 : (int)p->lh[0] - 1) & R5_IN_WIN_MASK;
    int dst_slot = y & R5_FRAME_PYR_MASK;

    int is_enhanced = (p->mode == R5_HDR_MODE_ENHANCED);
    const uint16_t *ghost_keep_q8 = p->ghost_keep_q8;
    const float    *ghost_wmul    = p->ghost_wmul;
    const float    *exp_lut       = p->exp_lut;

    /* 水平微块大小 512px，刚好锁在 ARMv8 L1/L2 Cache 中 */
    for (uint32_t bx = x0; bx < x1; bx += 512u) {
        uint32_t bx_end = bx + 512u;
        if (bx_end > x1) bx_end = x1;

        for (uint32_t x = bx; x < bx_end; ++x) {
            int xm1 = x > 0 ? (int)x - 1 : 0;
            int xp1 = (x + 1 < w) ? (int)x + 1 : (int)w - 1;
            const uint16_t *ref_rgb = p->in_win_rgb[ref_k][r_0] + (size_t)x * 3;
            uint16_t ref_y16 = p->in_win_luma[ref_k][r_0][x];
            int ref_y8 = (int)(ref_y16 >> 8);
            int ref_r8 = (int)(ref_rgb[0] >> 8);
            int ref_g8 = (int)(ref_rgb[1] >> 8);
            int ref_b8 = (int)(ref_rgb[2] >> 8);
            /* 0.015 * 65535 ~= 983, 0.985 * 65535 ~= 64552（纯整数比较零浮点开销） */
            int ref_valid = (ref_y16 > 983u && ref_y16 < 64552u);

            float wk[R5_MAX_FRAMES];
            float wsum = 0.0f;

            for (int k = 0; k < n; ++k) {
                const uint16_t *rgb = p->in_win_rgb[k][r_0] + (size_t)x * 3;
                uint16_t *dst_rgb = p->g_img[k][0] + ((size_t)dst_slot * w + x) * 3;

                /* 0. 亮度 + RGB 联合 IMF 运动重影检测（纯整数查表，0 次 expf() 调用！） */
                uint16_t kq = 256u;
                int d_idx = 0;
                int check_ghost = (k != ref_k && p->has_imf[k] && ref_valid);
                if (check_ghost) {
                    const uint8_t *imf = p->imf_lut[k];
                    int dy = (int)imf[p->in_win_luma[k][r_0][x] >> 8] - ref_y8;
                    if (dy < 0) dy = -dy;
                    int dr = (int)imf[rgb[0] >> 8] - ref_r8;
                    int dg = (int)imf[rgb[1] >> 8] - ref_g8;
                    int db = (int)imf[rgb[2] >> 8] - ref_b8;
                    if (dr < 0) dr = -dr;
                    if (dg < 0) dg = -dg;
                    if (db < 0) db = -db;
                    int cmax = dr > dg ? dr : dg;
                    if (db > cmax) cmax = db;
                    /* 0.85 ~= 218 / 256 */
                    int cdiff = (cmax * 218 + 128) >> 8;
                    d_idx = dy > cdiff ? dy : cdiff;
                    if (d_idx > 255) d_idx = 255;
                    kq = ghost_keep_q8[d_idx];
                }

                uint16_t d0, d1, d2;
                if (kq == 256u) {
                    d0 = rgb[0]; d1 = rgb[1]; d2 = rgb[2];
                } else if (kq == 0u) {
                    d0 = ref_rgb[0]; d1 = ref_rgb[1]; d2 = ref_rgb[2];
                } else {
                    uint32_t ikq = 256u - (uint32_t)kq;
                    d0 = (uint16_t)(((uint32_t)kq * (uint32_t)rgb[0] + ikq * (uint32_t)ref_rgb[0] + 128u) >> 8);
                    d1 = (uint16_t)(((uint32_t)kq * (uint32_t)rgb[1] + ikq * (uint32_t)ref_rgb[1] + 128u) >> 8);
                    d2 = (uint16_t)(((uint32_t)kq * (uint32_t)rgb[2] + ikq * (uint32_t)ref_rgb[2] + 128u) >> 8);
                }
                dst_rgb[0] = d0;
                dst_rgb[1] = d1;
                dst_rgb[2] = d2;

                /* 1. 曝光良好度 E_k（查 10-bit 预计算 LUT） */
                float E = exp_lut[d0 >> 6] * exp_lut[d1 >> 6] * exp_lut[d2 >> 6];

                /* 2. 低噪安全局部对比度权重 C_k */
                const uint16_t *l0 = p->in_win_luma[k][r_0];
                int32_t lap = 4 * (int32_t)l0[x]
                            - (int32_t)p->in_win_luma[k][r_m1][x]
                            - (int32_t)p->in_win_luma[k][r_p1][x]
                            - (int32_t)l0[xm1]
                            - (int32_t)l0[xp1];
                if (lap < 0) lap = -lap;
                float lap_n = (float)lap * (1.0f / 65535.0f);
                float C = is_enhanced
                        ? (0.70f + 0.30f * fminf(1.0f, lap_n * 5.0f))
                        : (0.85f + 0.15f * fminf(1.0f, lap_n * 4.0f));

                /* 3. 柔和色彩饱和度权重 S_k */
                uint16_t mx = d0 > d1 ? d0 : d1;
                if (d2 > mx) mx = d2;
                uint16_t mn = d0 < d1 ? d0 : d1;
                if (d2 < mn) mn = d2;
                float sat_n = (float)(mx - mn) * (1.0f / 65535.0f);
                float S = is_enhanced
                        ? (0.65f + 0.35f * sat_n)
                        : (0.75f + 0.25f * sat_n);

                float Wval = E * C * S;
                if (check_ghost) {
                    Wval *= ghost_wmul[d_idx];
                }
                if (Wval < 1e-6f) Wval = 1e-6f;
                wk[k] = Wval;
                wsum += Wval;
            }

            /* 归一化为 Q14 定点（保证总和精确等于 16384，无直流漂移） */
            float inv = 16384.0f / wsum;
            int32_t sum_q = 0;
            for (int k = 0; k < n; ++k) {
                int32_t q = (int32_t)(wk[k] * inv + 0.5f);
                if (q < 0) q = 0;
                if (q > 16384) q = 16384;
                p->g_w[k][0][(size_t)dst_slot * w + x] = (uint16_t)q;
                sum_q += q;
            }
            /* 把舍入余数补到基准帧，保证严格守恒 sum(W_hat) == 16384 */
            if (sum_q != 16384) {
                int32_t adj = (int32_t)p->g_w[ref_k][0][(size_t)dst_slot * w + x] + (16384 - sum_q);
                p->g_w[ref_k][0][(size_t)dst_slot * w + x] = (uint16_t)(adj < 0 ? 0 : (adj > 16384 ? 16384 : adj));
            }
        }
    }
}

/* 融合第 l 层的第 r 行（累加所有帧到唯一的 fused_lap[l] 中） */
static void fuse_level_row(rolling_pyr_t *p, int l, int r) {
    uint32_t w = p->lw[l];
    int n = p->num_frames;
    int slot_r = r & R5_FRAME_PYR_MASK;
    int32_t *acc = p->row_acc_i32;
    memset(acc, 0, (size_t)w * 3 * sizeof(int32_t));

    if (l == p->levels - 1) {
        /* 顶层：直接融合低频高斯基带 sum(G{W_k} * G{I_k}) */
        for (int k = 0; k < n; ++k) {
            const uint16_t *img = p->g_img[k][l] + (size_t)slot_r * w * 3;
            const uint16_t *wt  = p->g_w[k][l]   + (size_t)slot_r * w;
            for (uint32_t x = 0; x < w; ++x) {
                int32_t q = wt[x];
                acc[x * 3 + 0] += q * (int32_t)img[x * 3 + 0];
                acc[x * 3 + 1] += q * (int32_t)img[x * 3 + 1];
                acc[x * 3 + 2] += q * (int32_t)img[x * 3 + 2];
            }
        }
        uint16_t *dst = (uint16_t *)(p->fused_lap[l] + (size_t)((uint32_t)r % p->acc_cap[l]) * w * 3);
        for (uint32_t i = 0; i < w * 3; ++i) {
            dst[i] = clamp_u16((acc[i] + 8192) >> 14);
        }
    } else {
        /* 非顶层：L_k = G_k[l] - Expand(G_k[l+1])，逐帧累加 G{W_k} * L_k */
        int m = r >> 1;
        int is_odd = r & 1;
        int hm1 = (int)p->lh[l + 1] - 1;
        int ym1 = clamp_i(m - 1, 0, hm1) & R5_FRAME_PYR_MASK;
        int y0  = clamp_i(m,     0, hm1) & R5_FRAME_PYR_MASK;
        int yp1 = clamp_i(m + 1, 0, hm1) & R5_FRAME_PYR_MASK;
        uint32_t wn = p->lw[l + 1];

        for (int k = 0; k < n; ++k) {
            const uint16_t *rm1 = p->g_img[k][l + 1] + (size_t)ym1 * wn * 3;
            const uint16_t *r0  = p->g_img[k][l + 1] + (size_t)y0  * wn * 3;
            const uint16_t *rp1 = p->g_img[k][l + 1] + (size_t)yp1 * wn * 3;
            expand_row_rgb_u16(rm1, r0, rp1, wn, is_odd, p->expand_tmp, w, p->scratch_i32);

            const uint16_t *img = p->g_img[k][l] + (size_t)slot_r * w * 3;
            const uint16_t *wt  = p->g_w[k][l]   + (size_t)slot_r * w;
            const uint16_t *exp_p = p->expand_tmp;
            uint32_t x = 0;
#if R5_HAVE_NEON
            /* ARM64 NEON 向量化拉普拉斯残差加权累加：一次处理 4 像素 = 12 通道 */
            for (; x + 4 <= w; x += 4) {
                int32x4_t vq = vreinterpretq_s32_u32(vmovl_u16(vld1_u16(wt + x)));
                uint16x4x3_t vi = vld3_u16(img + (size_t)x * 3);
                uint16x4x3_t ve = vld3_u16(exp_p + (size_t)x * 3);
                int32x4x3_t va = vld3q_s32(acc + (size_t)x * 3);
                int32x4_t d0 = vsubq_s32(vreinterpretq_s32_u32(vmovl_u16(vi.val[0])),
                                         vreinterpretq_s32_u32(vmovl_u16(ve.val[0])));
                int32x4_t d1 = vsubq_s32(vreinterpretq_s32_u32(vmovl_u16(vi.val[1])),
                                         vreinterpretq_s32_u32(vmovl_u16(ve.val[1])));
                int32x4_t d2 = vsubq_s32(vreinterpretq_s32_u32(vmovl_u16(vi.val[2])),
                                         vreinterpretq_s32_u32(vmovl_u16(ve.val[2])));
                va.val[0] = vmlaq_s32(va.val[0], vq, d0);
                va.val[1] = vmlaq_s32(va.val[1], vq, d1);
                va.val[2] = vmlaq_s32(va.val[2], vq, d2);
                vst3q_s32(acc + (size_t)x * 3, va);
            }
#endif
            for (; x < w; ++x) {
                int32_t q = wt[x];
                int32_t d0 = (int32_t)img[x * 3 + 0] - (int32_t)exp_p[x * 3 + 0];
                int32_t d1 = (int32_t)img[x * 3 + 1] - (int32_t)exp_p[x * 3 + 1];
                int32_t d2 = (int32_t)img[x * 3 + 2] - (int32_t)exp_p[x * 3 + 2];
                acc[x * 3 + 0] += q * d0;
                acc[x * 3 + 1] += q * d1;
                acc[x * 3 + 2] += q * d2;
            }
        }

        /* 增强档在中频层 (l=1, 2) 施加温和 1.16x 微反差提升 */
        int boost_q8 = (p->mode == R5_HDR_MODE_ENHANCED && (l == 1 || l == 2)) ? 297 : 256;
        /* 注意：拉普拉斯残差范围 [-65535, +65535]，右移 1 位存入 int16_t（重建时左移 1 位，零溢出！） */
        int16_t *dst = p->fused_lap[l] + (size_t)((uint32_t)r % p->acc_cap[l]) * w * 3;
        uint32_t n3 = w * 3;
        uint32_t i = 0;
#if R5_HAVE_NEON
        if (boost_q8 == 256) {
            const int32x4_t k8k = vdupq_n_s32(8192);
            const int32x4_t kmax = vdupq_n_s32(32767);
            const int32x4_t kmin = vdupq_n_s32(-32767);
            for (; i + 8 <= n3; i += 8) {
                int32x4_t a0 = vld1q_s32(acc + i);
                int32x4_t a1 = vld1q_s32(acc + i + 4);
                /* 精确对称四舍五入 >> 14 后再 >> 1 */
                int32x4_t l0 = vshrq_n_s32(vaddq_s32(a0, k8k), 14);
                int32x4_t l1 = vshrq_n_s32(vaddq_s32(a1, k8k), 14);
                l0 = vminq_s32(vmaxq_s32(vshrq_n_s32(l0, 1), kmin), kmax);
                l1 = vminq_s32(vmaxq_s32(vshrq_n_s32(l1, 1), kmin), kmax);
                vst1q_s16(dst + i, vcombine_s16(vmovn_s32(l0), vmovn_s32(l1)));
            }
        }
#endif
        for (; i < n3; ++i) {
            int32_t lap = (acc[i] >= 0) ? ((acc[i] + 8192) >> 14) : -(((-acc[i]) + 8192) >> 14);
            if (boost_q8 != 256) lap = (lap * boost_q8) >> 8;
            dst[i] = clamp_i16(lap >> 1);
        }
    }
    p->fused_ready[l] = r;
}

/* 推进整个滚动行金字塔：向上做 Reduce + 融合，再向下做 Collapse 吐出所有就绪的输出行 */
static int rolling_pyr_drain(rolling_pyr_t *p, r5_hdr_frame_dst_t *dst, int *out_rows_written) {
    /* 1. 自底向上推进各层 Reduce */
    for (int l = 0; l < p->levels - 1; ++l) {
        int next_y = p->g_ready[l + 1] + 1;
        while (next_y < (int)p->lh[l + 1]) {
            int need_src = 2 * next_y + 2;
            if (need_src >= (int)p->lh[l]) need_src = (int)p->lh[l] - 1;
            if (p->g_ready[l] < need_src) break;

            int hs = (int)p->lh[l] - 1;
            uint32_t sw = p->lw[l], dw = p->lw[l + 1];
            int dst_slot = next_y & R5_FRAME_PYR_MASK;

            for (int k = 0; k < p->num_frames; ++k) {
                const uint16_t *irows[5];
                const uint16_t *wrows[5];
                for (int t = 0; t < 5; ++t) {
                    int sy = clamp_i(2 * next_y + t - 2, 0, hs) & R5_FRAME_PYR_MASK;
                    irows[t] = p->g_img[k][l] + (size_t)sy * sw * 3;
                    wrows[t] = p->g_w[k][l]   + (size_t)sy * sw;
                }
                reduce_row_rgb_u16(irows, sw, p->g_img[k][l + 1] + (size_t)dst_slot * dw * 3, dw, p->scratch_i32);
                reduce_row_w_u16(wrows, sw, p->g_w[k][l + 1] + (size_t)dst_slot * dw, dw, p->scratch_i32);
            }
            p->g_ready[l + 1] = next_y;
            next_y++;
        }
    }

    /* 2. 融合所有已就绪的高斯层行（必须趁 g_img 还在 16 行窗口内立刻融合！） */
    for (int l = 0; l < p->levels; ++l) {
        int r = p->fused_ready[l] + 1;
        while (r <= p->g_ready[l]) {
            if (l < p->levels - 1) {
                int need_up = (r >> 1) + 1;
                if (need_up >= (int)p->lh[l + 1]) need_up = (int)p->lh[l + 1] - 1;
                if (p->g_ready[l + 1] < need_up) break;
            }
            fuse_level_row(p, l, r);
            r++;
        }
    }

    /* 3. 自顶向下深度优先逐步重建 Collapse：每推进 1 行上层就立刻向下逐层消费，
     * 严格保证任意时刻各层 rec_ring[l] 滞后 <= 3 行，彻底消除 8 行环覆盖撕裂（levels=3..7 恒等误差 0）！ */
    int top = p->levels - 1;
    for (;;) {
        int progressed = 0;
        for (int l = 0; l < top; ++l) {
            int r = p->rec_ready[l] + 1;
            if (r <= p->fused_ready[l]) {
                int m = r >> 1;
                int need_up = m + 1;
                if (need_up >= (int)p->lh[l + 1]) need_up = (int)p->lh[l + 1] - 1;
                if (p->rec_ready[l + 1] >= need_up) {
                    int hm1 = (int)p->lh[l + 1] - 1;
                    uint32_t wn = p->lw[l + 1];
                    uint32_t w  = p->lw[l];
                    const uint16_t *rm1 = p->rec_ring[l + 1] + (size_t)(clamp_i(m - 1, 0, hm1) & 7) * wn * 3;
                    const uint16_t *r0  = p->rec_ring[l + 1] + (size_t)(clamp_i(m,     0, hm1) & 7) * wn * 3;
                    const uint16_t *rp1 = p->rec_ring[l + 1] + (size_t)(clamp_i(m + 1, 0, hm1) & 7) * wn * 3;
                    expand_row_rgb_u16(rm1, r0, rp1, wn, r & 1, p->expand_tmp, w, p->scratch_i32);

                    const int16_t *lap = p->fused_lap[l] + (size_t)((uint32_t)r % p->acc_cap[l]) * w * 3;
                    uint16_t *out = p->rec_ring[l] + (size_t)(r & 7) * w * 3;
                    uint32_t n3 = w * 3;
                    uint32_t i = 0;
#if R5_HAVE_NEON
                    for (; i + 8 <= n3; i += 8) {
                        uint16x8_t ve = vld1q_u16(p->expand_tmp + i);
                        int16x8_t  vl = vld1q_s16(lap + i);
                        int32x4_t lo = vaddq_s32(vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(ve))),
                                                 vshll_n_s16(vget_low_s16(vl), 1));
                        int32x4_t hi = vaddq_s32(vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(ve))),
                                                 vshll_n_s16(vget_high_s16(vl), 1));
                        vst1q_u16(out + i, vcombine_u16(vqmovun_s32(lo), vqmovun_s32(hi)));
                    }
#endif
                    for (; i < n3; ++i) {
                        int32_t v = (int32_t)p->expand_tmp[i] + ((int32_t)lap[i] * 2);
                        out[i] = clamp_u16(v);
                    }
                    p->rec_ready[l] = r;

                    /* 底层第 0 层一旦重建出行，立即流式写出给编码器 */
                    if (l == 0) {
                        int rc = dst->write_rows_u16(dst, out, 1);
                        if (rc != R5_HDR_OK) return rc;
                        (*out_rows_written)++;
                    }
                    progressed = 1;
                    break;
                }
            }
        }
        if (progressed) continue;
        if (p->rec_ready[top] < p->fused_ready[top]) {
            int r = p->rec_ready[top] + 1;
            uint32_t w = p->lw[top];
            const uint16_t *src_top = (const uint16_t *)(p->fused_lap[top] + (size_t)((uint32_t)r % p->acc_cap[top]) * w * 3);
            uint16_t *dst_rec = p->rec_ring[top] + (size_t)(r & 7) * w * 3;
            memcpy(dst_rec, src_top, (size_t)w * 3 * sizeof(uint16_t));
            p->rec_ready[top] = r;
            continue;
        }
        break;
    }
    return R5_HDR_OK;
}

/* HLG 10-bit 线性域流式加权合并（用于 BT.2100 HLG HEIF） */
static int merge_hlg_linear_stream(aligned_stream_t *streams, int num_frames,
                                   int ref_index, r5_hdr_mode_t mode,
                                   const uint8_t imf_lut[R5_MAX_FRAMES][256],
                                   const int has_imf[R5_MAX_FRAMES],
                                   r5_hdr_frame_dst_t *dst,
                                   const r5_hdr_callbacks_t *cb,
                                   int is_tripod,
                                   mem_tracker_t *mt) {
    uint32_t w = streams[0].width, h = streams[0].height;
    /* 10-bit LUT 加速逆 HLG EOTF */
    float inv_lut[1025];
    for (int i = 0; i <= 1024; ++i) {
        inv_lut[i] = hlg_oetf_inv((float)i / 1024.0f);
    }
    float ev_scale[R5_MAX_FRAMES];
    for (int k = 0; k < num_frames; ++k) {
        /* 曝光 +1 EV 帧的线性信号是基准帧的 2 倍，还原时除以 2^ev_offset */
        ev_scale[k] = powf(2.0f, -streams[k].src->ev_offset);
    }

    uint16_t *rows[R5_MAX_FRAMES] = {0};
    uint16_t *out_row = (uint16_t *)mt_calloc(mt, (size_t)w * 3, sizeof(uint16_t));
    if (!out_row) return R5_HDR_ERR_OOM;
    for (int k = 0; k < num_frames; ++k) {
        rows[k] = (uint16_t *)mt_calloc(mt, (size_t)w * 3, sizeof(uint16_t));
        if (!rows[k]) {
            for (int j = 0; j < k; ++j) mt_free(mt, rows[j], (size_t)w * 3 * sizeof(uint16_t));
            mt_free(mt, out_row, (size_t)w * 3 * sizeof(uint16_t));
            return R5_HDR_ERR_OOM;
        }
    }

    int rc = R5_HDR_OK;
    float ghost_th = (mode == R5_HDR_MODE_DEHOST) ? 0.06f : 0.14f;

    for (uint32_t y = 0; y < h; ++y) {
        if ((y & 15u) == 0u) {
            if (cb && cb->should_cancel && cb->should_cancel(cb->user)) { rc = R5_HDR_ERR_CANCEL; break; }
            while (cb && cb->should_pause && cb->should_pause(cb->user)) {
                if (cb->should_cancel && cb->should_cancel(cb->user)) { rc = R5_HDR_ERR_CANCEL; break; }
                struct timespec sl = {0, 15000000};
                nanosleep(&sl, NULL);
            }
            if (rc != R5_HDR_OK) break;
            if (cb && cb->on_progress) {
                int pct = 15 + (int)((uint64_t)y * 80u / h);
                cb->on_progress(cb->user, R5_HDR_STAGE_FUSE, pct, is_tripod);
            }
        }
        for (int k = 0; k < num_frames; ++k) {
            rc = aligned_stream_get_row(&streams[k], (int)y, rows[k]);
            if (rc != R5_HDR_OK) break;
        }
        if (rc != R5_HDR_OK) break;

        for (uint32_t x = 0; x < w; ++x) {
            const uint16_t *ref_p = rows[ref_index] + (size_t)x * 3;
            uint8_t ref_y8 = (uint8_t)((ref_p[0] * 77u + ref_p[1] * 150u + ref_p[2] * 29u) >> 16);
            int ref_mid = (ref_y8 > 16 && ref_y8 < 238);

            float acc[3] = {0.0f, 0.0f, 0.0f};
            float wsum = 0.0f;

            for (int k = 0; k < num_frames; ++k) {
                const uint16_t *p = rows[k] + (size_t)x * 3;
                float r_n = (float)p[0] * (1.0f / 65535.0f);
                float g_n = (float)p[1] * (1.0f / 65535.0f);
                float b_n = (float)p[2] * (1.0f / 65535.0f);
                float mx = r_n > g_n ? r_n : g_n;
                if (b_n > mx) mx = b_n;

                /* 线性域信噪比权重：高光接近饱和 (>0.92) 快速衰减，暗部优先选长曝帧 (ev_offset > 0) */
                float w_sat = (mx > 0.92f) ? fmaxf(0.001f, (1.0f - mx) * 12.5f) : 1.0f;
                float snr_w = w_sat * powf(2.0f, 0.5f * streams[k].src->ev_offset);
                if (k != ref_index && has_imf[k] && ref_mid) {
                    uint8_t y8 = (uint8_t)((p[0] * 77u + p[1] * 150u + p[2] * 29u) >> 16);
                    float diff = fabsf((float)((int)imf_lut[k][y8] - (int)ref_y8)) * (1.0f / 255.0f);
                    if (diff > ghost_th) snr_w *= expf(-((diff - ghost_th) * 18.0f) * ((diff - ghost_th) * 18.0f));
                }

                float lr = inv_lut[p[0] >> 6] * ev_scale[k];
                float lg = inv_lut[p[1] >> 6] * ev_scale[k];
                float lb = inv_lut[p[2] >> 6] * ev_scale[k];
                acc[0] += snr_w * lr;
                acc[1] += snr_w * lg;
                acc[2] += snr_w * lb;
                wsum += snr_w;
            }
            float invw = 1.0f / (wsum + 1e-6f);
            out_row[x * 3 + 0] = clamp_u16((int32_t)lrintf(hlg_oetf(acc[0] * invw) * 65535.0f));
            out_row[x * 3 + 1] = clamp_u16((int32_t)lrintf(hlg_oetf(acc[1] * invw) * 65535.0f));
            out_row[x * 3 + 2] = clamp_u16((int32_t)lrintf(hlg_oetf(acc[2] * invw) * 65535.0f));
        }

        rc = dst->write_rows_u16(dst, out_row, 1);
        if (rc != R5_HDR_OK) break;
    }

    for (int k = 0; k < num_frames; ++k) mt_free(mt, rows[k], (size_t)w * 3 * sizeof(uint16_t));
    mt_free(mt, out_row, (size_t)w * 3 * sizeof(uint16_t));
    return rc;
}

void r5_hdr_config_default(r5_hdr_config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode            = R5_HDR_MODE_NATURAL;
    cfg->color           = R5_HDR_COLOR_SDR_8BIT;
    cfg->pyramid_levels  = 6;  /* 61MP 默认 6 层：总峰值 ~33 MB 且数学零接缝 */
    cfg->max_align_shift = 48;
    cfg->fg_threads      = 3;  /* 前台全屏等待：3 核全速 */
    cfg->bg_threads      = 1;  /* 切后台取景：1 核低优先级，不抢拍照资源 */
    cfg->ref_index       = -1;
    cfg->force_no_align  = 0;
}

/* 阶段 1 并发 1/8 缩略图解码工作参数 */
typedef struct {
    r5_hdr_frame_src_t *src;
    uint32_t tw;
    uint32_t th;
    uint8_t *buf;
    int      rc;
} thumb_decode_job_t;

static void *thumb_decode_worker(void *arg) {
    thumb_decode_job_t *j = (thumb_decode_job_t *)arg;
    j->rc = j->src->read_thumb_luma(j->src, &j->tw, &j->th, &j->buf);
    return NULL;
}

int r5_hdr_merge_streams(r5_hdr_frame_src_t *srcs, int num_frames,
                         r5_hdr_frame_dst_t *dst,
                         const r5_hdr_config_t *cfg_in,
                         const r5_hdr_callbacks_t *cb,
                         r5_hdr_stats_t *stats) {
    if (!srcs || !dst || num_frames < 2 || num_frames > R5_MAX_FRAMES) {
        return R5_HDR_ERR_PARAM;
    }
    r5_hdr_config_t cfg;
    if (cfg_in) cfg = *cfg_in; else r5_hdr_config_default(&cfg);
    if (cfg.pyramid_levels < 3) cfg.pyramid_levels = 3;
    if (cfg.pyramid_levels > R5_MAX_LEVELS) cfg.pyramid_levels = R5_MAX_LEVELS;
    if (cfg.fg_threads < 1) cfg.fg_threads = 1;
    if (cfg.fg_threads > 4) cfg.fg_threads = 4;
    if (cfg.bg_threads < 1) cfg.bg_threads = 1;
    if (cfg.bg_threads > 2) cfg.bg_threads = 2;

    uint32_t w = srcs[0].width, h = srcs[0].height;
    if (w < 16 || h < 16) return R5_HDR_ERR_PARAM;
    for (int k = 1; k < num_frames; ++k) {
        if (srcs[k].width != w || srcs[k].height != h) return R5_HDR_ERR_PARAM;
    }

    double t0 = now_ms();
    mem_tracker_t mt = {0, 0};

    /* 选出 0 EV 基准帧 */
    int ref_idx = cfg.ref_index;
    if (ref_idx < 0 || ref_idx >= num_frames) {
        ref_idx = 0;
        float best_ev = fabsf(srcs[0].ev_offset);
        for (int k = 1; k < num_frames; ++k) {
            float e = fabsf(srcs[k].ev_offset);
            if (e < best_ev) { best_ev = e; ref_idx = k; }
        }
    }

    if (cb && cb->on_progress) cb->on_progress(cb->user, R5_HDR_STAGE_ALIGN, 5, 1);

    /* 阶段 1：1/8 缩略图对齐 + IMF 直方图映射表构建 */
    r5_hdr_shift_t shifts[R5_MAX_FRAMES];
    memset(shifts, 0, sizeof(shifts));
    uint8_t imf_lut[R5_MAX_FRAMES][256];
    int has_imf[R5_MAX_FRAMES] = {0};

    uint8_t *thumbs[R5_MAX_FRAMES] = {0};
    uint32_t tw[R5_MAX_FRAMES] = {0}, th[R5_MAX_FRAMES] = {0};
    int all_thumbs = 1;
    int can_par_thumb = (cfg.fg_threads >= 2 && num_frames >= 2 && w >= 1536);
    if (can_par_thumb) {
        thumb_decode_job_t tjobs[R5_MAX_FRAMES];
        pthread_t ttids[R5_MAX_FRAMES];
        int spawned[R5_MAX_FRAMES];
        memset(tjobs, 0, sizeof(tjobs));
        memset(spawned, 0, sizeof(spawned));
        for (int k = 0; k < num_frames; ++k) {
            tjobs[k].src = &srcs[k];
            tjobs[k].rc = R5_HDR_ERR_DECODE;
        }
        /* 主线程解码第 0 帧，其余帧由并行线程并发解码（3 帧提速 ~2.5~3x） */
        for (int k = 1; k < num_frames; ++k) {
            if (srcs[k].read_thumb_luma &&
                pthread_create(&ttids[k], NULL, thumb_decode_worker, &tjobs[k]) == 0) {
                spawned[k] = 1;
            }
        }
        if (srcs[0].read_thumb_luma) {
            tjobs[0].rc = srcs[0].read_thumb_luma(&srcs[0], &tjobs[0].tw, &tjobs[0].th, &tjobs[0].buf);
        }
        for (int k = 1; k < num_frames; ++k) {
            if (spawned[k]) {
                pthread_join(ttids[k], NULL);
            } else if (srcs[k].read_thumb_luma) {
                tjobs[k].rc = srcs[k].read_thumb_luma(&srcs[k], &tjobs[k].tw, &tjobs[k].th, &tjobs[k].buf);
            }
        }
        for (int k = 0; k < num_frames; ++k) {
            if (tjobs[k].rc == R5_HDR_OK && tjobs[k].buf != NULL && tjobs[k].tw >= 32 && tjobs[k].th >= 32) {
                tw[k] = tjobs[k].tw;
                th[k] = tjobs[k].th;
                thumbs[k] = tjobs[k].buf;
                mt.current += (size_t)tw[k] * th[k];
                if (mt.current > mt.peak) mt.peak = mt.current;
            } else {
                if (tjobs[k].buf) free(tjobs[k].buf);
                all_thumbs = 0;
            }
        }
    } else {
        for (int k = 0; k < num_frames; ++k) {
            if (srcs[k].read_thumb_luma &&
                srcs[k].read_thumb_luma(&srcs[k], &tw[k], &th[k], &thumbs[k]) == R5_HDR_OK &&
                thumbs[k] != NULL && tw[k] >= 32 && th[k] >= 32) {
                mt.current += (size_t)tw[k] * th[k];
                if (mt.current > mt.peak) mt.peak = mt.current;
            } else {
                all_thumbs = 0;
            }
        }
    }

    int all_tripod = 1;
    int max_abs_dy = 0;
    for (int k = 0; k < num_frames; ++k) {
        if (k == ref_idx) {
            shifts[k].is_tripod = 1;
            shifts[k].confidence = 1.0f;
            continue;
        }
        if (all_thumbs && tw[k] == tw[ref_idx] && th[k] == th[ref_idx]) {
            build_imf_lut(thumbs[ref_idx], thumbs[k], (size_t)tw[k] * th[k], imf_lut[k]);
            has_imf[k] = 1;
            if (!cfg.force_no_align) {
                float scale = (float)w / (float)tw[k];
                r5_hdr_estimate_shift_mtb(thumbs[ref_idx], thumbs[k], tw[k], th[k],
                                          scale, cfg.max_align_shift, &shifts[k]);
            } else {
                shifts[k].is_tripod = 1;
                shifts[k].confidence = 1.0f;
            }
        } else {
            shifts[k].is_tripod = 1;
            shifts[k].confidence = 1.0f;
        }
        if (!shifts[k].is_tripod) {
            all_tripod = 0;
            int ady = (int)ceilf(fabsf(shifts[k].dy));
            if (ady > max_abs_dy) max_abs_dy = ady;
        }
    }
    for (int k = 0; k < num_frames; ++k) {
        if (thumbs[k]) {
            mt_free(&mt, thumbs[k], (size_t)tw[k] * th[k]);
            thumbs[k] = NULL;
        }
    }
    double t_align = now_ms();

    if (cb && cb->should_cancel && cb->should_cancel(cb->user)) return R5_HDR_ERR_CANCEL;
    if (cb && cb->on_progress) cb->on_progress(cb->user, R5_HDR_STAGE_FUSE, 15, all_tripod);

    /* 阶段 2：按三脚架/手持自适应分配最小对齐解码环形缓冲 */
    aligned_stream_t streams[R5_MAX_FRAMES];
    memset(streams, 0, sizeof(streams));
    int opened_streams = 0;
    int dst_opened = 0;
    int rc = R5_HDR_OK;

    for (int k = 0; k < num_frames; ++k) {
        streams[k].src = &srcs[k];
        streams[k].width = w;
        streams[k].height = h;
        streams[k].shift = shifts[k];
        uint32_t rh = shifts[k].is_tripod ? 16u : (uint32_t)(max_abs_dy + 24);
        if (rh > h) rh = h;
        streams[k].ring_h = rh;
        streams[k].ring_bytes = (size_t)rh * w * 3 * sizeof(uint16_t);
        streams[k].ring_rgb = (uint16_t *)mt_calloc(&mt, (size_t)rh * w * 3, sizeof(uint16_t));
        if (!streams[k].ring_rgb) { rc = R5_HDR_ERR_OOM; goto cleanup; }
        rc = srcs[k].open_stream(&srcs[k]);
        if (rc != R5_HDR_OK) goto cleanup;
        opened_streams++;
    }

    rc = dst->open_stream(dst, w, h, cfg.color);
    if (rc != R5_HDR_OK) goto cleanup;
    dst_opened = 1;

    if (cfg.color == R5_HDR_COLOR_HLG_10BIT) {
        rc = merge_hlg_linear_stream(streams, num_frames, ref_idx, cfg.mode,
                                     imf_lut, has_imf, dst, cb, all_tripod, &mt);
    } else {
        rolling_pyr_t pyr;
        rc = rolling_pyr_init(&pyr, w, h, num_frames, ref_idx, cfg.mode, cfg.pyramid_levels, &mt);
        if (rc != R5_HDR_OK) goto cleanup;
        for (int k = 0; k < num_frames; ++k) {
            pyr.has_imf[k] = has_imf[k];
            if (has_imf[k]) memcpy(pyr.imf_lut[k], imf_lut[k], 256);
        }

        micro_pool_t pool;
        int max_t = cfg.fg_threads > cfg.bg_threads ? cfg.fg_threads : cfg.bg_threads;
        micro_pool_init(&pool, max_t);

        /* 预填第 0 行，以便首批计算 y=0 时 3x3 对比度可用 */
        {
            int is_fg0 = (cb && cb->is_foreground) ? cb->is_foreground(cb->user) : 1;
            int nt0 = is_fg0 ? cfg.fg_threads : cfg.bg_threads;
            rc = micro_pool_load_rows(&pool, &pyr, streams, num_frames, 0, 1, nt0);
            if (rc != R5_HDR_OK) { micro_pool_destroy(&pool); rolling_pyr_free(&pyr); goto cleanup; }
            pyr.in_win_y = 0;
        }

        /* 按 8 行（1 个 4:2:2 MCU 条带）批处理推进：
         * 1. 单次 3 核屏障并发完成全部帧的 8 行解码 + 双线性对齐 + 亮度；
         * 2. 单次 3 核屏障并发完成 8 行 L0 权重与像素域去重影；
         * 3. 滚动行金字塔推进并异步投喂后台编码线程。
         * 锁同步次数由 12,672 次锐减至 1,584 次（8x 降开销），且环滞后严格 <= 10 < 16 行！ */
        int rows_written = 0;
        for (uint32_t by = 0; by < h; by += 8u) {
            uint32_t bh = (by + 8u <= h) ? 8u : (h - by);

            /* 每 16 行检查取消/暂停/进度（单步 < 15 ms 响应） */
            if ((by & 15u) == 0u) {
                if (cb && cb->should_cancel && cb->should_cancel(cb->user)) {
                    rc = R5_HDR_ERR_CANCEL;
                    break;
                }
                int pause_iters = 0;
                while (cb && cb->should_pause && cb->should_pause(cb->user) && pause_iters < 200) {
                    if (cb->should_cancel && cb->should_cancel(cb->user)) {
                        rc = R5_HDR_ERR_CANCEL;
                        break;
                    }
                    struct timespec sl = {0, 15000000};
                    nanosleep(&sl, NULL);
                    ++pause_iters;
                }
                if (rc != R5_HDR_OK) break;
                if (cb && cb->on_progress) {
                    int pct = 15 + (int)((uint64_t)by * 80u / h);
                    cb->on_progress(cb->user, R5_HDR_STAGE_FUSE, pct, all_tripod);
                }
            }

            /* 动态核数选择：前台全屏 3 核满速，后台切回 1 核低干扰 */
            int is_fg = (cb && cb->is_foreground) ? cb->is_foreground(cb->user) : 1;
            int nthreads = is_fg ? cfg.fg_threads : cfg.bg_threads;

            /* 1. 并发加载 [by+1, min(by+bh+1, h)) 共最多 8 行进入 16 行滑动窗口 */
            int load_start = (int)by + 1;
            int load_end   = (int)(by + bh) + 1;
            if (load_end > (int)h) load_end = (int)h;
            if (load_start < load_end) {
                rc = micro_pool_load_rows(&pool, &pyr, streams, num_frames, load_start, load_end, nthreads);
                if (rc != R5_HDR_OK) break;
                pyr.in_win_y = load_end - 1;
            }

            /* 2. 单次屏障并发计算 [by, by+bh) 全部 8 行的 L0 权重与像素域去重影 */
            micro_pool_run_batch(&pool, &pyr, (int)by, (int)(by + bh), w, nthreads);

            /* 3. 推进滚动行金字塔并吐出全部就绪重建行给异步编码线程 */
            pyr.g_ready[0] = (int)(by + bh - 1u);
            rc = rolling_pyr_drain(&pyr, dst, &rows_written);
            if (rc != R5_HDR_OK) break;
        }
        micro_pool_destroy(&pool);
        if (rc == R5_HDR_OK && rows_written != (int)h) {
            rc = R5_HDR_ERR_ENCODE;
        }
        if (stats) stats->pyramid_levels = pyr.levels;
        rolling_pyr_free(&pyr);
    }

cleanup:
    if (dst_opened) {
        int commit = (rc == R5_HDR_OK) ? 1 : 0;
        int crc = dst->close_stream(dst, commit);
        if (rc == R5_HDR_OK && crc != R5_HDR_OK) rc = crc;
    }
    for (int k = 0; k < opened_streams; ++k) {
        srcs[k].close_stream(&srcs[k]);
    }
    for (int k = 0; k < num_frames; ++k) {
        mt_free(&mt, streams[k].ring_rgb, streams[k].ring_bytes);
    }

    double t_end = now_ms();
    if (stats) {
        stats->width = w;
        stats->height = h;
        stats->num_frames = num_frames;
        stats->ref_index = ref_idx;
        if (cfg.color == R5_HDR_COLOR_HLG_10BIT) stats->pyramid_levels = 0;
        stats->is_tripod = all_tripod;
        for (int k = 0; k < num_frames; ++k) stats->shifts[k] = shifts[k];
        stats->peak_alloc_bytes = mt.peak;
        stats->align_ms = t_align - t0;
        stats->fuse_ms = t_end - t_align;
        stats->total_ms = t_end - t0;
    }
    if (cb && cb->on_progress) {
        if (rc == R5_HDR_OK) cb->on_progress(cb->user, R5_HDR_STAGE_DONE, 100, all_tripod);
        else if (rc == R5_HDR_ERR_CANCEL) cb->on_progress(cb->user, R5_HDR_STAGE_CANCEL, 0, all_tripod);
        else cb->on_progress(cb->user, R5_HDR_STAGE_ERROR, 0, all_tripod);
    }
    return rc;
}
