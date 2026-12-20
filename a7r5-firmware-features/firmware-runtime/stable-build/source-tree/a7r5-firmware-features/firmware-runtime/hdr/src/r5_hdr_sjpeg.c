/* 零外部依赖纯 C 流式 Baseline JPEG 编解码器（ITU-T T.81）：
 * - 解码：按单个 MCU 行（8 或 16 行 RGB）流式解码，支持 4:4:4 / 4:2:2 / 4:2:0 / 灰度；
 *         支持 1/8 DC-only 极速缩略图解码（供 MTB 对齐直接调用）；
 *         支持 DRI 重启标记（RST0..RST7）与 APP1/APP2/APP13 元数据原样捕获；
 * - 编码：按 MCU 行流式 4:2:2 Baseline 编码（标准 Annex K 量化表 + 霍夫曼表 + 精确整数 FDCT），
 *         支持原样写入 EXIF/ICC/IPTC 元数据段。
 * - 兼容主机 libc 与相机 AP 独立 PT_LOAD 段（仅依赖 malloc/calloc/free/memcpy/memset）。
 */
#include "r5_hdr_sjpeg.h"

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define SJ_HAVE_NEON 1
#else
#define SJ_HAVE_NEON 0
#endif

#ifdef R5_HDR_CAMERA_AP
#include "../ap/r5_hdr_ap_libc_shim.h"
#define SJ_MALLOC(n)      ap_plt_malloc(n)
#define SJ_CALLOC(c, s)   ap_plt_calloc((c), (s))
#define SJ_FREE(p)        ap_plt_free(p)
#define SJ_MEMCPY(d,s,n)  ap_plt_memcpy((d), (s), (n))
#define SJ_MEMSET(d,v,n)  ap_plt_memset((d), (v), (n))
#else
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#define SJ_MALLOC(n)      malloc(n)
#define SJ_CALLOC(c, s)   calloc((c), (s))
#define SJ_FREE(p)        free(p)
#define SJ_MEMCPY(d,s,n)  memcpy((d), (s), (n))
#define SJ_MEMSET(d,v,n)  memset((d), (v), (n))
#endif

/* ============================================================================
 * 公共常量表：标准 ZigZag、Annex K 量化表、Annex K 霍夫曼表、定点数 IDCT/FDCT
 * ============================================================================ */

/* ZigZag -> 自然行优先索引 (0..63) */
static const uint8_t k_unzigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

/* ITU-T T.81 Annex K 标准亮度与色度量化表（自然行优先排列） */
static const uint8_t k_std_luma_qt[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,
    12, 12, 14, 19, 26,  58,  60,  55,
    14, 13, 16, 24, 40,  57,  69,  56,
    14, 17, 22, 29, 51,  87,  80,  62,
    18, 22, 37, 56, 68, 109, 103,  77,
    24, 35, 55, 64, 81, 104, 113,  92,
    49, 64, 78, 87,103, 121, 120, 101,
    72, 92, 95, 98,112, 100, 103,  99
};

static const uint8_t k_std_chroma_qt[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99
};

/* Annex K 标准霍夫曼表定义 */
static const uint8_t k_dc_luma_bits[16] = {0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0};
static const uint8_t k_dc_luma_vals[12] = {0,1,2,3,4,5,6,7,8,9,10,11};

static const uint8_t k_dc_chroma_bits[16] = {0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0};
static const uint8_t k_dc_chroma_vals[12] = {0,1,2,3,4,5,6,7,8,9,10,11};

static const uint8_t k_ac_luma_bits[16] = {0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,0x7d};
static const uint8_t k_ac_luma_vals[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
    0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

static const uint8_t k_ac_chroma_bits[16] = {0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,0x77};
static const uint8_t k_ac_chroma_vals[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
    0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
    0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
    0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

/* ============================================================================
 * 快速整型 8x8 IDCT / FDCT（标准 IJG Loeffler 1D 蝴蝶算法，纯 32-bit 定点 Q13）
 * 相比朴素 8x8 矩阵乘法（128 MAC + 64-bit 列循环），每 1D 仅 11~13 次乘法，
 * 兼具 IEEE-1180 级精度与 3~4x 提速，并保留全零行/列快路径。
 * ============================================================================ */

#define SJ_CONST_BITS 13
#define SJ_PASS1_BITS 2
#define SJ_FIX_0_298631336  ((int32_t)  2446) /* FIX(0.298631336) */
#define SJ_FIX_0_390180644  ((int32_t)  3196) /* FIX(0.390180644) */
#define SJ_FIX_0_541196100  ((int32_t)  4433) /* FIX(0.541196100) */
#define SJ_FIX_0_765366865  ((int32_t)  6270) /* FIX(0.765366865) */
#define SJ_FIX_0_899976223  ((int32_t)  7373) /* FIX(0.899976223) */
#define SJ_FIX_1_175875602  ((int32_t)  9633) /* FIX(1.175875602) */
#define SJ_FIX_1_501321110  ((int32_t) 12299) /* FIX(1.501321110) */
#define SJ_FIX_1_847759065  ((int32_t) 15137) /* FIX(1.847759065) */
#define SJ_FIX_1_961570560  ((int32_t) 16069) /* FIX(1.961570560) */
#define SJ_FIX_2_053119869  ((int32_t) 16819) /* FIX(2.053119869) */
#define SJ_FIX_2_562915447  ((int32_t) 20995) /* FIX(2.562915447) */
#define SJ_FIX_3_072711026  ((int32_t) 25172) /* FIX(3.072711026) */

#define SJ_DESCALE(x, n) (((x) + ((int32_t)1 << ((n) - 1))) >> (n))

static inline uint8_t sj_clamp_u8(int32_t v) {
    if ((uint32_t)v <= 255u) return (uint8_t)v;
    return (v < 0) ? 0u : 255u;
}

/* 8x8 快速整型 IDCT（系数已反量化）-> uint8[64] */
static void idct_8x8(const int32_t coef[64], uint8_t out[64]) {
    int32_t ws[64];

    /* Pass 1：列方向 1D IDCT（输入 coef[r*8+c]，输出 ws[r*8+c] 放大 2^PASS1_BITS） */
    for (int col = 0; col < 8; ++col) {
        const int32_t *in = coef + col;
        int32_t *w = ws + col;

        int32_t c0 = in[0 * 8], c1 = in[1 * 8], c2 = in[2 * 8], c3 = in[3 * 8];
        int32_t c4 = in[4 * 8], c5 = in[5 * 8], c6 = in[6 * 8], c7 = in[7 * 8];

        /* 常见 AC 全零列快路径 */
        if ((c1 | c2 | c3 | c4 | c5 | c6 | c7) == 0) {
            int32_t dc = c0 << SJ_PASS1_BITS;
            w[0 * 8] = dc; w[1 * 8] = dc; w[2 * 8] = dc; w[3 * 8] = dc;
            w[4 * 8] = dc; w[5 * 8] = dc; w[6 * 8] = dc; w[7 * 8] = dc;
            continue;
        }

        /* 偶部 */
        int32_t z1 = (c2 + c6) * SJ_FIX_0_541196100;
        int32_t tmp2 = z1 + c6 * (-SJ_FIX_1_847759065);
        int32_t tmp3 = z1 + c2 * SJ_FIX_0_765366865;
        int32_t tmp0 = (c0 + c4) << SJ_CONST_BITS;
        int32_t tmp1 = (c0 - c4) << SJ_CONST_BITS;
        int32_t tmp10 = tmp0 + tmp3;
        int32_t tmp13 = tmp0 - tmp3;
        int32_t tmp11 = tmp1 + tmp2;
        int32_t tmp12 = tmp1 - tmp2;

        /* 奇部 */
        int32_t t0 = c7, t1 = c5, t2 = c3, t3 = c1;
        int32_t z1o = t0 + t3;
        int32_t z2o = t1 + t2;
        int32_t z3o = t0 + t2;
        int32_t z4o = t1 + t3;
        int32_t z5o = (z3o + z4o) * SJ_FIX_1_175875602;

        t0 *= SJ_FIX_0_298631336;
        t1 *= SJ_FIX_2_053119869;
        t2 *= SJ_FIX_3_072711026;
        t3 *= SJ_FIX_1_501321110;
        z1o *= (-SJ_FIX_0_899976223);
        z2o *= (-SJ_FIX_2_562915447);
        z3o = z3o * (-SJ_FIX_1_961570560) + z5o;
        z4o = z4o * (-SJ_FIX_0_390180644) + z5o;

        t0 += z1o + z3o;
        t1 += z2o + z4o;
        t2 += z2o + z3o;
        t3 += z1o + z4o;

        w[0 * 8] = SJ_DESCALE(tmp10 + t3, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[7 * 8] = SJ_DESCALE(tmp10 - t3, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[1 * 8] = SJ_DESCALE(tmp11 + t2, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[6 * 8] = SJ_DESCALE(tmp11 - t2, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[2 * 8] = SJ_DESCALE(tmp12 + t1, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[5 * 8] = SJ_DESCALE(tmp12 - t1, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[3 * 8] = SJ_DESCALE(tmp13 + t0, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[4 * 8] = SJ_DESCALE(tmp13 - t0, SJ_CONST_BITS - SJ_PASS1_BITS);
    }

    /* Pass 2：行方向 1D IDCT + level shift (+128) + 饱和到 [0, 255] */
    for (int row = 0; row < 8; ++row) {
        const int32_t *w = ws + row * 8;
        uint8_t *o = out + row * 8;

        int32_t w0 = w[0], w1 = w[1], w2 = w[2], w3 = w[3];
        int32_t w4 = w[4], w5 = w[5], w6 = w[6], w7 = w[7];

        if ((w1 | w2 | w3 | w4 | w5 | w6 | w7) == 0) {
            uint8_t dc = sj_clamp_u8(SJ_DESCALE(w0, SJ_PASS1_BITS + 3) + 128);
            o[0] = dc; o[1] = dc; o[2] = dc; o[3] = dc;
            o[4] = dc; o[5] = dc; o[6] = dc; o[7] = dc;
            continue;
        }

        int32_t z1 = (w2 + w6) * SJ_FIX_0_541196100;
        int32_t tmp2 = z1 + w6 * (-SJ_FIX_1_847759065);
        int32_t tmp3 = z1 + w2 * SJ_FIX_0_765366865;
        int32_t tmp0 = (w0 + w4) << SJ_CONST_BITS;
        int32_t tmp1 = (w0 - w4) << SJ_CONST_BITS;
        int32_t tmp10 = tmp0 + tmp3;
        int32_t tmp13 = tmp0 - tmp3;
        int32_t tmp11 = tmp1 + tmp2;
        int32_t tmp12 = tmp1 - tmp2;

        int32_t t0 = w7, t1 = w5, t2 = w3, t3 = w1;
        int32_t z1o = t0 + t3;
        int32_t z2o = t1 + t2;
        int32_t z3o = t0 + t2;
        int32_t z4o = t1 + t3;
        int32_t z5o = (z3o + z4o) * SJ_FIX_1_175875602;

        t0 *= SJ_FIX_0_298631336;
        t1 *= SJ_FIX_2_053119869;
        t2 *= SJ_FIX_3_072711026;
        t3 *= SJ_FIX_1_501321110;
        z1o *= (-SJ_FIX_0_899976223);
        z2o *= (-SJ_FIX_2_562915447);
        z3o = z3o * (-SJ_FIX_1_961570560) + z5o;
        z4o = z4o * (-SJ_FIX_0_390180644) + z5o;

        t0 += z1o + z3o;
        t1 += z2o + z4o;
        t2 += z2o + z3o;
        t3 += z1o + z4o;

        o[0] = sj_clamp_u8(SJ_DESCALE(tmp10 + t3, SJ_CONST_BITS + SJ_PASS1_BITS + 3) + 128);
        o[7] = sj_clamp_u8(SJ_DESCALE(tmp10 - t3, SJ_CONST_BITS + SJ_PASS1_BITS + 3) + 128);
        o[1] = sj_clamp_u8(SJ_DESCALE(tmp11 + t2, SJ_CONST_BITS + SJ_PASS1_BITS + 3) + 128);
        o[6] = sj_clamp_u8(SJ_DESCALE(tmp11 - t2, SJ_CONST_BITS + SJ_PASS1_BITS + 3) + 128);
        o[2] = sj_clamp_u8(SJ_DESCALE(tmp12 + t1, SJ_CONST_BITS + SJ_PASS1_BITS + 3) + 128);
        o[5] = sj_clamp_u8(SJ_DESCALE(tmp12 - t1, SJ_CONST_BITS + SJ_PASS1_BITS + 3) + 128);
        o[3] = sj_clamp_u8(SJ_DESCALE(tmp13 + t0, SJ_CONST_BITS + SJ_PASS1_BITS + 3) + 128);
        o[4] = sj_clamp_u8(SJ_DESCALE(tmp13 - t0, SJ_CONST_BITS + SJ_PASS1_BITS + 3) + 128);
    }
}

/* 8x8 快速整型 FDCT（输入已减 128）-> 64 个标准正交 DCT 系数（自然顺序，已除 8） */
static void fdct_8x8(const int16_t in[64], int32_t out[64]) {
    int32_t ws[64];

    /* Pass 1：行方向 1D FDCT */
    for (int row = 0; row < 8; ++row) {
        const int16_t *p = in + row * 8;
        int32_t *w = ws + row * 8;

        int32_t tmp0 = (int32_t)p[0] + (int32_t)p[7];
        int32_t tmp7 = (int32_t)p[0] - (int32_t)p[7];
        int32_t tmp1 = (int32_t)p[1] + (int32_t)p[6];
        int32_t tmp6 = (int32_t)p[1] - (int32_t)p[6];
        int32_t tmp2 = (int32_t)p[2] + (int32_t)p[5];
        int32_t tmp5 = (int32_t)p[2] - (int32_t)p[5];
        int32_t tmp3 = (int32_t)p[3] + (int32_t)p[4];
        int32_t tmp4 = (int32_t)p[3] - (int32_t)p[4];

        /* 偶部 */
        int32_t tmp10 = tmp0 + tmp3;
        int32_t tmp13 = tmp0 - tmp3;
        int32_t tmp11 = tmp1 + tmp2;
        int32_t tmp12 = tmp1 - tmp2;

        w[0] = (tmp10 + tmp11) << SJ_PASS1_BITS;
        w[4] = (tmp10 - tmp11) << SJ_PASS1_BITS;

        int32_t z1 = (tmp12 + tmp13) * SJ_FIX_0_541196100;
        w[2] = SJ_DESCALE(z1 + tmp13 * SJ_FIX_0_765366865, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[6] = SJ_DESCALE(z1 + tmp12 * (-SJ_FIX_1_847759065), SJ_CONST_BITS - SJ_PASS1_BITS);

        /* 奇部 */
        int32_t z1o = tmp4 + tmp7;
        int32_t z2o = tmp5 + tmp6;
        int32_t z3o = tmp4 + tmp6;
        int32_t z4o = tmp5 + tmp7;
        int32_t z5o = (z3o + z4o) * SJ_FIX_1_175875602;

        tmp4 *= SJ_FIX_0_298631336;
        tmp5 *= SJ_FIX_2_053119869;
        tmp6 *= SJ_FIX_3_072711026;
        tmp7 *= SJ_FIX_1_501321110;
        z1o *= (-SJ_FIX_0_899976223);
        z2o *= (-SJ_FIX_2_562915447);
        z3o = z3o * (-SJ_FIX_1_961570560) + z5o;
        z4o = z4o * (-SJ_FIX_0_390180644) + z5o;

        w[7] = SJ_DESCALE(tmp4 + z1o + z3o, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[5] = SJ_DESCALE(tmp5 + z2o + z4o, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[3] = SJ_DESCALE(tmp6 + z2o + z3o, SJ_CONST_BITS - SJ_PASS1_BITS);
        w[1] = SJ_DESCALE(tmp7 + z1o + z4o, SJ_CONST_BITS - SJ_PASS1_BITS);
    }

    /* Pass 2：列方向 1D FDCT，缩放到标准正交 DCT 值（除以 8 * 2^PASS1_BITS = 32） */
    for (int col = 0; col < 8; ++col) {
        const int32_t *w = ws + col;
        int32_t *o = out + col;

        int32_t tmp0 = w[0 * 8] + w[7 * 8];
        int32_t tmp7 = w[0 * 8] - w[7 * 8];
        int32_t tmp1 = w[1 * 8] + w[6 * 8];
        int32_t tmp6 = w[1 * 8] - w[6 * 8];
        int32_t tmp2 = w[2 * 8] + w[5 * 8];
        int32_t tmp5 = w[2 * 8] - w[5 * 8];
        int32_t tmp3 = w[3 * 8] + w[4 * 8];
        int32_t tmp4 = w[3 * 8] - w[4 * 8];

        int32_t tmp10 = tmp0 + tmp3;
        int32_t tmp13 = tmp0 - tmp3;
        int32_t tmp11 = tmp1 + tmp2;
        int32_t tmp12 = tmp1 - tmp2;

        o[0 * 8] = SJ_DESCALE(tmp10 + tmp11, SJ_PASS1_BITS + 3);
        o[4 * 8] = SJ_DESCALE(tmp10 - tmp11, SJ_PASS1_BITS + 3);

        int32_t z1 = (tmp12 + tmp13) * SJ_FIX_0_541196100;
        o[2 * 8] = SJ_DESCALE(z1 + tmp13 * SJ_FIX_0_765366865, SJ_CONST_BITS + SJ_PASS1_BITS + 3);
        o[6 * 8] = SJ_DESCALE(z1 + tmp12 * (-SJ_FIX_1_847759065), SJ_CONST_BITS + SJ_PASS1_BITS + 3);

        int32_t z1o = tmp4 + tmp7;
        int32_t z2o = tmp5 + tmp6;
        int32_t z3o = tmp4 + tmp6;
        int32_t z4o = tmp5 + tmp7;
        int32_t z5o = (z3o + z4o) * SJ_FIX_1_175875602;

        tmp4 *= SJ_FIX_0_298631336;
        tmp5 *= SJ_FIX_2_053119869;
        tmp6 *= SJ_FIX_3_072711026;
        tmp7 *= SJ_FIX_1_501321110;
        z1o *= (-SJ_FIX_0_899976223);
        z2o *= (-SJ_FIX_2_562915447);
        z3o = z3o * (-SJ_FIX_1_961570560) + z5o;
        z4o = z4o * (-SJ_FIX_0_390180644) + z5o;

        o[7 * 8] = SJ_DESCALE(tmp4 + z1o + z3o, SJ_CONST_BITS + SJ_PASS1_BITS + 3);
        o[5 * 8] = SJ_DESCALE(tmp5 + z2o + z4o, SJ_CONST_BITS + SJ_PASS1_BITS + 3);
        o[3 * 8] = SJ_DESCALE(tmp6 + z2o + z3o, SJ_CONST_BITS + SJ_PASS1_BITS + 3);
        o[1 * 8] = SJ_DESCALE(tmp7 + z1o + z4o, SJ_CONST_BITS + SJ_PASS1_BITS + 3);
    }
}

/* ============================================================================
 * 元数据容器管理
 * ============================================================================ */

void r5_sjpeg_meta_init(r5_sjpeg_meta_t *m) {
    if (!m) return;
    SJ_MEMSET(m, 0, sizeof(*m));
}

void r5_sjpeg_meta_free(r5_sjpeg_meta_t *m) {
    if (!m) return;
    SJ_FREE(m->buf);
    SJ_MEMSET(m, 0, sizeof(*m));
}

static void meta_append_seg(r5_sjpeg_meta_t *m, uint8_t marker, const uint8_t *data, uint32_t len) {
    if (!m || m->seg_count >= R5_SJPEG_MAX_META_SEGS || len == 0u) return;
    if (m->used + len > R5_SJPEG_MAX_META_BYTES) return;
    if (m->used + len > m->cap) {
        uint32_t new_cap = m->cap ? m->cap * 2u : 16384u;
        while (new_cap < m->used + len) new_cap *= 2u;
        if (new_cap > R5_SJPEG_MAX_META_BYTES) new_cap = R5_SJPEG_MAX_META_BYTES;
        uint8_t *nb = (uint8_t *)SJ_MALLOC(new_cap);
        if (!nb) return;
        if (m->buf && m->used) SJ_MEMCPY(nb, m->buf, m->used);
        SJ_FREE(m->buf);
        m->buf = nb;
        m->cap = new_cap;
    }
    SJ_MEMCPY(m->buf + m->used, data, len);
    m->segs[m->seg_count].marker = marker;
    m->segs[m->seg_count].offset = m->used;
    m->segs[m->seg_count].length = len;
    m->seg_count++;
    m->used += len;
}

/* ============================================================================
 * 流式 Baseline JPEG 解码器
 * ============================================================================ */

#define SJ_INBUF_SIZE 131072u
#define SJ_FAST_BITS  10u

typedef struct {
    uint16_t fast_tab[1u << SJ_FAST_BITS]; /* 低 8 位 = sym，高 8 位 = len（0 表示需慢速路径 > SJ_FAST_BITS） */
    uint8_t  values[256];
    int32_t  maxcode[17];
    int32_t  valoffset[17];
    uint8_t  valid;
} sj_huff_dec_t;

typedef struct {
    uint8_t  id;
    uint8_t  h_samp;
    uint8_t  v_samp;
    uint8_t  qt_id;
    uint8_t  dc_tbl;
    uint8_t  ac_tbl;
    int32_t  dc_pred;
} sj_comp_t;

struct r5_sjpeg_dec {
    r5_sjpeg_read_fn read_cb;
    void            *io_ctx;
    uint8_t          inbuf[SJ_INBUF_SIZE];
    size_t           in_pos;
    size_t           in_len;
    int              eof;
    int              err;

    /* 熵位缓冲（高位优先） */
    uint64_t         bit_buf;
    int              bit_cnt;
    uint8_t          marker_seen;

    /* 图像参数 */
    uint32_t         width;
    uint32_t         height;
    uint32_t         out_width;
    uint32_t         out_height;
    int              dc_only_1_8;
    uint8_t          num_comps;
    uint8_t          max_h;
    uint8_t          max_v;
    uint16_t         restart_interval;
    uint32_t         mcu_until_rst;
    uint8_t          next_rst;
    uint32_t         mcu_cols;
    uint32_t         mcu_rows;
    uint32_t         cur_mcu_row;
    uint32_t         strip_row_idx;
    uint32_t         strip_rows_valid;
    uint32_t         rows_emitted;

    sj_comp_t        comps[4];
    uint16_t         qt[4][64]; /* 自然顺序量化表 */
    uint8_t          qt_valid[4];
    sj_huff_dec_t    huff_dc[4];
    sj_huff_dec_t    huff_ac[4];

    /* 单个 MCU 行输出 RGB24 条带缓存（仅 8 或 16 行高） */
    uint8_t         *strip_rgb;
    uint32_t         strip_h;
};

static int dec_refill_io(r5_sjpeg_dec_t *d) {
    if (d->eof) return -1;
    size_t got = d->read_cb(d->io_ctx, d->inbuf, SJ_INBUF_SIZE);
    d->in_pos = 0u;
    d->in_len = got;
    if (got == 0u) {
        d->eof = 1;
        return -1;
    }
    return 0;
}

static inline int dec_getc(r5_sjpeg_dec_t *d) {
    if (d->in_pos >= d->in_len) {
        if (dec_refill_io(d) != 0) return -1;
    }
    return (int)d->inbuf[d->in_pos++];
}

static int dec_read_exact(r5_sjpeg_dec_t *d, uint8_t *dst, size_t n) {
    size_t done = 0u;
    while (done < n) {
        if (d->in_pos >= d->in_len) {
            if (dec_refill_io(d) != 0) return -1;
        }
        size_t avail = d->in_len - d->in_pos;
        size_t take = (n - done < avail) ? (n - done) : avail;
        if (dst) SJ_MEMCPY(dst + done, d->inbuf + d->in_pos, take);
        d->in_pos += take;
        done += take;
    }
    return 0;
}

static int dec_read_be16(r5_sjpeg_dec_t *d) {
    int hi = dec_getc(d);
    int lo = dec_getc(d);
    if (hi < 0 || lo < 0) return -1;
    return (hi << 8) | lo;
}

static int build_huff_dec(sj_huff_dec_t *h, const uint8_t bits[16], const uint8_t *vals, int total) {
    SJ_MEMSET(h, 0, sizeof(*h));
    if (total > 256) return -1;
    SJ_MEMCPY(h->values, vals, (size_t)total);

    int code = 0;
    int idx = 0;
    for (int len = 1; len <= 16; ++len) {
        int count = bits[len - 1];
        if (count == 0) {
            h->maxcode[len] = -1;
            h->valoffset[len] = 0;
        } else {
            h->valoffset[len] = idx - code;
            for (int k = 0; k < count; ++k) {
                if (len <= (int)SJ_FAST_BITS) {
                    int shift = (int)SJ_FAST_BITS - len;
                    int base = code << shift;
                    int rep = 1 << shift;
                    uint16_t entry = (uint16_t)(((uint16_t)len << 8) | (uint16_t)vals[idx]);
                    for (int r = 0; r < rep; ++r) {
                        h->fast_tab[base + r] = entry;
                    }
                }
                code++;
                idx++;
            }
            h->maxcode[len] = code - 1;
        }
        code <<= 1;
    }
    h->valid = 1u;
    return 0;
}

/* 慢速位流填充路径（含 0xFF 字节解填充/跨缓冲重载/标记处理），禁止内联以防撑爆热循环寄存器 */
__attribute__((noinline))
static void dec_fill_bits_slow(r5_sjpeg_dec_t *d, uint64_t *pbb, int *pbc) {
    uint64_t bb = *pbb;
    int bc = *pbc;
    if (!d->marker_seen) {
        size_t pos = d->in_pos;
        size_t len = d->in_len;
        const uint8_t *buf = d->inbuf;
        while (bc <= 56 && pos < len) {
            uint8_t c = buf[pos++];
            if (__builtin_expect(c == 0xFFu, 0)) {
                d->in_pos = pos;
                int c2;
                do {
                    c2 = dec_getc(d);
                } while (c2 == 0xFF);
                pos = d->in_pos;
                len = d->in_len;
                if (c2 == 0x00) {
                    bb = (bb << 8) | 0xFFu;
                    bc += 8;
                } else {
                    d->marker_seen = (uint8_t)(c2 >= 0 ? c2 : 0xD9);
                    bb = (bb << 8);
                    bc += 8;
                    break;
                }
            } else {
                bb = (bb << 8) | (uint64_t)c;
                bc += 8;
            }
        }
        d->in_pos = pos;
    }
    while (bc <= 56) {
        if (d->marker_seen) {
            bb = (bb << 8);
            bc += 8;
            continue;
        }
        int c = dec_getc(d);
        if (c < 0) {
            bb = (bb << 8);
            bc += 8;
            continue;
        }
        if (__builtin_expect(c == 0xFF, 0)) {
            int c2;
            do {
                c2 = dec_getc(d);
            } while (c2 == 0xFF);
            if (c2 == 0x00) {
                bb = (bb << 8) | 0xFFu;
                bc += 8;
            } else {
                d->marker_seen = (uint8_t)(c2 >= 0 ? c2 : 0xD9);
                bb = (bb << 8);
                bc += 8;
            }
        } else {
            bb = (bb << 8) | (uint64_t)(uint8_t)c;
            bc += 8;
        }
    }
    *pbb = bb;
    *pbc = bc;
}

/* SWAR 8 字节无 0xFF 极速内联填充（仅 ~8 条指令，零寄存器溢出） */
static inline void dec_fill_bits_reg(r5_sjpeg_dec_t *d, uint64_t *pbb, int *pbc) {
    if (__builtin_expect(!d->marker_seen && d->in_pos + 8u <= d->in_len && *pbc <= 56, 1)) {
        uint64_t raw64;
        __builtin_memcpy(&raw64, d->inbuf + d->in_pos, 8u);
        uint64_t inv = ~raw64;
        if (__builtin_expect((((inv - 0x0101010101010101ULL) & ~inv & 0x8080808080808080ULL) == 0ULL), 1)) {
            int bytes = (64 - *pbc) >> 3;
            if (bytes > 7) bytes = 7;
            uint64_t be = __builtin_bswap64(raw64);
            int sh = bytes << 3;
            *pbb = (*pbb << sh) | (be >> (64 - sh));
            *pbc += sh;
            d->in_pos += (size_t)bytes;
            return;
        }
    }
    dec_fill_bits_slow(d, pbb, pbc);
}

static inline int32_t dec_extend(uint32_t v, int bits) {
    uint32_t thresh = 1u << (bits - 1);
    return (v < thresh) ? ((int32_t)v - (int32_t)((1u << bits) - 1u)) : (int32_t)v;
}

__attribute__((noinline))
static int dec_huff_slow(r5_sjpeg_dec_t *d, const sj_huff_dec_t *h, uint64_t *pbb, int *pbc) {
    if (*pbc < 16) dec_fill_bits_reg(d, pbb, pbc);
    uint64_t bb = *pbb;
    int bc = *pbc;
    bc -= (int)SJ_FAST_BITS;
    int32_t code = (int32_t)((bb >> bc) & ((1u << SJ_FAST_BITS) - 1u));
    for (int len = (int)SJ_FAST_BITS + 1; len <= 16; ++len) {
        if (bc < 1) {
            *pbb = bb; *pbc = bc;
            dec_fill_bits_reg(d, &bb, &bc);
        }
        bc--;
        code = (code << 1) | (int32_t)((bb >> bc) & 1u);
        if (code <= h->maxcode[len]) {
            *pbb = bb;
            *pbc = bc;
            int idx = code + h->valoffset[len];
            return (idx >= 0 && idx < 256) ? (int)h->values[idx] : -1;
        }
    }
    *pbb = bb;
    *pbc = bc;
    return -1;
}

static int dec_block(r5_sjpeg_dec_t *d, sj_comp_t *c, int32_t out_coef[64], int dc_only) {
    const sj_huff_dec_t *hdc = &d->huff_dc[c->dc_tbl];
    const sj_huff_dec_t *hac = &d->huff_ac[c->ac_tbl];
    const uint16_t *qt = d->qt[c->qt_id];
    const uint16_t *dc_fast = hdc->fast_tab;
    const uint16_t *ac_fast = hac->fast_tab;

    /* 将位缓冲缓存进寄存器，整块 8x8 解码零结构体访存 */
    uint64_t bb = d->bit_buf;
    int bc = d->bit_cnt;

    if (bc < 22) dec_fill_bits_reg(d, &bb, &bc);
    uint16_t dent = dc_fast[(bb >> (bc - (int)SJ_FAST_BITS)) & ((1u << SJ_FAST_BITS) - 1u)];
    int s;
    if (__builtin_expect(dent != 0u, 1)) {
        bc -= (int)(dent >> 8);
        s = (int)(dent & 0xFFu);
    } else {
        s = dec_huff_slow(d, hdc, &bb, &bc);
        if (__builtin_expect(s < 0 || s > 15, 0)) { d->bit_buf = bb; d->bit_cnt = bc; return -1; }
    }
    if (s > 0) {
        if (bc < s) dec_fill_bits_reg(d, &bb, &bc);
        bc -= s;
        uint32_t raw = (uint32_t)((bb >> bc) & ((1u << s) - 1u));
        c->dc_pred += dec_extend(raw, s);
    }

    if (dc_only) {
        out_coef[0] = c->dc_pred * (int32_t)qt[0];
        int k = 1;
        while (k < 64) {
            if (bc < 22) dec_fill_bits_reg(d, &bb, &bc);
            uint16_t ent = ac_fast[(bb >> (bc - (int)SJ_FAST_BITS)) & ((1u << SJ_FAST_BITS) - 1u)];
            int rs;
            if (__builtin_expect(ent != 0u, 1)) {
                bc -= (int)(ent >> 8);
                rs = (int)(ent & 0xFFu);
            } else {
                rs = dec_huff_slow(d, hac, &bb, &bc);
                if (__builtin_expect(rs < 0, 0)) { d->bit_buf = bb; d->bit_cnt = bc; return -1; }
            }
            int sz = rs & 0x0F;
            if (sz == 0) {
                if (rs == 0xF0) { k += 16; continue; }
                break;
            }
            k += (rs >> 4);
            if (__builtin_expect(k >= 64, 0)) { d->bit_buf = bb; d->bit_cnt = bc; return -1; }
            if (__builtin_expect(bc < sz, 0)) dec_fill_bits_reg(d, &bb, &bc);
            bc -= sz;
            k++;
        }
        d->bit_buf = bb;
        d->bit_cnt = bc;
        return 0;
    }

    /* 内联 64-bit 清零，避免每 8x8 块调用 PLT memset */
    uint64_t *z = (uint64_t *)(void *)out_coef;
    for (int i = 0; i < 32; ++i) z[i] = 0u;
    out_coef[0] = c->dc_pred * (int32_t)qt[0];

    int k = 1;
    while (k < 64) {
        if (bc < 22) dec_fill_bits_reg(d, &bb, &bc);
        uint16_t ent = ac_fast[(bb >> (bc - (int)SJ_FAST_BITS)) & ((1u << SJ_FAST_BITS) - 1u)];
        int rs;
        if (__builtin_expect(ent != 0u, 1)) {
            bc -= (int)(ent >> 8);
            rs = (int)(ent & 0xFFu);
        } else {
            rs = dec_huff_slow(d, hac, &bb, &bc);
            if (__builtin_expect(rs < 0, 0)) { d->bit_buf = bb; d->bit_cnt = bc; return -1; }
        }
        int sz = rs & 0x0F;
        if (sz == 0) {
            if (rs == 0xF0) {
                k += 16; /* ZRL */
                continue;
            }
            break; /* EOB */
        }
        k += (rs >> 4);
        if (__builtin_expect(k >= 64, 0)) { d->bit_buf = bb; d->bit_cnt = bc; return -1; }
        if (__builtin_expect(bc < sz, 0)) dec_fill_bits_reg(d, &bb, &bc);
        bc -= sz;
        uint32_t raw_bits = (uint32_t)((bb >> bc) & ((1u << sz) - 1u));
        int32_t ac = dec_extend(raw_bits, sz);
        uint8_t nat = k_unzigzag[k];
        out_coef[nat] = ac * (int32_t)qt[nat];
        k++;
    }
    d->bit_buf = bb;
    d->bit_cnt = bc;
    return 0;
}

static int dec_handle_restart(r5_sjpeg_dec_t *d) {
    /* 清空当前字节余位，等待 RSTn 标记 */
    d->bit_buf = 0u;
    d->bit_cnt = 0;
    if (d->marker_seen) {
        uint8_t m = d->marker_seen;
        d->marker_seen = 0u;
        if (m < 0xD0 || m > 0xD7) return -1;
    } else {
        int c;
        do {
            c = dec_getc(d);
            if (c < 0) return -1;
        } while (c != 0xFF);
        int m;
        do {
            m = dec_getc(d);
            if (m < 0) return -1;
        } while (m == 0xFF);
        if (m < 0xD0 || m > 0xD7) return -1;
    }
    for (uint8_t i = 0u; i < d->num_comps; ++i) d->comps[i].dc_pred = 0;
    d->next_rst = (uint8_t)((d->next_rst + 1u) & 7u);
    d->mcu_until_rst = d->restart_interval;
    return 0;
}

static inline void ycbcr_to_rgb(int32_t y, int32_t cb, int32_t cr, uint8_t *out) {
    int32_t cbd = cb - 128;
    int32_t crd = cr - 128;
    /* BT.601 JFIF 定点 Q16 */
    int32_t r = y + ((91881 * crd + 32768) >> 16);
    int32_t g = y - ((22554 * cbd + 46802 * crd + 32768) >> 16);
    int32_t b = y + ((116130 * cbd + 32768) >> 16);
    out[0] = sj_clamp_u8(r);
    out[1] = sj_clamp_u8(g);
    out[2] = sj_clamp_u8(b);
}

#if SJ_HAVE_NEON
/* NEON 向量化 4:2:2 完整 MCU 行转换：一次处理 16 像素（2 个 Y 块行 + 1 个 Cb/Cr 块行），零除法 */
static inline void ycbcr422_row16_neon(const uint8_t *y_left, const uint8_t *y_right,
                                       const uint8_t *cb8, const uint8_t *cr8,
                                       uint8_t *dst) {
    /* 将 8 个 Cb/Cr 水平 2x 复制为 16 个 (cb0,cb0,cb1,cb1,...) */
    uint8x8_t vcb = vld1_u8(cb8);
    uint8x8_t vcr = vld1_u8(cr8);
    uint8x8x2_t cb_dup = vzip_u8(vcb, vcb);
    uint8x8x2_t cr_dup = vzip_u8(vcr, vcr);

    const uint8_t *ys[2] = { y_left, y_right };
    uint8x8_t cbs[2] = { cb_dup.val[0], cb_dup.val[1] };
    uint8x8_t crs[2] = { cr_dup.val[0], cr_dup.val[1] };

    /* Q14 精确 BT.601 系数，与 Q16 误差 <= 1 LSB */
    const int16x8_t c128 = vdupq_n_s16(128);
    const int32x4_t k_r  = vdupq_n_s32(91881);
    const int32x4_t k_gb = vdupq_n_s32(22554);
    const int32x4_t k_gr = vdupq_n_s32(46802);
    const int32x4_t k_b  = vdupq_n_s32(116130);
    const int32x4_t k_rd = vdupq_n_s32(32768);

    for (int half = 0; half < 2; ++half) {
        int16x8_t vy  = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(ys[half])));
        int16x8_t cbd = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(cbs[half])), c128);
        int16x8_t crd = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(crs[half])), c128);

        int32x4_t y_lo  = vmovl_s16(vget_low_s16(vy));
        int32x4_t y_hi  = vmovl_s16(vget_high_s16(vy));
        int32x4_t cb_lo = vmovl_s16(vget_low_s16(cbd));
        int32x4_t cb_hi = vmovl_s16(vget_high_s16(cbd));
        int32x4_t cr_lo = vmovl_s16(vget_low_s16(crd));
        int32x4_t cr_hi = vmovl_s16(vget_high_s16(crd));

        int32x4_t r_lo = vaddq_s32(y_lo, vshrq_n_s32(vmlaq_s32(k_rd, cr_lo, k_r), 16));
        int32x4_t r_hi = vaddq_s32(y_hi, vshrq_n_s32(vmlaq_s32(k_rd, cr_hi, k_r), 16));
        int32x4_t g_lo = vsubq_s32(y_lo, vshrq_n_s32(vmlaq_s32(vmlaq_s32(k_rd, cb_lo, k_gb), cr_lo, k_gr), 16));
        int32x4_t g_hi = vsubq_s32(y_hi, vshrq_n_s32(vmlaq_s32(vmlaq_s32(k_rd, cb_hi, k_gb), cr_hi, k_gr), 16));
        int32x4_t b_lo = vaddq_s32(y_lo, vshrq_n_s32(vmlaq_s32(k_rd, cb_lo, k_b), 16));
        int32x4_t b_hi = vaddq_s32(y_hi, vshrq_n_s32(vmlaq_s32(k_rd, cb_hi, k_b), 16));

        uint8x8x3_t rgb;
        rgb.val[0] = vqmovun_s16(vcombine_s16(vqmovn_s32(r_lo), vqmovn_s32(r_hi)));
        rgb.val[1] = vqmovun_s16(vcombine_s16(vqmovn_s32(g_lo), vqmovn_s32(g_hi)));
        rgb.val[2] = vqmovun_s16(vcombine_s16(vqmovn_s32(b_lo), vqmovn_s32(b_hi)));
        vst3_u8(dst + half * 24, rgb);
    }
}
#endif

/* 解码下一整行 MCU 到 d->strip_rgb */
static int dec_decode_mcu_row(r5_sjpeg_dec_t *d) {
    if (d->cur_mcu_row >= d->mcu_rows) return -1;
    uint32_t mcu_w = (uint32_t)d->max_h * 8u;
    uint32_t mcu_h = (uint32_t)d->max_v * 8u;
    uint32_t out_row_base = d->dc_only_1_8
                          ? d->cur_mcu_row * (uint32_t)d->max_v
                          : d->cur_mcu_row * mcu_h;
    uint32_t strip_stride = d->out_width * 3u;

    /* 单 MCU 块临时缓存（最多 max_h*max_v <= 4 个 8x8 块/分量） */
    uint8_t blk_px[4][4][64];
    int32_t coef[64];

    for (uint32_t mx = 0u; mx < d->mcu_cols; ++mx) {
        if (d->restart_interval && d->mcu_until_rst == 0u) {
            if (dec_handle_restart(d) != 0) {
                d->err = 1;
                return -1;
            }
        }
        for (uint8_t ci = 0u; ci < d->num_comps; ++ci) {
            sj_comp_t *c = &d->comps[ci];
            uint32_t nb = (uint32_t)c->h_samp * (uint32_t)c->v_samp;
            for (uint32_t bi = 0u; bi < nb; ++bi) {
                if (dec_block(d, c, coef, d->dc_only_1_8) != 0) {
                    d->err = 1;
                    return -1;
                }
                if (d->dc_only_1_8) {
                    /* DC / 8 + 128 即该 8x8 块均值 */
                    int32_t dc_val = ((coef[0] + 4) >> 3) + 128;
                    blk_px[ci][bi][0] = sj_clamp_u8(dc_val);
                } else {
                    idct_8x8(coef, blk_px[ci][bi]);
                }
            }
        }
        if (d->restart_interval) d->mcu_until_rst--;

        if (d->dc_only_1_8) {
            /* 每个 MCU 输出 max_h x max_v 缩略图像素 */
            for (uint32_t by = 0u; by < d->max_v; ++by) {
                if (out_row_base + by >= d->out_height) continue;
                uint8_t *dst_row = d->strip_rgb + by * strip_stride;
                for (uint32_t bx = 0u; bx < d->max_h; ++bx) {
                    uint32_t ox = mx * d->max_h + bx;
                    if (ox >= d->out_width) continue;
                    if (d->num_comps == 1u) {
                        uint8_t yv = blk_px[0][by * d->comps[0].h_samp + bx][0];
                        dst_row[ox * 3u + 0u] = yv;
                        dst_row[ox * 3u + 1u] = yv;
                        dst_row[ox * 3u + 2u] = yv;
                    } else {
                        uint32_t y_bi  = (by * d->comps[0].v_samp / d->max_v) * d->comps[0].h_samp
                                       + (bx * d->comps[0].h_samp / d->max_h);
                        uint32_t cb_bi = (by * d->comps[1].v_samp / d->max_v) * d->comps[1].h_samp
                                       + (bx * d->comps[1].h_samp / d->max_h);
                        uint32_t cr_bi = (by * d->comps[2].v_samp / d->max_v) * d->comps[2].h_samp
                                       + (bx * d->comps[2].h_samp / d->max_h);
                        ycbcr_to_rgb(blk_px[0][y_bi][0], blk_px[1][cb_bi][0], blk_px[2][cr_bi][0],
                                     dst_row + ox * 3u);
                    }
                }
            }
        } else {
            /* 全分辨率合成：支持 4:4:4 / 4:2:2 / 4:2:0 / 灰度 */
            uint32_t x0 = mx * mcu_w;
            uint32_t x_lim = (x0 + mcu_w <= d->width) ? mcu_w : (d->width - x0);
            uint32_t y_lim = (out_row_base + mcu_h <= d->height) ? mcu_h : (d->height - out_row_base);

            if (d->num_comps == 1u) {
                for (uint32_t py = 0u; py < y_lim; ++py) {
                    uint8_t *dst = d->strip_rgb + py * strip_stride + x0 * 3u;
                    const uint8_t *yb = blk_px[0][(py >> 3) * d->comps[0].h_samp] + (py & 7u) * 8u;
                    for (uint32_t px = 0u; px < x_lim; ++px) {
                        uint8_t yv = yb[(px & 7u) + ((px >> 3) * 64u)];
                        dst[px * 3u + 0u] = yv;
                        dst[px * 3u + 1u] = yv;
                        dst[px * 3u + 2u] = yv;
                    }
                }
            } else {
                uint8_t h0 = d->comps[0].h_samp, v0 = d->comps[0].v_samp;
                uint8_t h1 = d->comps[1].h_samp, v1 = d->comps[1].v_samp;
                uint8_t h2 = d->comps[2].h_samp, v2 = d->comps[2].v_samp;

                if (h0 == 2u && v0 == 1u && h1 == 1u && v1 == 1u && h2 == 1u && v2 == 1u) {
                    /* Sony 机身标准 4:2:2 零除法快速路径（含 ARM64 NEON 向量化） */
                    if (__builtin_expect(x_lim == 16u && y_lim == 8u, 1)) {
                        for (uint32_t py = 0u; py < 8u; ++py) {
                            uint8_t *dst = d->strip_rgb + py * strip_stride + x0 * 3u;
                            const uint8_t *yl = blk_px[0][0] + py * 8u;
                            const uint8_t *yr = blk_px[0][1] + py * 8u;
                            const uint8_t *cb = blk_px[1][0] + py * 8u;
                            const uint8_t *cr = blk_px[2][0] + py * 8u;
#if SJ_HAVE_NEON
                            ycbcr422_row16_neon(yl, yr, cb, cr, dst);
#else
                            for (uint32_t j = 0u; j < 4u; ++j) {
                                int32_t cbv = cb[j], crv = cr[j];
                                ycbcr_to_rgb(yl[j * 2u],      cbv, crv, dst + (j * 2u) * 3u);
                                ycbcr_to_rgb(yl[j * 2u + 1u], cbv, crv, dst + (j * 2u + 1u) * 3u);
                            }
                            for (uint32_t j = 0u; j < 4u; ++j) {
                                int32_t cbv = cb[4u + j], crv = cr[4u + j];
                                ycbcr_to_rgb(yr[j * 2u],      cbv, crv, dst + (8u + j * 2u) * 3u);
                                ycbcr_to_rgb(yr[j * 2u + 1u], cbv, crv, dst + (8u + j * 2u + 1u) * 3u);
                            }
#endif
                        }
                    } else {
                        for (uint32_t py = 0u; py < y_lim; ++py) {
                            uint8_t *dst = d->strip_rgb + py * strip_stride + x0 * 3u;
                            const uint8_t *yl = blk_px[0][0] + py * 8u;
                            const uint8_t *yr = blk_px[0][1] + py * 8u;
                            const uint8_t *cb = blk_px[1][0] + py * 8u;
                            const uint8_t *cr = blk_px[2][0] + py * 8u;
                            for (uint32_t px = 0u; px < x_lim; ++px) {
                                uint8_t yv = (px < 8u) ? yl[px] : yr[px - 8u];
                                ycbcr_to_rgb(yv, cb[px >> 1], cr[px >> 1], dst + px * 3u);
                            }
                        }
                    }
                } else if (h0 == 2u && v0 == 2u && h1 == 1u && v1 == 1u && h2 == 1u && v2 == 1u) {
                    /* 标准 4:2:0 零除法快速路径 */
                    for (uint32_t py = 0u; py < y_lim; ++py) {
                        uint8_t *dst = d->strip_rgb + py * strip_stride + x0 * 3u;
                        uint32_t yb_row = (py >> 3) * 2u;
                        const uint8_t *yl = blk_px[0][yb_row]     + (py & 7u) * 8u;
                        const uint8_t *yr = blk_px[0][yb_row + 1] + (py & 7u) * 8u;
                        const uint8_t *cb = blk_px[1][0] + (py >> 1) * 8u;
                        const uint8_t *cr = blk_px[2][0] + (py >> 1) * 8u;
#if SJ_HAVE_NEON
                        if (__builtin_expect(x_lim == 16u, 1)) {
                            ycbcr422_row16_neon(yl, yr, cb, cr, dst);
                            continue;
                        }
#endif
                        for (uint32_t px = 0u; px < x_lim; ++px) {
                            uint8_t yv = (px < 8u) ? yl[px] : yr[px - 8u];
                            ycbcr_to_rgb(yv, cb[px >> 1], cr[px >> 1], dst + px * 3u);
                        }
                    }
                } else if (h0 == 1u && v0 == 1u && h1 == 1u && v1 == 1u && h2 == 1u && v2 == 1u) {
                    /* 4:4:4 零除法快速路径 */
                    for (uint32_t py = 0u; py < y_lim; ++py) {
                        uint8_t *dst = d->strip_rgb + py * strip_stride + x0 * 3u;
                        const uint8_t *yy = blk_px[0][0] + py * 8u;
                        const uint8_t *cb = blk_px[1][0] + py * 8u;
                        const uint8_t *cr = blk_px[2][0] + py * 8u;
                        for (uint32_t px = 0u; px < x_lim; ++px) {
                            ycbcr_to_rgb(yy[px], cb[px], cr[px], dst + px * 3u);
                        }
                    }
                } else {
                    for (uint32_t py = 0u; py < y_lim; ++py) {
                        uint8_t *dst = d->strip_rgb + py * strip_stride + x0 * 3u;
                        uint32_t cy1 = (py * v1) / d->max_v;
                        uint32_t cy2 = (py * v2) / d->max_v;
                        uint32_t y_by = (py * v0) / d->max_v;
                        uint32_t y_blk_row = (y_by >> 3) * h0;
                        uint32_t cb_blk_row = (cy1 >> 3) * h1;
                        uint32_t cr_blk_row = (cy2 >> 3) * h2;
                        uint32_t y_in = (y_by & 7u) * 8u;
                        uint32_t cb_in = (cy1 & 7u) * 8u;
                        uint32_t cr_in = (cy2 & 7u) * 8u;

                        for (uint32_t px = 0u; px < x_lim; ++px) {
                            uint32_t yx  = (px * h0) / d->max_h;
                            uint32_t cx1 = (px * h1) / d->max_h;
                            uint32_t cx2 = (px * h2) / d->max_h;
                            uint8_t yv  = blk_px[0][y_blk_row + (yx >> 3)][y_in + (yx & 7u)];
                            uint8_t cbv = blk_px[1][cb_blk_row + (cx1 >> 3)][cb_in + (cx1 & 7u)];
                            uint8_t crv = blk_px[2][cr_blk_row + (cx2 >> 3)][cr_in + (cx2 & 7u)];
                            ycbcr_to_rgb(yv, cbv, crv, dst + px * 3u);
                        }
                    }
                }
            }
        }
    }

    d->cur_mcu_row++;
    d->strip_row_idx = 0u;
    uint32_t rem = d->out_height - d->rows_emitted;
    d->strip_rows_valid = (rem < d->strip_h) ? rem : d->strip_h;
    return 0;
}

static int dec_parse_headers(r5_sjpeg_dec_t *d, r5_sjpeg_meta_t *meta_out) {
    /* 验证 SOI 0xFF 0xD8 */
    if (dec_getc(d) != 0xFF || dec_getc(d) != 0xD8) return -1;

    int seen_sof = 0;
    while (1) {
        int c = dec_getc(d);
        if (c < 0) return -1;
        while (c != 0xFF) {
            c = dec_getc(d);
            if (c < 0) return -1;
        }
        int marker;
        do {
            marker = dec_getc(d);
            if (marker < 0) return -1;
        } while (marker == 0xFF);

        if (marker == 0xD9) return -1; /* 未见 SOS 就到 EOI */
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;

        int seg_len = dec_read_be16(d);
        if (seg_len < 2) return -1;
        uint32_t payload_len = (uint32_t)(seg_len - 2);

        if (marker == 0xDB) {
            /* DQT */
            uint32_t left = payload_len;
            while (left > 0u) {
                int pq_tq = dec_getc(d);
                if (pq_tq < 0) return -1;
                left--;
                int prec = (pq_tq >> 4) & 0x0F;
                int tq   = pq_tq & 0x0F;
                if (tq > 3 || (prec != 0 && prec != 1)) return -1;
                uint32_t need = prec ? 128u : 64u;
                if (left < need) return -1;
                for (int i = 0; i < 64; ++i) {
                    int qv = prec ? dec_read_be16(d) : dec_getc(d);
                    if (qv <= 0) return -1;
                    d->qt[tq][k_unzigzag[i]] = (uint16_t)qv;
                }
                d->qt_valid[tq] = 1u;
                left -= need;
            }
        } else if (marker == 0xC4) {
            /* DHT */
            uint32_t left = payload_len;
            while (left > 0u) {
                int tc_th = dec_getc(d);
                if (tc_th < 0) return -1;
                left--;
                int tc = (tc_th >> 4) & 0x0F; /* 0=DC, 1=AC */
                int th = tc_th & 0x0F;
                if (tc > 1 || th > 3 || left < 16u) return -1;
                uint8_t bits[16];
                if (dec_read_exact(d, bits, 16u) != 0) return -1;
                left -= 16u;
                int total = 0;
                for (int i = 0; i < 16; ++i) total += bits[i];
                if (total > 256 || left < (uint32_t)total) return -1;
                uint8_t vals[256];
                if (total > 0 && dec_read_exact(d, vals, (size_t)total) != 0) return -1;
                left -= (uint32_t)total;
                sj_huff_dec_t *dst_h = (tc == 0) ? &d->huff_dc[th] : &d->huff_ac[th];
                if (build_huff_dec(dst_h, bits, vals, total) != 0) return -1;
            }
        } else if (marker == 0xDD) {
            /* DRI */
            if (payload_len != 2u) return -1;
            int ri = dec_read_be16(d);
            if (ri < 0) return -1;
            d->restart_interval = (uint16_t)ri;
            d->mcu_until_rst = (uint32_t)ri;
        } else if (marker == 0xC0 || marker == 0xC1) {
            /* SOF0 (Baseline) / SOF1 (Extended Sequential) */
            if (payload_len < 6u) return -1;
            int prec = dec_getc(d);
            int h = dec_read_be16(d);
            int w = dec_read_be16(d);
            int nf = dec_getc(d);
            if (prec != 8 || w <= 0 || h <= 0 || (nf != 1 && nf != 3)) return -1;
            if (payload_len != (uint32_t)(6 + nf * 3)) return -1;
            d->width = (uint32_t)w;
            d->height = (uint32_t)h;
            d->num_comps = (uint8_t)nf;
            d->max_h = 1u;
            d->max_v = 1u;
            for (int i = 0; i < nf; ++i) {
                int cid = dec_getc(d);
                int hv  = dec_getc(d);
                int qid = dec_getc(d);
                if (cid < 0 || hv < 0 || qid < 0 || qid > 3) return -1;
                uint8_t hs = (uint8_t)((hv >> 4) & 0x0F);
                uint8_t vs = (uint8_t)(hv & 0x0F);
                if (hs == 0u || hs > 2u || vs == 0u || vs > 2u) return -1;
                d->comps[i].id = (uint8_t)cid;
                d->comps[i].h_samp = hs;
                d->comps[i].v_samp = vs;
                d->comps[i].qt_id = (uint8_t)qid;
                if (hs > d->max_h) d->max_h = hs;
                if (vs > d->max_v) d->max_v = vs;
            }
            seen_sof = 1;
        } else if (marker == 0xDA) {
            /* SOS：进入熵编码扫描区 */
            if (!seen_sof || payload_len < 4u) return -1;
            int ns = dec_getc(d);
            if (ns != (int)d->num_comps || payload_len != (uint32_t)(4 + ns * 2)) return -1;
            for (int i = 0; i < ns; ++i) {
                int cs = dec_getc(d);
                int td_ta = dec_getc(d);
                if (cs < 0 || td_ta < 0) return -1;
                int found = -1;
                for (int j = 0; j < ns; ++j) {
                    if (d->comps[j].id == (uint8_t)cs) { found = j; break; }
                }
                if (found < 0) return -1;
                uint8_t td = (uint8_t)((td_ta >> 4) & 0x0F);
                uint8_t ta = (uint8_t)(td_ta & 0x0F);
                if (td > 3u || ta > 3u) return -1;
                d->comps[found].dc_tbl = td;
                d->comps[found].ac_tbl = ta;
            }
            int ss = dec_getc(d);
            int se = dec_getc(d);
            int ah_al = dec_getc(d);
            if (ss != 0 || se != 63 || ah_al != 0) return -1;
            break;
        } else if (meta_out && (marker == 0xE1 || marker == 0xE2 || marker == 0xED)) {
            /* 捕获 APP1 (EXIF) / APP2 (ICC) / APP13 (IPTC) */
            if (payload_len <= R5_SJPEG_MAX_META_BYTES) {
                uint8_t *tmp = (uint8_t *)SJ_MALLOC(payload_len);
                if (tmp) {
                    if (dec_read_exact(d, tmp, payload_len) != 0) {
                        SJ_FREE(tmp);
                        return -1;
                    }
                    meta_append_seg(meta_out, (uint8_t)marker, tmp, payload_len);
                    SJ_FREE(tmp);
                } else {
                    if (dec_read_exact(d, NULL, payload_len) != 0) return -1;
                }
            } else {
                if (dec_read_exact(d, NULL, payload_len) != 0) return -1;
            }
        } else {
            /* 跳过其他 APP/COM 等段 */
            if (dec_read_exact(d, NULL, payload_len) != 0) return -1;
        }
    }

    /* 校验所需的 Q 表与 H 表均已加载 */
    for (uint8_t i = 0u; i < d->num_comps; ++i) {
        if (!d->qt_valid[d->comps[i].qt_id]) return -1;
        if (!d->huff_dc[d->comps[i].dc_tbl].valid || !d->huff_ac[d->comps[i].ac_tbl].valid) return -1;
    }

    uint32_t mcu_w = (uint32_t)d->max_h * 8u;
    uint32_t mcu_h = (uint32_t)d->max_v * 8u;
    d->mcu_cols = (d->width + mcu_w - 1u) / mcu_w;
    d->mcu_rows = (d->height + mcu_h - 1u) / mcu_h;

    if (d->dc_only_1_8) {
        d->out_width  = (d->width + 7u) / 8u;
        d->out_height = (d->height + 7u) / 8u;
        d->strip_h    = (uint32_t)d->max_v;
    } else {
        d->out_width  = d->width;
        d->out_height = d->height;
        d->strip_h    = mcu_h;
    }

    d->strip_rgb = (uint8_t *)SJ_MALLOC((size_t)d->out_width * 3u * d->strip_h);
    if (!d->strip_rgb) return -1;
    return 0;
}

r5_sjpeg_dec_t *r5_sjpeg_dec_open(r5_sjpeg_read_fn read_cb,
                                  void *io_ctx,
                                  r5_sjpeg_meta_t *meta_out,
                                  int dc_only_1_8) {
    if (!read_cb) return NULL;
    r5_sjpeg_dec_t *d = (r5_sjpeg_dec_t *)SJ_CALLOC(1u, sizeof(r5_sjpeg_dec_t));
    if (!d) return NULL;
    d->read_cb = read_cb;
    d->io_ctx = io_ctx;
    d->dc_only_1_8 = dc_only_1_8 ? 1 : 0;
    if (dec_parse_headers(d, meta_out) != 0) {
        r5_sjpeg_dec_close(d);
        return NULL;
    }
    return d;
}

void r5_sjpeg_dec_get_info(const r5_sjpeg_dec_t *dec, uint32_t *out_w, uint32_t *out_h) {
    if (!dec) return;
    if (out_w) *out_w = dec->out_width;
    if (out_h) *out_h = dec->out_height;
}

int r5_sjpeg_dec_read_row(r5_sjpeg_dec_t *d, uint8_t *rgb_row) {
    if (!d || !rgb_row || d->err || d->rows_emitted >= d->out_height) return -1;
    if (d->strip_row_idx >= d->strip_rows_valid) {
        if (dec_decode_mcu_row(d) != 0) return -1;
    }
    SJ_MEMCPY(rgb_row, d->strip_rgb + (size_t)d->strip_row_idx * d->out_width * 3u,
              (size_t)d->out_width * 3u);
    d->strip_row_idx++;
    d->rows_emitted++;
    return 0;
}

void r5_sjpeg_dec_close(r5_sjpeg_dec_t *d) {
    if (!d) return;
    SJ_FREE(d->strip_rgb);
    SJ_FREE(d);
}

/* ============================================================================
 * 流式 Baseline JPEG 编码器（4:2:2 高质量采样，单 MCU 行 = 8 行 RGB 滑动缓存）
 * ============================================================================ */

#define SJ_OUTBUF_SIZE 65536u

typedef struct {
    uint16_t code[256];
    uint8_t  len[256];
} sj_huff_enc_t;

struct r5_sjpeg_enc {
    r5_sjpeg_write_fn write_cb;
    void             *io_ctx;
    uint32_t          width;
    uint32_t          height;
    uint32_t          rows_written;
    int               err;

    uint8_t           outbuf[SJ_OUTBUF_SIZE];
    size_t            out_pos;
    uint64_t          bit_buf;
    int               bit_cnt;

    uint8_t           qt_y[64];     /* 自然顺序 */
    uint8_t           qt_c[64];
    uint32_t          qt_y_inv[64]; /* 预计算 Q24 倒数：消除编码量化全部整数除法 */
    uint32_t          qt_c_inv[64];
    sj_huff_enc_t     huff_dc_y;
    sj_huff_enc_t     huff_ac_y;
    sj_huff_enc_t     huff_dc_c;
    sj_huff_enc_t     huff_ac_c;
    int32_t           dc_pred[3];

    /* 8 行 RGB 缓存（4:2:2 MCU 高度 = 8，宽度 = 16） */
    uint8_t          *strip_rgb;
    uint32_t          strip_fill;
};

static int enc_flush_out(r5_sjpeg_enc_t *e) {
    if (e->out_pos == 0u) return 0;
    if (e->write_cb(e->io_ctx, e->outbuf, e->out_pos) != 0) {
        e->err = 1;
        return -1;
    }
    e->out_pos = 0u;
    return 0;
}

static inline int enc_put_byte(r5_sjpeg_enc_t *e, uint8_t b) {
    if (e->err) return -1;
    e->outbuf[e->out_pos++] = b;
    if (e->out_pos >= SJ_OUTBUF_SIZE) return enc_flush_out(e);
    return 0;
}

static int enc_put_bytes(r5_sjpeg_enc_t *e, const uint8_t *p, size_t n) {
    for (size_t i = 0u; i < n; ++i) {
        if (enc_put_byte(e, p[i]) != 0) return -1;
    }
    return 0;
}

static int enc_put_be16(r5_sjpeg_enc_t *e, uint16_t v) {
    if (enc_put_byte(e, (uint8_t)(v >> 8)) != 0) return -1;
    return enc_put_byte(e, (uint8_t)(v & 0xFFu));
}

static inline void enc_put_bits(r5_sjpeg_enc_t *e, uint32_t bits, int n) {
    if (__builtin_expect(n <= 0 || e->err, 0)) return;
    uint64_t bb = (e->bit_buf << n) | ((uint64_t)bits & ((1ULL << n) - 1ULL));
    int bc = e->bit_cnt + n;
    /* 当输出缓冲剩余 >= 16 字节时走内联快路径，减少条件判断与成员访存 */
    if (__builtin_expect(e->out_pos + 16u <= SJ_OUTBUF_SIZE, 1)) {
        uint8_t *ob = e->outbuf;
        size_t op = e->out_pos;
        while (bc >= 8) {
            bc -= 8;
            uint8_t b = (uint8_t)((bb >> bc) & 0xFFu);
            ob[op++] = b;
            if (__builtin_expect(b == 0xFFu, 0)) {
                ob[op++] = 0x00u;
            }
        }
        e->out_pos = op;
        e->bit_buf = bb;
        e->bit_cnt = bc;
        return;
    }
    e->bit_buf = bb;
    e->bit_cnt = bc;
    while (e->bit_cnt >= 8) {
        e->bit_cnt -= 8;
        uint8_t b = (uint8_t)((e->bit_buf >> e->bit_cnt) & 0xFFu);
        if (enc_put_byte(e, b) != 0) return;
        if (b == 0xFFu) {
            if (enc_put_byte(e, 0x00u) != 0) return;
        }
    }
}

static void build_huff_enc(sj_huff_enc_t *h, const uint8_t bits[16], const uint8_t *vals) {
    SJ_MEMSET(h, 0, sizeof(*h));
    uint16_t code = 0u;
    int idx = 0;
    for (int len = 1; len <= 16; ++len) {
        int count = bits[len - 1];
        for (int k = 0; k < count; ++k) {
            uint8_t sym = vals[idx++];
            h->code[sym] = code++;
            h->len[sym] = (uint8_t)len;
        }
        code <<= 1;
    }
}

static void scale_quant_table(uint8_t dst[64], const uint8_t base[64], int quality) {
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = (quality < 50) ? (5000 / quality) : (200 - quality * 2);
    for (int i = 0; i < 64; ++i) {
        int v = (base[i] * scale + 50) / 100;
        if (v < 1) v = 1;
        if (v > 255) v = 255;
        dst[i] = (uint8_t)v;
    }
}

static int enc_write_dht(r5_sjpeg_enc_t *e, uint8_t tc_th, const uint8_t bits[16], const uint8_t *vals, int nvals) {
    if (enc_put_byte(e, 0xFFu) || enc_put_byte(e, 0xC4u)) return -1;
    if (enc_put_be16(e, (uint16_t)(2 + 1 + 16 + nvals))) return -1;
    if (enc_put_byte(e, tc_th)) return -1;
    if (enc_put_bytes(e, bits, 16u)) return -1;
    return enc_put_bytes(e, vals, (size_t)nvals);
}

static int enc_write_dqt(r5_sjpeg_enc_t *e, uint8_t tq, const uint8_t qt_nat[64]) {
    if (enc_put_byte(e, 0xFFu) || enc_put_byte(e, 0xDBu)) return -1;
    if (enc_put_be16(e, 67u)) return -1;
    if (enc_put_byte(e, tq)) return -1;
    for (int i = 0; i < 64; ++i) {
        if (enc_put_byte(e, qt_nat[k_unzigzag[i]])) return -1;
    }
    return 0;
}

static inline int bit_size_signed(int32_t v) {
    uint32_t a = (uint32_t)(v < 0 ? -v : v);
    if (a == 0u) return 0;
    return 32 - __builtin_clz(a);
}

static void enc_encode_block(r5_sjpeg_enc_t *e,
                             const int16_t in[64],
                             const uint8_t qt[64],
                             const uint32_t qt_inv[64],
                             const sj_huff_enc_t *hdc,
                             const sj_huff_enc_t *hac,
                             int32_t *dc_pred) {
    int32_t dct[64];
    fdct_8x8(in, dct);

    /* 预计算 Q24 倒数零除法精确量化（已穷举验证 q in [1..255], |c| <= 32768 零误差） */
    int32_t qcoef[64];
    for (int i = 0; i < 64; ++i) {
        int32_t c = dct[i];
        uint32_t q = (uint32_t)qt[i];
        uint32_t inv = qt_inv[i];
        if (c >= 0) {
            qcoef[i] = (int32_t)(((uint64_t)((uint32_t)c + (q >> 1)) * (uint64_t)inv) >> 24);
        } else {
            qcoef[i] = -(int32_t)(((uint64_t)((uint32_t)(-c) + (q >> 1)) * (uint64_t)inv) >> 24);
        }
    }

    /* 将位缓冲与输出指针缓存进寄存器，整块 8x8 编码零结构体访存 */
    if (__builtin_expect(e->out_pos + 256u > SJ_OUTBUF_SIZE, 0)) {
        if (enc_flush_out(e) != 0) return;
    }
    uint64_t bb = e->bit_buf;
    int bc = e->bit_cnt;
    uint8_t *ob = e->outbuf;
    size_t op = e->out_pos;

#define SJ_EMIT_BITS(val, nbits) do { \
        int _n = (nbits); \
        bb = (bb << _n) | (uint64_t)(val); \
        bc += _n; \
        while (bc >= 8) { \
            bc -= 8; \
            uint8_t _b = (uint8_t)((bb >> bc) & 0xFFu); \
            ob[op++] = _b; \
            if (__builtin_expect(_b == 0xFFu, 0)) ob[op++] = 0x00u; \
        } \
    } while (0)

    /* DC 差分编码（严格钳位至 Annex K 霍夫曼表上限 ±2047，同步累加预测器防码流漂移） */
    int32_t diff = qcoef[0] - *dc_pred;
    if (diff > 2047) diff = 2047;
    else if (diff < -2047) diff = -2047;
    *dc_pred += diff;
    int sz = bit_size_signed(diff);
    if (sz == 0) {
        SJ_EMIT_BITS(hdc->code[0], hdc->len[0]);
    } else {
        uint32_t bits = (diff >= 0) ? (uint32_t)diff : (uint32_t)(diff + ((1 << sz) - 1));
        uint32_t comb = ((uint32_t)hdc->code[sz] << sz) | bits;
        SJ_EMIT_BITS(comb, hdc->len[sz] + sz);
    }

    /* AC 游程编码（合并霍夫曼码字与附加位为单次移位） */
    int zero_run = 0;
    uint32_t zrl_code = hac->code[0xF0];
    int zrl_len = hac->len[0xF0];
    for (int k = 1; k < 64; ++k) {
        int32_t ac = qcoef[k_unzigzag[k]];
        if (ac == 0) {
            zero_run++;
            continue;
        }
        while (zero_run >= 16) {
            SJ_EMIT_BITS(zrl_code, zrl_len);
            zero_run -= 16;
        }
        if (ac > 1023) ac = 1023;
        else if (ac < -1023) ac = -1023;
        int asz = bit_size_signed(ac);
        uint8_t sym = (uint8_t)((zero_run << 4) | asz);
        uint32_t bits = (ac >= 0) ? (uint32_t)ac : (uint32_t)(ac + ((1 << asz) - 1));
        uint32_t comb = ((uint32_t)hac->code[sym] << asz) | bits;
        SJ_EMIT_BITS(comb, hac->len[sym] + asz);
        zero_run = 0;
    }
    if (zero_run > 0) {
        SJ_EMIT_BITS(hac->code[0x00], hac->len[0x00]); /* EOB */
    }
#undef SJ_EMIT_BITS

    e->bit_buf = bb;
    e->bit_cnt = bc;
    e->out_pos = op;
}

#if SJ_HAVE_NEON
/* NEON 向量化 16 像素 RGB24 -> 4:2:2 (y0[8], y1[8], cb[8], cr[8])（减 128 中心化） */
static inline void rgb24_to_ycbcr422_row16_neon(const uint8_t *row_rgb,
                                                int16_t *y0_dst, int16_t *y1_dst,
                                                int16_t *cb_dst, int16_t *cr_dst) {
    /* 分别读取左 8 像素与右 8 像素，拆分为 R/G/B 三通道 */
    uint8x16x3_t rgb = vld3q_u8(row_rgb);
    uint16x8_t r_l = vmovl_u8(vget_low_u8(rgb.val[0]));
    uint16x8_t g_l = vmovl_u8(vget_low_u8(rgb.val[1]));
    uint16x8_t b_l = vmovl_u8(vget_low_u8(rgb.val[2]));
    uint16x8_t r_r = vmovl_u8(vget_high_u8(rgb.val[0]));
    uint16x8_t g_r = vmovl_u8(vget_high_u8(rgb.val[1]));
    uint16x8_t b_r = vmovl_u8(vget_high_u8(rgb.val[2]));

    /* Q16 亮度系数: 19595*R + 38470*G + 7471*B + 32768 >> 16 - 128 */
    const uint32x4_t kr = vdupq_n_u32(19595u);
    const uint32x4_t kg = vdupq_n_u32(38470u);
    const uint32x4_t kb = vdupq_n_u32(7471u);
    const uint32x4_t k32k = vdupq_n_u32(32768u);
    const int16x8_t c128 = vdupq_n_s16(128);

    uint32x4_t y_ll = vshrq_n_u32(vmlaq_u32(vmlaq_u32(vmlaq_u32(k32k, vmovl_u16(vget_low_u16(r_l)), kr),
                                                      vmovl_u16(vget_low_u16(g_l)), kg),
                                            vmovl_u16(vget_low_u16(b_l)), kb), 16);
    uint32x4_t y_lh = vshrq_n_u32(vmlaq_u32(vmlaq_u32(vmlaq_u32(k32k, vmovl_u16(vget_high_u16(r_l)), kr),
                                                      vmovl_u16(vget_high_u16(g_l)), kg),
                                            vmovl_u16(vget_high_u16(b_l)), kb), 16);
    uint32x4_t y_rl = vshrq_n_u32(vmlaq_u32(vmlaq_u32(vmlaq_u32(k32k, vmovl_u16(vget_low_u16(r_r)), kr),
                                                      vmovl_u16(vget_low_u16(g_r)), kg),
                                            vmovl_u16(vget_low_u16(b_r)), kb), 16);
    uint32x4_t y_rh = vshrq_n_u32(vmlaq_u32(vmlaq_u32(vmlaq_u32(k32k, vmovl_u16(vget_high_u16(r_r)), kr),
                                                      vmovl_u16(vget_high_u16(g_r)), kg),
                                            vmovl_u16(vget_high_u16(b_r)), kb), 16);
    vst1q_s16(y0_dst, vsubq_s16(vreinterpretq_s16_u16(vcombine_u16(vmovn_u32(y_ll), vmovn_u32(y_lh))), c128));
    vst1q_s16(y1_dst, vsubq_s16(vreinterpretq_s16_u16(vcombine_u16(vmovn_u32(y_rl), vmovn_u32(y_rh))), c128));

    /* 4:2:2 水平相邻两像素均值：(p0 + p1 + 1) >> 1，vpaddlq_u8 + vrshrq_n_u16 */
    uint16x8_t rm = vrshrq_n_u16(vpaddlq_u8(rgb.val[0]), 1);
    uint16x8_t gm = vrshrq_n_u16(vpaddlq_u8(rgb.val[1]), 1);
    uint16x8_t bm = vrshrq_n_u16(vpaddlq_u8(rgb.val[2]), 1);

    int32x4_t rml = vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(rm)));
    int32x4_t rmh = vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(rm)));
    int32x4_t gml = vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(gm)));
    int32x4_t gmh = vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(gm)));
    int32x4_t bml = vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(bm)));
    int32x4_t bmh = vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(bm)));

    const int32x4_t k32s = vdupq_n_s32(32768);
    int32x4_t cbl = vshrq_n_s32(vmlaq_s32(vmlaq_s32(vmlaq_s32(k32s, rml, vdupq_n_s32(-11059)),
                                                    gml, vdupq_n_s32(-21709)),
                                          bml, k32s), 16);
    int32x4_t cbh = vshrq_n_s32(vmlaq_s32(vmlaq_s32(vmlaq_s32(k32s, rmh, vdupq_n_s32(-11059)),
                                                    gmh, vdupq_n_s32(-21709)),
                                          bmh, k32s), 16);
    int32x4_t crl = vshrq_n_s32(vmlaq_s32(vmlaq_s32(vmlaq_s32(k32s, rml, k32s),
                                                    gml, vdupq_n_s32(-27439)),
                                          bml, vdupq_n_s32(-5329)), 16);
    int32x4_t crh = vshrq_n_s32(vmlaq_s32(vmlaq_s32(vmlaq_s32(k32s, rmh, k32s),
                                                    gmh, vdupq_n_s32(-27439)),
                                          bmh, vdupq_n_s32(-5329)), 16);
    vst1q_s16(cb_dst, vcombine_s16(vmovn_s32(cbl), vmovn_s32(cbh)));
    vst1q_s16(cr_dst, vcombine_s16(vmovn_s32(crl), vmovn_s32(crh)));
}
#endif

static int enc_flush_mcu_strip_buf(r5_sjpeg_enc_t *e, uint8_t *strip_buf, uint32_t fill_rows) {
    if (fill_rows == 0u) return 0;
    uint32_t stride = e->width * 3u;
    /* 若末尾不足 8 行，复制最后一行填充 */
    for (uint32_t r = fill_rows; r < 8u; ++r) {
        SJ_MEMCPY(strip_buf + (size_t)r * stride,
                  strip_buf + (size_t)(fill_rows - 1u) * stride,
                  stride);
    }

    /* 4:2:2 MCU：宽 16，高 8 -> 2 个 Y 块 + 1 个 Cb 块 + 1 个 Cr 块 */
    int16_t y0[64], y1[64], cb[64], cr[64];
    for (uint32_t x0 = 0u; x0 < e->width; x0 += 16u) {
        if (__builtin_expect(x0 + 16u <= e->width, 1)) {
            for (uint32_t r = 0u; r < 8u; ++r) {
                const uint8_t *row = strip_buf + (size_t)r * stride + x0 * 3u;
#if SJ_HAVE_NEON
                rgb24_to_ycbcr422_row16_neon(row, y0 + r * 8u, y1 + r * 8u, cb + r * 8u, cr + r * 8u);
#else
                for (uint32_t j = 0u; j < 4u; ++j) {
                    const uint8_t *p0 = row + (j * 2u) * 3u;
                    const uint8_t *p1 = p0 + 3u;
                    int32_t r0 = p0[0], g0 = p0[1], b0 = p0[2];
                    int32_t r1 = p1[0], g1 = p1[1], b1 = p1[2];
                    y0[r * 8u + j * 2u]      = (int16_t)(((19595 * r0 + 38470 * g0 + 7471 * b0 + 32768) >> 16) - 128);
                    y0[r * 8u + j * 2u + 1u] = (int16_t)(((19595 * r1 + 38470 * g1 + 7471 * b1 + 32768) >> 16) - 128);
                    int32_t rm = (r0 + r1 + 1) >> 1;
                    int32_t gm = (g0 + g1 + 1) >> 1;
                    int32_t bm = (b0 + b1 + 1) >> 1;
                    cb[r * 8u + j] = (int16_t)((-11059 * rm - 21709 * gm + 32768 * bm + 32768) >> 16);
                    cr[r * 8u + j] = (int16_t)(( 32768 * rm - 27439 * gm -  5329 * bm + 32768) >> 16);
                }
                for (uint32_t j = 0u; j < 4u; ++j) {
                    const uint8_t *p0 = row + (8u + j * 2u) * 3u;
                    const uint8_t *p1 = p0 + 3u;
                    int32_t r0 = p0[0], g0 = p0[1], b0 = p0[2];
                    int32_t r1 = p1[0], g1 = p1[1], b1 = p1[2];
                    y1[r * 8u + j * 2u]      = (int16_t)(((19595 * r0 + 38470 * g0 + 7471 * b0 + 32768) >> 16) - 128);
                    y1[r * 8u + j * 2u + 1u] = (int16_t)(((19595 * r1 + 38470 * g1 + 7471 * b1 + 32768) >> 16) - 128);
                    int32_t rm = (r0 + r1 + 1) >> 1;
                    int32_t gm = (g0 + g1 + 1) >> 1;
                    int32_t bm = (b0 + b1 + 1) >> 1;
                    cb[r * 8u + 4u + j] = (int16_t)((-11059 * rm - 21709 * gm + 32768 * bm + 32768) >> 16);
                    cr[r * 8u + 4u + j] = (int16_t)(( 32768 * rm - 27439 * gm -  5329 * bm + 32768) >> 16);
                }
#endif
            }
        } else {
            for (uint32_t r = 0u; r < 8u; ++r) {
                const uint8_t *row = strip_buf + (size_t)r * stride;
                for (uint32_t j = 0u; j < 8u; ++j) {
                    uint32_t px0 = x0 + j * 2u;
                    uint32_t px1 = px0 + 1u;
                    if (px0 >= e->width) px0 = e->width - 1u;
                    if (px1 >= e->width) px1 = e->width - 1u;
                    const uint8_t *p0 = row + px0 * 3u;
                    const uint8_t *p1 = row + px1 * 3u;

                    int32_t r0 = p0[0], g0 = p0[1], b0 = p0[2];
                    int32_t r1 = p1[0], g1 = p1[1], b1 = p1[2];
                    int32_t l0 = ((19595 * r0 + 38470 * g0 + 7471 * b0 + 32768) >> 16) - 128;
                    int32_t l1 = ((19595 * r1 + 38470 * g1 + 7471 * b1 + 32768) >> 16) - 128;

                    int32_t rm = (r0 + r1 + 1) >> 1;
                    int32_t gm = (g0 + g1 + 1) >> 1;
                    int32_t bm = (b0 + b1 + 1) >> 1;
                    int32_t cbv = ((-11059 * rm - 21709 * gm + 32768 * bm + 32768) >> 16);
                    int32_t crv = (( 32768 * rm - 27439 * gm -  5329 * bm + 32768) >> 16);

                    uint32_t c0 = j * 2u;
                    uint32_t c1 = c0 + 1u;
                    if (c0 < 8u) {
                        y0[r * 8u + c0] = (int16_t)l0;
                        y0[r * 8u + c1] = (int16_t)l1;
                    } else {
                        y1[r * 8u + (c0 - 8u)] = (int16_t)l0;
                        y1[r * 8u + (c1 - 8u)] = (int16_t)l1;
                    }
                    cb[r * 8u + j] = (int16_t)cbv;
                    cr[r * 8u + j] = (int16_t)crv;
                }
            }
        }
        enc_encode_block(e, y0, e->qt_y, e->qt_y_inv, &e->huff_dc_y, &e->huff_ac_y, &e->dc_pred[0]);
        enc_encode_block(e, y1, e->qt_y, e->qt_y_inv, &e->huff_dc_y, &e->huff_ac_y, &e->dc_pred[0]);
        enc_encode_block(e, cb, e->qt_c, e->qt_c_inv, &e->huff_dc_c, &e->huff_ac_c, &e->dc_pred[1]);
        enc_encode_block(e, cr, e->qt_c, e->qt_c_inv, &e->huff_dc_c, &e->huff_ac_c, &e->dc_pred[2]);
        if (e->err) return -1;
    }
    return 0;
}

static int enc_flush_mcu_strip(r5_sjpeg_enc_t *e) {
    if (e->strip_fill == 0u) return 0;
    int rc = enc_flush_mcu_strip_buf(e, e->strip_rgb, e->strip_fill);
    e->strip_fill = 0u;
    return rc;
}

r5_sjpeg_enc_t *r5_sjpeg_enc_open(r5_sjpeg_write_fn write_cb,
                                  void *io_ctx,
                                  uint32_t width,
                                  uint32_t height,
                                  int quality,
                                  const r5_sjpeg_meta_t *meta_in) {
    if (!write_cb || width == 0u || height == 0u || width > 65535u || height > 65535u) return NULL;
    r5_sjpeg_enc_t *e = (r5_sjpeg_enc_t *)SJ_CALLOC(1u, sizeof(r5_sjpeg_enc_t));
    if (!e) return NULL;
    e->write_cb = write_cb;
    e->io_ctx = io_ctx;
    e->width = width;
    e->height = height;

    scale_quant_table(e->qt_y, k_std_luma_qt, quality);
    scale_quant_table(e->qt_c, k_std_chroma_qt, quality);
    for (int i = 0; i < 64; ++i) {
        uint32_t qy = e->qt_y[i];
        uint32_t qc = e->qt_c[i];
        e->qt_y_inv[i] = (uint32_t)(((1ULL << 24) + (uint64_t)qy - 1ULL) / (uint64_t)qy);
        e->qt_c_inv[i] = (uint32_t)(((1ULL << 24) + (uint64_t)qc - 1ULL) / (uint64_t)qc);
    }
    build_huff_enc(&e->huff_dc_y, k_dc_luma_bits, k_dc_luma_vals);
    build_huff_enc(&e->huff_ac_y, k_ac_luma_bits, k_ac_luma_vals);
    build_huff_enc(&e->huff_dc_c, k_dc_chroma_bits, k_dc_chroma_vals);
    build_huff_enc(&e->huff_ac_c, k_ac_chroma_bits, k_ac_chroma_vals);

    e->strip_rgb = (uint8_t *)SJ_MALLOC((size_t)width * 3u * 8u);
    if (!e->strip_rgb) {
        SJ_FREE(e);
        return NULL;
    }

    /* 1. SOI */
    if (enc_put_byte(e, 0xFFu) || enc_put_byte(e, 0xD8u)) goto fail;

    /* 2. 若无 APP1 EXIF，写标准 APP0 JFIF；随后原样写入透传的 APP1/APP2/APP13 */
    if (!meta_in || meta_in->seg_count == 0u) {
        static const uint8_t jfif[18] = {
            0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00,
            0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00
        };
        if (enc_put_bytes(e, jfif, sizeof(jfif))) goto fail;
    } else {
        for (uint32_t i = 0u; i < meta_in->seg_count; ++i) {
            const r5_sjpeg_meta_seg_t *sg = &meta_in->segs[i];
            if (sg->length + 2u > 65535u) continue;
            if (enc_put_byte(e, 0xFFu) || enc_put_byte(e, sg->marker)) goto fail;
            if (enc_put_be16(e, (uint16_t)(sg->length + 2u))) goto fail;
            if (enc_put_bytes(e, meta_in->buf + sg->offset, sg->length)) goto fail;
        }
    }

    /* 3. DQT (0=Luma, 1=Chroma) */
    if (enc_write_dqt(e, 0x00u, e->qt_y)) goto fail;
    if (enc_write_dqt(e, 0x01u, e->qt_c)) goto fail;

    /* 4. SOF0 (8-bit, 3 通道, 4:2:2: Y=2x1, Cb=1x1, Cr=1x1) */
    if (enc_put_byte(e, 0xFFu) || enc_put_byte(e, 0xC0u)) goto fail;
    if (enc_put_be16(e, 17u)) goto fail;
    if (enc_put_byte(e, 8u)) goto fail;
    if (enc_put_be16(e, (uint16_t)height)) goto fail;
    if (enc_put_be16(e, (uint16_t)width)) goto fail;
    if (enc_put_byte(e, 3u)) goto fail;
    /* comp 1 (Y): 2x1, qt 0; comp 2 (Cb): 1x1, qt 1; comp 3 (Cr): 1x1, qt 1 */
    static const uint8_t sof_comps[9] = { 1, 0x21, 0,  2, 0x11, 1,  3, 0x11, 1 };
    if (enc_put_bytes(e, sof_comps, sizeof(sof_comps))) goto fail;

    /* 5. DHT */
    if (enc_write_dht(e, 0x00u, k_dc_luma_bits, k_dc_luma_vals, 12)) goto fail;
    if (enc_write_dht(e, 0x10u, k_ac_luma_bits, k_ac_luma_vals, 162)) goto fail;
    if (enc_write_dht(e, 0x01u, k_dc_chroma_bits, k_dc_chroma_vals, 12)) goto fail;
    if (enc_write_dht(e, 0x11u, k_ac_chroma_bits, k_ac_chroma_vals, 162)) goto fail;

    /* 6. SOS */
    static const uint8_t sos[14] = {
        0xFF, 0xDA, 0x00, 0x0C, 0x03,
        0x01, 0x00, 0x02, 0x11, 0x03, 0x11,
        0x00, 0x3F, 0x00
    };
    if (enc_put_bytes(e, sos, sizeof(sos))) goto fail;
    return e;

fail:
    r5_sjpeg_enc_close(e);
    return NULL;
}

int r5_sjpeg_enc_write_row(r5_sjpeg_enc_t *e, const uint8_t *rgb_row) {
    if (!e || !rgb_row || e->err || e->rows_written >= e->height) return -1;
    SJ_MEMCPY(e->strip_rgb + (size_t)e->strip_fill * e->width * 3u,
              rgb_row, (size_t)e->width * 3u);
    e->strip_fill++;
    e->rows_written++;
    if (e->strip_fill == 8u) {
        return enc_flush_mcu_strip(e);
    }
    return 0;
}

int r5_sjpeg_enc_finish(r5_sjpeg_enc_t *e) {
    if (!e || e->err) return -1;
    if (e->strip_fill > 0u) {
        if (enc_flush_mcu_strip(e) != 0) return -1;
    }
    /* 用 1 填充最后不足 1 字节的位并输出 EOI */
    if (e->bit_cnt > 0) {
        int pad = 8 - e->bit_cnt;
        enc_put_bits(e, (1u << pad) - 1u, pad);
    }
    if (enc_put_byte(e, 0xFFu) || enc_put_byte(e, 0xD9u)) return -1;
    return enc_flush_out(e);
}

void r5_sjpeg_enc_close(r5_sjpeg_enc_t *e) {
    if (!e) return;
    SJ_FREE(e->strip_rgb);
    SJ_FREE(e);
}

/* ============================================================================
 * 通用零依赖流式多帧 HDR 融合桥接（r5_hdr_merge_sjpeg_streams）
 * ============================================================================ */

#define SJ_MAX_FRAMES 9u

typedef struct {
    r5_sjpeg_stream_in_t in;
    r5_sjpeg_dec_t      *dec;
    uint8_t             *row_rgb;
    r5_sjpeg_meta_t     *meta_target;
} sj_frame_impl_t;

#define SJ_ENC_SLOTS 3u

typedef struct {
    r5_sjpeg_write_fn      write_cb;
    void                  *io_ctx;
    int                    quality;
    const r5_sjpeg_meta_t *meta;
    r5_sjpeg_enc_t        *enc;
    uint32_t               width;
    int                    want_async;

    /* 3 槽异步编码流水线（仅占 ~680 KiB）：使 61MP JPEG 编码与解码/金字塔计算并行重叠 */
    int                    async_active;
    uint8_t               *slot_buf[SJ_ENC_SLOTS];
    uint32_t               slot_rows[SJ_ENC_SLOTS];
    uint32_t               prod_slot;
    uint32_t               prod_fill;
    uint32_t               q_head;
    uint32_t               q_tail;
    int                    enc_shutdown;
    int                    enc_err;
    pthread_t              enc_tid;
    pthread_mutex_t        enc_mu;
    pthread_cond_t         enc_cv_not_empty;
    pthread_cond_t         enc_cv_not_full;
} sj_dst_impl_t;

static void *sj_async_enc_worker(void *arg) {
    sj_dst_impl_t *im = (sj_dst_impl_t *)arg;
    for (;;) {
        pthread_mutex_lock(&im->enc_mu);
        while (im->q_head == im->q_tail && !im->enc_shutdown) {
            pthread_cond_wait(&im->enc_cv_not_empty, &im->enc_mu);
        }
        if (im->q_head == im->q_tail && im->enc_shutdown) {
            pthread_mutex_unlock(&im->enc_mu);
            break;
        }
        uint32_t slot = im->q_head % SJ_ENC_SLOTS;
        uint32_t rows = im->slot_rows[slot];
        uint8_t *buf = im->slot_buf[slot];
        pthread_mutex_unlock(&im->enc_mu);

        int rc = 0;
        if (!im->enc_err) {
            rc = enc_flush_mcu_strip_buf(im->enc, buf, rows);
        }

        pthread_mutex_lock(&im->enc_mu);
        if (rc != 0) im->enc_err = 1;
        im->q_head++;
        pthread_cond_signal(&im->enc_cv_not_full);
        pthread_mutex_unlock(&im->enc_mu);
    }
    return NULL;
}

static int sj_src_read_thumb_luma(r5_hdr_frame_src_t *self,
                                  uint32_t *out_w, uint32_t *out_h,
                                  uint8_t **out_buf) {
    sj_frame_impl_t *im = (sj_frame_impl_t *)self->impl;
    if (im->in.rewind_cb && im->in.rewind_cb(im->in.io_ctx) != 0) return R5_HDR_ERR_IO;
    /* 若宽 < 1536 则用全分辨率生成缩略，否则用 1/8 DC-only 极速解码 */
    int use_dc = (self->width >= 1536u) ? 1 : 0;
    r5_sjpeg_dec_t *td = r5_sjpeg_dec_open(im->in.read_cb, im->in.io_ctx, im->meta_target, use_dc);
    if (!td) return R5_HDR_ERR_DECODE;
    uint32_t tw = 0u, th = 0u;
    r5_sjpeg_dec_get_info(td, &tw, &th);
    uint8_t *luma = (uint8_t *)SJ_MALLOC((size_t)tw * th);
    uint8_t *rgb  = (uint8_t *)SJ_MALLOC((size_t)tw * 3u);
    if (!luma || !rgb) {
        SJ_FREE(luma);
        SJ_FREE(rgb);
        r5_sjpeg_dec_close(td);
        return R5_HDR_ERR_OOM;
    }
    int rc = R5_HDR_OK;
    for (uint32_t y = 0u; y < th; ++y) {
        if (r5_sjpeg_dec_read_row(td, rgb) != 0) { rc = R5_HDR_ERR_DECODE; break; }
        uint8_t *dst = luma + (size_t)y * tw;
        for (uint32_t x = 0u; x < tw; ++x) {
            uint32_t r = rgb[x * 3u + 0u];
            uint32_t g = rgb[x * 3u + 1u];
            uint32_t b = rgb[x * 3u + 2u];
            dst[x] = (uint8_t)((77u * r + 150u * g + 29u * b + 128u) >> 8);
        }
    }
    SJ_FREE(rgb);
    r5_sjpeg_dec_close(td);
    if (rc != R5_HDR_OK) {
        SJ_FREE(luma);
        return rc;
    }
    *out_w = tw;
    *out_h = th;
    *out_buf = luma;
    return R5_HDR_OK;
}

static int sj_src_open_stream(r5_hdr_frame_src_t *self) {
    sj_frame_impl_t *im = (sj_frame_impl_t *)self->impl;
    if (im->in.rewind_cb && im->in.rewind_cb(im->in.io_ctx) != 0) return R5_HDR_ERR_IO;
    im->dec = r5_sjpeg_dec_open(im->in.read_cb, im->in.io_ctx, NULL, 0);
    if (!im->dec) return R5_HDR_ERR_DECODE;
    im->row_rgb = (uint8_t *)SJ_MALLOC((size_t)self->width * 3u);
    if (!im->row_rgb) {
        r5_sjpeg_dec_close(im->dec);
        im->dec = NULL;
        return R5_HDR_ERR_OOM;
    }
    return R5_HDR_OK;
}

static int sj_src_read_rows_u16(r5_hdr_frame_src_t *self, uint16_t *rgb_u16, uint32_t count) {
    sj_frame_impl_t *im = (sj_frame_impl_t *)self->impl;
    uint32_t w3 = self->width * 3u;
    for (uint32_t r = 0u; r < count; ++r) {
        r5_sjpeg_dec_t *d = im->dec;
        if (!d || d->err || d->rows_emitted >= d->out_height) return R5_HDR_ERR_DECODE;
        if (d->strip_row_idx >= d->strip_rows_valid) {
            if (dec_decode_mcu_row(d) != 0) return R5_HDR_ERR_DECODE;
        }
        const uint8_t *src = d->strip_rgb + (size_t)d->strip_row_idx * w3;
        d->strip_row_idx++;
        d->rows_emitted++;
        uint16_t *dst = rgb_u16 + (size_t)r * w3;
        uint32_t i = 0u;
#if SJ_HAVE_NEON
        for (; i + 16u <= w3; i += 16u) {
            uint8x16_t v = vld1q_u8(src + i);
            uint16x8_t lo = vmovl_u8(vget_low_u8(v));
            uint16x8_t hi = vmovl_u8(vget_high_u8(v));
            vst1q_u16(dst + i,      vorrq_u16(vshlq_n_u16(lo, 8), lo));
            vst1q_u16(dst + i + 8u, vorrq_u16(vshlq_n_u16(hi, 8), hi));
        }
#endif
        for (; i < w3; ++i) {
            uint16_t v = src[i];
            dst[i] = (uint16_t)((v << 8) | v);
        }
    }
    return R5_HDR_OK;
}

static void sj_src_close_stream(r5_hdr_frame_src_t *self) {
    sj_frame_impl_t *im = (sj_frame_impl_t *)self->impl;
    if (im->dec) { r5_sjpeg_dec_close(im->dec); im->dec = NULL; }
    SJ_FREE(im->row_rgb);
    im->row_rgb = NULL;
}

static int sj_dst_open_stream(r5_hdr_frame_dst_t *self, uint32_t width, uint32_t height, r5_hdr_color_t color) {
    (void)color;
    sj_dst_impl_t *im = (sj_dst_impl_t *)self->impl;
    im->width = width;
    im->enc = r5_sjpeg_enc_open(im->write_cb, im->io_ctx, width, height, im->quality, im->meta);
    if (!im->enc) return R5_HDR_ERR_ENCODE;
    im->async_active = 0;
    im->enc_err = 0;
    im->enc_shutdown = 0;
    im->q_head = 0u;
    im->q_tail = 0u;
    im->prod_slot = 0u;
    im->prod_fill = 0u;

    /* 宽度 >= 1024 且前台多核时启用异步 3 槽编码流水线，隐藏全部 JPEG 编码耗时 */
    if (im->want_async && width >= 1024u) {
        int ok = 1;
        for (uint32_t s = 0u; s < SJ_ENC_SLOTS; ++s) {
            im->slot_buf[s] = (uint8_t *)SJ_MALLOC((size_t)width * 3u * 8u);
            if (!im->slot_buf[s]) { ok = 0; break; }
        }
        if (ok) {
            pthread_mutex_init(&im->enc_mu, NULL);
            pthread_cond_init(&im->enc_cv_not_empty, NULL);
            pthread_cond_init(&im->enc_cv_not_full, NULL);
            if (pthread_create(&im->enc_tid, NULL, sj_async_enc_worker, im) == 0) {
                im->async_active = 1;
            } else {
                pthread_cond_destroy(&im->enc_cv_not_full);
                pthread_cond_destroy(&im->enc_cv_not_empty);
                pthread_mutex_destroy(&im->enc_mu);
                ok = 0;
            }
        }
        if (!ok) {
            for (uint32_t s = 0u; s < SJ_ENC_SLOTS; ++s) {
                SJ_FREE(im->slot_buf[s]);
                im->slot_buf[s] = NULL;
            }
        }
    }
    return R5_HDR_OK;
}

static inline void sj_convert_row_u16_to_u8(const uint16_t *src, uint8_t *dst, uint32_t w3) {
    uint32_t i = 0u;
#if SJ_HAVE_NEON
    /* 精确无回绕 NEON u16 -> u8：((v * 255 + 32896) >> 16) */
    const uint32x4_t k255 = vdupq_n_u32(255u);
    const uint32x4_t krd  = vdupq_n_u32(32896u);
    for (; i + 8u <= w3; i += 8u) {
        uint16x8_t v = vld1q_u16(src + i);
        uint32x4_t lo = vshrq_n_u32(vmlaq_u32(krd, vmovl_u16(vget_low_u16(v)), k255), 16);
        uint32x4_t hi = vshrq_n_u32(vmlaq_u32(krd, vmovl_u16(vget_high_u16(v)), k255), 16);
        vst1_u8(dst + i, vqmovn_u16(vcombine_u16(vmovn_u32(lo), vmovn_u32(hi))));
    }
#endif
    for (; i < w3; ++i) {
        uint32_t v = ((uint32_t)src[i] * 255u + 32896u) >> 16;
        dst[i] = (uint8_t)(v > 255u ? 255u : v);
    }
}

static int sj_dst_write_rows_u16(r5_hdr_frame_dst_t *self, const uint16_t *rgb_u16, uint32_t count) {
    sj_dst_impl_t *im = (sj_dst_impl_t *)self->impl;
    uint32_t w3 = im->width * 3u;
    r5_sjpeg_enc_t *e = im->enc;
    if (!e || e->err) return R5_HDR_ERR_ENCODE;

    if (im->async_active) {
        for (uint32_t r = 0u; r < count; ++r) {
            if (e->rows_written >= e->height) return R5_HDR_ERR_ENCODE;
            if (im->prod_fill == 0u) {
                pthread_mutex_lock(&im->enc_mu);
                while ((im->q_tail - im->q_head) >= SJ_ENC_SLOTS && !im->enc_err) {
                    pthread_cond_wait(&im->enc_cv_not_full, &im->enc_mu);
                }
                int err = im->enc_err;
                im->prod_slot = im->q_tail % SJ_ENC_SLOTS;
                pthread_mutex_unlock(&im->enc_mu);
                if (err) return R5_HDR_ERR_ENCODE;
            }
            const uint16_t *src = rgb_u16 + (size_t)r * w3;
            uint8_t *dst = im->slot_buf[im->prod_slot] + (size_t)im->prod_fill * w3;
            sj_convert_row_u16_to_u8(src, dst, w3);
            im->prod_fill++;
            e->rows_written++;
            if (im->prod_fill == 8u) {
                pthread_mutex_lock(&im->enc_mu);
                im->slot_rows[im->prod_slot] = 8u;
                im->q_tail++;
                pthread_cond_signal(&im->enc_cv_not_empty);
                pthread_mutex_unlock(&im->enc_mu);
                im->prod_fill = 0u;
            }
        }
        return R5_HDR_OK;
    }

    for (uint32_t r = 0u; r < count; ++r) {
        if (e->rows_written >= e->height) return R5_HDR_ERR_ENCODE;
        const uint16_t *src = rgb_u16 + (size_t)r * w3;
        uint8_t *dst = e->strip_rgb + (size_t)e->strip_fill * w3;
        sj_convert_row_u16_to_u8(src, dst, w3);
        e->strip_fill++;
        e->rows_written++;
        if (e->strip_fill == 8u) {
            if (enc_flush_mcu_strip(e) != 0) return R5_HDR_ERR_ENCODE;
        }
    }
    return R5_HDR_OK;
}

static int sj_dst_close_stream(r5_hdr_frame_dst_t *self, int commit) {
    sj_dst_impl_t *im = (sj_dst_impl_t *)self->impl;
    int rc = R5_HDR_OK;
    if (im->async_active) {
        if (commit && im->prod_fill > 0u) {
            pthread_mutex_lock(&im->enc_mu);
            im->slot_rows[im->prod_slot] = im->prod_fill;
            im->q_tail++;
            pthread_cond_signal(&im->enc_cv_not_empty);
            pthread_mutex_unlock(&im->enc_mu);
            im->prod_fill = 0u;
        }
        pthread_mutex_lock(&im->enc_mu);
        im->enc_shutdown = 1;
        pthread_cond_signal(&im->enc_cv_not_empty);
        pthread_mutex_unlock(&im->enc_mu);
        pthread_join(im->enc_tid, NULL);
        if (im->enc_err) rc = R5_HDR_ERR_ENCODE;
        pthread_cond_destroy(&im->enc_cv_not_full);
        pthread_cond_destroy(&im->enc_cv_not_empty);
        pthread_mutex_destroy(&im->enc_mu);
        for (uint32_t s = 0u; s < SJ_ENC_SLOTS; ++s) {
            SJ_FREE(im->slot_buf[s]);
            im->slot_buf[s] = NULL;
        }
        im->async_active = 0;
    }
    if (im->enc) {
        if (commit && rc == R5_HDR_OK && r5_sjpeg_enc_finish(im->enc) != 0) rc = R5_HDR_ERR_ENCODE;
        r5_sjpeg_enc_close(im->enc);
        im->enc = NULL;
    }
    return rc;
}

int r5_hdr_merge_sjpeg_streams(const r5_sjpeg_stream_in_t *inputs,
                               uint32_t num_frames,
                               r5_sjpeg_write_fn out_write_cb,
                               void *out_io_ctx,
                               int jpeg_quality,
                               const r5_hdr_config_t *cfg,
                               const r5_hdr_callbacks_t *cb,
                               r5_hdr_stats_t *stats) {
    if (!inputs || !out_write_cb || !cfg || num_frames < 2u || num_frames > SJ_MAX_FRAMES) {
        return R5_HDR_ERR_PARAM;
    }

    r5_sjpeg_meta_t meta;
    r5_sjpeg_meta_init(&meta);

    sj_frame_impl_t impls[SJ_MAX_FRAMES];
    r5_hdr_frame_src_t srcs[SJ_MAX_FRAMES];
    SJ_MEMSET(impls, 0, sizeof(impls));
    SJ_MEMSET(srcs, 0, sizeof(srcs));

    uint32_t ref_idx = (cfg->ref_index >= 0 && (uint32_t)cfg->ref_index < num_frames)
                     ? (uint32_t)cfg->ref_index : 0u;
    uint32_t full_w = 0u, full_h = 0u;

    /* 探测各帧宽高一致性并捕获基准帧 EXIF/ICC/IPTC 元数据 */
    for (uint32_t i = 0u; i < num_frames; ++i) {
        if (inputs[i].rewind_cb && inputs[i].rewind_cb(inputs[i].io_ctx) != 0) {
            r5_sjpeg_meta_free(&meta);
            return R5_HDR_ERR_IO;
        }
        r5_sjpeg_dec_t *probe = r5_sjpeg_dec_open(inputs[i].read_cb, inputs[i].io_ctx,
                                                  (i == ref_idx) ? &meta : NULL, 1);
        if (!probe) {
            r5_sjpeg_meta_free(&meta);
            return R5_HDR_ERR_DECODE;
        }
        uint32_t w = probe->width, h = probe->height;
        r5_sjpeg_dec_close(probe);
        if (i == 0u) {
            full_w = w;
            full_h = h;
        } else if (w != full_w || h != full_h) {
            r5_sjpeg_meta_free(&meta);
            return R5_HDR_ERR_PARAM;
        }
        impls[i].in = inputs[i];
        impls[i].meta_target = NULL;
        srcs[i].width = full_w;
        srcs[i].height = full_h;
        srcs[i].ev_offset = inputs[i].ev_offset;
        srcs[i].read_thumb_luma = sj_src_read_thumb_luma;
        srcs[i].open_stream = sj_src_open_stream;
        srcs[i].read_rows_u16 = sj_src_read_rows_u16;
        srcs[i].close_stream = sj_src_close_stream;
        srcs[i].impl = &impls[i];
    }

    sj_dst_impl_t dst_impl;
    SJ_MEMSET(&dst_impl, 0, sizeof(dst_impl));
    dst_impl.write_cb = out_write_cb;
    dst_impl.io_ctx = out_io_ctx;
    dst_impl.quality = (jpeg_quality >= 50 && jpeg_quality <= 100) ? jpeg_quality : 95;
    dst_impl.meta = &meta;
    dst_impl.want_async = (cfg->fg_threads >= 2) ? 1 : 0;

    r5_hdr_frame_dst_t dst;
    dst.open_stream = sj_dst_open_stream;
    dst.write_rows_u16 = sj_dst_write_rows_u16;
    dst.close_stream = sj_dst_close_stream;
    dst.impl = &dst_impl;

    int rc = r5_hdr_merge_streams(srcs, (int)num_frames, &dst, cfg, cb, stats);
    r5_sjpeg_meta_free(&meta);
    return rc;
}
