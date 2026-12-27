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

typedef enum {
    PG_IDLE,        /**< LVGL is not drawing */
    PG_RECORD,      /**< commands are collected, for all of `area` */
    PG_DIRECT,      /**< there was no room for all of them: they go to the GPU at once, but only
                      * what is in `band`. LVGL has to draw the rest of `area` again. */
} pg_mode_t;

typedef struct {
    lv_display_t * disp;
    lv_picogpu_port_t port;
    lv_picogpu_config_t config;
    int32_t ofs_x, ofs_y;       /**< of LVGL's screen on the GPU's */

    /*VRAM: the surface, then the cache*/
    uint32_t surface, surface_size;
    uint32_t cache, cache_size;
    uint32_t reserved;          /*everything from here on belongs to the program*/

    pg_mode_t mode;
    lv_area_t area;             /**< the part of the screen that LVGL draws in this pass */
    lv_area_t band;             /**< the part of it that is the GPU's target now */
    lv_area_t dirty[LV_INV_BUF_SIZE]; /**< what really changes in `area`, if LVGL draws several areas as one */
    uint32_t dirty_count;       /**< 0: all of it */
    lv_area_t rest[LV_INV_BUF_SIZE]; /**< what LVGL has to draw again */
    uint32_t rest_count;

    uint16_t pass;              /**< number of this pass... */
    uint16_t first_pass, recent_pass; /**< ...and of the first one of this refresh, and of the one before */
    uint32_t needed;            /**< by this refresh, in units of the cache */
    uint32_t refresh_id;        /**< counts refreshes, never 0 */

    bool suspended;             /**< the program has the GPU */
    bool double_buffered;       /**< profile has two screen buffers; swap after refresh */
    bool has_stale, has_next_stale;
    lv_area_t stale, next_stale; /**< area drawn in the previous / current refresh */
    lv_timer_t * check_timer;
    uint32_t errors_seen;
    lv_picogpu_stats_t stats;
} pg_t;

extern pg_t pg;

/** Colour and opacity as LVGL's renderer treats them */
static inline uint16_t pg_color(lv_color_t c) { return lv_color_to_u16(c); }
static inline uint8_t pg_opa(lv_opa_t opa) { return opa >= LV_OPA_MAX ? 255 : opa; }
static inline uint8_t pg_mix(uint8_t a, uint8_t opa) { return opa == 255 ? a : a == 255 ? opa : LV_OPA_MIX2(a, opa); }

/*=====================
 * lv_picogpu_draw.c
 *====================*/
void pg_draw_init(void);

/** Draw a task. Its layer is the screen, or one that looks like it. */
void pg_execute(lv_draw_task_t * t);

/** Alpha values of the top left corner of a rounded rectangle at `a`: `c` x `c` of them.
 * That of the inside is `full`. */
void pg_render_corner(uint8_t * out, const lv_area_t * a, int32_t c, uint8_t full);

/** Let LVGL's renderer, or whoever else there is, apply for a task */
void pg_ask_other_units(lv_draw_task_t * t);

/** Draw a transformed layer whose contents are still in VRAM.
 * @return false if they are not */
bool pg_draw_known_layer(lv_draw_task_t * t, uint64_t key);

/*=====================
 * lv_picogpu_layer.c
 *====================*/
/** Is this a layer whose tasks wait here? */
bool pg_layer_is_ours(lv_layer_t * layer);
void pg_layer_deleted(lv_layer_t * layer);
int32_t pg_layer_dispatch(lv_layer_t * layer);
void pg_layer_watch(void);

/** The GPU has drawn it: there is nothing left to do */
bool pg_layer_is_drawn(const lv_layer_t * layer);

/** What its contents are known as in VRAM; 0: they are not worth keeping */
uint64_t pg_layer_key(const lv_layer_t * layer);

/*=====================
 * lv_picogpu_list.c
 *====================*/
/** A pass begins: LVGL draws `area` */
void pg_list_begin(const lv_area_t * area);

/** LVGL is done: draw everything and copy it to the screen */
void pg_list_end(void);

/** Forget everything, for example because the GPU was reset */
void pg_list_drop(void);

/** Limit `clip` to where something changes
 * @return false if nothing does */
bool pg_changes(const lv_area_t * area, lv_area_t * clip);

/** Memory is full. Draws the first band with what there is, and goes on in PG_DIRECT mode. */
void pg_list_spill(void);

/** Fill `area` (screen coordinates) as far as it is in `clip` */
void pg_rect(const lv_area_t * area, const lv_area_t * clip, uint16_t color, uint8_t opa);

/** Draw from VRAM. `img` is complete except for x and y, which `area` gives. */
void pg_image(const gpu_image_t * img, const lv_area_t * area, const lv_area_t * clip);

/** A letter, or any other small shape in one color whose alpha values are in VRAM. They are
 * collected until something else is drawn or pg_flush_letters() is called. */
typedef struct {
    int16_t x, y;
    uint16_t entry;
} pg_letter_t;
#define PG_LETTERS 24
void pg_letter(int32_t x, int32_t y, uint16_t entry, uint16_t color, uint8_t opa, uint8_t format, const lv_area_t * clip);
void pg_flush_letters(void);

/** Pieces of rows: `len` alpha values each, `at` bytes behind the start of `entry` */
typedef struct {
    int16_t x, y;
    uint16_t at;
    uint8_t len;
} pg_piece_t;
#define PG_PIECES 96
void pg_pieces(const pg_piece_t * pieces, uint32_t count, uint16_t entry, uint16_t color, uint8_t opa);

/** What follows is drawn on a copy of `area`, until pg_pop() blends it over the original:
 * with opacity, and cut off outside of the rounded rectangle `mask` if that is not NULL. */
void pg_push(const lv_area_t * area);
void pg_pop(uint8_t opa, const lv_area_t * mask, int32_t radius);

/** Is there room for `depth` copies in each other? Then it is kept for them. */
bool pg_can_push(uint32_t depth);

/*=====================
 * lv_picogpu_blend.c
 *====================*/
void pg_blend_init(void);

/** Add what the software renderer blended so far to the list */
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
#define PG_NO_ENTRY 0xFFFFu

typedef struct {
    uint32_t key[2];         /**< 0: needed only once */
    void * note;             /**< whatever belongs to it in the host's memory */
    uint16_t at, size;       /**< in units of 4 bytes, from pg.cache on */
    uint16_t before, after;  /**< neighbours in memory */
    uint16_t next;           /**< in the same bucket */
    uint16_t pass;           /**< that needed it last */
    uint8_t w, h;            /**< of a letter */
} pg_entry_t;

bool pg_vram_init(void);
void pg_vram_clear(void);
void pg_vram_new_pass(void);

/** What has been stored under `key`, or PG_NO_ENTRY */
uint16_t pg_vram_find(uint64_t key);

/** Make room for `size` bytes and remember them under `key`; 0: they are drawn right
 * away and not needed again. `note` is freed when they are given up.
 * @return PG_NO_ENTRY if it does not fit; `note` is freed then too */
uint16_t pg_vram_add(uint64_t key, uint32_t size, void * note);

pg_entry_t * pg_vram_entry(uint16_t entry);
static inline uint32_t pg_vram_offset(uint16_t entry) { return pg.cache + pg_vram_entry(entry)->at * 4u; }

void pg_vram_upload(uint32_t offset, const uint8_t * data, uint32_t size);

/** Turns descriptors into keys, never 0 for real ones */
#define PG_HASH_START 0xcbf29ce484222325ull
uint64_t pg_hash(uint64_t h, const void * data, uint32_t size);

#endif /*LV_PICOGPU_PRIVATE_H*/
