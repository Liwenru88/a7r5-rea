/* libjpeg-turbo 扫描线流式适配器：
 * 1. 1/8 硬件 DCT 缩放解码缩略图灰度（极快且几乎零内存）；
 * 2. 全尺寸按行流式解码到 16-bit RGB（8-bit 扩展 x * 257，无精度截断）；
 * 3. 完整提取并无损透传基准帧的 APP1(EXIF/XMP)、APP2(ICC)、APP13(IPTC) 元数据；
 * 4. 原子落盘：先写 .TMP，fflush + fsync 后 rename 覆盖目标路径，断电/取消绝不留残文件。
 */
#include "r5_hdr.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <jpeglib.h>

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf env;
} r5_jpeg_err_t;

static void r5_jpeg_error_exit(j_common_ptr cinfo) {
    r5_jpeg_err_t *err = (r5_jpeg_err_t *)cinfo->err;
    longjmp(err->env, 1);
}

typedef struct {
    int      marker;
    uint32_t len;
    uint8_t *data;
} r5_app_marker_t;

typedef struct {
    r5_app_marker_t *items;
    int              count;
} r5_marker_list_t;

static void marker_list_free(r5_marker_list_t *ml) {
    if (!ml) return;
    for (int i = 0; i < ml->count; ++i) free(ml->items[i].data);
    free(ml->items);
    ml->items = NULL;
    ml->count = 0;
}

typedef struct {
    const char *path;
    FILE       *fp;
    struct jpeg_decompress_struct cinfo;
    r5_jpeg_err_t jerr;
    int         opened;
    uint8_t    *row_buf8;
    r5_marker_list_t *capture_markers; /* 仅基准帧非空：抓取 EXIF/ICC */
} jpeg_src_impl_t;

static int jpeg_src_read_thumb_luma(r5_hdr_frame_src_t *self,
                                    uint32_t *out_w, uint32_t *out_h, uint8_t **out_buf) {
    jpeg_src_impl_t *im = (jpeg_src_impl_t *)self->impl;
    FILE *fp = fopen(im->path, "rb");
    if (!fp) return R5_HDR_ERR_IO;

    struct jpeg_decompress_struct cinfo;
    r5_jpeg_err_t jerr;
    uint8_t *buf = NULL;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = r5_jpeg_error_exit;
    if (setjmp(jerr.env)) {
        free(buf);
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return R5_HDR_ERR_DECODE;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    /* 基准帧顺带保存全部 APP1/APP2/APP13 元数据 */
    if (im->capture_markers) {
        jpeg_save_markers(&cinfo, JPEG_APP0 + 1, 0xFFFF);
        jpeg_save_markers(&cinfo, JPEG_APP0 + 2, 0xFFFF);
        jpeg_save_markers(&cinfo, JPEG_APP0 + 13, 0xFFFF);
    }
    jpeg_read_header(&cinfo, TRUE);

    if (im->capture_markers && im->capture_markers->count == 0) {
        int cnt = 0;
        for (jpeg_saved_marker_ptr m = cinfo.marker_list; m; m = m->next) cnt++;
        if (cnt > 0) {
            im->capture_markers->items = (r5_app_marker_t *)calloc((size_t)cnt, sizeof(r5_app_marker_t));
            if (im->capture_markers->items) {
                int idx = 0;
                for (jpeg_saved_marker_ptr m = cinfo.marker_list; m; m = m->next) {
                    uint8_t *cp = (uint8_t *)malloc(m->data_length);
                    if (cp) {
                        memcpy(cp, m->data, m->data_length);
                        im->capture_markers->items[idx].marker = m->marker;
                        im->capture_markers->items[idx].len = m->data_length;
                        im->capture_markers->items[idx].data = cp;
                        idx++;
                    }
                }
                im->capture_markers->count = idx;
            }
        }
    }

    /* 大图用 1/8 DCT 硬件缩放（61MP->1188px），中小图自动降缩放因子保证缩略图宽 >= 256 提升亚像素精度 */
    unsigned denom = 8;
    while (denom > 1 && cinfo.image_width / denom < 256) denom >>= 1;
    cinfo.scale_num = 1;
    cinfo.scale_denom = denom;
    cinfo.out_color_space = JCS_GRAYSCALE;
    cinfo.dct_method = JDCT_IFAST;
    jpeg_start_decompress(&cinfo);

    uint32_t w = cinfo.output_width;
    uint32_t h = cinfo.output_height;
    buf = (uint8_t *)malloc((size_t)w * h);
    if (!buf) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return R5_HDR_ERR_OOM;
    }

    while (cinfo.output_scanline < h) {
        JSAMPROW row = buf + (size_t)cinfo.output_scanline * w;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);

    *out_w = w;
    *out_h = h;
    *out_buf = buf;
    return R5_HDR_OK;
}

static int jpeg_src_open(r5_hdr_frame_src_t *self) {
    jpeg_src_impl_t *im = (jpeg_src_impl_t *)self->impl;
    im->fp = fopen(im->path, "rb");
    if (!im->fp) return R5_HDR_ERR_IO;

    im->cinfo.err = jpeg_std_error(&im->jerr.pub);
    im->jerr.pub.error_exit = r5_jpeg_error_exit;
    if (setjmp(im->jerr.env)) {
        jpeg_destroy_decompress(&im->cinfo);
        fclose(im->fp);
        im->fp = NULL;
        return R5_HDR_ERR_DECODE;
    }
    jpeg_create_decompress(&im->cinfo);
    jpeg_stdio_src(&im->cinfo, im->fp);
    jpeg_read_header(&im->cinfo, TRUE);
    im->cinfo.out_color_space = JCS_RGB;
    im->cinfo.dct_method = JDCT_ISLOW;
    jpeg_start_decompress(&im->cinfo);
    im->row_buf8 = (uint8_t *)malloc((size_t)im->cinfo.output_width * 3);
    if (!im->row_buf8) {
        jpeg_destroy_decompress(&im->cinfo);
        fclose(im->fp);
        im->fp = NULL;
        return R5_HDR_ERR_OOM;
    }
    im->opened = 1;
    return R5_HDR_OK;
}

static int jpeg_src_read_rows_u16(r5_hdr_frame_src_t *self, uint16_t *rgb_u16, uint32_t count) {
    jpeg_src_impl_t *im = (jpeg_src_impl_t *)self->impl;
    if (!im->opened) return R5_HDR_ERR_DECODE;
    if (setjmp(im->jerr.env)) return R5_HDR_ERR_DECODE;

    uint32_t w3 = im->cinfo.output_width * 3;
    for (uint32_t r = 0; r < count; ++r) {
        if (im->cinfo.output_scanline >= im->cinfo.output_height) return R5_HDR_ERR_DECODE;
        JSAMPROW row = im->row_buf8;
        jpeg_read_scanlines(&im->cinfo, &row, 1);
        uint16_t *dst = rgb_u16 + (size_t)r * w3;
        for (uint32_t i = 0; i < w3; ++i) {
            uint16_t v = im->row_buf8[i];
            dst[i] = (uint16_t)((v << 8) | v);
        }
    }
    return R5_HDR_OK;
}

static void jpeg_src_close(r5_hdr_frame_src_t *self) {
    jpeg_src_impl_t *im = (jpeg_src_impl_t *)self->impl;
    if (!im) return;
    if (im->opened) {
        if (!setjmp(im->jerr.env)) {
            if (im->cinfo.output_scanline >= im->cinfo.output_height) {
                jpeg_finish_decompress(&im->cinfo);
            } else {
                jpeg_abort_decompress(&im->cinfo);
            }
        }
        jpeg_destroy_decompress(&im->cinfo);
        im->opened = 0;
    }
    free(im->row_buf8);
    im->row_buf8 = NULL;
    if (im->fp) {
        fclose(im->fp);
        im->fp = NULL;
    }
}

typedef struct {
    const char *final_path;
    char       *tmp_path;
    int         quality;
    const r5_marker_list_t *markers;
    FILE       *fp;
    struct jpeg_compress_struct cinfo;
    r5_jpeg_err_t jerr;
    int         opened;
    uint8_t    *row_buf8;
} jpeg_dst_impl_t;

static int jpeg_dst_open(r5_hdr_frame_dst_t *self, uint32_t width, uint32_t height, r5_hdr_color_t color) {
    (void)color;
    jpeg_dst_impl_t *im = (jpeg_dst_impl_t *)self->impl;
    size_t plen = strlen(im->final_path);
    im->tmp_path = (char *)malloc(plen + 8);
    if (!im->tmp_path) return R5_HDR_ERR_OOM;
    snprintf(im->tmp_path, plen + 8, "%s.TMP", im->final_path);

    im->fp = fopen(im->tmp_path, "wb");
    if (!im->fp) return R5_HDR_ERR_IO;

    im->cinfo.err = jpeg_std_error(&im->jerr.pub);
    im->jerr.pub.error_exit = r5_jpeg_error_exit;
    if (setjmp(im->jerr.env)) {
        jpeg_destroy_compress(&im->cinfo);
        fclose(im->fp);
        im->fp = NULL;
        unlink(im->tmp_path);
        return R5_HDR_ERR_ENCODE;
    }

    jpeg_create_compress(&im->cinfo);
    jpeg_stdio_dest(&im->cinfo, im->fp);
    im->cinfo.image_width = width;
    im->cinfo.image_height = height;
    im->cinfo.input_components = 3;
    im->cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&im->cinfo);
    /* 4:2:2 / 4:4:4 极高质量保留色彩边缘细节 */
    im->cinfo.comp_info[0].h_samp_factor = 1;
    im->cinfo.comp_info[0].v_samp_factor = 1;
    jpeg_set_quality(&im->cinfo, im->quality > 0 ? im->quality : 95, TRUE);
    im->cinfo.dct_method = JDCT_ISLOW;
    jpeg_start_compress(&im->cinfo, TRUE);

    /* 透传原片 EXIF / ICC / IPTC 标记 */
    if (im->markers) {
        for (int i = 0; i < im->markers->count; ++i) {
            jpeg_write_marker(&im->cinfo, im->markers->items[i].marker,
                              im->markers->items[i].data, im->markers->items[i].len);
        }
    }

    im->row_buf8 = (uint8_t *)malloc((size_t)width * 3);
    if (!im->row_buf8) {
        jpeg_destroy_compress(&im->cinfo);
        fclose(im->fp);
        im->fp = NULL;
        unlink(im->tmp_path);
        return R5_HDR_ERR_OOM;
    }
    im->opened = 1;
    return R5_HDR_OK;
}

static int jpeg_dst_write_rows_u16(r5_hdr_frame_dst_t *self, const uint16_t *rgb_u16, uint32_t count) {
    jpeg_dst_impl_t *im = (jpeg_dst_impl_t *)self->impl;
    if (!im->opened) return R5_HDR_ERR_ENCODE;
    if (setjmp(im->jerr.env)) return R5_HDR_ERR_ENCODE;

    uint32_t w3 = im->cinfo.image_width * 3;
    for (uint32_t r = 0; r < count; ++r) {
        const uint16_t *src = rgb_u16 + (size_t)r * w3;
        for (uint32_t i = 0; i < w3; ++i) {
            uint32_t v = ((uint32_t)src[i] * 255u + 32768u) / 65535u;
            im->row_buf8[i] = (uint8_t)(v > 255u ? 255u : v);
        }
        JSAMPROW row = im->row_buf8;
        jpeg_write_scanlines(&im->cinfo, &row, 1);
    }
    return R5_HDR_OK;
}

static int jpeg_dst_close(r5_hdr_frame_dst_t *self, int commit) {
    jpeg_dst_impl_t *im = (jpeg_dst_impl_t *)self->impl;
    int rc = R5_HDR_OK;
    if (im->opened) {
        if (commit) {
            if (setjmp(im->jerr.env)) {
                rc = R5_HDR_ERR_ENCODE;
            } else {
                jpeg_finish_compress(&im->cinfo);
            }
        } else {
            jpeg_abort_compress(&im->cinfo);
        }
        jpeg_destroy_compress(&im->cinfo);
        im->opened = 0;
    }
    free(im->row_buf8);
    im->row_buf8 = NULL;
    if (im->fp) {
        if (commit && rc == R5_HDR_OK) {
            if (fflush(im->fp) != 0 || fsync(fileno(im->fp)) != 0) rc = R5_HDR_ERR_IO;
        }
        if (fclose(im->fp) != 0 && commit) rc = R5_HDR_ERR_IO;
        im->fp = NULL;
    }
    if (im->tmp_path) {
        if (commit && rc == R5_HDR_OK) {
            if (rename(im->tmp_path, im->final_path) != 0) {
                unlink(im->tmp_path);
                rc = R5_HDR_ERR_IO;
            }
        } else {
            unlink(im->tmp_path);
        }
        free(im->tmp_path);
        im->tmp_path = NULL;
    }
    return rc;
}

static int probe_jpeg_dims(const char *path, uint32_t *w, uint32_t *h) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return R5_HDR_ERR_IO;
    struct jpeg_decompress_struct cinfo;
    r5_jpeg_err_t jerr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = r5_jpeg_error_exit;
    if (setjmp(jerr.env)) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return R5_HDR_ERR_DECODE;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);
    *w = cinfo.image_width;
    *h = cinfo.image_height;
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);
    return R5_HDR_OK;
}

int r5_hdr_merge_jpeg_files(const char *const *in_paths, const float *ev_offsets,
                            int num_frames, const char *out_path, int jpeg_quality,
                            const r5_hdr_config_t *cfg_in,
                            const r5_hdr_callbacks_t *cb,
                            r5_hdr_stats_t *stats) {
    if (!in_paths || !out_path || num_frames < 2 || num_frames > 9) return R5_HDR_ERR_PARAM;

    r5_hdr_frame_src_t srcs[9];
    jpeg_src_impl_t impls[9];
    r5_marker_list_t markers = {0};
    memset(srcs, 0, sizeof(srcs));
    memset(impls, 0, sizeof(impls));

    int ref_idx = (cfg_in && cfg_in->ref_index >= 0 && cfg_in->ref_index < num_frames) ? cfg_in->ref_index : 0;
    if (ev_offsets && (!cfg_in || cfg_in->ref_index < 0)) {
        float best = ev_offsets[0] < 0 ? -ev_offsets[0] : ev_offsets[0];
        for (int k = 1; k < num_frames; ++k) {
            float e = ev_offsets[k] < 0 ? -ev_offsets[k] : ev_offsets[k];
            if (e < best) { best = e; ref_idx = k; }
        }
    }

    for (int k = 0; k < num_frames; ++k) {
        uint32_t w = 0, h = 0;
        int rc = probe_jpeg_dims(in_paths[k], &w, &h);
        if (rc != R5_HDR_OK) return rc;
        impls[k].path = in_paths[k];
        impls[k].capture_markers = (k == ref_idx) ? &markers : NULL;
        srcs[k].width = w;
        srcs[k].height = h;
        srcs[k].ev_offset = ev_offsets ? ev_offsets[k] : (float)(k - num_frames / 2);
        srcs[k].read_thumb_luma = jpeg_src_read_thumb_luma;
        srcs[k].open_stream = jpeg_src_open;
        srcs[k].read_rows_u16 = jpeg_src_read_rows_u16;
        srcs[k].close_stream = jpeg_src_close;
        srcs[k].impl = &impls[k];
    }

    jpeg_dst_impl_t dimpl;
    memset(&dimpl, 0, sizeof(dimpl));
    dimpl.final_path = out_path;
    dimpl.quality = jpeg_quality > 0 ? jpeg_quality : 95;
    dimpl.markers = &markers;

    r5_hdr_frame_dst_t dst;
    memset(&dst, 0, sizeof(dst));
    dst.open_stream = jpeg_dst_open;
    dst.write_rows_u16 = jpeg_dst_write_rows_u16;
    dst.close_stream = jpeg_dst_close;
    dst.impl = &dimpl;

    int rc = r5_hdr_merge_streams(srcs, num_frames, &dst, cfg_in, cb, stats);
    marker_list_free(&markers);
    return rc;
}
