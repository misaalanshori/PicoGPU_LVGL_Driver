#include "scenes.h"
#include "lvgl.h"
#include <stdlib.h>
#include <string.h>
#include <demos/benchmark/lv_demo_benchmark.c> /* its scenes are private */

static uint32_t step;
static lv_obj_t *things[32];
static lv_chart_series_t *series[3];

static void look(lv_obj_t *o, int x, int y, int w, int h) {
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
}

static lv_obj_t *card(int i, int x, int y, int w, int h) {
    lv_obj_t *o = things[i] = lv_obj_create(lv_screen_active());
    look(o, x, y, w, h);
    lv_obj_set_style_radius(o, 12, 0);
    lv_obj_set_style_bg_color(o, lv_palette_main((lv_palette_t)(i * 5 % 19)), 0);
    lv_obj_t *l = lv_label_create(o);
    lv_label_set_text_fmt(l, "Card %d " LV_SYMBOL_OK, i);
    lv_obj_center(l);
    return o;
}

static int wave(int size, int offset) { return size * lv_trigo_sin((int16_t)((step * 6 + (uint32_t)offset) % 360)) / 32768; }

/* A few numbers change, like in most programs most of the time */
static void numbers(void) {
    for (int i = 0; i < 12; i++) {
        lv_obj_t *o = card(i, 20 + i % 4 * 152, 60 + i / 4 * 130, 140, 110);
        lv_obj_clean(o);
        lv_obj_center(lv_label_create(o));
    }
}
static void numbers_step(void) {
    for (int i = 0; i < 12; i++) lv_label_set_text_fmt(lv_obj_get_child(things[i], 0), "%d.%d C", 20 + wave(9, i * 30), (int)(step + i) % 10);
}

/* Two screens full of cards slide past, like when a program changes its page */
static void pages(void) { for (int i = 0; i < 24; i++) card(i, i % 4 * 158 + i / 12 * 640 + 8, 50 + i / 4 % 3 * 140, 150, 130); }
static void pages_step(void) { for (int i = 0; i < 24; i++) lv_obj_set_x(things[i], i % 4 * 158 + i / 12 * 640 + 8 - 320 + wave(320, 0)); }

static void shadows(void) {
    for (int i = 0; i < 6; i++) {
        lv_obj_t *o = card(i, 40 + i % 3 * 200, 70 + i / 3 * 190, 150, 120);
        lv_obj_set_style_shadow_width(o, 30, 0);
        lv_obj_set_style_shadow_offset_y(o, 8, 0);
        lv_obj_set_style_shadow_opa(o, LV_OPA_50, 0);
    }
}
static void shadows_step(void) { for (int i = 0; i < 6; i++) lv_obj_set_y(things[i], 70 + i / 3 * 190 + wave(20, i * 40)); }

static void gradients(void) {
    for (int i = 0; i < 6; i++) {
        lv_obj_t *o = card(i, 20 + i % 3 * 205, 60 + i / 3 * 200, 190, 180);
        lv_obj_set_style_bg_grad_color(o, lv_palette_main((lv_palette_t)(i * 3 + 1)), 0);
        lv_obj_set_style_bg_grad_dir(o, i % 2 ? LV_GRAD_DIR_VER : LV_GRAD_DIR_HOR, 0);
    }
}
static void gradients_step(void) { for (int i = 0; i < 6; i++) lv_obj_set_y(things[i], 60 + i / 3 * 200 + wave(15, i * 40)); }

static void chart(void) {
    lv_obj_t *c = things[0] = lv_chart_create(lv_screen_active());
    lv_obj_set_pos(c, 20, 50);
    lv_obj_set_size(c, 600, 400);
    lv_chart_set_point_count(c, 60);
    lv_chart_set_div_line_count(c, 5, 8);
    for (int i = 0; i < 3; i++) {
        series[i] = lv_chart_add_series(c, lv_palette_main((lv_palette_t)(i * 5)), LV_CHART_AXIS_PRIMARY_Y);
        for (int k = 0; k < 60; k++) lv_chart_set_next_value(c, series[i], 50 + 12 * i - 12 + wave(30, k * (7 + i * 3)));
    }
}
static void chart_step(void) { for (int i = 0; i < 3; i++) lv_chart_set_next_value(things[0], series[i], 50 + 12 * i - 12 + wave(30, i * 50)); }

/* Widgets as a whole transparent, turned, or cut by round corners */
static void faded(void) { for (int i = 0; i < 6; i++) lv_obj_set_style_opa_layered(card(i, 30 + i % 3 * 200, 60 + i / 3 * 200, 180, 170), LV_OPA_50, 0); }
static void faded_step(void) { for (int i = 0; i < 6; i++) lv_obj_set_style_opa_layered(things[i], (lv_opa_t)(128 + wave(100, i * 60)), 0); }

static void turned(void) {
    for (int i = 0; i < 3; i++) {
        lv_obj_t *o = card(i, 50 + i * 195, 180, 150, 110);
        lv_obj_set_style_transform_pivot_x(o, 75, 0);
        lv_obj_set_style_transform_pivot_y(o, 55, 0);
    }
}
static void turned_step(void) { for (int i = 0; i < 3; i++) lv_obj_set_style_transform_rotation(things[i], (int32_t)(step * 20 + i * 300) % 3600, 0); }

/* A pressed button that wobbles: what it looks like stays the same */
static void button(void) {
    lv_obj_t *o = card(0, 250, 200, 120, 60);
    lv_obj_set_style_transform_pivot_x(o, 60, 0);
    lv_obj_set_style_transform_pivot_y(o, 30, 0);
}
static void button_step(void) {
    lv_obj_set_style_transform_rotation(things[0], 3600 + wave(100, 0), 0);
    lv_obj_set_style_transform_scale(things[0], 280 + wave(30, 90), 0);
}

static void clipped(void) {
    for (int i = 0; i < 3; i++) {
        lv_obj_t *o = card(i, 20 + i * 205, 60, 190, 380);
        lv_obj_set_style_radius(o, 40, 0);
        lv_obj_set_style_clip_corner(o, true, 0);
        for (int k = 0; k < 12; k++) {
            lv_obj_t *row = lv_obj_create(o);
            look(row, 0, k * 44, 190, 40);
            lv_obj_set_style_bg_color(row, lv_palette_lighten((lv_palette_t)(k + i), 2), 0);
            lv_label_set_text_fmt(lv_label_create(row), "Row %d", k);
        }
    }
}
static void clipped_step(void) { for (int i = 0; i < 3; i++) lv_obj_scroll_to_y(things[i], 70 + wave(70, i * 60), LV_ANIM_OFF); }

/* A picture that does not fit into the GPU's memory, and one that the program changes */
LV_IMAGE_DECLARE(img_clothes);
static uint16_t *photo;
static lv_image_dsc_t photo_dsc = { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, .w = 400, .h = 300, .stride = 800 }, .data_size = 240000 };
static void large(void) {
    if (!photo) {
        photo = malloc(240000);
        for (int y = 0; y < 300; y++) for (int x = 0; x < 400; x++) photo[y * 400 + x] = (uint16_t)((x * 31 / 399) << 11 | (y * 63 / 299) << 5 | ((x ^ y) & 31));
        photo_dsc.data = (const uint8_t *)photo;
    }
    things[0] = lv_image_create(lv_screen_active());
    lv_image_set_src(things[0], &photo_dsc);
}
static void large_step(void) { lv_obj_set_pos(things[0], 120 + wave(100, 0), 90 + wave(80, 90)); }

static uint16_t *canvas;
static void changing(void) {
    if (!canvas) canvas = malloc(128 * 96 * 2);
    memset(canvas, 0, 128 * 96 * 2);
    things[0] = lv_canvas_create(lv_screen_active());
    lv_canvas_set_buffer(things[0], canvas, 128, 96, LV_COLOR_FORMAT_RGB565);
    lv_image_set_pivot(things[0], 0, 0);
    lv_image_set_scale(things[0], 5 * 256);
}
static void changing_step(void) {
    for (int y = 0; y < 96; y++) for (int x = 0; x < 128; x++) canvas[y * 128 + x] = (uint16_t)((x + step) * (y + 2 * step));
    lv_obj_invalidate(things[0]);
}

/* Pictures with round corners and in another color */
LV_IMAGE_DECLARE(img_benchmark_avatar);
static void portraits(void) {
    for (int i = 0; i < 8; i++) {
        lv_obj_t *o = things[i] = lv_image_create(lv_screen_active());
        lv_image_set_src(o, &img_benchmark_avatar);
        lv_obj_set_pos(o, 30 + i % 4 * 150, 80 + i / 4 * 180);
        if (i % 2) lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
        if (i % 4 > 1) {
            lv_obj_set_style_image_recolor(o, lv_palette_main((lv_palette_t)i), 0);
            lv_obj_set_style_image_recolor_opa(o, LV_OPA_50, 0);
        }
    }
}
static void portraits_step(void) { for (int i = 0; i < 8; i++) lv_obj_set_y(things[i], 80 + i / 4 * 180 + wave(30, i * 30)); }

static const struct { const char *name; void (*open)(void), (*step)(void); } more[] = {
    { "Numbers", numbers, numbers_step },          { "Pages", pages, pages_step },
    { "Shadows", shadows, shadows_step },          { "Gradients", gradients, gradients_step },
    { "Chart", chart, chart_step },                { "Faded widgets", faded, faded_step },
    { "Turned widgets", turned, turned_step },     { "Turned button", button, button_step },
    { "Clipped widgets", clipped, clipped_step },
    { "Large picture", large, large_step },        { "Changing picture", changing, changing_step },
    { "Portraits", portraits, portraits_step },
};
enum { MORE = sizeof more / sizeof more[0], LVGLS = sizeof scenes / sizeof scenes[0] - 1 };
static int current;

int scenes_count(void) { return LVGLS + MORE; }
const char *scenes_name(int scene) { return scene < LVGLS ? scenes[scene].name : more[scene - LVGLS].name; }

void scenes_open(int scene) {
    lv_anim_delete_all();
    current = scene;
    step = 0;
    load_scene((uint32_t)(scene < LVGLS ? scene : LVGLS)); /* the last one is empty */
    if (scene < LVGLS) return;
    lv_obj_set_layout(lv_screen_active(), LV_LAYOUT_NONE);
    more[scene - LVGLS].open();
}

void scenes_step(void) {
    step++;
    if (current >= LVGLS) more[current - LVGLS].step();
}
