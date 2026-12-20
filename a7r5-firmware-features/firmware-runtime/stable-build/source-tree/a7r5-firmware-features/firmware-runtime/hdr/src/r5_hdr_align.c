/* Ward MTB（中值阈值位图）多尺度粗对齐 + 归一化梯度亚像素精修。
 * 抗曝光差异设计：不同 EV 帧间亮度呈单调非线性变化，MTB 仅保留高于/低于中值的轮廓，
 * 并用排除掩码忽略中值附近 ±4 灰阶的噪声区，避免暗部噪点干扰对齐。
 */
#include "r5_hdr.h"
#ifdef R5_HDR_CAMERA_AP
#include "../ap/r5_hdr_ap_libc_shim.h"
#else
#include <math.h>
#include <stdlib.h>
#include <string.h>
#endif

typedef struct {
    uint32_t w, h, stride_words;
    uint64_t *bits;
    uint64_t *mask;
} mtb_plane_t;

static void mtb_free(mtb_plane_t *p) {
    if (!p) return;
    free(p->bits);
    free(p->mask);
    p->bits = NULL;
    p->mask = NULL;
}

/* 对灰度图做 2x2 盒式下采样，用于金字塔粗到精搜索 */
static uint8_t *downsample_2x(const uint8_t *src, uint32_t sw, uint32_t sh,
                              uint32_t *dw_out, uint32_t *dh_out) {
    uint32_t dw = sw >> 1, dh = sh >> 1;
    if (dw < 16 || dh < 16) return NULL;
    uint8_t *dst = (uint8_t *)malloc((size_t)dw * dh);
    if (!dst) return NULL;
    for (uint32_t y = 0; y < dh; ++y) {
        const uint8_t *r0 = src + (size_t)(2 * y) * sw;
        const uint8_t *r1 = r0 + sw;
        uint8_t *o = dst + (size_t)y * dw;
        for (uint32_t x = 0; x < dw; ++x) {
            uint32_t s = r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1] + 2u;
            o[x] = (uint8_t)(s >> 2);
        }
    }
    *dw_out = dw;
    *dh_out = dh;
    return dst;
}

/* 构建 64-bit 打包的 MTB 位图与排除掩码（支持按 word 级 popcount 加速） */
static int build_mtb(const uint8_t *img, uint32_t w, uint32_t h, mtb_plane_t *out) {
    uint32_t hist[256] = {0};
    size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; ++i) hist[img[i]]++;

    /* 忽略极暗/极亮裁剪像素，防止大面积天空或黑边让中值落到 0 或 255 */
    size_t valid = 0;
    for (int v = 4; v <= 251; ++v) valid += hist[v];
    int median = 128;
    if (valid > n / 8) {
        size_t acc = 0, half = valid >> 1;
        for (int v = 4; v <= 251; ++v) {
            acc += hist[v];
            if (acc >= half) { median = v; break; }
        }
    } else {
        size_t acc = 0, half = n >> 1;
        for (int v = 0; v < 256; ++v) {
            acc += hist[v];
            if (acc >= half) { median = v; break; }
        }
    }

    int lo = median - 4;
    int hi = median + 4;
    uint32_t sw = (w + 63u) >> 6;
    out->w = w;
    out->h = h;
    out->stride_words = sw;
    out->bits = (uint64_t *)calloc((size_t)sw * h, sizeof(uint64_t));
    out->mask = (uint64_t *)calloc((size_t)sw * h, sizeof(uint64_t));
    if (!out->bits || !out->mask) {
        mtb_free(out);
        return R5_HDR_ERR_OOM;
    }

    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *row = img + (size_t)y * w;
        uint64_t *bw = out->bits + (size_t)y * sw;
        uint64_t *mw = out->mask + (size_t)y * sw;
        for (uint32_t x = 0; x < w; ++x) {
            int v = row[x];
            uint32_t wi = x >> 6;
            uint64_t bit = 1ULL << (x & 63u);
            if (v > median) bw[wi] |= bit;
            if (v < lo || v > hi) mw[wi] |= bit;
        }
    }
    return R5_HDR_OK;
}

/* 读取位移 (dx, dy) 处打包位图的某 word（支持任意整数水平位移） */
static inline uint64_t fetch_shifted(const uint64_t *row, uint32_t sw, int wi, int bit_shift) {
    if (bit_shift == 0) {
        return (wi >= 0 && (uint32_t)wi < sw) ? row[wi] : 0ULL;
    }
    uint64_t lo = (wi >= 0 && (uint32_t)wi < sw) ? row[wi] : 0ULL;
    uint64_t hi = (wi + 1 >= 0 && (uint32_t)(wi + 1) < sw) ? row[wi + 1] : 0ULL;
    return (lo >> bit_shift) | (hi << (64 - bit_shift));
}

/* 计算候选位移 (dx, dy) 的 MTB 归一化不匹配率（越小越好；正确支持任意正负位移与小图宽度） */
static double mtb_mismatch(const mtb_plane_t *ref, const mtb_plane_t *src, int dx, int dy) {
    /* dx, dy 表示 src(x + dx, y + dy) 与 ref(x, y) 对齐 */
    int margin_x = (int)(ref->w / 12);
    int margin_y = (int)(ref->h / 12);
    if (margin_x < 4) margin_x = 4;
    if (margin_y < 4) margin_y = 4;

    int y0 = margin_y;
    int y1 = (int)ref->h - margin_y;
    if (y0 + dy < 0) y0 = -dy;
    if (y1 + dy > (int)src->h) y1 = (int)src->h - dy;
    if (y1 <= y0 + 4) return 1.0;

    int x0 = margin_x;
    int x1 = (int)ref->w - margin_x;
    if (x0 + dx < 0) x0 = -dx;
    if (x1 + dx > (int)src->w) x1 = (int)src->w - dx;
    if (x1 <= x0 + 8) return 1.0;

    int word_off = dx >= 0 ? (dx >> 6) : -(((-dx) + 63) >> 6);
    int bit_shift = dx - word_off * 64; /* 始终在 0..63 */
    int w0 = x0 >> 6;
    int w1 = (x1 + 63) >> 6;

    uint64_t diff_cnt = 0;
    uint64_t valid_cnt = 0;
    for (int y = y0; y < y1; ++y) {
        const uint64_t *rb = ref->bits + (size_t)y * ref->stride_words;
        const uint64_t *rm = ref->mask + (size_t)y * ref->stride_words;
        const uint64_t *sb = src->bits + (size_t)(y + dy) * src->stride_words;
        const uint64_t *sm = src->mask + (size_t)(y + dy) * src->stride_words;
        for (int wi = w0; wi < w1; ++wi) {
            uint64_t xmask = ~0ULL;
            int bx = wi << 6;
            if (bx < x0) xmask &= (~0ULL << (x0 - bx));
            if (bx + 64 > x1) xmask &= (~0ULL >> (bx + 64 - x1));

            int swi = wi + word_off;
            uint64_t s_bit = fetch_shifted(sb, src->stride_words, swi, bit_shift);
            uint64_t s_msk = fetch_shifted(sm, src->stride_words, swi, bit_shift);
            uint64_t active = rm[wi] & s_msk & xmask;
            uint64_t diff = (rb[wi] ^ s_bit) & active;
            diff_cnt += (uint64_t)__builtin_popcountll(diff);
            valid_cnt += (uint64_t)__builtin_popcountll(active);
        }
    }
    if (valid_cnt < 64) return 1.0;
    return (double)diff_cnt / (double)valid_cnt;
}

/* 使用方向梯度归一化互相关做 3x3 抛物线亚像素精修（屏蔽死黑/死白裁剪区，防曝光差异诱发伪偏移） */
static void refine_subpixel_grad(const uint8_t *ref, const uint8_t *src,
                                 uint32_t w, uint32_t h,
                                 int base_dx, int base_dy,
                                 float *out_dx, float *out_dy, float *out_conf) {
    int mx = (int)(w / 10), my = (int)(h / 10);
    if (mx < 4) mx = 4;
    if (my < 4) my = 4;
    ptrdiff_t sw = (ptrdiff_t)w;

    double score[3][3];
    int bx = 1, by = 1;
    for (int iter = 0; iter < 3; ++iter) {
        for (int oy = -1; oy <= 1; ++oy) {
            for (int ox = -1; ox <= 1; ++ox) {
                int dx = base_dx + ox;
                int dy = base_dy + oy;
                int y0 = my, y1 = (int)h - my;
                int x0 = mx, x1 = (int)w - mx;
                if (y0 + dy < 1) y0 = 1 - dy;
                if (y1 + dy > (int)h - 1) y1 = (int)h - 1 - dy;
                if (x0 + dx < 1) x0 = 1 - dx;
                if (x1 + dx > (int)w - 1) x1 = (int)w - 1 - dx;
                if (y1 <= y0 + 2 || x1 <= x0 + 2) {
                    score[oy + 1][ox + 1] = 0.0;
                    continue;
                }
                double dot = 0.0, n_ref = 0.0, n_src = 0.0;
                for (int y = y0; y < y1; ++y) {
                    const uint8_t *rr = ref + (size_t)y * w;
                    const uint8_t *sr = src + (size_t)(y + dy) * w;
                    for (int x = x0; x < x1; ++x) {
                        int sx = x + dx;
                        /* 仅在两帧都未死黑/死白裁剪的有效区域比对梯度，彻底消除极端曝光差导致的假位移 */
                        uint8_t rv = rr[x], sv = sr[sx];
                        if (rv <= 5 || rv >= 250 || sv <= 5 || sv >= 250) continue;
                        double rgx = (double)rr[x + 1] - (double)rr[x - 1];
                        double rgy = (double)rr[x + sw] - (double)rr[x - sw];
                        double sgx = (double)sr[sx + 1] - (double)sr[sx - 1];
                        double sgy = (double)sr[sx + sw] - (double)sr[sx - sw];
                        dot += rgx * sgx + rgy * sgy;
                        n_ref += rgx * rgx + rgy * rgy;
                        n_src += sgx * sgx + sgy * sgy;
                    }
                }
                double denom = sqrt(n_ref * n_src) + 1e-6;
                score[oy + 1][ox + 1] = dot / denom;
            }
        }

        bx = 1; by = 1;
        for (int j = 0; j < 3; ++j) {
            for (int i = 0; i < 3; ++i) {
                if (score[j][i] > score[by][bx] + 1e-4) { bx = i; by = j; }
            }
        }
        if (bx == 1 && by == 1) break;
        base_dx += (bx - 1);
        base_dy += (by - 1);
    }
    double best = score[by][bx];
    /* 仅当中心点与邻域相关性几乎完全一致 (>0.995) 时直接锁死零位移，
     * 避免在 1/8 缩略图下把 1~4px 手持微抖误锁为三脚架导致静物轻微重影 */
    if (base_dx == 0 && base_dy == 0 && score[1][1] >= best - 1e-5 && score[1][1] > 0.995) {
        *out_dx = 0.0f;
        *out_dy = 0.0f;
        *out_conf = (float)score[1][1];
        return;
    }
    double sub_x = (double)(bx - 1);
    double sub_y = (double)(by - 1);
    if (bx == 1) {
        double d = score[by][0] - 2.0 * score[by][1] + score[by][2];
        if (d < -1e-6) {
            double off = 0.5 * (score[by][0] - score[by][2]) / d;
            if (off > -0.5 && off < 0.5) sub_x += off;
        }
    }
    if (by == 1) {
        double d = score[0][bx] - 2.0 * score[1][bx] + score[2][bx];
        if (d < -1e-6) {
            double off = 0.5 * (score[0][bx] - score[2][bx]) / d;
            if (off > -0.5 && off < 0.5) sub_y += off;
        }
    }
    *out_dx = (float)(base_dx + sub_x);
    *out_dy = (float)(base_dy + sub_y);
    *out_conf = (float)(best < 0.0 ? 0.0 : (best > 1.0 ? 1.0 : best));
}

int r5_hdr_estimate_shift_mtb(const uint8_t *ref_y, const uint8_t *src_y,
                              uint32_t w, uint32_t h, float scale,
                              int max_full_shift, r5_hdr_shift_t *out_shift) {
    if (!ref_y || !src_y || !out_shift || w < 32 || h < 32 || scale <= 0.0f) {
        return R5_HDR_ERR_PARAM;
    }
    memset(out_shift, 0, sizeof(*out_shift));

    /* 构建最多 4 层缩略图金字塔（从最粗层逐层细化） */
    const uint8_t *r_pyr[4] = {ref_y, NULL, NULL, NULL};
    const uint8_t *s_pyr[4] = {src_y, NULL, NULL, NULL};
    uint32_t pw[4] = {w, 0, 0, 0};
    uint32_t ph[4] = {h, 0, 0, 0};
    int levels = 1;

    int max_thumb_shift = (int)ceilf((float)max_full_shift / scale);
    if (max_thumb_shift < 2) max_thumb_shift = 2;

    while (levels < 4 && (max_thumb_shift >> levels) >= 1 && pw[levels - 1] >= 64 && ph[levels - 1] >= 64) {
        uint32_t nw = 0, nh = 0, nw2 = 0, nh2 = 0;
        uint8_t *rn = downsample_2x(r_pyr[levels - 1], pw[levels - 1], ph[levels - 1], &nw, &nh);
        uint8_t *sn = downsample_2x(s_pyr[levels - 1], pw[levels - 1], ph[levels - 1], &nw2, &nh2);
        if (!rn || !sn) {
            free(rn);
            free(sn);
            break;
        }
        r_pyr[levels] = rn;
        s_pyr[levels] = sn;
        pw[levels] = nw;
        ph[levels] = nh;
        levels++;
    }

    int cur_dx = 0, cur_dy = 0;
    int err = R5_HDR_OK;

    for (int lv = levels - 1; lv >= 0; --lv) {
        mtb_plane_t rm = {0}, sm = {0};
        if (build_mtb(r_pyr[lv], pw[lv], ph[lv], &rm) != R5_HDR_OK ||
            build_mtb(s_pyr[lv], pw[lv], ph[lv], &sm) != R5_HDR_OK) {
            mtb_free(&rm);
            mtb_free(&sm);
            err = R5_HDR_ERR_OOM;
            break;
        }

        int rad = (lv == levels - 1) ? ((max_thumb_shift >> lv) + 2) : 2;
        if (rad < 2) rad = 2;
        if (rad > 16) rad = 16;

        int best_dx = cur_dx, best_dy = cur_dy;
        double best_err = 1e9;
        for (int dy = cur_dy - rad; dy <= cur_dy + rad; ++dy) {
            for (int dx = cur_dx - rad; dx <= cur_dx + rad; ++dx) {
                double e = mtb_mismatch(&rm, &sm, dx, dy);
                /* 轻微偏向零位移，防止平坦天空区域误抖动 */
                if (e + 1e-6 < best_err || (fabs(e - best_err) <= 1e-6 &&
                    (dx * dx + dy * dy) < (best_dx * best_dx + best_dy * best_dy))) {
                    best_err = e;
                    best_dx = dx;
                    best_dy = dy;
                }
            }
        }
        mtb_free(&rm);
        mtb_free(&sm);
        cur_dx = (lv > 0) ? (best_dx * 2) : best_dx;
        cur_dy = (lv > 0) ? (best_dy * 2) : best_dy;
    }

    for (int lv = 1; lv < levels; ++lv) {
        free((void *)r_pyr[lv]);
        free((void *)s_pyr[lv]);
    }
    if (err != R5_HDR_OK) return err;

    /* 在缩略图最高分辨率层做梯度亚像素精修 */
    float sub_dx = (float)cur_dx, sub_dy = (float)cur_dy, conf = 0.0f;
    refine_subpixel_grad(ref_y, src_y, w, h, cur_dx, cur_dy, &sub_dx, &sub_dy, &conf);

    float full_dx = sub_dx * scale;
    float full_dy = sub_dy * scale;

    /* 钳位在最大允许位移范围内；若置信度过低（纯白墙/全黑）回退零位移 */
    if (conf < 0.20f) {
        full_dx = 0.0f;
        full_dy = 0.0f;
    } else {
        if (full_dx > (float)max_full_shift) full_dx = (float)max_full_shift;
        if (full_dx < -(float)max_full_shift) full_dx = -(float)max_full_shift;
        if (full_dy > (float)max_full_shift) full_dy = (float)max_full_shift;
        if (full_dy < -(float)max_full_shift) full_dy = -(float)max_full_shift;
    }

    out_shift->dx = full_dx;
    out_shift->dy = full_dy;
    out_shift->confidence = conf;
    out_shift->is_tripod = (fabsf(full_dx) < 0.5f && fabsf(full_dy) < 0.5f) ? 1 : 0;
    return R5_HDR_OK;
}
