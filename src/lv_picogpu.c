/**
 * @file lv_picogpu.c
 * Display: LVGL refreshes the screen area by area. Each area is drawn into a
 * surface in the GPU's memory, where nobody sees it, and copied to the screen
 * when it is finished. Unlike drawing on the screen directly this never flickers,
 * although there is only memory for one screen buffer.
 */
#include "lv_picogpu_private.h"
#include <string.h>

#define CHECK_PERIOD 200 /*[ms] between two looks at the GPU's state*/

pg_t pg;

static void flush_cb(lv_display_t * disp, const lv_area_t * area, uint8_t * px_map);
static void refresh_cb(lv_event_t * e);
static void delete_cb(lv_event_t * e);
static void check_cb(lv_timer_t * timer);
static void check_gpu(void);

void lv_picogpu_lock(void)
{
    if(pg.port.lock) pg.port.lock();
}

uint32_t lv_picogpu_reserved(void)
{
    return pg.reserved;
}

void lv_picogpu_unlock(void)
{
    if(pg.port.unlock) pg.port.unlock();
}

const lv_picogpu_stats_t * lv_picogpu_get_stats(void)
{
    return &pg.stats;
}

/*Also after a reset of the GPU. Everything in its memory is gone then.*/
static bool configure(void)
{
    gpu_system_config(pg.config.profile, GPU_RESERVE_VM_NO);
    if(gpu_get_profile() != pg.config.profile) return false;

    uint32_t vram = gpu_get_vram_free();
    if(vram < pg.config.reserve) return false;
    vram = (vram - pg.config.reserve) & ~3u;
    const uint32_t row = (uint32_t)pg.config.hor_res * 2u;
    uint32_t surface = pg.config.surface_size ? pg.config.surface_size : vram / 2u;
    surface -= surface % row;
    if(surface == 0 || surface + PG_SCRATCH_SIZE + 4096u > vram) return false;
    pg.surface = 0;
    pg.surface_size = surface;
    pg.scratch = surface;
    pg.cache = surface + PG_SCRATCH_SIZE;
    pg.cache_size = vram - pg.cache;
    pg.reserved = vram;
    pg_vram_clear();

    gpu_set_dither_mode(pg.config.dither ? 2 : 0);
    gpu_fill_screen(0);
    pg.target_set = false;
    pg.errors_seen = gpu_get_link_errors();
    gpu_batch_begin(pg.port.buffer, pg.port.buffer_size, pg.port.send);
    return true;
}

lv_display_t * lv_picogpu_create(const lv_picogpu_port_t * port, const lv_picogpu_config_t * config)
{
    static uint32_t no_pixels[4]; /*LVGL wants a buffer. Nothing is ever written into it.*/
    LV_ASSERT_MSG(pg.disp == NULL, "there can be one PicoGPU display");
    memset(&pg, 0, sizeof(pg));
    pg.port = *port;
    pg.config = *config;
    pg.refresh_id = 1;

    if(!gpu_wait_ready(10000)) {
        LV_LOG_ERROR("PicoGPU does not answer");
        return NULL;
    }
    if(!(gpu_get_capabilities() & GPU_CAP_SURFACES)) {
        LV_LOG_ERROR("PicoGPU's firmware is too old: 1.3.0 or newer is needed");
        return NULL;
    }
    if(!pg_vram_init() || !configure()) {
        LV_LOG_ERROR("PicoGPU: profile 0x%02X does not work", config->profile);
        return NULL;
    }
    static const struct { uint8_t profile; int16_t w, h; } screens[] = {
        { GPU_PROFILE_320x240_DOUBLE, 320, 240 }, { GPU_PROFILE_640x480_SINGLE, 640, 480 },
        { GPU_PROFILE_320x180_DOUBLE, 320, 180 }, { GPU_PROFILE_640x360_SINGLE, 640, 360 },
        { GPU_PROFILE_320x240_16BPP, 320, 240 }, { GPU_PROFILE_320x180_16BPP, 320, 180 },
    };
    for(uint32_t i = 0; i < sizeof(screens) / sizeof(screens[0]); i++) {
        if(screens[i].profile != config->profile) continue;
        pg.ofs_x = (screens[i].w - config->hor_res) / 2;
        pg.ofs_y = (screens[i].h - config->ver_res) / 2;
    }

    pg_draw_init();
    pg_blend_init();
    pg.disp = lv_display_create(config->hor_res, config->ver_res);
    if(pg.disp == NULL) return NULL;
    lv_display_set_color_format(pg.disp, PG_COLOR_FORMAT);
    lv_display_set_buffers(pg.disp, no_pixels, NULL, pg.surface_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(pg.disp, flush_cb);
    lv_display_add_event_cb(pg.disp, refresh_cb, LV_EVENT_REFR_START, NULL);
    lv_display_add_event_cb(pg.disp, refresh_cb, LV_EVENT_REFR_READY, NULL);
    lv_display_add_event_cb(pg.disp, delete_cb, LV_EVENT_DELETE, NULL);
    pg.check_timer = lv_timer_create(check_cb, CHECK_PERIOD, NULL);
    return pg.disp;
}

void lv_picogpu_set_dither(bool on)
{
    pg.config.dither = on;
    if(pg.disp == NULL || pg.suspended) return;
    lv_picogpu_lock();
    gpu_set_dither_mode(on ? 2 : 0);
    lv_picogpu_unlock();
    lv_obj_invalidate(lv_display_get_screen_active(pg.disp));
}

/*The area that has been drawn into the surface goes to the screen*/
static void flush_cb(lv_display_t * disp, const lv_area_t * area, uint8_t * px_map)
{
    LV_UNUSED(px_map);
    lv_picogpu_lock();
    if(pg.target_set && !pg.suspended) {
        pg_clip(&pg.chunk);
        gpu_set_render_target_screen();
        const gpu_image_t img = {
            .x = (int16_t)(area->x1 + pg.ofs_x), .y = (int16_t)(area->y1 + pg.ofs_y),
            .w = (uint16_t)lv_area_get_width(area), .h = (uint16_t)lv_area_get_height(area),
            .offset = pg.surface,
            .src_w = (uint16_t)lv_area_get_width(area), .src_h = (uint16_t)lv_area_get_height(area),
            .format = GPU_IMAGE_RGB565, .flags = pg.config.allow_tearing ? 0 : GPU_IMAGE_NO_TEAR, .opacity = GPU_OPAQUE,
        };
        gpu_draw_image(&img);
        pg.target_set = false;
        gpu_batch_flush(); /*let the GPU start while LVGL prepares the next area*/
    }
    lv_picogpu_unlock();
    lv_display_flush_ready(disp);
}

static void redraw_all(void)
{
    pg_vram_clear(); /*uploads may be among what was lost*/
    lv_obj_invalidate(lv_display_get_screen_active(pg.disp));
    lv_obj_invalidate(lv_display_get_layer_top(pg.disp));
    lv_obj_invalidate(lv_display_get_layer_sys(pg.disp));
}

/*Transfers can be damaged on the way, and the GPU can lose its power or be reset
 *without the host noticing. Not after every refresh, because a query waits until
 *the GPU has drawn everything.*/
static void check_cb(lv_timer_t * timer)
{
    LV_UNUSED(timer);
    if(pg.disp == NULL) return;
    lv_picogpu_lock();
    check_gpu();
    lv_picogpu_unlock();
}

static void check_gpu(void)
{
    const uint8_t profile = gpu_get_profile();
    if(profile == pg.config.profile) {
        const uint32_t errors = gpu_get_link_errors();
        if(errors == pg.errors_seen) return;
        LV_LOG_WARN("PicoGPU: %u transfers were damaged", (unsigned)(errors - pg.errors_seen));
        pg.stats.lost_transfers += errors - pg.errors_seen;
        pg.errors_seen = errors;
        redraw_all();
        return;
    }
    LV_LOG_WARN("PicoGPU has been reset (profile 0x%02X)", profile);
    gpu_batch_end();
    if(gpu_wait_ready(100) && configure()) {
        pg.stats.restarts++;
        redraw_all();
    }
}

void lv_picogpu_suspend(void)
{
    if(pg.disp == NULL || pg.suspended) return;
    lv_display_enable_invalidation(pg.disp, false);
    lv_timer_pause(lv_display_get_refr_timer(pg.disp));
    lv_timer_pause(pg.check_timer);
    lv_picogpu_lock();
    gpu_batch_end();
    pg.suspended = true;
    lv_picogpu_unlock();
}

bool lv_picogpu_resume(void)
{
    if(pg.disp == NULL || !pg.suspended) return true;
    lv_picogpu_lock();
    gpu_batch_end(); /*the program's*/
    const bool ok = configure(); /*if not, check_gpu() tries again and again*/
    pg.suspended = false;
    lv_picogpu_unlock();
    lv_display_enable_invalidation(pg.disp, true);
    lv_timer_resume(pg.check_timer);
    lv_timer_resume(lv_display_get_refr_timer(pg.disp));
    redraw_all();
    return ok;
}

static void refresh_cb(lv_event_t * e)
{
    lv_picogpu_lock();
    if(lv_event_get_code(e) == LV_EVENT_REFR_START) {
        pg.stats.refreshes++;
        if(++pg.refresh_id == 0) pg.refresh_id = 1;
    }
    else {
        gpu_batch_flush();
    }
    lv_picogpu_unlock();
}

static void delete_cb(lv_event_t * e)
{
    LV_UNUSED(e);
    lv_picogpu_lock();
    gpu_batch_end();
    pg_vram_clear();
    lv_timer_delete(pg.check_timer);
    pg.disp = NULL;
    lv_picogpu_unlock();
}
