#include "host.h"
#include "gpu.h"
#include "lv_picogpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef HOST_HEIGHT
#define HOST_HEIGHT 360
#endif
enum { W = 640, H = HOST_HEIGHT, TOP = (480 - H) / 2 };
bool host_gpu, host_always_alpha;
static FILE *out;
static uint32_t now;
static uint8_t sw_screen[W * H];

static uint32_t tick(void) { return now; }

/* The original demo's way to the screen: LVGL renders 20 rows of RGB565 at a
 * time, and the upper bits of each channel go to an RGB332 buffer. */
static void sw_flush(lv_display_t *d, const lv_area_t *a, uint8_t *px) {
    const uint16_t *c = (const uint16_t *)px;
    for (int y = a->y1; y <= a->y2; y++) for (int x = a->x1; x <= a->x2; x++, c++) {
        sw_screen[y * W + x] = (uint8_t)((*c >> 13 & 7) << 5 | (*c >> 8 & 7) << 2 | (*c >> 3 & 3));
    }
    lv_display_flush_ready(d);
}

static uint8_t batch[2][GPU_BATCH_MAX];
static uint8_t *send(uint8_t *buf, uint32_t len) {
    if (len == 0) return buf;
    gpu_hal_cs_assert(); gpu_hal_spi_write(buf, len); gpu_hal_cs_deassert();
    memset(buf, 0xEE, GPU_BATCH_MAX);
    return buf == batch[0] ? batch[1] : batch[0];
}

static void print(lv_log_level_t level, const char *text) { (void)level; fputs(text, stdout); }

void host_open(int argc, char **argv) {
    if (argc != 3) { printf("usage: %s sw|gpu OUT\n", argv[0]); exit(2); }
    host_gpu = strcmp(argv[1], "gpu") == 0;
    out = fopen(argv[2], "wb");
    if (!out) { printf("cannot write %s\n", argv[2]); exit(2); }
}

void host_display(void) {
    lv_log_register_print_cb(print);
    if (host_gpu) {
        const lv_picogpu_port_t port = { .buffer = batch[0], .buffer_size = GPU_BATCH_MAX, .send = send };
        const lv_picogpu_config_t config = { .profile = GPU_PROFILE_640x480_SINGLE, .hor_res = W, .ver_res = H,
                                             .list_size = getenv("LIST") ? (uint32_t)atoi(getenv("LIST")) : 0 };
        if (!lv_picogpu_create(&port, &config)) { printf("no display\n"); exit(2); }
    } else {
        static uint8_t buf[W * 60 * 2] __attribute__((aligned(4)));
        const int rows = getenv("SW_ROWS") ? atoi(getenv("SW_ROWS")) : 20;
        lv_display_t *d = lv_display_create(W, H);
        lv_display_set_flush_cb(d, sw_flush);
        lv_display_set_buffers(d, buf, NULL, (uint32_t)(W * rows * 2), LV_DISPLAY_RENDER_MODE_PARTIAL);
    }
}

void host_start(int argc, char **argv) {
    host_open(argc, argv);
    lv_init();
    lv_tick_set_cb(tick);
    if (getenv("EAT")) lv_malloc((size_t)atoi(getenv("EAT"))); /* less memory for LVGL */
    host_display();
}

void host_run(uint32_t ms) {
    for (uint32_t end = now + ms; now < end;) { now += 5; lv_timer_handler(); }
}

void host_record(void) {
    if (!host_gpu) { fwrite(sw_screen, 1, sizeof sw_screen, out); return; }
    const uint8_t *s = test_gpu_screen();
    for (int i = 0; i < 640 * TOP; i++) if (s[i] || s[640 * (TOP + H) + i]) { printf("drawn outside of LVGL's screen\n"); exit(1); }
    fwrite(s + 640 * TOP, 1, W * H, out);
}

void host_finish(void) {
    fclose(out);
    if (!host_gpu) return;
    const lv_picogpu_stats_t *s = lv_picogpu_get_stats();
    printf("%u refreshes, %u areas, %u tasks (%u slow), %u uploads and %u hits, %u bytes uploaded; %u transfers with %u bytes; %u lost, %u restarts; %u passes, %u spills, list %u bytes\n",
           s->refreshes, s->areas, s->tasks, s->slow_tasks, s->vram_misses, s->vram_hits, s->upload_bytes,
           test_gpu_stats.transfers, test_gpu_stats.bytes, s->lost_transfers, s->restarts,
           s->passes, s->spills, s->list_bytes);
}
