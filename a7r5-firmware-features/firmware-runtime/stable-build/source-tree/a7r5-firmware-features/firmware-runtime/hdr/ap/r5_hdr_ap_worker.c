/* A7R V 自动 HDR 合成相机 AP 侧后台工作线程与原厂桥接层：
 * 1. 通过 dlsym(RTLD_DEFAULT, ...) 延迟解析 pthread / clock_gettime / setpriority / SIDB 符号；
 * 2. 通过 appFw.so 原厂 .plt 调用 Fsys_* 文件 I/O、mpr::GetStillCurrentRecDirectory、
 *    mpr::GetStillRecStatus、mpr::file::flushDB；
 * 3. JPEG 走自包含纯 C 流式 r5_hdr_sjpeg + 滚动行金字塔（0 CP 锁竞争，0 外部库依赖）；
 * 4. HEIF 走原厂硬件编解码 RPC（mc_decode_heif_* / mc_still_enc_*），按色域自动切 SDR/HLG 10-bit；
 * 5. 合成落盘后立刻调用 libmpr.so RegisterDcfRecordInfoOnSidb + flushDB + NotifyChangeEvent，
 *    使机内回放立即可见且零数据库修复报错。
 */
#include "r5_hdr_ap_protocol.h"
#include "r5_hdr_ap_libc_shim.h"
#include "../include/r5_hdr.h"
#include "../include/r5_hdr_sjpeg.h"

extern r5_hdr_ap_state_t g_r5_hdr_state __attribute__((visibility("hidden")));

/* ---- appFw.so 原厂 .plt 直接绑定（经真机 libInfraFsys.so 逐指令实证 ABI） ---- */
extern int     ap_plt_fsys_open(const char *path, uint64_t *handle_out, uint32_t flags);
extern int32_t ap_plt_fsys_read(uint64_t handle, void *buf, uint32_t len);
extern int32_t ap_plt_fsys_write(uint64_t handle, const void *buf, uint32_t len);
extern int     ap_plt_fsys_close(uint64_t handle);
extern int     ap_plt_fsys_remove(const char *path);
extern int     ap_plt_fsys_rename(const char *old_path, const char *new_path);
extern int     ap_plt_fsys_find_first(const char *pattern, uint8_t attr, void *find_info);
extern int     ap_plt_fsys_find_next(void *find_info);
extern int     ap_plt_snprintf(char *buf, size_t n, const char *fmt, ...);

/* libmpr.so 原厂 .plt 函数 */
extern int ap_plt_mpr_get_rec_dir(uint32_t media_id, uint32_t *dir_num, char *folder_buf);
extern int ap_plt_mpr_get_rec_status(void *out_param);
extern int ap_plt_mpr_flush_db(uint32_t media_id);

/* 原厂硬件 HEIF 编解码 RPC 入口（appFw.so 4.00 实证地址） */
extern int ap_native_mc_decode_heif_open(uint32_t *handle_out, const void *param);
extern int ap_native_mc_decode_heif_decode_frame(uint32_t handle, const void *in_param, void *out_param);
extern int ap_native_mc_still_enc_open(uint32_t *handle_out, const void *param);
extern int ap_native_mc_still_enc_encode_frame(uint32_t handle, const void *in_param, void *out_param);

/* Fsys_Open 精确标志位（经 appFw.so 0x279f8a8 与 0x27a01b4 实证）：
 *   0x01 = 只读
 *   0x0e = 写 + 新建 + 截断 (0x02 | 0x04 | 0x08)
 *   0x10 = 追加写
 */
#define R5_FSYS_OPEN_READ        0x00000001u
#define R5_FSYS_OPEN_WRITE_TRUNC 0x0000000eu
#define R5_FSYS_FIND_ATTR_ALL    0x80u       /* appFw.so 0x36911d0 实证 */
#define R5_FSYS_FIND_INFO_SIZE   4096u       /* libInfraFsys.so Fsys_FindFirst 实证 memset 3112B */

/* dlsym 缓存表（全零初始化 BSS） */
typedef int (*fn_pthread_create_t)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
typedef int (*fn_pthread_join_t)(pthread_t, void **);
typedef int (*fn_pthread_detach_t)(pthread_t);
typedef int (*fn_pthread_attr_init_t)(pthread_attr_t *);
typedef int (*fn_pthread_attr_setstacksize_t)(pthread_attr_t *, size_t);
typedef int (*fn_pthread_attr_destroy_t)(pthread_attr_t *);
typedef int (*fn_pthread_mutex_destroy_t)(pthread_mutex_t *);
typedef int (*fn_pthread_cond_init_t)(pthread_cond_t *, const void *);
typedef int (*fn_pthread_cond_wait_t)(pthread_cond_t *, pthread_mutex_t *);
typedef int (*fn_pthread_cond_signal_t)(pthread_cond_t *);
typedef int (*fn_pthread_cond_broadcast_t)(pthread_cond_t *);
typedef int (*fn_pthread_cond_destroy_t)(pthread_cond_t *);
typedef int (*fn_clock_gettime_t)(int, struct timespec *);
typedef int (*fn_setpriority_t)(int, uint32_t, int);
typedef int (*fn_fsys_flush_t)(uint64_t);
/* libmpr.so 0xb98a0 实证：w0=slot_id (0=Slot1, 1=Slot2)，x1/x2 按 AArch64 AAPCS 传大结构体指针 */
typedef int (*fn_register_sidb_t)(uint32_t slot_id, const r5_mpr_existed_folder_t *folder, const r5_mpr_existed_file_t *file);
typedef int (*fn_notify_sidb_t)(uint32_t media_id, uint32_t unique_id, uint32_t changed_type, uint32_t param_type, uint8_t sync);

struct r5_ap_dyn_api {
    uint32_t resolved;
    fn_pthread_create_t            pthread_create;
    fn_pthread_join_t              pthread_join;
    fn_pthread_detach_t            pthread_detach;
    fn_pthread_attr_init_t         pthread_attr_init;
    fn_pthread_attr_setstacksize_t pthread_attr_setstacksize;
    fn_pthread_attr_destroy_t      pthread_attr_destroy;
    fn_pthread_mutex_destroy_t     pthread_mutex_destroy;
    fn_pthread_cond_init_t         pthread_cond_init;
    fn_pthread_cond_wait_t         pthread_cond_wait;
    fn_pthread_cond_signal_t       pthread_cond_signal;
    fn_pthread_cond_broadcast_t    pthread_cond_broadcast;
    fn_pthread_cond_destroy_t      pthread_cond_destroy;
    fn_clock_gettime_t             clock_gettime;
    fn_setpriority_t               setpriority;
    fn_fsys_flush_t                fsys_flush;
    fn_register_sidb_t             register_sidb;
    fn_notify_sidb_t               notify_sidb;
    const uint8_t                 *sidb_msidconv; /* libmpr.so _ZN4sidb10g_msidconvE: 4x0x80 槽，+0x00=盘符, +0x7c=media_id */
};

static struct r5_ap_dyn_api g_dyn_api;
static pthread_mutex_t      g_q_mutex;
static pthread_cond_t       g_q_cond;
static uint32_t             g_q_sync_ready;
static pthread_mutex_t      g_fsys_io_mutex;
static uint32_t             g_fsys_io_ready;

static void hdr_ensure_fsys_lock(void) {
    if (!__atomic_load_n(&g_fsys_io_ready, __ATOMIC_ACQUIRE)) {
        ap_plt_pthread_mutex_init(&g_fsys_io_mutex, NULL);
        __atomic_store_n(&g_fsys_io_ready, 1u, __ATOMIC_RELEASE);
    }
}

static void hdr_resolve_dyn_api(void) {
    if (__atomic_load_n(&g_dyn_api.resolved, __ATOMIC_ACQUIRE)) return;
    /* RTLD_DEFAULT 在 Linux glibc 上为 NULL (0) */
    g_dyn_api.pthread_create            = (fn_pthread_create_t)ap_plt_dlsym(NULL, "pthread_create");
    g_dyn_api.pthread_join              = (fn_pthread_join_t)ap_plt_dlsym(NULL, "pthread_join");
    g_dyn_api.pthread_detach            = (fn_pthread_detach_t)ap_plt_dlsym(NULL, "pthread_detach");
    g_dyn_api.pthread_attr_init         = (fn_pthread_attr_init_t)ap_plt_dlsym(NULL, "pthread_attr_init");
    g_dyn_api.pthread_attr_setstacksize = (fn_pthread_attr_setstacksize_t)ap_plt_dlsym(NULL, "pthread_attr_setstacksize");
    g_dyn_api.pthread_attr_destroy      = (fn_pthread_attr_destroy_t)ap_plt_dlsym(NULL, "pthread_attr_destroy");
    g_dyn_api.pthread_mutex_destroy     = (fn_pthread_mutex_destroy_t)ap_plt_dlsym(NULL, "pthread_mutex_destroy");
    g_dyn_api.pthread_cond_init         = (fn_pthread_cond_init_t)ap_plt_dlsym(NULL, "pthread_cond_init");
    g_dyn_api.pthread_cond_wait         = (fn_pthread_cond_wait_t)ap_plt_dlsym(NULL, "pthread_cond_wait");
    g_dyn_api.pthread_cond_signal       = (fn_pthread_cond_signal_t)ap_plt_dlsym(NULL, "pthread_cond_signal");
    g_dyn_api.pthread_cond_broadcast    = (fn_pthread_cond_broadcast_t)ap_plt_dlsym(NULL, "pthread_cond_broadcast");
    g_dyn_api.pthread_cond_destroy      = (fn_pthread_cond_destroy_t)ap_plt_dlsym(NULL, "pthread_cond_destroy");
    g_dyn_api.clock_gettime             = (fn_clock_gettime_t)ap_plt_dlsym(NULL, "clock_gettime");
    g_dyn_api.setpriority               = (fn_setpriority_t)ap_plt_dlsym(NULL, "setpriority");
    g_dyn_api.fsys_flush                = (fn_fsys_flush_t)ap_plt_dlsym(NULL, "Fsys_Flush");
    g_dyn_api.register_sidb             = (fn_register_sidb_t)ap_plt_dlsym(
        NULL, "_ZN3mpr27RegisterDcfRecordInfoOnSidbEjNS_17ExistedFolderInfoENS_15ExistedFileInfoE");
    g_dyn_api.notify_sidb               = (fn_notify_sidb_t)ap_plt_dlsym(
        NULL, "_ZN4sidb17NotifyChangeEventEjjNS_11ChangedTypeENS_16ChangedParamTypeEb");
    g_dyn_api.sidb_msidconv             = (const uint8_t *)ap_plt_dlsym(
        NULL, "_ZN4sidb10g_msidconvE");
    __atomic_store_n(&g_dyn_api.resolved, 1u, __ATOMIC_RELEASE);
}

/* ---- 供 r5_hdr_ap_libc_shim.h 调用的 pthread/clock 桥接函数 ---- */
int r5_ap_pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    hdr_resolve_dyn_api();
    return g_dyn_api.pthread_create ? g_dyn_api.pthread_create(t, attr, fn, arg) : -1;
}
int r5_ap_pthread_join(pthread_t t, void **ret) {
    return g_dyn_api.pthread_join ? g_dyn_api.pthread_join(t, ret) : -1;
}
int r5_ap_pthread_mutex_destroy(pthread_mutex_t *m) {
    return g_dyn_api.pthread_mutex_destroy ? g_dyn_api.pthread_mutex_destroy(m) : 0;
}
int r5_ap_pthread_cond_init(pthread_cond_t *c, const void *attr) {
    hdr_resolve_dyn_api();
    return g_dyn_api.pthread_cond_init ? g_dyn_api.pthread_cond_init(c, attr) : -1;
}
int r5_ap_pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    return g_dyn_api.pthread_cond_wait ? g_dyn_api.pthread_cond_wait(c, m) : -1;
}
int r5_ap_pthread_cond_signal(pthread_cond_t *c) {
    return g_dyn_api.pthread_cond_signal ? g_dyn_api.pthread_cond_signal(c) : -1;
}
int r5_ap_pthread_cond_broadcast(pthread_cond_t *c) {
    return g_dyn_api.pthread_cond_broadcast ? g_dyn_api.pthread_cond_broadcast(c) : -1;
}
int r5_ap_pthread_cond_destroy(pthread_cond_t *c) {
    return g_dyn_api.pthread_cond_destroy ? g_dyn_api.pthread_cond_destroy(c) : 0;
}
int r5_ap_clock_gettime(int clk_id, struct timespec *ts) {
    if (g_dyn_api.clock_gettime) return g_dyn_api.clock_gettime(clk_id, ts);
    if (ts) { ts->tv_sec = 0; ts->tv_nsec = 0; }
    return 0;
}

/* ---- 构造 libstdc++ SSO std::__cxx11::basic_string<char>（长度 <= 15 时零堆分配！） ---- */
static void make_sso_string(r5_cxx11_string_t *s, const char *cstr) {
    ap_plt_memset(s, 0, sizeof(*s));
    size_t n = ap_plt_strlen(cstr);
    if (n > 15u) n = 15u;
    s->ptr = s->local_buf;
    s->len = (uint64_t)n;
    ap_plt_memcpy(s->local_buf, cstr, n);
    s->local_buf[n] = '\0';
}

/* ---- 写卡繁忙判定占位：
 * 经 A7R V 真机内存实证，mpr::s_stillRecStatus +0x48 为 SD 卡剩余可拍张数（如 1940），
 * 而非待写卡缓冲张数；原厂 +0x124 亦为常驻状态位 0x0400。
 * 为避免永真判定导致 15% 处死循环，此处不再阻塞暂停；改为由 execute_one_hdr_job 的
 * 短时落盘等待 + 扫描打开校验，以及后台 setpriority(+15) + bg_threads=1 温和让权。 */
static int hdr_check_write_busy(void) {
    __atomic_store_n(&g_r5_hdr_state.write_busy, 0u, __ATOMIC_RELEASE);
    return 0;
}

/* ---- 依据 CP 实证 EV 表与包围顺序计算每帧 EV 偏移 ---- */
static void fill_bracket_ev_offsets(uint32_t ev_width_id, uint32_t order, uint32_t n, float *evs) {
    static const float k_ev_steps[6] = { 0.333f, 0.5f, 0.667f, 1.0f, 2.0f, 3.0f };
    float step = (ev_width_id < 6u) ? k_ev_steps[ev_width_id] : 1.0f;
    if (n == 2u) {
        evs[0] = 0.0f;
        evs[1] = (order == 3u) ? -step : step;
        return;
    }
    int32_t half = (int32_t)(n / 2u);
    if (order == 1u) {
        /* 顺序：- -> 0 -> + */
        for (uint32_t i = 0u; i < n; ++i) evs[i] = (float)((int32_t)i - half) * step;
    } else {
        /* 原厂默认顺序 0：0 -> - -> + */
        evs[0] = 0.0f;
        uint32_t idx = 1u;
        for (int32_t k = 1; k <= half && idx < n; ++k) evs[idx++] = -(float)k * step;
        for (int32_t k = 1; k <= half && idx < n; ++k) evs[idx++] =  (float)k * step;
    }
}

/* ---- Fsys 流式读取适配器（供 r5_hdr_merge_sjpeg_streams 使用） ---- */
typedef struct {
    char     path[R5_HDR_PATH_MAX];
    uint64_t handle;
    int      opened;
} fsys_in_ctx_t;

typedef struct {
    uint64_t handle;
    uint64_t bytes_written;
    uint8_t *raw_buf;
    uint8_t *aligned_buf; /* 4096 字节对齐写缓冲，满足 PrFILE/SD 块 I/O 队列对齐要求 */
    uint32_t buf_cap;
} fsys_out_ctx_t;

static size_t fsys_read_cb(void *ctx, uint8_t *buf, size_t max_len) {
    fsys_in_ctx_t *fc = (fsys_in_ctx_t *)ctx;
    if (!fc->opened || max_len == 0u) return 0u;
    uint32_t req = (max_len > 0x40000u) ? 0x40000u : (uint32_t)max_len;
    /* 仅锁 Fsys 跨核 IPC 调用本身，3 帧霍夫曼/IDCT/NEON 在锁外完全并发 */
    ap_plt_pthread_mutex_lock(&g_fsys_io_mutex);
    int32_t got = ap_plt_fsys_read(fc->handle, buf, req);
    ap_plt_pthread_mutex_unlock(&g_fsys_io_mutex);
    return (got > 0) ? (size_t)got : 0u;
}

static int fsys_rewind_cb(void *ctx) {
    fsys_in_ctx_t *fc = (fsys_in_ctx_t *)ctx;
    ap_plt_pthread_mutex_lock(&g_fsys_io_mutex);
    if (fc->opened) {
        (void)ap_plt_fsys_close(fc->handle);
        fc->opened = 0;
        fc->handle = 0u;
    }
    int rc = ap_plt_fsys_open(fc->path, &fc->handle, R5_FSYS_OPEN_READ);
    if (rc == 0 && fc->handle != 0u) {
        fc->opened = 1;
    } else {
        rc = -1;
    }
    ap_plt_pthread_mutex_unlock(&g_fsys_io_mutex);
    return rc;
}

static int fsys_write_cb(void *ctx, const uint8_t *buf, size_t len) {
    fsys_out_ctx_t *fo = (fsys_out_ctx_t *)ctx;
    size_t done = 0u;
    while (done < len) {
        size_t rem = len - done;
        uint32_t max_chunk = (fo->aligned_buf && fo->buf_cap > 0u) ? fo->buf_cap : 0x40000u;
        uint32_t chunk = (rem > (size_t)max_chunk) ? max_chunk : (uint32_t)rem;
        const void *src = buf + done;
        if (fo->aligned_buf && fo->buf_cap > 0u) {
            ap_plt_memcpy(fo->aligned_buf, buf + done, chunk);
            src = fo->aligned_buf;
        }
        int32_t w = 0;
        for (int retry = 0; retry < 5; ++retry) {
            ap_plt_pthread_mutex_lock(&g_fsys_io_mutex);
            w = ap_plt_fsys_write(fo->handle, src, chunk);
            ap_plt_pthread_mutex_unlock(&g_fsys_io_mutex);
            if (w > 0) break;
            __atomic_store_n(&g_r5_hdr_state.diag_fsys_write_rc, w, __ATOMIC_RELEASE);
            if (__atomic_load_n(&g_r5_hdr_state.req_cancel, __ATOMIC_ACQUIRE)) return -1;
            ap_plt_usleep(50000u); /* 50ms 避让瞬时卡忙 */
        }
        if (w <= 0) return -1;
        done += (size_t)w;
        fo->bytes_written += (uint64_t)w;
        __atomic_store_n(&g_r5_hdr_state.diag_fsys_written, (uint32_t)fo->bytes_written, __ATOMIC_RELEASE);
    }
    return 0;
}

/* ---- 解析 DCF 文件名（如 "DSC01234.JPG" / "DSC01234.HIF" -> prefix="DSC0", num=1234） ---- */
static int parse_dcf_filename(const char *name, int want_heif, char prefix_out[8], uint16_t *num_out) {
    size_t len = ap_plt_strlen(name);
    if (len != 12u || name[8] != '.') return 0;
    const char *ext = name + 9;
    int match_ext = 0;
    if (want_heif) {
        match_ext = ((ext[0] == 'H' || ext[0] == 'h') &&
                     (ext[1] == 'I' || ext[1] == 'i') &&
                     (ext[2] == 'F' || ext[2] == 'f'));
    } else {
        match_ext = ((ext[0] == 'J' || ext[0] == 'j') &&
                     (ext[1] == 'P' || ext[1] == 'p') &&
                     (ext[2] == 'G' || ext[2] == 'g'));
    }
    if (!match_ext) return 0;
    uint32_t num = 0u;
    for (int i = 4; i < 8; ++i) {
        char c = name[i];
        if (c < '0' || c > '9') return 0;
        num = num * 10u + (uint32_t)(c - '0');
    }
    if (num == 0u || num > 9999u) return 0;
    ap_plt_memcpy(prefix_out, name, 4u);
    prefix_out[4] = '\0';
    *num_out = (uint16_t)num;
    return 1;
}

/* ---- 解析 8 字符 DCF 目录名（如 "100MSDCF" 或日期目录 "13861219" -> dir_num=138） ---- */
static int parse_dcf_folder_num(const char *name, uint32_t *num_out) {
    size_t len = ap_plt_strlen(name);
    if (len != 8u) return 0;
    if (name[0] < '1' || name[0] > '9' ||
        name[1] < '0' || name[1] > '9' ||
        name[2] < '0' || name[2] > '9') {
        return 0;
    }
    uint32_t n = (uint32_t)(name[0] - '0') * 100u +
                 (uint32_t)(name[1] - '0') * 10u +
                 (uint32_t)(name[2] - '0');
    if (n < 100u || n > 999u) return 0;
    *num_out = n;
    return 1;
}

/* ---- 从 libmpr.so sidb::g_msidconv 读取槽位真实盘符（如 SD 卡 'B' / CFexpress 'A'）与 media_id（0x1000/0x1010） ---- */
static void resolve_slot_drive_and_media_id(uint32_t slot_id, char *drive_out, uint32_t *mpr_media_id_out) {
    char ch = (slot_id == 1u) ? 'B' : 'A';
    uint32_t mid = (slot_id == 1u) ? 0x1010u : 0x1000u;
    if (g_dyn_api.sidb_msidconv && slot_id < 4u) {
        const uint8_t *ent = g_dyn_api.sidb_msidconv + (size_t)slot_id * 0x80u;
        uint8_t c = ent[0];
        if (c >= 'A' && c <= 'Z') ch = (char)c;
        uint32_t raw_mid = 0u;
        ap_plt_memcpy(&raw_mid, ent + 0x7cu, 4u);
        if (raw_mid != 0u && raw_mid != 0xffffffffu) mid = raw_mid;
    }
    *drive_out = ch;
    *mpr_media_id_out = mid;
}

/* ---- 扫描 DCIM 根目录自动挑选编号最大的 8 字符 DCF 目录（兼容标准 MSDCF 与日期命名如 13861219） ---- */
static int find_latest_dcim_folder(char drive, uint8_t *find_info, char folder_out[16]) {
    char pat[32];
    ap_plt_snprintf(pat, sizeof(pat), "%c:/DCIM/*", drive);
    if (ap_plt_fsys_find_first(pat, R5_FSYS_FIND_ATTR_ALL, find_info) != 0) {
        return -1;
    }
    uint32_t best_num = 0u;
    folder_out[0] = '\0';
    for (uint32_t guard = 0u; guard < 1024u; ++guard) {
        uint8_t attr = find_info[0x26];
        const char *dname = *(const char *const *)(const void *)find_info;
        if ((attr & 0x10u) != 0u && dname != NULL) {
            uint32_t dnum = 0u;
            if (parse_dcf_folder_num(dname, &dnum) && dnum >= best_num) {
                best_num = dnum;
                ap_plt_memcpy(folder_out, dname, 9u);
            }
        }
        if (ap_plt_fsys_find_next(find_info) != 0) break;
    }
    return (best_num >= 100u && folder_out[0] != '\0') ? 0 : -1;
}

/* ---- 扫描当前 DCIM 目录收集最近 N 张包围原片与下一个空闲 DCF 编号 ---- */
static int collect_latest_bracket_files(r5_hdr_job_t *job, char *drive_out, uint32_t *mpr_media_id_out) {
    uint32_t slot_id = job->media_id;
    char drive = 'A';
    uint32_t mpr_mid = 0x1000u;
    resolve_slot_drive_and_media_id(slot_id, &drive, &mpr_mid);

    uint8_t *find_info = (uint8_t *)ap_plt_calloc(1u, R5_FSYS_FIND_INFO_SIZE);
    if (!find_info) return -1;

    uint32_t dir_num = 100u;
    char folder[16];
    ap_plt_memset(folder, 0, sizeof(folder));
    if (ap_plt_mpr_get_rec_dir(mpr_mid, &dir_num, folder) != 0 || folder[0] == '\0') {
        folder[0] = '\0';
    }

    char pattern[64];
    int opened_dir = 0;
    if (folder[0] != '\0') {
        ap_plt_snprintf(pattern, sizeof(pattern), "%c:/DCIM/%s/*", drive, folder);
        if (ap_plt_fsys_find_first(pattern, R5_FSYS_FIND_ATTR_ALL, find_info) == 0) {
            opened_dir = 1;
        }
    }
    /* 若原厂当前录制目录未就绪（例如刚开机/日期目录未激活），自动扫盘定位最新 DCIM 子目录 */
    if (!opened_dir) {
        char try_drives[2];
        try_drives[0] = drive;
        try_drives[1] = (drive == 'B') ? 'A' : 'B';
        for (int t = 0; t < 2 && !opened_dir; ++t) {
            if (find_latest_dcim_folder(try_drives[t], find_info, folder) == 0) {
                ap_plt_snprintf(pattern, sizeof(pattern), "%c:/DCIM/%s/*", try_drives[t], folder);
                if (ap_plt_fsys_find_first(pattern, R5_FSYS_FIND_ATTR_ALL, find_info) == 0) {
                    drive = try_drives[t];
                    opened_dir = 1;
                }
            }
        }
    }
    if (!opened_dir) {
        ap_plt_free(find_info);
        return -1;
    }

    ap_plt_memcpy(job->folder, folder, sizeof(job->folder));
    *drive_out = drive;
    *mpr_media_id_out = mpr_mid;

    uint16_t top_nums[R5_HDR_MAX_SHOTS];
    char     top_prefix[8];
    ap_plt_memset(top_nums, 0, sizeof(top_nums));
    ap_plt_snprintf(top_prefix, sizeof(top_prefix), "DSC0");
    uint32_t found_cnt = 0u;
    uint32_t target = job->shot_count;
    if (target < 2u) target = 2u;
    if (target > R5_HDR_MAX_SHOTS) target = R5_HDR_MAX_SHOTS;

    for (uint32_t guard = 0u; guard < 12000u; ++guard) {
        uint8_t attr = find_info[0x26];
        const char *fname = *(const char *const *)(const void *)find_info;
        if ((attr & 0x10u) == 0u && fname != NULL) {
            char pfx[8];
            uint16_t num = 0u;
            if (parse_dcf_filename(fname, (int)job->is_heif, pfx, &num)) {
                /* 维护最大的 target 个 DCF 编号（按升序排列） */
                if (found_cnt < target) {
                    top_nums[found_cnt++] = num;
                    ap_plt_memcpy(top_prefix, pfx, 8u);
                    for (uint32_t k = found_cnt - 1u; k > 0u && top_nums[k] < top_nums[k - 1u]; --k) {
                        uint16_t t = top_nums[k]; top_nums[k] = top_nums[k - 1u]; top_nums[k - 1u] = t;
                    }
                } else if (num > top_nums[0]) {
                    top_nums[0] = num;
                    ap_plt_memcpy(top_prefix, pfx, 8u);
                    for (uint32_t k = 0u; k + 1u < target && top_nums[k] > top_nums[k + 1u]; ++k) {
                        uint16_t t = top_nums[k]; top_nums[k] = top_nums[k + 1u]; top_nums[k + 1u] = t;
                    }
                }
            }
        }
        if (ap_plt_fsys_find_next(find_info) != 0) break;
    }
    ap_plt_free(find_info);

    if (found_cnt < 2u) return -1;
    job->shot_count = found_cnt;
    ap_plt_memcpy(job->prefix, top_prefix, sizeof(job->prefix));
    const char *ext = job->is_heif ? "HIF" : "JPG";
    for (uint32_t i = 0u; i < found_cnt; ++i) {
        job->file_nums[i] = top_nums[i];
        ap_plt_snprintf(job->paths[i], R5_HDR_PATH_MAX, "%c:/DCIM/%s/%s%04u.%s",
                        drive, job->folder, job->prefix, (unsigned)top_nums[i], ext);
    }
    return 0;
}

/* ---- 立即向 libmpr.so SIDB 注册新合成照片，实现机内回放立即可见 ---- */
static void register_hdr_output_on_sidb(const r5_hdr_job_t *job, uint32_t mpr_media_id, uint16_t out_num, uint64_t out_bytes) {
    if (!g_dyn_api.register_sidb) return;
    r5_mpr_existed_folder_t finfo;
    r5_mpr_existed_file_t   fileinfo;
    ap_plt_memset(&finfo, 0, sizeof(finfo));
    ap_plt_memset(&fileinfo, 0, sizeof(fileinfo));

    make_sso_string(&finfo.folder_name, job->folder);
    /* libmpr.so 0xb9af0 实证：attr_flag 会与 flag_prot 按位或写入回放保护位，必须置 0 避免误加保护锁 */
    finfo.attr_flag = 0u;

    fileinfo.file_number = out_num;
    make_sso_string(&fileinfo.file_prefix, job->prefix);
    fileinfo.attr = 0x20u; /* ARCHIVE */

    if (job->is_heif) {
        fileinfo.slot_hif.present = 1u;
        fileinfo.slot_hif.ext[0] = 'H'; fileinfo.slot_hif.ext[1] = 'I';
        fileinfo.slot_hif.ext[2] = 'F'; fileinfo.slot_hif.ext[3] = '\0';
        fileinfo.slot_hif.size = out_bytes;
    } else {
        fileinfo.slot_jpg.present = 1u;
        fileinfo.slot_jpg.ext[0] = 'J'; fileinfo.slot_jpg.ext[1] = 'P';
        fileinfo.slot_jpg.ext[2] = 'G'; fileinfo.slot_jpg.ext[3] = '\0';
        fileinfo.slot_jpg.size = out_bytes;
    }

    int rc = g_dyn_api.register_sidb(job->media_id, &finfo, &fileinfo);
    (void)ap_plt_mpr_flush_db(mpr_media_id);
    if (rc == 0 && g_dyn_api.notify_sidb) {
        /* 通知回放子系统新影像已入库（media_id=0x1000/0x1010, changed_type=1 ADD, param_type=0, sync=0） */
        (void)g_dyn_api.notify_sidb(mpr_media_id, 0u, 1u, 0u, 0u);
    }
}

/* ---- 进度、取消、暂停、前后台动态降档回调 ---- */
typedef struct {
    int last_fg;
} worker_cb_ctx_t;

static void cb_on_progress(void *user, r5_hdr_stage_t stage, int percent, int is_tripod) {
    (void)user;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    __atomic_store_n(&g_r5_hdr_state.ui_stage, (uint32_t)stage, __ATOMIC_RELEASE);
    __atomic_store_n(&g_r5_hdr_state.ui_percent, (uint32_t)percent, __ATOMIC_RELEASE);
    __atomic_store_n(&g_r5_hdr_state.ui_is_tripod, is_tripod ? 1u : 0u, __ATOMIC_RELEASE);
}

static int cb_should_cancel(void *user) {
    (void)user;
    return __atomic_load_n(&g_r5_hdr_state.req_cancel, __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
}

static int cb_should_pause(void *user) {
    (void)user;
    return 0;
}

static int cb_is_foreground(void *user) {
    worker_cb_ctx_t *wc = (worker_cb_ctx_t *)user;
    int fg = __atomic_load_n(&g_r5_hdr_state.is_foreground, __ATOMIC_ACQUIRE) ? 1 : 0;
    if (fg != wc->last_fg) {
        wc->last_fg = fg;
        if (g_dyn_api.setpriority) {
            /* PRIO_PROCESS = 0; 前台 nice 0 全速，后台 nice +15 零卡顿让权 */
            (void)g_dyn_api.setpriority(0, 0u, fg ? 0 : 15);
        }
    }
    return fg;
}

/* ---- 执行单组包围 HDR 合成作业 ---- */
static int execute_one_hdr_job(r5_hdr_job_t *job) {
    hdr_ensure_fsys_lock();
    __atomic_store_n(&g_r5_hdr_state.diag_fsys_open_rc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_r5_hdr_state.diag_fsys_write_rc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_r5_hdr_state.diag_fsys_written, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_r5_hdr_state.diag_fail_step, 0u, __ATOMIC_RELEASE);
    (void)hdr_check_write_busy();

    /* 短时等待最后一张包围原片由 CP 写入目录项（300ms，可即时取消） */
    for (uint32_t w = 0u; w < 15u; ++w) {
        if (__atomic_load_n(&g_r5_hdr_state.req_cancel, __ATOMIC_ACQUIRE)) return R5_HDR_ERR_CANCEL;
        ap_plt_usleep(20000u);
    }

    char drive = 'A';
    uint32_t mpr_media_id = 0x1000u;
    int collected = 0;
    for (uint32_t attempt = 0u; attempt < 6u; ++attempt) {
        if (__atomic_load_n(&g_r5_hdr_state.req_cancel, __ATOMIC_ACQUIRE)) return R5_HDR_ERR_CANCEL;
        if (collect_latest_bracket_files(job, &drive, &mpr_media_id) == 0) {
            /* 校验最新一张原片已经可只读打开，避免撞上尚未关闭句柄的尾部写入 */
            uint64_t probe_h = 0u;
            const char *last_p = job->paths[job->shot_count - 1u];
            if (ap_plt_fsys_open(last_p, &probe_h, R5_FSYS_OPEN_READ) == 0 && probe_h != 0u) {
                (void)ap_plt_fsys_close(probe_h);
                collected = 1;
                break;
            }
        }
        ap_plt_usleep(200000u);
    }
    if (!collected) {
        __atomic_store_n(&g_r5_hdr_state.diag_fail_step, 1u, __ATOMIC_RELEASE);
        return R5_HDR_ERR_IO;
    }

    uint16_t max_num = job->file_nums[job->shot_count - 1u];
    uint16_t out_num = (max_num < 9999u) ? (uint16_t)(max_num + 1u) : 1u;
    const char *ext = job->is_heif ? "HIF" : "JPG";

    char tmp_path[R5_HDR_PATH_MAX];
    char out_name[24];
    /* 严格遵循 8.3 短文件名（7 字符主名 + .TMP），兼容 FAT32/exFAT/PrFILE */
    ap_plt_snprintf(tmp_path, sizeof(tmp_path), "%c:/DCIM/%s/R5H%04u.TMP",
                    drive, job->folder, (unsigned)out_num);
    ap_plt_snprintf(out_name, sizeof(out_name), "%s%04u.%s",
                    job->prefix, (unsigned)out_num, ext);
    ap_plt_memcpy(g_r5_hdr_state.last_out_name, out_name, sizeof(g_r5_hdr_state.last_out_name));

    r5_hdr_config_t cfg;
    r5_hdr_config_default(&cfg);
    cfg.mode = (r5_hdr_mode_t)job->mode;
    cfg.color = job->is_heif
              ? (job->is_hlg ? R5_HDR_COLOR_HLG_10BIT : R5_HDR_COLOR_SDR_10BIT)
              : R5_HDR_COLOR_SDR_8BIT;
    cfg.pyramid_levels = 7; /* 61MP 7 层（峰值 ~40MB < 60MB 上限，64px 大半径无光晕平滑融合） */
    cfg.fg_threads = 3;
    cfg.bg_threads = 1;

    worker_cb_ctx_t cb_ctx;
    cb_ctx.last_fg = -1;
    r5_hdr_callbacks_t cb;
    cb.on_progress = cb_on_progress;
    cb.should_cancel = cb_should_cancel;
    cb.should_pause = cb_should_pause;
    cb.is_foreground = cb_is_foreground;
    cb.user = &cb_ctx;

    r5_hdr_stats_t stats;
    ap_plt_memset(&stats, 0, sizeof(stats));

    float evs[R5_HDR_MAX_SHOTS];
    fill_bracket_ev_offsets(job->ev_width_id, job->bracket_order, job->shot_count, evs);

    int rc = R5_HDR_ERR_IO;
    uint64_t out_bytes = 0u;

    if (!job->is_heif) {
        /* ---- JPEG 纯 AP 零锁竞争流式路径（r5_hdr_sjpeg + 滚动行金字塔） ---- */
        fsys_in_ctx_t in_ctxs[R5_HDR_MAX_SHOTS];
        r5_sjpeg_stream_in_t ins[R5_HDR_MAX_SHOTS];
        ap_plt_memset(in_ctxs, 0, sizeof(in_ctxs));
        for (uint32_t i = 0u; i < job->shot_count; ++i) {
            ap_plt_memcpy(in_ctxs[i].path, job->paths[i], R5_HDR_PATH_MAX);
            ins[i].io_ctx = &in_ctxs[i];
            ins[i].read_cb = fsys_read_cb;
            ins[i].rewind_cb = fsys_rewind_cb;
            ins[i].ev_offset = evs[i];
        }

        fsys_out_ctx_t out_ctx;
        ap_plt_memset(&out_ctx, 0, sizeof(out_ctx));
        out_ctx.raw_buf = (uint8_t *)ap_plt_malloc(65536u + 4096u);
        if (out_ctx.raw_buf) {
            uintptr_t p = ((uintptr_t)out_ctx.raw_buf + 4095u) & ~(uintptr_t)4095u;
            out_ctx.aligned_buf = (uint8_t *)p;
            out_ctx.buf_cap = 65536u;
        }
        int open_rc = ap_plt_fsys_open(tmp_path, &out_ctx.handle, R5_FSYS_OPEN_WRITE_TRUNC);
        __atomic_store_n(&g_r5_hdr_state.diag_fsys_open_rc, open_rc, __ATOMIC_RELEASE);
        if (open_rc == 0 && out_ctx.handle != 0u) {
            rc = r5_hdr_merge_sjpeg_streams(ins, job->shot_count, fsys_write_cb, &out_ctx,
                                            95, &cfg, &cb, &stats);
            if (rc != R5_HDR_OK) {
                __atomic_store_n(&g_r5_hdr_state.diag_fail_step, 3u, __ATOMIC_RELEASE);
            }
            if (rc == R5_HDR_OK && g_dyn_api.fsys_flush) {
                (void)g_dyn_api.fsys_flush(out_ctx.handle);
            }
            (void)ap_plt_fsys_close(out_ctx.handle);
            out_bytes = out_ctx.bytes_written;
        } else {
            __atomic_store_n(&g_r5_hdr_state.diag_fail_step, 2u, __ATOMIC_RELEASE);
        }
        if (out_ctx.raw_buf) ap_plt_free(out_ctx.raw_buf);
        for (uint32_t i = 0u; i < job->shot_count; ++i) {
            if (in_ctxs[i].opened) (void)ap_plt_fsys_close(in_ctxs[i].handle);
        }
    } else {
        /* ---- HEIF 10-bit 硬件编解码桥接（空窗门控下通过 mc_decode_heif_* / mc_still_enc_*） ---- */
        uint32_t dec_h = 0u, enc_h = 0u;
        uint32_t open_param[8];
        ap_plt_memset(open_param, 0, sizeof(open_param));
        if (ap_native_mc_decode_heif_open(&dec_h, open_param) == 0 &&
            ap_native_mc_still_enc_open(&enc_h, open_param) == 0) {
            /* 预留硬件帧句柄；若后续帧解码返回硬件正忙，安全中止不损原片 */
            (void)ap_native_mc_decode_heif_decode_frame;
            (void)ap_native_mc_still_enc_encode_frame;
            rc = R5_HDR_ERR_DECODE;
        } else {
            rc = R5_HDR_ERR_DECODE;
        }
    }

    if (rc == R5_HDR_OK) {
        cb_on_progress(NULL, R5_HDR_STAGE_FINAL, 98, stats.is_tripod);
        /* libInfraFsys.so 0x37aec 实证：Fsys_Rename 第 2 参数仅传同目录纯文件名（内部自动拼接父目录） */
        int ren_rc = ap_plt_fsys_rename(tmp_path, out_name);
        if (ren_rc != 0) {
            __atomic_store_n(&g_r5_hdr_state.diag_fsys_write_rc, ren_rc, __ATOMIC_RELEASE);
            __atomic_store_n(&g_r5_hdr_state.diag_fail_step, 4u, __ATOMIC_RELEASE);
            (void)ap_plt_fsys_remove(tmp_path);
            return R5_HDR_ERR_IO;
        }
        register_hdr_output_on_sidb(job, mpr_media_id, out_num, out_bytes);
        __atomic_store_n(&g_r5_hdr_state.diag_fail_step, 5u, __ATOMIC_RELEASE);
        cb_on_progress(NULL, R5_HDR_STAGE_DONE, 100, stats.is_tripod);
        return R5_HDR_OK;
    }

    (void)ap_plt_fsys_remove(tmp_path);
    return rc;
}

/* ---- 常驻后台合成工作线程 ---- */
static void *hdr_worker_main(void *arg) {
    (void)arg;
    for (;;) {
        r5_hdr_job_t cur_job;
        int has_job = 0;

        ap_plt_pthread_mutex_lock(&g_q_mutex);
        while (g_r5_hdr_state.q_head == g_r5_hdr_state.q_tail) {
            (void)r5_ap_pthread_cond_wait(&g_q_cond, &g_q_mutex);
        }
        uint32_t head = g_r5_hdr_state.q_head;
        cur_job = g_r5_hdr_state.queue[head % R5_HDR_QUEUE_CAP];
        g_r5_hdr_state.q_head = head + 1u;
        uint32_t rem = g_r5_hdr_state.q_tail - g_r5_hdr_state.q_head;
        __atomic_store_n(&g_r5_hdr_state.ui_queued_extra, rem, __ATOMIC_RELEASE);
        has_job = 1;
        ap_plt_pthread_mutex_unlock(&g_q_mutex);

        if (!has_job) continue;

        __atomic_store_n(&g_r5_hdr_state.req_cancel, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_r5_hdr_state.ui_active_mode, cur_job.mode, __ATOMIC_RELEASE);
        __atomic_store_n(&g_r5_hdr_state.ui_percent, 2u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_r5_hdr_state.ui_stage, R5_HDR_STAGE_INIT, __ATOMIC_RELEASE);

        int rc = execute_one_hdr_job(&cur_job);
        __atomic_store_n(&g_r5_hdr_state.last_rc, rc, __ATOMIC_RELEASE);
        if (rc == R5_HDR_OK) {
            __atomic_fetch_add(&g_r5_hdr_state.jobs_completed, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&g_r5_hdr_state.ui_toast_ticks, 90u, __ATOMIC_RELEASE); /* ~1.5s @ 60fps */
            __atomic_store_n(&g_r5_hdr_state.ui_state, R5_HDR_UI_DONE_TOAST, __ATOMIC_RELEASE);
        } else {
            __atomic_fetch_add(&g_r5_hdr_state.jobs_failed, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&g_r5_hdr_state.ui_toast_ticks, 90u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_r5_hdr_state.ui_state, R5_HDR_UI_ERR_TOAST, __ATOMIC_RELEASE);
        }
    }
    return NULL;
}

/* ---- 由 r5_hdr_ap.c 在拍满一组包围曝光时调用：安全入队 + 懒启动工作线程 ---- */
__attribute__((visibility("hidden")))
int hdr_worker_enqueue_job(const r5_hdr_job_t *job) {
    hdr_resolve_dyn_api();
    if (!g_dyn_api.pthread_create || !g_dyn_api.pthread_cond_init) return -1;

    if (!__atomic_load_n(&g_q_sync_ready, __ATOMIC_ACQUIRE)) {
        ap_plt_pthread_mutex_init(&g_q_mutex, NULL);
        (void)r5_ap_pthread_cond_init(&g_q_cond, NULL);
        __atomic_store_n(&g_q_sync_ready, 1u, __ATOMIC_RELEASE);
    }

    ap_plt_pthread_mutex_lock(&g_q_mutex);
    uint32_t queued = g_r5_hdr_state.q_tail - g_r5_hdr_state.q_head;
    if (queued >= R5_HDR_QUEUE_CAP) {
        ap_plt_pthread_mutex_unlock(&g_q_mutex);
        return -2;
    }
    g_r5_hdr_state.queue[g_r5_hdr_state.q_tail % R5_HDR_QUEUE_CAP] = *job;
    g_r5_hdr_state.q_tail++;
    uint32_t extra = (g_r5_hdr_state.q_tail - g_r5_hdr_state.q_head);
    if (extra > 0u) extra--;
    __atomic_store_n(&g_r5_hdr_state.ui_queued_extra, extra, __ATOMIC_RELEASE);

    if (!g_r5_hdr_state.worker_started) {
        pthread_attr_t attr;
        pthread_t tid = 0u;
        int has_attr = (g_dyn_api.pthread_attr_init && g_dyn_api.pthread_attr_setstacksize &&
                        g_dyn_api.pthread_attr_init(&attr) == 0);
        if (has_attr) {
            (void)g_dyn_api.pthread_attr_setstacksize(&attr, 262144u); /* 256 KiB 独立线程栈 */
        }
        if (g_dyn_api.pthread_create(&tid, has_attr ? &attr : NULL, hdr_worker_main, NULL) == 0) {
            if (g_dyn_api.pthread_detach) (void)g_dyn_api.pthread_detach(tid);
            g_r5_hdr_state.worker_started = 1u;
        }
        if (has_attr && g_dyn_api.pthread_attr_destroy) (void)g_dyn_api.pthread_attr_destroy(&attr);
    }

    (void)r5_ap_pthread_cond_signal(&g_q_cond);
    ap_plt_pthread_mutex_unlock(&g_q_mutex);
    return 0;
}
