/* A7R V 连续阶段曝光「自动 HDR 合成」AP 侧驻留核心：
 * 1. 提供「阶段曝光设置」菜单第 4 项（mkey=0x012a, apid=0x05ee）四语文本；
 * 2. 零侵入捕获 set_drive_mode_i / set_bracket_mode_i / mpr::RecordStill 完成事件；
 * 3. 管理全屏模态合成进度页 / MENU 与 S1 切后台 / DELETE 取消状态机；
 * 4. 在 UI 主线程顶层独立 Layer 上用纯 Sprite + 5x7 点阵像素渲染全屏进度页、后台角落胶囊与待命角标。
 */
#include "r5_hdr_ap_protocol.h"

/* 原厂全局参数符号（由 hdr/patch.py 在静态链接阶段绑定） */
extern const volatile uint32_t hdr_native_05ee_val __attribute__((visibility("hidden"))); /* apid=0x05ee 用户/NVRAM槽 @ 0x07f1f068 */
extern const volatile uint32_t hdr_native_lang_val __attribute__((visibility("hidden"))); /* 语言索引 @ 0x07f22318 */
extern const volatile uint32_t hdr_native_direction_val __attribute__((visibility("hidden"))); /* 屏幕方向 @ 0x08014ed8 (0=横屏,1/2=竖屏) */

/* 后台工作线程入队接口（r5_hdr_ap_worker.c） */
extern int hdr_worker_enqueue_job(const r5_hdr_job_t *job) __attribute__((visibility("hidden")));

/* 原厂 UI / Sprite .plt 绑定（与 wfm2_ap.c 完全一致的已实证 PLT 地址） */
struct hdr_vec2 { float x; float y; };
struct hdr_ccolor { uint64_t opaque; };

extern void *ap_plt_memset(void *dst, int v, size_t n);
extern void *ap_plt_ux_wgtsys(void);
extern uint32_t ap_plt_core_id_gen(const char *name);
extern void *ap_plt_wgtsys_create_layer(void *wgtsys, const uint32_t *id);
extern void  ap_plt_widget_ctor(void *widget);
extern void  ap_plt_widget_set_size(void *widget, float w, float h);
extern void  ap_plt_widget_set_pos(void *widget, const struct hdr_vec2 *pos);
extern void  ap_plt_widget_set_mode(void *widget, uint32_t mode);
extern void  ap_plt_sprite_ctor(void *sprite);
extern void  ap_plt_init_sprite(void *widget, void *sprite, uint16_t rect_count);
extern void  ap_plt_vec2_init(struct hdr_vec2 *out, float x, float y);
extern void  ap_plt_set_rect_pos(void *sprite, uint16_t idx, const struct hdr_vec2 *pos);
extern void  ap_plt_set_rect_size(void *sprite, uint16_t idx, float w, float h);
extern void  ap_plt_ccolor_init(struct hdr_ccolor *out, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
extern void  ap_plt_set_rect_color(void *sprite, uint16_t idx, const struct hdr_ccolor *color);

/* 驻留于独立 64 KiB AP_RW BSS 段的全局状态（零初始化数据节，满足严格 PIE 约束） */
__attribute__((visibility("protected"), section(".bss.hdr_ap_state")))
r5_hdr_ap_state_t g_r5_hdr_state;

static inline uint32_t hdr_read_mode(void) {
    uint32_t v = __atomic_load_n(&hdr_native_05ee_val, __ATOMIC_RELAXED);
    return v <= R5_HDR_MENU_DEGHOST ? v : R5_HDR_MENU_OFF;
}

/* ============================================================================
 * 1. 四语种菜单文案查找（全部 PC 相对 ADRP+ADD，不在 .data.rel.ro 留指针表）
 * ============================================================================ */
__attribute__((visibility("hidden")))
const char *hdr_lookup_menu_text(uint32_t idx) {
    uint32_t lang = __atomic_load_n(&hdr_native_lang_val, __ATOMIC_RELAXED);
    if (lang == R5_HDR_LANG_ZHCN) {
        switch (idx) {
            case 0u: return "自动HDR合成";
            case 1u: return "连续阶段曝光拍摄完毕后，自动在机内合成HDR影像并即时加入回放。";
            case 2u: return "关";
            case 3u: return "开（自然）";
            case 4u: return "开（增强）";
            case 5u: return "开（防重影）";
            case 6u: return "仅保存原始包围曝光照片，不进行机内合成。";
            case 7u: return "多分辨率曝光融合，保留原生色彩与自定义滤镜影调，过渡自然。";
            case 8u: return "强化细节与中频微反差，适合大光比风光与建筑直出。";
            default: return "强锁定基准帧并抑制移动物体鬼影，适合手持街拍与逆光人像。";
        }
    }
    if (lang == R5_HDR_LANG_ZHTW) {
        switch (idx) {
            case 0u: return "自動HDR合成";
            case 1u: return "連續階段曝光拍攝完畢後，自動於機內合成HDR影像並即時加入播放。";
            case 2u: return "關";
            case 3u: return "開（自然）";
            case 4u: return "開（增強）";
            case 5u: return "開（防重影）";
            case 6u: return "僅保存原始包圍曝光相片，不進行機內合成。";
            case 7u: return "多解析度曝光融合，保留原生色彩與自訂濾鏡影調，過渡自然。";
            case 8u: return "強化細節與中頻微反差，適合大光比風光與建築直出。";
            default: return "強鎖定基準格並抑制移動物體鬼影，適合手持街拍與逆光人像。";
        }
    }
    if (lang == R5_HDR_LANG_JA) {
        switch (idx) {
            case 0u: return "オートHDR合成";
            case 1u: return "連続ブラケット撮影完了後、カメラ内で自動的にHDR合成し再生へ登録します。";
            case 2u: return "切";
            case 3u: return "入（ナチュラル）";
            case 4u: return "入（強調）";
            case 5u: return "入（ゴースト低減）";
            case 6u: return "元のブラケット画像のみを保存し、HDR合成を行いません。";
            case 7u: return "自然な諧調で多重露出合成し、カスタムルックの色調を維持します。";
            case 8u: return "ディテールとコントラストを強調し、高輝度差の風景に適します。";
            default: return "基準フレームを優先して動体ゴーストを強力に抑制します。";
        }
    }
    switch (idx) {
        case 0u: return "Auto HDR Merge";
        case 1u: return "Automatically merges Cont. Bracket shots into an HDR photo visible in playback.";
        case 2u: return "Off";
        case 3u: return "On (Natural)";
        case 4u: return "On (Enhanced)";
        case 5u: return "On (De-ghost)";
        case 6u: return "Saves original bracketed photos only without in-camera HDR merging.";
        case 7u: return "Natural multi-resolution exposure fusion preserving custom look color.";
        case 8u: return "Boosts mid-frequency detail and clarity for high-contrast landscapes.";
        default: return "Strong reference-frame anchoring to suppress moving-subject ghosts.";
    }
}

/* ============================================================================
 * 2. 连续阶段曝光配置与拍摄完成收集状态机
 * ============================================================================ */
static void decode_cont_bracket_enum(uint32_t e, uint32_t *ev_w, uint32_t *shots, uint32_t *forced_order) {
    *ev_w = 0u;
    *shots = 3u;
    *forced_order = 0xffu;
    if (e >= 1u && e <= 6u) {
        *ev_w = 0u;
        uint32_t d = e - 1u;
        *shots = (d < 2u) ? 2u : (d == 2u ? 3u : (d == 3u ? 5u : (d == 4u ? 7u : 9u)));
        if (d == 0u) *forced_order = 2u; else if (d == 1u) *forced_order = 3u;
    } else if (e >= 7u && e <= 12u) {
        *ev_w = 1u;
        uint32_t d = e - 7u;
        *shots = (d < 2u) ? 2u : (d == 2u ? 3u : (d == 3u ? 5u : (d == 4u ? 7u : 9u)));
        if (d == 0u) *forced_order = 2u; else if (d == 1u) *forced_order = 3u;
    } else if (e >= 14u && e <= 19u) {
        *ev_w = 2u;
        uint32_t d = e - 14u;
        *shots = (d < 2u) ? 2u : (d == 2u ? 3u : (d == 3u ? 5u : (d == 4u ? 7u : 9u)));
        if (d == 0u) *forced_order = 2u; else if (d == 1u) *forced_order = 3u;
    } else if (e >= 21u && e <= 26u) {
        *ev_w = 3u;
        uint32_t d = e - 21u;
        *shots = (d < 2u) ? 2u : (d == 2u ? 3u : (d == 3u ? 5u : (d == 4u ? 7u : 9u)));
        if (d == 0u) *forced_order = 2u; else if (d == 1u) *forced_order = 3u;
    } else if (e >= 43u && e <= 47u) {
        *ev_w = 4u;
        uint32_t d = e - 43u;
        *shots = (d < 2u) ? 2u : (d == 2u ? 3u : (d == 3u ? 5u : 7u));
        if (d == 0u) *forced_order = 2u; else if (d == 1u) *forced_order = 3u;
    } else if (e >= 61u && e <= 64u) {
        *ev_w = 5u;
        uint32_t d = e - 61u;
        *shots = (d < 2u) ? 2u : (d == 2u ? 3u : 5u);
        if (d == 0u) *forced_order = 2u; else if (d == 1u) *forced_order = 3u;
    }
}

__attribute__((visibility("hidden")))
uint32_t hdr_is_armed(void) {
    return (hdr_read_mode() != R5_HDR_MENU_OFF &&
            __atomic_load_n(&g_r5_hdr_state.cur_drive_mode, __ATOMIC_RELAXED) == R5_SONY_DRIVE_CONT_BRACKET &&
            __atomic_load_n(&g_r5_hdr_state.cur_bracket_mode, __ATOMIC_RELAXED) == R5_SONY_BRACKET_MODE_CONT)
           ? 1u : 0u;
}

/* 「阶段曝光设置 -> 自动HDR合成」菜单当前值读取回调（替换 desc_012a + 0x78 @ 0x0588a0c8）：
 * 原厂 apid=0x05ee 出厂 NVRAM 默认值为 7，超出 4 档选项 [0..3] 会导致首次进入菜单全部空心白点并锁死方向键；
 * 此处原子读取并将 > 3 的原厂默认值规范化为 0（关），确保首次进入即正确选中「关」。 */
__attribute__((visibility("default")))
uint32_t hdr_get_05ee(void) {
    uint32_t v = __atomic_load_n(&hdr_native_05ee_val, __ATOMIC_ACQUIRE);
    return (v <= R5_HDR_MENU_DEGHOST) ? v : R5_HDR_MENU_OFF;
}

/* 「阶段曝光设置 -> 自动HDR合成」菜单项动态禁用回调（替换 desc_012a + 0xa8 @ 0x0588a0f8）：
 * 经 appFw.so 0x01bdfbec 与原厂 0x01c3563c 实证，desc + 0xa8 语义为 is_disabled（置灰标志）：
 *   0 = 亮起可点开（仅在当前驱动模式为连续阶段曝光时返回 0）；
 *   1 = 置灰不可点开（其他驱动模式返回 1，点击弹出不可用提示）。 */
__attribute__((visibility("default")))
uint32_t hdr_menu_012a_avail(void) {
    uint32_t dm = __atomic_load_n(&g_r5_hdr_state.cur_drive_mode, __ATOMIC_ACQUIRE);
    return (dm == R5_SONY_DRIVE_CONT_BRACKET) ? 0u : 1u;
}

__attribute__((visibility("hidden")))
void hdr_on_set_drive_mode(uint32_t drive_mode) {
    __atomic_store_n(&g_r5_hdr_state.cur_drive_mode, drive_mode, __ATOMIC_RELEASE);
    if (drive_mode != R5_SONY_DRIVE_CONT_BRACKET) {
        __atomic_store_n(&g_r5_hdr_state.collected_count, 0u, __ATOMIC_RELEASE);
    }
}

__attribute__((visibility("hidden")))
void hdr_on_set_bracket_mode(uint32_t drive_mode, uint32_t cont_enum, uint32_t order) {
    __atomic_store_n(&g_r5_hdr_state.cur_drive_mode, drive_mode, __ATOMIC_RELEASE);
    if (drive_mode == R5_SONY_DRIVE_CONT_BRACKET) {
        uint32_t ev_w = 0u, shots = 3u, forced_ord = 0xffu;
        decode_cont_bracket_enum(cont_enum, &ev_w, &shots, &forced_ord);
        __atomic_store_n(&g_r5_hdr_state.cur_bracket_mode, R5_SONY_BRACKET_MODE_CONT, __ATOMIC_RELEASE);
        __atomic_store_n(&g_r5_hdr_state.cur_ev_width, ev_w, __ATOMIC_RELEASE);
        __atomic_store_n(&g_r5_hdr_state.cur_target_shots, shots, __ATOMIC_RELEASE);
        __atomic_store_n(&g_r5_hdr_state.cur_bracket_order,
                         forced_ord != 0xffu ? forced_ord : (order & 1u), __ATOMIC_RELEASE);
        __atomic_store_n(&g_r5_hdr_state.collected_count, 0u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&g_r5_hdr_state.cur_bracket_mode, 0xffu, __ATOMIC_RELEASE);
        __atomic_store_n(&g_r5_hdr_state.collected_count, 0u, __ATOMIC_RELEASE);
    }
}

/* 交互控制接口 */
__attribute__((visibility("hidden")))
void hdr_ui_enter_modal(void) {
    __atomic_store_n(&g_r5_hdr_state.req_cancel, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_r5_hdr_state.is_foreground, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_r5_hdr_state.ui_percent, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_r5_hdr_state.ui_state, R5_HDR_UI_MODAL, __ATOMIC_RELEASE);
}

__attribute__((visibility("hidden")))
void hdr_ui_move_to_background(void) {
    uint32_t st = __atomic_load_n(&g_r5_hdr_state.ui_state, __ATOMIC_ACQUIRE);
    if (st == R5_HDR_UI_MODAL) {
        __atomic_store_n(&g_r5_hdr_state.is_foreground, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_r5_hdr_state.ui_state, R5_HDR_UI_BACKGROUND, __ATOMIC_RELEASE);
    }
}

__attribute__((visibility("hidden")))
void hdr_ui_request_cancel(void) {
    uint32_t st = __atomic_load_n(&g_r5_hdr_state.ui_state, __ATOMIC_ACQUIRE);
    if (st == R5_HDR_UI_MODAL || st == R5_HDR_UI_BACKGROUND) {
        __atomic_store_n(&g_r5_hdr_state.req_cancel, 1u, __ATOMIC_RELEASE);
    }
}

/* 捕获 mpr::RecordStill 完成回调（appFw.so 0x03591fc4）：
 * in_param 偏移经 0x3591f70..0x3591f88 日志实证：
 *   +0x08 = J0 (Slot1 JPEG), +0x10 = H0 (Slot1 HEIF), +0x18 = R0 (Slot1 RAW)
 *   +0x20 = J1 (Slot2 JPEG), +0x28 = H1 (Slot2 HEIF), +0x30 = R1 (Slot2 RAW)
 */
__attribute__((visibility("hidden")))
void hdr_on_record_still(const uint8_t *in_param, int32_t rc) {
    if (rc != 0 || !in_param || !hdr_is_armed()) return;

    uint64_t j0 = *(const uint64_t *)(in_param + 0x08u);
    uint64_t h0 = *(const uint64_t *)(in_param + 0x10u);
    uint64_t j1 = *(const uint64_t *)(in_param + 0x20u);
    uint64_t h1 = *(const uint64_t *)(in_param + 0x28u);

    uint32_t media_id = 0u;
    uint32_t is_heif  = 0u;
    if (j0 != 0u) {
        media_id = 0u; is_heif = 0u;
    } else if (h0 != 0u) {
        media_id = 0u; is_heif = 1u;
    } else if (j1 != 0u) {
        media_id = 1u; is_heif = 0u;
    } else if (h1 != 0u) {
        media_id = 1u; is_heif = 1u;
    } else {
        /* 纯 RAW 拍摄（未开 JPEG/HEIF），不触发误合成 */
        return;
    }

    uint32_t target = __atomic_load_n(&g_r5_hdr_state.cur_target_shots, __ATOMIC_RELAXED);
    if (target < 2u || target > R5_HDR_MAX_SHOTS) target = 3u;

    uint32_t cnt = __atomic_fetch_add(&g_r5_hdr_state.collected_count, 1u, __ATOMIC_ACQ_REL) + 1u;
    g_r5_hdr_state.collected_media = media_id;
    g_r5_hdr_state.collected_is_heif = is_heif;

    if (cnt >= target) {
        __atomic_store_n(&g_r5_hdr_state.collected_count, 0u, __ATOMIC_RELEASE);

        r5_hdr_job_t job;
        ap_plt_memset(&job, 0, sizeof(job));
        job.media_id      = media_id;
        job.mode          = hdr_read_mode();
        job.ev_width_id   = __atomic_load_n(&g_r5_hdr_state.cur_ev_width, __ATOMIC_RELAXED);
        job.bracket_order = __atomic_load_n(&g_r5_hdr_state.cur_bracket_order, __ATOMIC_RELAXED);
        job.shot_count    = target;
        job.is_heif       = is_heif;
        job.is_hlg        = 0u; /* 若检测到 HLG 色彩空间由桥接层自动切换 */

        if (hdr_worker_enqueue_job(&job) == 0) {
            uint32_t st = __atomic_load_n(&g_r5_hdr_state.ui_state, __ATOMIC_ACQUIRE);
            /* 若当前空闲或刚播完提示，自动弹出全屏进度页；若已在后台合成前一组则静默排队 +1 */
            if (st == R5_HDR_UI_IDLE || st == R5_HDR_UI_DONE_TOAST || st == R5_HDR_UI_ERR_TOAST) {
                hdr_ui_enter_modal();
            }
        }
    }
}

/* ============================================================================
 * 3. 全屏进度页按键拦截器（挂在 0x01800da4 UI InfraInput 总回调入口）
 * 返回值：1 = 拦截并吞掉该事件，0 = 放行透传给原厂回调
 * ============================================================================ */
__attribute__((visibility("hidden")))
uint32_t hdr_on_key_event(const uint32_t *ev) {
    if (!ev) return 0u;
    uint32_t key_code  = ev[0];
    uint32_t key_state = ev[2]; /* 1 = 按下, 0 = 松开 */

    /* 配对吞掉先前在模态页被吞掉按键的 key-up */
    uint32_t sw = __atomic_load_n(&g_r5_hdr_state.swallowed_key, __ATOMIC_ACQUIRE);
    if (key_state == 0u && sw != 0u && sw == key_code) {
        __atomic_store_n(&g_r5_hdr_state.swallowed_key, 0u, __ATOMIC_RELEASE);
        return 1u;
    }

    uint32_t st = __atomic_load_n(&g_r5_hdr_state.ui_state, __ATOMIC_ACQUIRE);
    if (st != R5_HDR_UI_MODAL) return 0u;

    if (key_state == 1u) {
        if (key_code >= R5_HDR_KEY_PANEL_LO && key_code < R5_HDR_KEY_PANEL_HI) {
            if (key_code == R5_HDR_KEY_DELETE_A || key_code == R5_HDR_KEY_DELETE_B) {
                hdr_ui_request_cancel();
            } else {
                /* MENU / 返回 / 中心键 / 方向键：立刻撤下全屏页转后台继续合成，并吞掉防弹大菜单 */
                hdr_ui_move_to_background();
            }
            __atomic_store_n(&g_r5_hdr_state.swallowed_key, key_code, __ATOMIC_RELEASE);
            return 1u;
        }
        /* S1 半按快门 / S2 全按快门 / 模式拨盘 / 开关：立刻切后台并 100% 透传给原厂！ */
        hdr_ui_move_to_background();
        return 0u;
    }
    return 0u;
}

/* ============================================================================
 * 4. 顶层 Overlay 渲染器（纯 Sprite + 极简 5x7 点阵像素字形，零字体依赖）
 * ============================================================================ */

/* 仅包含 HUD 所需字符的 5x7 点阵位图（每行 5 bit，共 7 行），零指针表纯静态数组 */
static uint8_t hdr_glyph_row(char ch, uint32_t row) {
    if (row >= 7u) return 0u;
    switch (ch) {
        case '0': { static const uint8_t g[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; return g[row]; }
        case '1': { static const uint8_t g[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; return g[row]; }
        case '2': { static const uint8_t g[7]={0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}; return g[row]; }
        case '3': { static const uint8_t g[7]={0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}; return g[row]; }
        case '4': { static const uint8_t g[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; return g[row]; }
        case '5': { static const uint8_t g[7]={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; return g[row]; }
        case '6': { static const uint8_t g[7]={0x0E,0x10,0x1E,0x11,0x11,0x11,0x0E}; return g[row]; }
        case '7': { static const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; return g[row]; }
        case '8': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; return g[row]; }
        case '9': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E}; return g[row]; }
        case '%': { static const uint8_t g[7]={0x19,0x19,0x02,0x04,0x08,0x13,0x13}; return g[row]; }
        case '+': { static const uint8_t g[7]={0x00,0x04,0x04,0x1F,0x04,0x04,0x00}; return g[row]; }
        case ':': { static const uint8_t g[7]={0x00,0x04,0x04,0x00,0x04,0x04,0x00}; return g[row]; }
        case 'A': { static const uint8_t g[7]={0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; return g[row]; }
        case 'B': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; return g[row]; }
        case 'D': { static const uint8_t g[7]={0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}; return g[row]; }
        case 'E': { static const uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}; return g[row]; }
        case 'G': { static const uint8_t g[7]={0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}; return g[row]; }
        case 'H': { static const uint8_t g[7]={0x11,0x11,0x11,0x1F,0x11,0x11,0x11}; return g[row]; }
        case 'I': { static const uint8_t g[7]={0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; return g[row]; }
        case 'K': { static const uint8_t g[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; return g[row]; }
        case 'L': { static const uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; return g[row]; }
        case 'M': { static const uint8_t g[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; return g[row]; }
        case 'N': { static const uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; return g[row]; }
        case 'O': { static const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; return g[row]; }
        case 'P': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; return g[row]; }
        case 'R': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; return g[row]; }
        case 'S': { static const uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; return g[row]; }
        case 'T': { static const uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; return g[row]; }
        case 'U': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; return g[row]; }
        case 'V': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; return g[row]; }
        default: return 0u;
    }
}

static void osd_put_rect(void *sprite, uint16_t *idx, float x, float y, float w, float h,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (*idx >= R5_HDR_OSD_MAX_RECTS) return;
    struct hdr_vec2 pos;
    struct hdr_ccolor col;
    ap_plt_vec2_init(&pos, x, y);
    ap_plt_ccolor_init(&col, r, g, b, a);
    ap_plt_set_rect_pos(sprite, *idx, &pos);
    ap_plt_set_rect_size(sprite, *idx, w, h);
    ap_plt_set_rect_color(sprite, *idx, &col);
    (*idx)++;
}

/* 按水平 RLE 合并行像素，大幅减少 Sprite 矩形消耗 */
static void osd_draw_text(void *sprite, uint16_t *idx, float x0, float y0, float px,
                          const char *str, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    float cx = x0;
    for (uint32_t k = 0u; str[k] != '\0'; ++k) {
        char ch = str[k];
        if (ch != ' ') {
            for (uint32_t row = 0u; row < 7u; ++row) {
                uint8_t bits = hdr_glyph_row(ch, row);
                if (!bits) continue;
                uint32_t col = 0u;
                while (col < 5u) {
                    if ((bits & (1u << (4u - col))) == 0u) { col++; continue; }
                    uint32_t start = col;
                    while (col < 5u && (bits & (1u << (4u - col))) != 0u) col++;
                    osd_put_rect(sprite, idx, cx + (float)start * px, y0 + (float)row * px,
                                 (float)(col - start) * px, px, r, g, b, a);
                }
            }
        }
        cx += 6.0f * px;
    }
}

static void osd_ensure_layer(void) {
    if (g_r5_hdr_state.osd_init_state != 0u) return;
    void *wgtsys = ap_plt_ux_wgtsys();
    if (!wgtsys) return;

    g_r5_hdr_state.osd_layer_id = ap_plt_core_id_gen("R5HD");
    void *layer = ap_plt_wgtsys_create_layer(wgtsys, &g_r5_hdr_state.osd_layer_id);
    if (!layer) {
        g_r5_hdr_state.osd_init_state = 2u;
        return;
    }
    /* 严格复现 appFw.so 0x182a9ac..0x182a9cc: layer->vtable[+0x08](layer, 1); vtable[+0x18](layer, 0); */
    void **vtbl = *(void ***)layer;
    ((void (*)(void *, uint32_t))vtbl[1])(layer, 1u);
    ((void (*)(void *, uint32_t))vtbl[3])(layer, 0u);

    ap_plt_memset(g_r5_hdr_state.osd_widget_buf, 0, sizeof(g_r5_hdr_state.osd_widget_buf));
    ap_plt_memset(g_r5_hdr_state.osd_sprite_buf, 0, sizeof(g_r5_hdr_state.osd_sprite_buf));

    void *wgt = g_r5_hdr_state.osd_widget_buf;
    void *spr = g_r5_hdr_state.osd_sprite_buf;
    ap_plt_widget_ctor(wgt);
    /* 经 /lib/libObj.so (0x174bcc / 0x261a20) 实证：Layer 非 WidgetBase 子类，
     * 严禁调用 Widget::setParent(wgt, layer)；必须通过 Widget 虚表 +0x18 (vtbl[3])
     * 调用 Widget::setLayerID(const ux::core::ID &) 将顶层 Widget 挂载至新建 Layer。 */
    void **wgt_vtbl = *(void ***)wgt;
    ((void (*)(void *, const uint32_t *))wgt_vtbl[3])(wgt, &g_r5_hdr_state.osd_layer_id);
    struct hdr_vec2 zero_pos;
    ap_plt_vec2_init(&zero_pos, 0.0f, 0.0f);
    ap_plt_widget_set_pos(wgt, &zero_pos);
    /* 经 A7R V 实机画面实证，UXEngine LCD 虚拟画布坐标系为 640x480 */
    ap_plt_widget_set_size(wgt, 640.0f, 480.0f);
    /* 经 /lib/libObj.so (0x1746d8 / 0x177814) 实证：
     *   WidgetMode 0 = 可见且截获触控（全屏 640x480 会吞掉整机触控！）
     *   WidgetMode 2 = 可见且彻底跳过触控命中测试（纯显示穿透）
     *   WidgetMode 3 = 隐藏且跳过触控命中测试
     * 同时置位 [wgt + 0x40] bit1（0x177860 实证跳过命中标志），双保险永不拦截触控。 */
    ((uint8_t *)wgt)[0x40] |= 0x02u;
    ap_plt_widget_set_mode(wgt, 2u);
    ap_plt_sprite_ctor(spr);
    ap_plt_init_sprite(wgt, spr, (uint16_t)R5_HDR_OSD_MAX_RECTS);

    for (uint16_t i = 0u; i < R5_HDR_OSD_MAX_RECTS; ++i) {
        ap_plt_set_rect_size(spr, i, 0.0f, 0.0f);
    }

    g_r5_hdr_state.osd_layer = layer;
    g_r5_hdr_state.osd_prev_rects = 0u;
    g_r5_hdr_state.osd_last_sig = 0xffffffffu;
    g_r5_hdr_state.osd_init_state = 1u;
}

static void fmt_pct_str(char out[12], uint32_t pct, uint32_t extra_q) {
    if (pct > 100u) pct = 100u;
    uint32_t p = 0u;
    if (pct == 100u) {
        out[p++] = '1'; out[p++] = '0'; out[p++] = '0';
    } else if (pct >= 10u) {
        out[p++] = (char)('0' + (pct / 10u));
        out[p++] = (char)('0' + (pct % 10u));
    } else {
        out[p++] = (char)('0' + pct);
    }
    out[p++] = '%';
    if (extra_q > 0u) {
        out[p++] = '+';
        out[p++] = (char)('0' + (extra_q < 9u ? extra_q : 9u));
    }
    out[p] = '\0';
}

/* UI 主帧循环钩子（appFw.so 0x01800f84 notifyDraw 之后调用） */
__attribute__((visibility("hidden")))
void hdr_on_ui_frame(void) {
    uint32_t st = __atomic_load_n(&g_r5_hdr_state.ui_state, __ATOMIC_ACQUIRE);

    /* 处理完成/取消提示倒计时自动归位 */
    if (st == R5_HDR_UI_DONE_TOAST || st == R5_HDR_UI_ERR_TOAST) {
        uint32_t ticks = __atomic_load_n(&g_r5_hdr_state.ui_toast_ticks, __ATOMIC_RELAXED);
        if (ticks > 0u) {
            __atomic_store_n(&g_r5_hdr_state.ui_toast_ticks, ticks - 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_store_n(&g_r5_hdr_state.ui_state, R5_HDR_UI_IDLE, __ATOMIC_RELEASE);
            st = R5_HDR_UI_IDLE;
        }
    }

    uint32_t armed  = hdr_is_armed();
    uint32_t pct    = __atomic_load_n(&g_r5_hdr_state.ui_percent, __ATOMIC_RELAXED);
    uint32_t mode   = __atomic_load_n(&g_r5_hdr_state.ui_active_mode, __ATOMIC_RELAXED);
    uint32_t tripod = __atomic_load_n(&g_r5_hdr_state.ui_is_tripod, __ATOMIC_RELAXED);
    uint32_t extra  = __atomic_load_n(&g_r5_hdr_state.ui_queued_extra, __ATOMIC_RELAXED);
    uint32_t dir    = __atomic_load_n(&hdr_native_direction_val, __ATOMIC_RELAXED);
    /* 经 appFw.so 0x01ec48b4 与 waveform 实证：dir == 1 或 2 时 GraphicsEngine::setScreenRotate
     * 将整个 UXEngine 画布旋转为 480x640 竖屏逻辑坐标系；否则为 640x480 横屏坐标系。 */
    uint32_t portrait = (dir == 1u || dir == 2u) ? 1u : 0u;

    /* 若完全闲置且未开启待命，连顶层 Layer 都无需懒创建，零开销直出 */
    if (st == R5_HDR_UI_IDLE && !armed && g_r5_hdr_state.osd_init_state == 0u) {
        return;
    }

    osd_ensure_layer();
    if (g_r5_hdr_state.osd_init_state != 1u) return;

    uint32_t sig = (st << 24) | ((pct & 0x7fu) << 16) | ((armed & 1u) << 15) |
                   ((tripod & 1u) << 14) | ((mode & 3u) << 12) | ((portrait & 1u) << 11) |
                   (extra & 0xfu);
    if (sig == g_r5_hdr_state.osd_last_sig) return;
    g_r5_hdr_state.osd_last_sig = sig;

    float cw = portrait ? 480.0f : 640.0f;
    float ch = portrait ? 640.0f : 480.0f;
    ap_plt_widget_set_size(g_r5_hdr_state.osd_widget_buf, cw, ch);

    void *spr = g_r5_hdr_state.osd_sprite_buf;
    uint16_t idx = 0u;
    float top_y = portrait ? 54.0f : 46.0f;
    const float right_margin = 14.0f;

    if (st == R5_HDR_UI_MODAL) {
        /* 1. 全屏半透明暗色遮罩（横屏 640x480 / 竖屏 480x640 完整覆盖） */
        osd_put_rect(spr, &idx, 0.0f, 0.0f, cw, ch, 8u, 10u, 16u, 196u);

        /* 2. 正中居中模态进度卡片（横屏 420x200 @ (110,140)；竖屏 400x210 @ (40,215)） */
        float card_w = portrait ? 400.0f : 420.0f;
        float card_h = portrait ? 210.0f : 200.0f;
        float card_x = (cw - card_w) * 0.5f;
        float card_y = (ch - card_h) * 0.5f;
        osd_put_rect(spr, &idx, card_x - 2.0f, card_y - 2.0f, card_w + 4.0f, card_h + 4.0f, 110u, 130u, 160u, 225u);
        osd_put_rect(spr, &idx, card_x, card_y, card_w, card_h, 20u, 24u, 34u, 244u);

        /* 3. 顶部标题与模式徽章 */
        osd_draw_text(spr, &idx, card_x + 26.0f, card_y + 24.0f, 3.0f, "AUTO HDR", 240u, 246u, 255u, 255u);
        const char *mtag = (mode == R5_HDR_MENU_ENHANCED) ? "ENH"
                         : (mode == R5_HDR_MENU_DEGHOST ? "DGH" : "NAT");
        float badge_x = card_x + card_w - 106.0f;
        osd_put_rect(spr, &idx, badge_x, card_y + 20.0f, 80.0f, 28.0f, 46u, 96u, 168u, 235u);
        osd_draw_text(spr, &idx, badge_x + 23.0f, card_y + 27.0f, 2.0f, mtag, 255u, 255u, 255u, 255u);

        /* 4. 进度条槽与动态彩色填充条 */
        float bar_x = card_x + 26.0f;
        float bar_y = card_y + 78.0f;
        float bar_w = card_w - 52.0f;
        osd_put_rect(spr, &idx, bar_x, bar_y, bar_w, 18.0f, 45u, 52u, 68u, 255u);
        uint32_t cpct = (pct > 100u) ? 100u : pct;
        float fill_w = (bar_w - 4.0f) * (float)cpct * 0.01f;
        if (fill_w > 0.0f) {
            osd_put_rect(spr, &idx, bar_x + 2.0f, bar_y + 2.0f, fill_w, 14.0f, 72u, 196u, 255u, 255u);
        }

        /* 5. 严格水平居中百分比 */
        char pbuf[12];
        fmt_pct_str(pbuf, pct, extra);
        uint32_t plen = 0u;
        while (pbuf[plen] != '\0') plen++;
        float p_w = (plen > 0u) ? ((float)plen * 18.0f - 3.0f) : 0.0f;
        osd_draw_text(spr, &idx, card_x + (card_w - p_w) * 0.5f, card_y + 108.0f, 3.0f, pbuf, 255u, 232u, 148u, 255u);

        /* 6. 底部按键提示栏（MENU 切后台 / DEL 取消 / S1 直接取景），自动居中于卡片内 */
        osd_put_rect(spr, &idx, card_x + 18.0f, card_y + 154.0f, card_w - 36.0f, 2.0f, 64u, 74u, 96u, 200u);
        const float hint_w = 26.0f * 12.0f - 2.0f; /* "MENU:BG  DEL:STOP  S1:LIVE" = 26 字符 @ px=2 */
        osd_draw_text(spr, &idx, card_x + (card_w - hint_w) * 0.5f, card_y + 168.0f, 2.0f,
                      "MENU:BG  DEL:STOP  S1:LIVE", 205u, 216u, 232u, 255u);
    } else if (st == R5_HDR_UI_BACKGROUND) {
        /* 后台合成中：动态锚定当前画布右上角（横屏 x=482, y=46；竖屏 x=322, y=54） */
        float bx = cw - 144.0f - right_margin;
        osd_put_rect(spr, &idx, bx, top_y, 144.0f, 30.0f, 16u, 22u, 32u, 215u);
        osd_put_rect(spr, &idx, bx + 2.0f, top_y + 24.0f, 140.0f, 4.0f, 48u, 58u, 76u, 230u);
        float bw = (float)(pct > 100u ? 100u : pct) * 1.40f;
        if (bw > 0.0f) {
            osd_put_rect(spr, &idx, bx + 2.0f, top_y + 24.0f, bw, 4.0f, 72u, 214u, 255u, 255u);
        }
        char pbuf[12];
        fmt_pct_str(pbuf, pct, extra);
        osd_draw_text(spr, &idx, bx + 8.0f, top_y + 6.0f, 2.0f, "HDR", 110u, 218u, 255u, 255u);
        osd_draw_text(spr, &idx, bx + 54.0f, top_y + 6.0f, 2.0f, pbuf, 255u, 255u, 255u, 255u);
    } else if (st == R5_HDR_UI_DONE_TOAST) {
        float bx = cw - 130.0f - right_margin;
        osd_put_rect(spr, &idx, bx, top_y, 130.0f, 28.0f, 22u, 74u, 44u, 225u);
        osd_draw_text(spr, &idx, bx + 30.0f, top_y + 7.0f, 2.0f, "HDR OK", 180u, 255u, 200u, 255u);
    } else if (st == R5_HDR_UI_ERR_TOAST) {
        float bx = cw - 144.0f - right_margin;
        osd_put_rect(spr, &idx, bx, top_y, 144.0f, 28.0f, 96u, 52u, 20u, 225u);
        osd_draw_text(spr, &idx, bx + 24.0f, top_y + 7.0f, 2.0f, "HDR STOP", 255u, 218u, 160u, 255u);
    } else if (armed) {
        /* 连续阶段曝光 + 自动 HDR 已启用时的极简待命角标（动态锚定右上角） */
        float bx = cw - 60.0f - right_margin;
        osd_put_rect(spr, &idx, bx, top_y, 60.0f, 24.0f, 16u, 24u, 36u, 185u);
        osd_draw_text(spr, &idx, bx + 12.0f, top_y + 5.0f, 2.0f, "HDR", 145u, 226u, 255u, 235u);
    }

    /* 清零上一帧多出来的旧矩形，并根据是否有内容动态切换纯显示穿透(2)/完全隐藏(3) */
    for (uint16_t k = idx; k < g_r5_hdr_state.osd_prev_rects; ++k) {
        ap_plt_set_rect_size(spr, k, 0.0f, 0.0f);
    }
    ap_plt_widget_set_mode(g_r5_hdr_state.osd_widget_buf, (idx > 0u) ? 2u : 3u);
    g_r5_hdr_state.osd_prev_rects = idx;
}
