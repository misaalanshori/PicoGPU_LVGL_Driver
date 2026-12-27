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
#include "graphics/palette.h"
#include "graphics/target.h"
#include "assets/vram.h"
#include "error_codes.h"
#include "opcodes.h"

gpu_state_t g_state;
void coprocessor_set_error(uint8_t err) { g_state.last_error = err; }
void event_buffer_push(uint8_t type, uint32_t payload) { (void)type; (void)payload; }
void display_rp2350_wait_beam(int y0, int y1) { (void)y0; (void)y1; }
void display_rp2350_palette_changed(void) {}

static uint8_t screen_a[460 * 1024], screen_b[460 * 1024], vram[340 * 1024];
static uint8_t wire[GPU_BATCH_MAX], reply[64];
static uint32_t wired, replied, errors, profile = 0xFF;
static bool foreign; /* the program borrowed the GPU: its drawing is not looked at */
bool test_gpu_borrowed;
test_gpu_stats_t test_gpu_stats;
int test_gpu_damage; /* 1: lose the next transfer; 2: reset */

static uint32_t profile_vram(uint8_t id) {
    switch (id) {
        case 0x01: return 289u * 1024u; case 0x02: return 128u * 1024u; case 0x03: return 331u * 1024u; case 0x04: return 216u * 1024u;
        case 0x05: return  15u * 1024u; case 0x06: return  47u * 1024u; case 0x07: return 201u * 1024u; case 0x08: return  51u * 1024u;
        case 0x09: return 131u * 1024u; case 0x0A: return 208u * 1024u; case 0x0B: return  39u * 1024u;
        case 0x11: return 139u * 1024u; case 0x12: return 216u * 1024u; case 0x13: return  15u * 1024u; case 0x14: return 201u * 1024u;
        case 0x15: return  51u * 1024u; case 0x16: return  47u * 1024u; case 0x17: return 171u * 1024u; case 0x18: return  43u * 1024u;
        case 0x21: return 139u * 1024u; case 0x22: return 191u * 1024u; case 0x23: return  43u * 1024u; case 0x24: return  12u * 1024u;
        case 0x51: return 201u * 1024u; case 0x52: return  12u * 1024u; case 0x53: return  43u * 1024u; case 0x54: return  61u * 1024u; case 0x55: return 27u * 1024u;
        case 0x61: return 166u * 1024u; case 0x62: return 166u * 1024u; case 0x63: return 201u * 1024u; case 0x64: return  13u * 1024u;
        default:   return 128u * 1024u;
    }
}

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
        case GPU_OP_SYSTEM_CONFIG: {
            gpu_profile_info_t known;
            if (!gpu_profile_info(p[0], &known)) return;
            profile = p[0];
            foreign = test_gpu_borrowed;
            test_gpu_stats.foreign += foreign;
            memset(&g_state, 0, sizeof g_state);
            g_state.active_profile_id = (uint8_t)profile;
            g_state.bpp_class = known.bits;
            g_state.active_pixel_format = known.bits == 16 ? PIXEL_FORMAT_RGB565 : known.bits == 4 ? PIXEL_FORMAT_RGB121
                                        : known.bits == 2 ? PIXEL_FORMAT_MONO2 : known.bits == 1 ? PIXEL_FORMAT_MONO1 : PIXEL_FORMAT_RGB332;
            palette_select(g_state.active_pixel_format);
            memset(screen_a, 0, sizeof screen_a);
            memset(screen_b, 0, sizeof screen_b);
            memset(vram, 0xA5, sizeof vram);
            const uint32_t vsize = getenv("VRAM") ? (uint32_t)atoi(getenv("VRAM")) : profile_vram((uint8_t)profile);
            vram_init(vram, vsize <= sizeof vram ? vsize : sizeof vram);
            g_fb_back = screen_a;
            g_fb_front = known.buffers == 2 ? screen_b : screen_a;
            g_fb_width = known.width;
            g_fb_height = known.height;
            g_fb_bpp = known.bits;
            g_fb_stride = ((uint32_t)known.width * known.bits + 7u) / 8u;
            g_fb_size = g_fb_stride * known.height;
            target_init();
            scissor_init();
            return;
        }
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
        case GPU_OP_SET_PIXEL_FORMAT:  if (len >= 1) { g_state.active_pixel_format = p[0]; palette_select(p[0]); } return;
        case GPU_OP_SET_PALETTE:       handle_set_palette(p, len); return;
        case GPU_OP_SWAP_BUFFERS:      /* fall through */
        case GPU_OP_SWAP_BUFFERS_IMM:  target_flip(); return;
        case GPU_OP_AUDIO_CONFIG:      /* fall through */
        case GPU_OP_AUDIO_WRITE:       return;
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

const uint8_t *test_gpu_screen(void) { return g_fb_front; }
