#ifndef R5_HDR_H
#define R5_HDR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 自动 HDR 菜单第 4 项风格预设（与阶段曝光设置菜单直接对应） */
typedef enum {
    R5_HDR_MODE_OFF      = 0, /* 关 */
    R5_HDR_MODE_NATURAL  = 1, /* 开（自然）：标准 Mertens 曝光融合 */
    R5_HDR_MODE_ENHANCED = 2, /* 开（增强）：强化局部对比度与微反差 */
    R5_HDR_MODE_DEHOST   = 3, /* 开（防重影）：基准帧强锚定，抑制运动重影 */
} r5_hdr_mode_t;

/* 色彩与位深管线 */
typedef enum {
    R5_HDR_COLOR_SDR_8BIT  = 0, /* JPEG / SDR HEIF：多分辨率曝光融合 */
    R5_HDR_COLOR_SDR_10BIT = 1, /* SDR 10-bit HEIF：16-bit 精度曝光融合 */
    R5_HDR_COLOR_HLG_10BIT = 2, /* BT.2100 HLG 10-bit HEIF：逆 EOTF 线性域合并 */
} r5_hdr_color_t;

/* 合成进度阶段（驱动全屏进度页与角落胶囊） */
typedef enum {
    R5_HDR_STAGE_INIT    = 0, /* 初始化与元信息校验 */
    R5_HDR_STAGE_ALIGN   = 1, /* 1/8 缩略图对齐与三脚架判定 */
    R5_HDR_STAGE_FUSE    = 2, /* 滚动行金字塔流式融合与编码 */
    R5_HDR_STAGE_FINAL   = 3, /* 落盘刷新与 SIDB 回放注册 */
    R5_HDR_STAGE_DONE    = 4, /* 完成 */
    R5_HDR_STAGE_CANCEL  = 5, /* 用户取消或电源/拔卡中止 */
    R5_HDR_STAGE_ERROR   = 6, /* 运行错误 */
} r5_hdr_stage_t;

/* 帧级对齐结果（相对于 0 EV 基准帧的整数与亚像素位移） */
typedef struct {
    float dx;          /* 水平位移（像素） */
    float dy;          /* 垂直位移（像素） */
    float confidence;  /* 对齐置信度 0.0~1.0 */
    int   is_tripod;   /* 1 = 三脚架无损直通（|dx|,|dy| < 0.5px） */
} r5_hdr_shift_t;

/* 进度与控制回调接口（全屏进度页 / 后台暂停 / 取消 / 动态核数） */
typedef struct {
    /* 进度通知：percent 取值 0..100 */
    void (*on_progress)(void *user, r5_hdr_stage_t stage, int percent, int is_tripod);
    /* 非零表示应立刻中止并清理临时文件（用户取消 / 关机 / 退卡） */
    int  (*should_cancel)(void *user);
    /* 非零表示 CP 正在连拍写卡，应在当前 16 行边界主动让权暂停 */
    int  (*should_pause)(void *user);
    /* 返回 1 表示前台全屏等待（允许 3 核全速），0 表示已切后台（降档 1~2 核低优先级） */
    int  (*is_foreground)(void *user);
    void *user;
} r5_hdr_callbacks_t;

/* 通用流式图像输入源（支持 JPEG 扫描线 / HEIF 硬件解码平面 / 内存测试缓冲） */
typedef struct r5_hdr_frame_src r5_hdr_frame_src_t;
struct r5_hdr_frame_src {
    uint32_t width;
    uint32_t height;
    float    ev_offset; /* 相对基准帧的 EV 偏移（如 -1.0, 0.0, +1.0） */
    /* 读取缩略图灰度行（用于 1/8 快速对齐），返回 0 成功 */
    int (*read_thumb_luma)(r5_hdr_frame_src_t *self, uint32_t *out_w, uint32_t *out_h, uint8_t **out_buf);
    /* 开启全尺寸流式顺序解码 */
    int (*open_stream)(r5_hdr_frame_src_t *self);
    /* 读取最多 count 行到 16-bit 交错 RGB 缓冲（值域 0..65535，每像素 3 x uint16_t） */
    int (*read_rows_u16)(r5_hdr_frame_src_t *self, uint16_t *rgb_u16, uint32_t count);
    /* 关闭全尺寸流式解码并释放内部解码缓冲 */
    void (*close_stream)(r5_hdr_frame_src_t *self);
    void *impl;
};

/* 通用流式图像输出目标 */
typedef struct r5_hdr_frame_dst r5_hdr_frame_dst_t;
struct r5_hdr_frame_dst {
    int  (*open_stream)(r5_hdr_frame_dst_t *self, uint32_t width, uint32_t height, r5_hdr_color_t color);
    int  (*write_rows_u16)(r5_hdr_frame_dst_t *self, const uint16_t *rgb_u16, uint32_t count);
    int  (*close_stream)(r5_hdr_frame_dst_t *self, int commit);
    void *impl;
};

/* 引擎配置参数 */
typedef struct {
    r5_hdr_mode_t  mode;             /* 风格档位 */
    r5_hdr_color_t color;            /* SDR 8/10-bit 或 HLG 10-bit */
    int            pyramid_levels;   /* 金字塔层数：默认 6（33MB）或 7（44MB），范围 3..7 */
    int            max_align_shift;  /* 允许的最大手持纵向/横向位移像素（默认 48，三脚架自动缩为 0） */
    int            fg_threads;       /* 前台线程数（默认 3） */
    int            bg_threads;       /* 后台线程数（默认 1 或 2） */
    int            ref_index;        /* 基准帧（0 EV）索引，-1 表示自动按最小 |ev_offset| 选择 */
    int            force_no_align;   /* 1 = 强制跳过对齐（用于基准对比） */
} r5_hdr_config_t;

/* 统计与诊断输出（便于离线验证与真机调优） */
typedef struct {
    uint32_t width;
    uint32_t height;
    int      num_frames;
    int      ref_index;
    int      pyramid_levels;
    int      is_tripod;
    r5_hdr_shift_t shifts[9];
    size_t   peak_alloc_bytes;       /* 引擎自身追踪的峰值堆内存 */
    double   align_ms;
    double   fuse_ms;
    double   total_ms;
} r5_hdr_stats_t;

/* 返回码 */
enum {
    R5_HDR_OK         = 0,
    R5_HDR_ERR_PARAM  = -1,
    R5_HDR_ERR_OOM    = -2,
    R5_HDR_ERR_IO     = -3,
    R5_HDR_ERR_DECODE = -4,
    R5_HDR_ERR_ENCODE = -5,
    R5_HDR_ERR_CANCEL = -6,
};

/* 初始化默认最优配置（滚动行金字塔 6 层 + 前台 3 核 / 后台 1 核） */
void r5_hdr_config_default(r5_hdr_config_t *cfg);

/* Ward MTB + 亚像素对齐估计（输入为 1/8 缩略图灰度平面，scale 为缩放倍率如 8.0） */
int r5_hdr_estimate_shift_mtb(const uint8_t *ref_y, const uint8_t *src_y,
                              uint32_t w, uint32_t h, float scale,
                              int max_full_shift, r5_hdr_shift_t *out_shift);

/* 核心流式滚动行金字塔 HDR 融合入口 */
int r5_hdr_merge_streams(r5_hdr_frame_src_t *srcs, int num_frames,
                         r5_hdr_frame_dst_t *dst,
                         const r5_hdr_config_t *cfg,
                         const r5_hdr_callbacks_t *cb,
                         r5_hdr_stats_t *stats);

/* JPEG 文件级快捷封装（含 EXIF/ICC 完整透传与原子落盘） */
int r5_hdr_merge_jpeg_files(const char *const *in_paths, const float *ev_offsets,
                            int num_frames, const char *out_path, int jpeg_quality,
                            const r5_hdr_config_t *cfg,
                            const r5_hdr_callbacks_t *cb,
                            r5_hdr_stats_t *stats);

#ifdef __cplusplus
}
#endif

#endif /* R5_HDR_H */
