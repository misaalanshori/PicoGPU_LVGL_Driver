/* A PicoGPU for this PC: the firmware's own drawing code behind the gpu_hal_*
 * functions of the host SDK. No timing, no display; the picture is in
 * test_gpu_screen(). */
#include "gpu.h"
#include "gpu_driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* from the PicoGPU repository */
#include "graphics/effects.h"
#include "graphics/primitives.h"
#include "graphics/region.h"
#include "graphics/scissor.h"
#include "graphics/blit.h"
#include "graphics/image.h"
#include "graphics/target.h"
#include "assets/vram.h"
#include "error_codes.h"

gpu_state_t g_state;
void coprocessor_set_error(uint8_t err) { g_state.last_error = err; }
void event_buffer_push(uint8_t type, uint32_t payload) { (void)type; (void)payload; }
void display_rp2350_wait_beam(int y0, int y1) { (void)y0; (void)y1; }
void display_rp2350_palette_changed(void) {}

static uint8_t screen[640 * 480], vram[128 * 1024];
static uint8_t wire[GPU_BATCH_MAX], reply[64];
static uint32_t wired, replied, errors, profile = 0xFF;
static bool foreign; /* another profile than LVGL's: its drawing is not looked at */
bool test_gpu_borrowed;
test_gpu_stats_t test_gpu_stats;
int test_gpu_damage; /* 1: lose the next transfer; 2: reset */

static void die(const char *what, int n) { printf("GPU: %s (%d)\n", what, n); exit(2); }

static void answer(uint32_t v, uint8_t len) {
    const uint32_t data[3] = { v };
    reply[0] = 0xA5;
    reply[1] = len;
    memcpy(reply + 2, data, len);
    uint16_t crc = 0xFFFF;
    for (int i = 1; i < 2 + len; i++) {
        crc ^= (uint16_t)(reply[i] << 8);
        for (int k = 0; k < 8; k++) crc = (uint16_t)(crc & 0x8000 ? crc << 1 ^ 0x1021 : crc << 1);
    }
    reply[2 + len] = (uint8_t)crc;
    reply[3 + len] = (uint8_t)(crc >> 8);
    replied = 0;
}

static void execute(uint8_t op, const uint8_t *p, uint16_t len) {
    test_gpu_stats.commands[op]++;
    switch (op) {
        case GPU_OP_GET_VERSION:      answer(0x0301, 4); return;
        case GPU_OP_GET_CAPABILITIES: answer(GPU_CAP_SURFACES, 4); return;
        case GPU_OP_GET_PROFILE:      answer(profile, 1); return;
        case GPU_OP_GET_VRAM_FREE:    answer(profile == 0xFF ? 0 : vram_get_free(), 4); return;
        case GPU_OP_GET_LINK_ERRORS:  answer(errors, 4); return;
        case GPU_OP_GET_STATUS:       answer(g_state.last_error, 1); return;
        case GPU_OP_SYSTEM_CONFIG:
            { gpu_profile_info_t known; if (!gpu_profile_info(p[0], &known)) return; }
            profile = p[0];
            foreign = test_gpu_borrowed || profile != GPU_PROFILE_640x480_SINGLE;
            test_gpu_stats.foreign += foreign;
            memset(&g_state, 0, sizeof g_state);
            memset(screen, 0, sizeof screen);
            memset(vram, 0xA5, sizeof vram);
            vram_init(vram, getenv("VRAM") ? (uint32_t)atoi(getenv("VRAM")) : sizeof vram);
            g_fb_back = g_fb_front = screen;
            g_fb_width = g_fb_stride = 640; g_fb_height = 480; g_fb_bpp = 8; g_fb_size = sizeof screen;
            target_init();
            scissor_init();
            return;
        default: break;
    }
    if (op == GPU_OP_SOFT_RESET) { profile = 0xFF; return; }
    switch (op) { /* of no interest to LVGL */
        case GPU_OP_GET_VRAM_USED: case GPU_OP_GET_SRAM_FREE: answer(0, 4); return;
        case GPU_OP_VRAM_ALLOC_NAMED: case GPU_OP_VRAM_LOOKUP: answer(0xFFFFFFFF, 4); return;
        case GPU_OP_GET_FRAME_STATS: case GPU_OP_GET_AUDIO_STATE: answer(0, 8); return;
        case GPU_OP_GET_VM_STATE:      answer(0, 2); return;
        case GPU_OP_GET_EVENTS:        answer(0, 1); return;
        case GPU_OP_GET_FONT_METADATA: answer(0x00080008, 7); return;
        default: if (foreign && (op < 0xE0 || op > GPU_OP_GET_AUDIO_STATE)) return; break;
    }
    if (profile == 0xFF) return; /* not configured */
    switch (op) {
        case GPU_OP_SET_DITHER_MODE:   g_state.dither_mode = p[0]; return;
        case GPU_OP_PUSH_CLIP_RECT:    { int16_t v[4]; memcpy(v, p, 8); if (!scissor_push(v[0], v[1], v[2], v[3])) die("clip stack", 0); return; }
        case GPU_OP_POP_CLIP_RECT:     if (!scissor_pop()) die("clip stack", 1); return;
        case GPU_OP_FILL_SCREEN:       handle_fill_screen(p, len); break;
        case GPU_OP_DRAW_PRIMITIVE:    handle_draw_primitive(p, len); break;
        case GPU_OP_UPLOAD_VRAM:       handle_upload_vram(p, len); break;
        case GPU_OP_SET_RENDER_TARGET: handle_set_render_target(p, len); break;
        case GPU_OP_BLEND_RECT:        handle_blend_rect(p, len); break;
        case GPU_OP_DRAW_IMAGE:        handle_draw_image(p, len); break;
        case GPU_OP_DRAW_GLYPHS:       handle_draw_glyphs(p, len); break;
        default:                       die("unknown command", op);
    }
    if (g_state.last_error != ERR_OK) die("command failed", op << 8 | g_state.last_error);
}

void gpu_hal_cs_assert(void) { wired = 0; }
void gpu_hal_spi_write(const uint8_t *d, uint32_t len) {
    if (wired + len > sizeof wire) die("transfer too long", (int)(wired + len));
    memcpy(wire + wired, d, len);
    wired += len;
}
void gpu_hal_spi_read(uint8_t *d, uint32_t len) { memcpy(d, reply + replied, len); replied += len; }
bool gpu_hal_busy(void) { return false; }
void gpu_hal_delay_us(uint32_t us) { (void)us; }
void gpu_hal_cs_deassert(void) {
    if (wired == 0) return;
    test_gpu_stats.transfers++;
    test_gpu_stats.bytes += wired;
    if (test_gpu_damage && wire[1] < 0xE0) {
        if (test_gpu_damage == 2) profile = 0xFF;
        else errors++;
        test_gpu_damage = 0;
        return;
    }
    for (uint32_t at = 0; at < wired;) {
        const uint32_t len = wire[at + 2] | (uint32_t)wire[at + 3] << 8;
        if (wire[at] != GPU_SYNC_BYTE || at + len + 6 > wired) die("damaged packet", (int)at);
        execute(wire[at + 1], wire + at + 4, (uint16_t)len);
        at += len + 6;
    }
    wired = 0;
}

const uint8_t *test_gpu_screen(void) { return screen; }
