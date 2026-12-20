#ifndef R5_HDR_AP_PROTOCOL_H
#define R5_HDR_AP_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

/* 菜单第 4 项（mkey=0x012a, apid=0x05ee）可选档位，与 r5_hdr_mode_t 一一对应 */
#define R5_HDR_MENU_OFF       0u
#define R5_HDR_MENU_NATURAL   1u
#define R5_HDR_MENU_ENHANCED  2u
#define R5_HDR_MENU_DEGHOST   3u

/* AP 交互 UI 状态机 */
#define R5_HDR_UI_IDLE        0u /* 未合成（若开启自动HDR且在连续阶段曝光，角落显示待命角标） */
#define R5_HDR_UI_MODAL       1u /* 拍完自动弹出全屏进度页（可按 MENU/返回 或 半按快门 S1 切后台） */
#define R5_HDR_UI_BACKGROUND  2u /* 已切回取景页，角落显示极小胶囊 HDR 64% */
#define R5_HDR_UI_DONE_TOAST  3u /* 合成完成短时提示（自动归位） */
#define R5_HDR_UI_ERR_TOAST   4u /* 跳过/取消/出错短时提示（原片完整无损） */

/* 四语种索引（经 appFw.so 0x07f22318 与 wfm2_ap.c 实证完全一致） */
#define R5_HDR_LANG_JA        1u
#define R5_HDR_LANG_ZHTW     24u
#define R5_HDR_LANG_ZHCN     25u

/* 专属菜单 string_id（经验证在原厂 4.00 appFw.so 中出现次数为 0，零碰撞） */
#define R5_HDR_STRID_TITLE       0x021c6291u /* 复用休眠槽 desc_012a 原标题 ID */
#define R5_HDR_STRID_HELP        0x021c6292u /* 复用休眠槽 desc_012a 原说明 ID */
#define R5_HDR_STRID_OPT_BASE    0x02fe7700u /* 0..3: 选项名；4..7: 选项帮助说明 */
#define R5_HDR_STRID_OPT_OFF     0x02fe7700u
#define R5_HDR_STRID_OPT_NAT     0x02fe7701u
#define R5_HDR_STRID_OPT_ENH     0x02fe7702u
#define R5_HDR_STRID_OPT_DEGH    0x02fe7703u
#define R5_HDR_STRID_HLP_OFF     0x02fe7704u
#define R5_HDR_STRID_HLP_NAT     0x02fe7705u
#define R5_HDR_STRID_HLP_ENH     0x02fe7706u
#define R5_HDR_STRID_HLP_DEGH    0x02fe7707u

/* 连续阶段曝光原厂 drive_mode 与 bracket_mode 枚举实证值 */
#define R5_SONY_DRIVE_CONT_BRACKET 8u
#define R5_SONY_BRACKET_MODE_CONT  0u

/* 顶层 Overlay Sprite 最大矩形槽位（全屏遮罩 + 卡片 + 进度条 + 5x7 像素字形） */
#define R5_HDR_OSD_MAX_RECTS   384u
/* 原厂实证对象大小：Widget = 0x1b8 (440B), Sprite = 0xf8 (248B) */
#define R5_HDR_WIDGET_STORAGE  512u
#define R5_HDR_SPRITE_STORAGE  256u

/* 单组包围合成作业（最多 9 张，环形队列最多排 3 组防 OOM） */
#define R5_HDR_MAX_SHOTS      9u
#define R5_HDR_QUEUE_CAP      3u
#define R5_HDR_PATH_MAX       64u

/* 面板按键码区间（基于 appFw.so 0x3720018 实证键表） */
#define R5_HDR_KEY_PANEL_LO   0x04000000u
#define R5_HDR_KEY_PANEL_HI   0x07000000u
#define R5_HDR_KEY_DELETE_A   0x04000014u
#define R5_HDR_KEY_DELETE_B   0x04000028u

typedef struct {
    uint32_t media_id;      /* 0=Slot1 (A:), 1=Slot2 (B:) */
    uint32_t mode;          /* 1=自然, 2=增强, 3=防重影 */
    uint32_t ev_width_id;   /* 0..11 对应 CP 12 档 EV 表 */
    uint32_t bracket_order; /* 0: 0->- ->+, 1: - ->0->+, 2: 2+, 3: 2- */
    uint32_t shot_count;    /* 2/3/5/7/9 */
    uint32_t is_heif;       /* 0=JPEG, 1=HEIF (.HIF) */
    uint32_t is_hlg;        /* 0=SDR, 1=HLG 10-bit */
    char     folder[16];    /* 如 "100MSDCF" */
    char     prefix[8];     /* 如 "DSC0" */
    uint16_t file_nums[R5_HDR_MAX_SHOTS];
    char     paths[R5_HDR_MAX_SHOTS][R5_HDR_PATH_MAX];
} r5_hdr_job_t;

/* AP 侧共享运行时状态（存放于独立 64 KiB AP_RW BSS 中，零初始化数据节） */
typedef struct {
    /* 1. 来自 set_drive_mode_i / set_bracket_mode_i 的实时拍摄配置 */
    uint32_t cur_drive_mode;    /* 8 = 连续阶段曝光 */
    uint32_t cur_bracket_mode;  /* 0 = 连续阶段曝光 */
    uint32_t cur_ev_width;      /* 0..11 */
    uint32_t cur_target_shots;  /* 2/3/5/7/9 */
    uint32_t cur_bracket_order; /* 0..3 */

    /* 2. 落盘收集状态（由 mpr::RecordStill Hook 驱动） */
    uint32_t collected_count;
    uint32_t collected_media;   /* 0=Slot1, 1=Slot2 */
    uint32_t collected_is_heif; /* 0=JPEG, 1=HEIF */
    uint32_t write_busy;        /* CP 写卡缓冲非空标志（后台让权门控） */

    /* 3. UI 交互状态（全屏页 / 切后台 / 进度 / 完成提示） */
    uint32_t ui_state;          /* R5_HDR_UI_* */
    uint32_t ui_stage;          /* r5_hdr_stage_t */
    uint32_t ui_percent;        /* 0..100 */
    uint32_t ui_is_tripod;      /* 1=三脚架无损直通 */
    uint32_t ui_active_mode;    /* 当前执行中的风格 1..3 */
    uint32_t ui_toast_ticks;    /* 提示倒计时帧数 */
    uint32_t ui_queued_extra;   /* 队列中等待的额外组数 */
    uint32_t req_cancel;        /* 1=用户按删除键或关机请求中止 */
    uint32_t is_foreground;     /* 1=前台3核全速, 0=后台1核让权 */
    uint32_t swallowed_key;     /* 刚在全屏模态页吞掉的按键按下码（配对吞掉 key-up） */

    /* 4. 顶层 Overlay 渲染对象状态（UI 主线程独占访问） */
    uint32_t osd_init_state;    /* 0=未初始化, 1=已就绪, 2=初始化失败禁止重试 */
    uint32_t osd_layer_id;
    void    *osd_layer;
    uint32_t osd_last_sig;      /* 上次渲染状态签名，无变化时零绘制开销 */
    uint16_t osd_prev_rects;    /* 上次有效矩形数，用于最小化清理 */
    uint16_t osd_pad;
    uint8_t  osd_widget_buf[R5_HDR_WIDGET_STORAGE] __attribute__((aligned(16)));
    uint8_t  osd_sprite_buf[R5_HDR_SPRITE_STORAGE] __attribute__((aligned(16)));

    /* 5. 任务环形队列与工作线程控制 */
    uint32_t q_head;
    uint32_t q_tail;
    uint32_t worker_started;
    uint32_t jobs_completed;
    uint32_t jobs_failed;
    int32_t  last_rc;
    char     last_out_name[24]; /* 如 "DSC01235.JPG" */
    r5_hdr_job_t queue[R5_HDR_QUEUE_CAP];

    /* 6. 实机底层 I/O 诊断字段（追加在末尾，保持既有偏移完全不变） */
    int32_t  diag_fsys_open_rc;  /* 最近一次输出临时文件 Fsys_Open 原始返回码 */
    int32_t  diag_fsys_write_rc; /* 最近一次 Fsys_Write 失败时的原始返回码 */
    uint32_t diag_fsys_written;  /* 最近一次作业累计写入输出文件的字节数 */
    uint32_t diag_fail_step;     /* 1=扫描原片, 2=打开临时文件, 3=融合编码, 4=重命名, 5=成功 */
} r5_hdr_ap_state_t;

/* -----------------------------------------------------------------------
 * libmpr.so 原生 SIDB 注册结构体（基于 4.00 libmpr.so 0x000b98a0 与 0x000bc430 实证）
 * 用于将合成后的 JPEG/HEIF 立即写入索尼影像数据库，实现机内回放立即可见。
 * ----------------------------------------------------------------------- */
typedef struct {
    char    *ptr;
    uint64_t len;
    char     local_buf[16];
} r5_cxx11_string_t; /* libstdc++ GCC5+ std::__cxx11::basic_string<char> 32 字节标准 ABI */

_Static_assert(sizeof(r5_cxx11_string_t) == 32, "std::string ABI size must be 32 bytes");

typedef struct {
    uint64_t          reserved0;   /* +0x00 */
    r5_cxx11_string_t folder_name; /* +0x08: 如 "100MSDCF" */
    uint8_t           attr_flag;   /* +0x28: 文件夹属性位 */
    uint8_t           pad[7];
} r5_mpr_existed_folder_t;

_Static_assert(offsetof(r5_mpr_existed_folder_t, folder_name) == 0x08, "ExistedFolderInfo+0x08");
_Static_assert(offsetof(r5_mpr_existed_folder_t, attr_flag) == 0x28, "ExistedFolderInfo+0x28");

typedef struct {
    uint8_t  present; /* +0x00: 1=存在该格式文件 */
    char     ext[7];  /* +0x01: 大写扩展名如 "JPG" / "HIF" / "ARW" */
    uint64_t size;    /* +0x08: 文件字节大小 */
} r5_mpr_ext_slot_t;

_Static_assert(sizeof(r5_mpr_ext_slot_t) == 16, "ext slot size 16");

typedef struct {
    uint16_t          file_number; /* +0x00: DCF 4位编号 (1..9999) */
    uint8_t           pad0[6];
    r5_cxx11_string_t file_prefix; /* +0x08: 4字符前缀如 "DSC0" */
    uint64_t          local_time;  /* +0x28: DefStruct::LocalTime */
    uint32_t          time_extra;  /* +0x30 */
    uint8_t           attr;        /* +0x34 */
    uint8_t           flag_prot;   /* +0x35 */
    uint8_t           flag_ro;     /* +0x36 */
    uint8_t           pad1;
    r5_mpr_ext_slot_t slot_jpg;    /* +0x38: JPG */
    r5_mpr_ext_slot_t slot_arw;    /* +0x48: ARW */
    r5_mpr_ext_slot_t slot_hif;    /* +0x58: HIF (0x000bc430 实证) */
    r5_mpr_ext_slot_t slot_wav;    /* +0x68: WAV */
} r5_mpr_existed_file_t;

_Static_assert(offsetof(r5_mpr_existed_file_t, file_prefix) == 0x08, "ExistedFileInfo+0x08");
_Static_assert(offsetof(r5_mpr_existed_file_t, local_time) == 0x28, "ExistedFileInfo+0x28");
_Static_assert(offsetof(r5_mpr_existed_file_t, slot_jpg) == 0x38, "ExistedFileInfo+0x38 JPG");
_Static_assert(offsetof(r5_mpr_existed_file_t, slot_arw) == 0x48, "ExistedFileInfo+0x48 ARW");
_Static_assert(offsetof(r5_mpr_existed_file_t, slot_hif) == 0x58, "ExistedFileInfo+0x58 HIF");
_Static_assert(offsetof(r5_mpr_existed_file_t, slot_wav) == 0x68, "ExistedFileInfo+0x68 WAV");

#endif /* R5_HDR_AP_PROTOCOL_H */
