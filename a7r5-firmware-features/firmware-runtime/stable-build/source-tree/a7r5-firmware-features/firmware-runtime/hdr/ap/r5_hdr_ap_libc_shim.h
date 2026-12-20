#ifndef R5_HDR_AP_LIBC_SHIM_H
#define R5_HDR_AP_LIBC_SHIM_H

/* 相机 AP 独立 PT_LOAD 段（--target=aarch64-none-elf -ffreestanding）最小 libc/libm/pthread 垫片：
 * - 所有堆内存/基础内存/互斥锁调用直连 appFw.so 原厂 .plt；
 * - pthread_create/join/cond 与 clock_gettime 经 dlsym(RTLD_DEFAULT, ...) 一次性解析；
 * - 数学函数使用高精度无依赖纯 C/ARM64 内联实现，彻底免除 libm/glibc 版本耦合。
 */
#include <stddef.h>
#include <stdint.h>

/* ---- 1. appFw.so 原厂 .plt 直接绑定 ---- */
extern void *ap_plt_malloc(size_t n);
extern void *ap_plt_calloc(size_t nmemb, size_t size);
extern void  ap_plt_free(void *p);
extern void *ap_plt_memcpy(void *dst, const void *src, size_t n);
extern void *ap_plt_memmove(void *dst, const void *src, size_t n);
extern void *ap_plt_memset(void *dst, int v, size_t n);
extern size_t ap_plt_strlen(const char *s);
extern int   ap_plt_usleep(uint32_t usec);
extern void *ap_plt_dlsym(void *handle, const char *symbol);

#define malloc   ap_plt_malloc
#define calloc   ap_plt_calloc
#define free     ap_plt_free
#define memcpy   ap_plt_memcpy
#define memmove  ap_plt_memmove
#define memset   ap_plt_memset
#define strlen   ap_plt_strlen
#define usleep   ap_plt_usleep

/* ---- 2. AArch64 glibc pthread ABI 类型（与相机 Linux 5.x glibc 100% 匹配） ---- */
typedef uintptr_t pthread_t;
typedef struct { uint64_t opaque[8]; } pthread_attr_t;
typedef struct { uint64_t opaque[6]; } pthread_mutex_t; /* 48 bytes */
typedef struct { uint64_t opaque[6]; } pthread_cond_t;  /* 48 bytes */

extern int ap_plt_pthread_mutex_init(pthread_mutex_t *m, const void *attr);
extern int ap_plt_pthread_mutex_lock(pthread_mutex_t *m);
extern int ap_plt_pthread_mutex_unlock(pthread_mutex_t *m);

#define pthread_mutex_init   ap_plt_pthread_mutex_init
#define pthread_mutex_lock   ap_plt_pthread_mutex_lock
#define pthread_mutex_unlock ap_plt_pthread_mutex_unlock

/* 由 r5_hdr_ap_worker.c 经 dlsym 解析并提供的函数指针表 */
int r5_ap_pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);
int r5_ap_pthread_join(pthread_t t, void **ret);
int r5_ap_pthread_mutex_destroy(pthread_mutex_t *m);
int r5_ap_pthread_cond_init(pthread_cond_t *c, const void *attr);
int r5_ap_pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
int r5_ap_pthread_cond_signal(pthread_cond_t *c);
int r5_ap_pthread_cond_broadcast(pthread_cond_t *c);
int r5_ap_pthread_cond_destroy(pthread_cond_t *c);

#define pthread_create        r5_ap_pthread_create
#define pthread_join          r5_ap_pthread_join
#define pthread_mutex_destroy r5_ap_pthread_mutex_destroy
#define pthread_cond_init     r5_ap_pthread_cond_init
#define pthread_cond_wait     r5_ap_pthread_cond_wait
#define pthread_cond_signal   r5_ap_pthread_cond_signal
#define pthread_cond_broadcast r5_ap_pthread_cond_broadcast
#define pthread_cond_destroy  r5_ap_pthread_cond_destroy

/* ---- 3. clock_gettime 兼容 ---- */
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
struct timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};
int r5_ap_clock_gettime(int clk_id, struct timespec *ts);
#define clock_gettime r5_ap_clock_gettime

static inline int r5_ap_nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)rem;
    if (!req) return 0;
    uint32_t us = (uint32_t)(req->tv_sec * 1000000LL + (req->tv_nsec + 999LL) / 1000LL);
    return ap_plt_usleep(us ? us : 1u);
}
#define nanosleep r5_ap_nanosleep

/* ---- 4. 高精度零外部依赖数学函数（仅用 IEEE754 位运算与多项式，误差 < 1e-6） ---- */
static inline float r5_fabsf(float x) { return x < 0.0f ? -x : x; }
static inline double r5_fabs(double x) { return x < 0.0 ? -x : x; }

static inline float r5_floorf(float x) {
    int32_t i = (int32_t)x;
    return (float)((x < (float)i) ? (i - 1) : i);
}

static inline float r5_ceilf(float x) {
    int32_t i = (int32_t)x;
    return (float)((x > (float)i) ? (i + 1) : i);
}

static inline float r5_roundf(float x) {
    return (x >= 0.0f) ? r5_floorf(x + 0.5f) : -r5_floorf(-x + 0.5f);
}

static inline long r5_lrintf(float x) {
    return (long)r5_roundf(x);
}

static inline float r5_fmaxf(float a, float b) {
    return (a >= b) ? a : b;
}

static inline float r5_fminf(float a, float b) {
    return (a <= b) ? a : b;
}

static inline float r5_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
#if defined(__aarch64__)
    float r;
    __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
    return r;
#else
    float r = x;
    for (int i = 0; i < 8; ++i) r = 0.5f * (r + x / r);
    return r;
#endif
}

static inline double r5_sqrt(double x) {
    if (x <= 0.0) return 0.0;
#if defined(__aarch64__)
    double r;
    __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x));
    return r;
#else
    double r = x;
    for (int i = 0; i < 10; ++i) r = 0.5 * (r + x / r);
    return r;
#endif
}

/* expf(x): 区间归约 x = k*ln(2) + r, |r| <= ln(2)/2，6阶 Taylor 多项式 */
static inline float r5_expf(float x) {
    if (x > 88.0f) return 3.4e38f;
    if (x < -88.0f) return 0.0f;
    const float inv_ln2 = 1.4426950408889634f;
    const float ln2_hi  = 0.693145751953125f;
    const float ln2_lo  = 1.428606765330187e-6f;
    float kf = r5_floorf(x * inv_ln2 + 0.5f);
    int32_t k = (int32_t)kf;
    float r = (x - kf * ln2_hi) - kf * ln2_lo;
    float p = 1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f + r * (0.041666668f + r * (0.008333334f + r * 0.001388889f)))));
    union { uint32_t u; float f; } scale;
    int32_t exp_bits = k + 127;
    if (exp_bits <= 0) return 0.0f;
    if (exp_bits >= 255) return 3.4e38f;
    scale.u = (uint32_t)exp_bits << 23;
    return p * scale.f;
}

/* logf(x): 尾数归一化到 [sqrt(0.5), sqrt(2)]，使用 t=(m-1)/(m+1) 奇次多项式 */
static inline float r5_logf(float x) {
    if (x <= 0.0f) return -88.0f;
    union { float f; uint32_t u; } v;
    v.f = x;
    int32_t e = (int32_t)((v.u >> 23) & 0xFFu) - 127;
    v.u = (v.u & 0x007FFFFFu) | (127u << 23);
    float m = v.f;
    if (m > 1.41421356f) { m *= 0.5f; e += 1; }
    float t = (m - 1.0f) / (m + 1.0f);
    float t2 = t * t;
    float poly = 2.0f * t * (1.0f + t2 * (0.33333334f + t2 * (0.20000000f + t2 * (0.14285715f + t2 * 0.11111111f))));
    return (float)e * 0.69314718056f + poly;
}

static inline float r5_powf(float base, float exp_v) {
    if (base <= 0.0f) return 0.0f;
    return r5_expf(exp_v * r5_logf(base));
}

#define fabsf  r5_fabsf
#define fabs   r5_fabs
#define floorf r5_floorf
#define ceilf  r5_ceilf
#define roundf r5_roundf
#define lrintf r5_lrintf
#define fmaxf  r5_fmaxf
#define fminf  r5_fminf
#define sqrtf  r5_sqrtf
#define sqrt   r5_sqrt
#define expf   r5_expf
#define logf   r5_logf
#define powf   r5_powf

#endif /* R5_HDR_AP_LIBC_SHIM_H */
