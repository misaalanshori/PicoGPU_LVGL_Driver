/**
 * @file lv_picogpu.c
 * Display: LVGL refreshes the screen area by area. Each area is drawn into a
 * surface in the GPU's memory, where nobody sees it, and copied to the screen
 * when it is finished. Unlike drawing on the screen directly this never flickers,
 * although there is only memory for one screen buffer.
 *
 * LVGL gets the largest areas for which there is memory: if one turns out to be too
 * large, the next ones are smaller, and after a while larger ones are tried again.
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

/*How much LVGL gets at a time*/
#define PATIENCE 16u /*refreshes until more is tried*/
static struct {
    uint32_t size;      /*bytes, as if the pixels were in the host's memory*/
    uint32_t calm;      /*refreshes since the last change*/
    uint32_t patience;
    bool drawing_rest;
} pass;

static uint32_t screen_size(void)
{
    return (uint32_t)(pg.config.hor_res * pg.config.ver_res) * 2u;
}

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
    if(surface == 0 || surface + 8192u > vram) return false;
    pg.surface = 0;
    pg.surface_size = surface;
    pg.cache = surface;
    pg.cache_size = vram - pg.cache;
    pg.reserved = vram;
    pg_list_drop();
    pg_vram_clear();

    if(pg.config.pixel_format) gpu_set_pixel_format(pg.config.pixel_format);
    if(pg.config.palette) gpu_set_palette(0, pg.config.palette, pg.config.palette_size);
    gpu_set_dither_mode(pg.config.dither ? 2 : 0);
    gpu_fill_screen(0);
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
    gpu_profile_info_t screen;
    if(gpu_profile_info(config->profile, &screen)) {
        pg.ofs_x = (screen.width - config->hor_res) / 2;
        pg.ofs_y = (screen.height - config->ver_res) / 2;
    }

    pg_draw_init();
    pg_blend_init();
    pg.disp = lv_display_create(config->hor_res, config->ver_res);
    if(pg.disp == NULL) return NULL;
    lv_display_set_color_format(pg.disp, PG_COLOR_FORMAT);
    pass.size = screen_size();
    pass.patience = PATIENCE;
    lv_display_set_buffers(pg.disp, no_pixels, NULL, pass.size, LV_DISPLAY_RENDER_MODE_PARTIAL);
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

static void flush_cb(lv_display_t * disp, const lv_area_t * area, uint8_t * px_map)
{
    LV_UNUSED(area);
    LV_UNUSED(px_map);
    lv_picogpu_lock();
    if(pg.suspended) pg_list_drop();
    else pg_list_end();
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
        if(pg.port.link_trouble) pg.port.link_trouble(false);
        redraw_all();
        return;
    }
    LV_LOG_WARN("PicoGPU has been reset (profile 0x%02X)", profile);
    gpu_batch_end();
    if(pg.port.link_trouble) pg.port.link_trouble(true);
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
    pg_list_drop();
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

/*LVGL asks how many rows fit into its buffer before each area*/
static void set_pass_size(uint32_t size)
{
    pass.size = LV_CLAMP(pg.surface_size, size, screen_size());
    pg.disp->buf_act->data_size = pass.size;
}

/*There was no room for everything in some passes, and only a part was drawn*/
static void draw_rest(void)
{
    lv_timer_t * timer = lv_display_get_refr_timer(pg.disp);
    pass.drawing_rest = true;
    while(pg.rest_count > 0) {
        uint32_t largest = 0;
        for(uint32_t i = 0; i < pg.rest_count; i++) {
            largest = LV_MAX(largest, lv_area_get_size(&pg.rest[i]) * 2u);
            lv_inv_area(pg.disp, &pg.rest[i]);
        }
        pg.rest_count = 0;
        set_pass_size(LV_MIN(largest, pass.size) / 2u);
        lv_display_refr_timer(timer);
    }
    pass.drawing_rest = false;
    /*It was too soon if the last change was an attempt with more*/
    pass.patience = pass.calm == 0 ? LV_MIN(pass.patience * 2u, 256u) : PATIENCE;
    pass.calm = 0;
}

static void refresh_cb(lv_event_t * e)
{
    if(pass.drawing_rest) return;
    if(lv_event_get_code(e) == LV_EVENT_REFR_START) {
        pg.stats.refreshes++;
        if(++pg.refresh_id == 0) pg.refresh_id = 1;
        pg.recent_pass = pg.first_pass;
        pg.first_pass = (uint16_t)(pg.pass + 1);
        if(pass.size < screen_size() && ++pass.calm >= pass.patience) {
            set_pass_size(pass.size * 2u);
            pass.calm = 0;
        }
        return;
    }
    if(pg.rest_count > 0 && !pg.suspended) draw_rest();
    lv_picogpu_lock();
    gpu_batch_flush();
    lv_picogpu_unlock();
}

static void delete_cb(lv_event_t * e)
{
    LV_UNUSED(e);
    lv_picogpu_lock();
    pg_list_drop();
    gpu_batch_end();
    pg_vram_clear();
    lv_timer_delete(pg.check_timer);
    pg.disp = NULL;
    lv_picogpu_unlock();
}
