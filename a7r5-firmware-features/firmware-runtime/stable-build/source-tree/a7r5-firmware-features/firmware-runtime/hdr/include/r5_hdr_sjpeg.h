#ifndef R5_HDR_SJPEG_H
#define R5_HDR_SJPEG_H

#include <stddef.h>
#include <stdint.h>
#include "r5_hdr.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 零外部依赖纯 C 流式 Baseline JPEG 编解码器（专为相机 AP 静态链接段设计）
 * 特点：
 *   1. 解码端按 MCU 行（8/16 行）流式输出 RGB24，61MP 峰值内存 < 1.8 MB；
 *   2. 支持 4:4:4 / 4:2:2 / 4:2:0 / 灰度 Baseline JPEG，完整覆盖索尼机身 JPEG；
 *   3. 支持 1/8 DC-only 极速缩略图解码（供 MTB 对齐直接调用，无需 IDCT）；
 *   4. 自动捕获并原样透传 APP1 (EXIF) / APP2 (ICC) / APP13 (IPTC) 元数据；
 *   5. 编码端按 8/16 行流式 FDCT + 量化 + 霍夫曼打包，默认 4:2:2 高质量输出。
 * ============================================================================ */

typedef size_t (*r5_sjpeg_read_fn)(void *ctx, uint8_t *buf, size_t max_len);
typedef int    (*r5_sjpeg_write_fn)(void *ctx, const uint8_t *buf, size_t len);
typedef int    (*r5_sjpeg_rewind_fn)(void *ctx);

/* 透传元数据段容器（APP1 EXIF / APP2 ICC / APP13 IPTC） */
#define R5_SJPEG_MAX_META_SEGS 8u
#define R5_SJPEG_MAX_META_BYTES (256u * 1024u)

typedef struct {
    uint8_t  marker; /* 0xE1 / 0xE2 / 0xED */
    uint8_t  pad[3];
    uint32_t offset;
    uint32_t length;
} r5_sjpeg_meta_seg_t;

typedef struct {
    uint8_t            *buf;
    uint32_t            used;
    uint32_t            cap;
    uint32_t            seg_count;
    r5_sjpeg_meta_seg_t segs[R5_SJPEG_MAX_META_SEGS];
} r5_sjpeg_meta_t;

void r5_sjpeg_meta_init(r5_sjpeg_meta_t *m);
void r5_sjpeg_meta_free(r5_sjpeg_meta_t *m);

/* ---- 流式解码器 ---- */
typedef struct r5_sjpeg_dec r5_sjpeg_dec_t;

/* 创建并解析 JPEG 头（可选提取 APP1/APP2/APP13 元数据到 meta） */
r5_sjpeg_dec_t *r5_sjpeg_dec_open(r5_sjpeg_read_fn read_cb,
                                  void *io_ctx,
                                  r5_sjpeg_meta_t *meta_out,
                                  int dc_only_1_8);

void     r5_sjpeg_dec_get_info(const r5_sjpeg_dec_t *dec, uint32_t *out_w, uint32_t *out_h);
/* 读取下一行 RGB24（长度 = out_w * 3），成功返回 0 */
int      r5_sjpeg_dec_read_row(r5_sjpeg_dec_t *dec, uint8_t *rgb_row);
void     r5_sjpeg_dec_close(r5_sjpeg_dec_t *dec);

/* ---- 流式编码器 ---- */
typedef struct r5_sjpeg_enc r5_sjpeg_enc_t;

r5_sjpeg_enc_t *r5_sjpeg_enc_open(r5_sjpeg_write_fn write_cb,
                                  void *io_ctx,
                                  uint32_t width,
                                  uint32_t height,
                                  int quality,
                                  const r5_sjpeg_meta_t *meta_in);

int      r5_sjpeg_enc_write_row(r5_sjpeg_enc_t *enc, const uint8_t *rgb_row);
int      r5_sjpeg_enc_finish(r5_sjpeg_enc_t *enc);
void     r5_sjpeg_enc_close(r5_sjpeg_enc_t *enc);

/* ---- 通用流式多帧 HDR 融合桥接（基于回调，主机与相机 Fsys 共享同一条代码路径） ---- */
typedef struct {
    void              *io_ctx;
    r5_sjpeg_read_fn   read_cb;
    r5_sjpeg_rewind_fn rewind_cb;
    float              ev_offset;
} r5_sjpeg_stream_in_t;

int r5_hdr_merge_sjpeg_streams(const r5_sjpeg_stream_in_t *inputs,
                               uint32_t num_frames,
                               r5_sjpeg_write_fn out_write_cb,
                               void *out_io_ctx,
                               int jpeg_quality,
                               const r5_hdr_config_t *cfg,
                               const r5_hdr_callbacks_t *cb,
                               r5_hdr_stats_t *stats);

#ifdef __cplusplus
}
#endif

#endif /* R5_HDR_SJPEG_H */
