/* r5_hdr_cli：独立离线与 SSH 真机基准测试工具。
 * 用法：
 *   r5_hdr_cli [-m natural|enhanced|deghost] [-l 6|7] [-t fg_threads] [-o out.jpg] in1.jpg in2.jpg ...
 */
#include "r5_hdr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void cli_progress(void *user, r5_hdr_stage_t stage, int pct, int is_tripod) {
    (void)user;
    if (stage == R5_HDR_STAGE_ALIGN) {
        fprintf(stderr, "[HDR] 对齐阶段 (%d%%)...\n", pct);
    } else if (stage == R5_HDR_STAGE_DONE) {
        fprintf(stderr, "[HDR] 完成 (%s)\n", is_tripod ? "三脚架无损直通" : "手持亚像素对齐");
    }
}

int main(int argc, char **argv) {
    r5_hdr_config_t cfg;
    r5_hdr_config_default(&cfg);
    const char *out_path = NULL;
    const char *inputs[9];
    float evs[9];
    int n_in = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "natural") == 0) cfg.mode = R5_HDR_MODE_NATURAL;
            else if (strcmp(m, "enhanced") == 0) cfg.mode = R5_HDR_MODE_ENHANCED;
            else if (strcmp(m, "deghost") == 0) cfg.mode = R5_HDR_MODE_DEHOST;
        } else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
            cfg.pyramid_levels = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            cfg.fg_threads = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--no-align") == 0) {
            cfg.force_no_align = 1;
        } else if (n_in < 9) {
            inputs[n_in] = argv[i];
            evs[n_in] = (float)(n_in - 1);
            n_in++;
        }
    }

    if (!out_path || n_in < 2) {
        fprintf(stderr, "Usage: %s [-m natural|enhanced|deghost] [-l 6|7] [-t threads] -o out.jpg in1.jpg in2.jpg [...]\n", argv[0]);
        return 2;
    }

    r5_hdr_callbacks_t cb = {0};
    cb.on_progress = cli_progress;
    r5_hdr_stats_t stats = {0};
    int rc = r5_hdr_merge_jpeg_files(inputs, evs, n_in, out_path, 95, &cfg, &cb, &stats);
    if (rc != R5_HDR_OK) {
        fprintf(stderr, "HDR merge failed: rc=%d\n", rc);
        return 1;
    }

    printf("OK %ux%u frames=%d levels=%d tripod=%d peak_heap=%.2fMB align=%.1fms fuse=%.1fms total=%.1fms\n",
           stats.width, stats.height, stats.num_frames, stats.pyramid_levels,
           stats.is_tripod, (double)stats.peak_alloc_bytes / (1024.0 * 1024.0),
           stats.align_ms, stats.fuse_ms, stats.total_ms);
    for (int k = 0; k < stats.num_frames; ++k) {
        printf("  frame[%d]: dx=%.2f dy=%.2f conf=%.3f tripod=%d\n",
               k, stats.shifts[k].dx, stats.shifts[k].dy, stats.shifts[k].confidence, stats.shifts[k].is_tripod);
    }
    return 0;
}
