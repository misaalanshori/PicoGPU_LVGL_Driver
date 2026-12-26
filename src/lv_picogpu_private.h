/**
 * @file lv_picogpu_private.h
 * Shared by the files of the driver. There can be one PicoGPU display.
 */
#ifndef LV_PICOGPU_PRIVATE_H
#define LV_PICOGPU_PRIVATE_H

#include "lv_picogpu.h"
#include "lvgl_private.h"

/** The display's color format. The surface really holds plain RGB565; the
 * unusual value tells LVGL's software renderer apart from other layers, so that
 * its blending can be handed to the GPU (see lv_picogpu_blend.c). */
#define PG_COLOR_FORMAT LV_COLOR_FORMAT_RGB565_SWAPPED

typedef struct {
    lv_display_t * disp;
    lv_picogpu_port_t port;
    lv_picogpu_config_t config;
    int32_t ofs_x, ofs_y;       /**< of LVGL's screen on the GPU's */

    /*VRAM: the surface, then scratch, then the cache*/
    uint32_t surface, surface_size;
    uint32_t scratch;
    uint32_t cache, cache_size;
    uint32_t reserved;           /*everything from here on belongs to the program*/

    bool target_set;            /**< the GPU draws into the surface */
    lv_area_t chunk;            /**< the part of the screen that the surface holds */
    bool clipped;               /**< a clip rectangle is set on the GPU... */
    lv_area_t clip;             /**< ...this one */

    bool suspended;             /**< the program has the GPU */
    uint32_t refresh_id;        /**< counts refreshes, never 0 */
    lv_timer_t * check_timer;
    uint32_t errors_seen;
    lv_picogpu_stats_t stats;
} pg_t;

extern pg_t pg;

#define PG_SCRATCH_SIZE 4096u

/*=====================
 * lv_picogpu_draw.c
 *====================*/
void pg_draw_init(void);

/** Colour and opacity as LVGL's renderer treats them */
static inline uint16_t pg_color(lv_color_t c) { return lv_color_to_u16(c); }
static inline uint8_t pg_opa(lv_opa_t opa) { return opa >= LV_OPA_MAX ? 255 : opa; }
static inline uint8_t pg_mix(uint8_t a, uint8_t opa) { return opa == 255 ? a : a == 255 ? opa : LV_OPA_MIX2(a, opa); }

/** Fill `area` (screen coordinates) as far as it is in `clip` */
void pg_rect(const lv_area_t * area, const lv_area_t * clip, uint16_t color, uint8_t opa);

/** Draw from VRAM. `img` is complete except for x and y, which `area` gives. */
void pg_image(gpu_image_t * img, const lv_area_t * area, const lv_area_t * clip);

/** Let the GPU cut off what is outside of `clip` */
void pg_clip(const lv_area_t * clip);

/** Draw collected letters now, before something overwrites them in VRAM */
void pg_flush_glyphs(void);

/*=====================
 * lv_picogpu_blend.c
 *====================*/
void pg_blend_init(void);

/** Everything the software renderer blended so far is with the GPU */
void pg_blend_flush(void);

/** Render a shape of one color into `buf` (`area` rows of alpha values) instead
 * of drawing it. `task` is the task whose descriptor `render` gets. */
typedef void (*pg_render_cb_t)(lv_draw_task_t * t, const void * dsc, const lv_area_t * coords);
void pg_capture(lv_draw_task_t * task, pg_render_cb_t render, const void * dsc, const lv_area_t * coords,
                const lv_area_t * area, uint8_t * buf);

/** Convert `w` pixels to RGB565, and to alpha values if `alpha` is not NULL
 * @return false if the format is not supported */
bool pg_convert(lv_color_format_t cf, const uint8_t * src, int32_t w, uint16_t * color, uint8_t * alpha);

/*=====================
 * lv_picogpu_vram.c
 *====================*/
#define PG_NO_VRAM 0xFFFFFFFFu

bool pg_vram_init(void);
void pg_vram_clear(void);

/** Offset of what has been stored under `key`, or PG_NO_VRAM. `*note` gets the
 * pointer stored with it. */
uint32_t pg_vram_find(uint64_t key, void ** note);

/** Make room for `size` bytes and remember them under `key` (0: cannot be found
 * again, valid until the next call). `note` is freed when they are given up.
 * @return PG_NO_VRAM if it does not fit; `note` is freed then too */
uint32_t pg_vram_add(uint64_t key, uint32_t size, void * note);

void pg_vram_upload(uint32_t offset, const uint8_t * data, uint32_t size);

/** 64-bit FNV-1a, to turn descriptors into keys */
#define PG_HASH_START 0xcbf29ce484222325ull
uint64_t pg_hash(uint64_t h, const void * data, uint32_t size);

#endif /*LV_PICOGPU_PRIVATE_H*/
