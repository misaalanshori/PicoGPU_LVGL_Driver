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
static void redraw_all(void);

/*How much LVGL gets at a time*/
#define PATIENCE 8u /*refreshes until everything is tried again...*/
#define MODEST   4u /*...or this many in a row that needed little*/
static uint32_t no_pixels[4]; /*LVGL wants a buffer. Nothing is ever written into it.*/
static struct {
    uint32_t size;      /*bytes, as if the pixels were in the host's memory*/
    uint32_t calm;      /*refreshes since the last change*/
    uint32_t patience;
    uint32_t modest;    /*refreshes in a row that needed little memory*/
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
    gpu_profile_info_t screen;
    if(!gpu_profile_info(pg.config.profile, &screen)) return false;
    gpu_system_config(pg.config.profile, GPU_RESERVE_VM_NO);
    if(gpu_get_profile() != pg.config.profile) return false;

    uint32_t vram = gpu_get_vram_free();
    if(vram < pg.config.reserve) return false;
    vram = (vram - pg.config.reserve) & ~3u;
    const uint32_t row = (uint32_t)pg.config.hor_res * 2u;
    const uint32_t pair = row * 2u; /*begin_band() draws at least 2 rows*/
    uint32_t surface = pg.config.surface_size ? pg.config.surface_size : vram / 2u;
    surface -= surface % pair;
    if(surface < pair) surface = pair;
    if(surface + 2048u > vram) return false;
    pg.surface = 0;
    pg.surface_size = surface;
    pg.cache = surface;
    pg.cache_size = vram - pg.cache;
    pg.reserved = vram;
    pg.double_buffered = screen.buffers == 2;
    pg.has_stale = pg.has_next_stale = false;
    pg_list_drop();
    pg_vram_clear();

    if(pg.config.pixel_format) gpu_set_pixel_format(pg.config.pixel_format);
    if(pg.config.palette) gpu_set_palette(0, pg.config.palette, pg.config.palette_size);
    gpu_set_dither_mode(pg.config.dither ? 2 : 0);
    gpu_fill_screen(0);
    if(pg.double_buffered) {
        gpu_swap_buffers();
        gpu_fill_screen(0);
    }
    pg.errors_seen = gpu_get_link_errors();
    gpu_batch_begin(pg.port.buffer, pg.port.buffer_size, pg.port.send);
    return true;
}

lv_display_t * lv_picogpu_create(const lv_picogpu_port_t * port, const lv_picogpu_config_t * config)
{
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
    lv_display_add_event_cb(pg.disp, refresh_cb, LV_EVENT_INVALIDATE_AREA, NULL);
    lv_display_add_event_cb(pg.disp, refresh_cb, LV_EVENT_RENDER_START, NULL);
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

void lv_picogpu_set_palette(const uint16_t * palette, uint16_t count)
{
    pg.config.palette = palette;
    pg.config.palette_size = count;
    if(pg.disp == NULL || pg.suspended || !palette || count == 0) return;
    lv_picogpu_lock();
    gpu_set_palette(0, palette, count);
    gpu_batch_flush();
    lv_picogpu_unlock();
    lv_obj_invalidate(lv_display_get_screen_active(pg.disp));
}

bool lv_picogpu_reconfigure(const lv_picogpu_config_t * config)
{
    if(pg.disp == NULL || config == NULL) return false;
    const lv_picogpu_config_t old_cfg = pg.config;
    lv_picogpu_lock();
    pg_list_drop();
    gpu_batch_end();
    pg.config = *config;
    const bool ok = configure();
    if(!ok) {
        pg.config = old_cfg;
        configure();
        lv_picogpu_unlock();
        return false;
    }
    gpu_profile_info_t screen;
    pg.ofs_x = pg.ofs_y = 0;
    if(gpu_profile_info(config->profile, &screen)) {
        pg.ofs_x = (screen.width - config->hor_res) / 2;
        pg.ofs_y = (screen.height - config->ver_res) / 2;
    }
    lv_picogpu_unlock();

    pass.size = screen_size();
    pass.patience = PATIENCE;
    pass.calm = pass.modest = 0;
    pg.rest_count = pg.dirty_count = 0;
    lv_display_set_resolution(pg.disp, config->hor_res, config->ver_res);
    lv_display_set_buffers(pg.disp, no_pixels, NULL, pass.size, LV_DISPLAY_RENDER_MODE_PARTIAL);
    redraw_all();
    return true;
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

/*If the command is lost that selects the surface, the following ones draw on the screen. Next
 *to LVGL's part of it nobody would ever paint over that.*/
static void clear_border(void)
{
    gpu_profile_info_t screen;
    if(!gpu_profile_info(pg.config.profile, &screen)) return;
    const int32_t w = screen.width, h = screen.height, right = pg.ofs_x + pg.config.hor_res, low = pg.ofs_y + pg.config.ver_res;
    gpu_set_render_target_screen();
    if(pg.ofs_y > 0) gpu_rect_filled(0, 0, (int16_t)w, (int16_t)pg.ofs_y, 0);
    if(low < h) gpu_rect_filled(0, (int16_t)low, (int16_t)w, (int16_t)(h - low), 0);
    if(pg.ofs_x > 0) gpu_rect_filled(0, (int16_t)pg.ofs_y, (int16_t)pg.ofs_x, (int16_t)pg.config.ver_res, 0);
    if(right < w) gpu_rect_filled((int16_t)right, (int16_t)pg.ofs_y, (int16_t)(w - right), (int16_t)pg.config.ver_res, 0);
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
        clear_border();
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
    /*It was too soon if the last change was such an attempt*/
    pass.patience = pass.calm == 0 ? LV_MIN(pass.patience * 2u, 256u) : PATIENCE;
    pass.calm = 0;
}

/*---------------------------------------------------
 * Several areas in one pass
 *--------------------------------------------------*/

/*What a pass takes on an ESP32-S3, in hundredths of a millisecond*/
#define PASS    50u /*itself*/
#define REACHED 3u  /*each widget that LVGL looks at*/
#define DRAWN   15u /*and each one that it draws*/

typedef struct {
    const lv_area_t * area;
    uint32_t count;
    lv_area_t around;
    uint32_t apart, together; /*the work*/
} work_t;

/*`in`: the areas that the widget is in, one bit each*/
static void count_children(const lv_obj_t * obj, uint32_t in, work_t * w)
{
    const uint32_t n = lv_obj_get_child_count(obj);
    for(uint32_t i = 0; i < n; i++) {
        const lv_obj_t * child = obj->spec_attr->children[i];
        if(lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN)) continue;
        lv_area_t a = child->coords;
        const int32_t ext = child->spec_attr ? child->spec_attr->ext_draw_size : 0;
        if(ext) lv_area_increase(&a, ext, ext);
        w->together += REACHED;
        uint32_t child_in = 0;
        for(uint32_t k = 0; k < w->count; k++) {
            if(!(in >> k & 1u)) continue;
            w->apart += REACHED;
            if(!lv_area_is_on(&a, &w->area[k])) continue;
            w->apart += DRAWN;
            child_in |= 1u << k;
        }
        if(!lv_area_is_on(&a, &w->around)) continue;
        w->together += DRAWN;
        count_children(child, child_in, w);
    }
}

/*LVGL goes through its widgets once for each area that has changed. If they are many, it is
 *less work to do this once for the whole area around them.*/
static void join_areas(void)
{
    lv_display_t * const d = pg.disp;
    pg.dirty_count = 0;
    if(pass.drawing_rest || pass.size < screen_size()) return; /*there was too little memory a moment ago*/
    uint32_t first = 0;
    for(uint32_t i = d->inv_p; i-- > 0;) {
        if(d->inv_area_joined[i]) continue;
        pg.dirty[pg.dirty_count++] = d->inv_areas[i];
        first = i;
    }
    work_t w = { .area = pg.dirty, .count = pg.dirty_count, .around = d->inv_areas[first], .apart = PASS * pg.dirty_count, .together = PASS };
    if(w.count > 1) {
        for(uint32_t i = 0; i < w.count; i++) lv_area_join(&w.around, &w.around, &pg.dirty[i]);
        const lv_obj_t * const layers[] = { d->bottom_layer, d->prev_scr, d->act_scr, d->top_layer, d->sys_layer };
        for(uint32_t i = 0; i < sizeof(layers) / sizeof(layers[0]); i++) {
            if(layers[i]) count_children(layers[i], w.count < 32 ? (1u << w.count) - 1u : 0xFFFFFFFFu, &w);
        }
    }
    if(w.count < 2 || w.together >= w.apart) {
        pg.dirty_count = 0;
        return;
    }
    for(uint32_t i = 0; i < d->inv_p; i++) d->inv_area_joined[i] = i != first;
    d->inv_areas[first] = w.around;
}

static void refresh_cb(lv_event_t * e)
{
    if(lv_event_get_code(e) == LV_EVENT_RENDER_START) {
        join_areas();
        return;
    }
    if(lv_event_get_code(e) == LV_EVENT_INVALIDATE_AREA) {
        /*LVGL 9.5 does not draw transparent and transformed widgets in areas that are a single
         *row high. With an even number of rows there are none, however it divides them.*/
        lv_area_t * a = lv_event_get_param(e);
        a->y1 &= ~1;
        a->y2 = LV_MIN(a->y2 | 1, LV_MAX(pg.config.ver_res - 1, 1));
        return;
    }
    if(pass.drawing_rest) return;
    if(lv_event_get_code(e) == LV_EVENT_REFR_START) {
        pg.stats.refreshes++;
        if(++pg.refresh_id == 0) pg.refresh_id = 1;
        pg.recent_pass = pg.first_pass;
        pg.first_pass = (uint16_t)(pg.pass + 1);
        /*Did the last one get by with half of the memory?*/
        pass.modest = pg.needed < pg.cache_size / 8u ? pass.modest + 1u : 0;
        pg.needed = 0;
        if(pass.size < screen_size() && (++pass.calm >= pass.patience || pass.modest >= MODEST)) {
            set_pass_size(screen_size());
            pass.calm = 0;
        }
        /*On double-buffered profiles, the back buffer still lacks what the previous
         *refresh drew into the front buffer. Add it now so both buffers stay in sync.*/
        if(pg.double_buffered && pg.disp->inv_p > 0) {
            lv_area_t dirty = pg.disp->inv_areas[0];
            for(uint32_t i = 1; i < pg.disp->inv_p; i++) lv_area_join(&dirty, &dirty, &pg.disp->inv_areas[i]);
            pg.next_stale = dirty;
            pg.has_next_stale = true;
            if(pg.has_stale) lv_inv_area(pg.disp, &pg.stale);
        }
        else {
            pg.has_next_stale = false;
        }
        return;
    }
    if(pg.rest_count > 0 && !pg.suspended) draw_rest();
    lv_picogpu_lock();
    if(pg.double_buffered && pg.has_next_stale && !pg.suspended) {
        gpu_swap_buffers();
        pg.stale = pg.next_stale;
        pg.has_stale = true;
        pg.has_next_stale = false;
    }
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
