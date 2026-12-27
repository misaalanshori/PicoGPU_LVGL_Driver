/* Random widgets with random styles, moved at random. Whatever the driver thinks up to
 * save time, the picture must be LVGL's.
 *   SEEDS=from-to   which ones, 1-24 if not given
 *   PLAIN=1         nothing transformed: no pixel may be off by more than one step
 *   ODD=1           also what the two renderers do differently, only to see that it goes on */
#include "host.h"
#include "lvgl_private.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t state;
static int rnd(int from, int to) {
    state ^= state << 13; state ^= state >> 17; state ^= state << 5;
    return from + (int)(state % (uint32_t)(to - from + 1));
}
static bool one_in(int n) { return rnd(1, n) == 1; }
static lv_color_t color(void) { return lv_color_make((uint8_t)rnd(0, 255), (uint8_t)rnd(0, 255), (uint8_t)rnd(0, 255)); }
static bool plain;

enum { MOST = 60 };
static lv_obj_t *obj[MOST];
static int count;

static uint32_t argb[40 * 30];
static uint16_t rgb[64 * 48];
static uint8_t mask[32 * 32];
static uint32_t large[180 * 140];
static const lv_image_dsc_t images[] = {
    { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = 40, .h = 30, .stride = 160 }, .data_size = sizeof argb, .data = (const uint8_t *)argb },
    { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, .w = 64, .h = 48, .stride = 128 }, .data_size = sizeof rgb, .data = (const uint8_t *)rgb },
    { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .w = 32, .h = 32, .stride = 32 }, .data_size = sizeof mask, .data = mask },
    { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = 180, .h = 140, .stride = 720 }, .data_size = sizeof large, .data = (const uint8_t *)large },
};

static void paint(void) {
    for (int i = 0; i < 40 * 30; i++) argb[i] = (uint32_t)(i % 40 * 6) << 16 | (uint32_t)(i / 40 * 8) << 8 | 0x80u | (uint32_t)(i % 40 > 30 ? 0 : i % 40 > 20 ? 120 : 255) << 24;
    for (int i = 0; i < 64 * 48; i++) rgb[i] = (uint16_t)(i * 37);
    for (int i = 0; i < 32 * 32; i++) mask[i] = (uint8_t)(i % 32 * 8);
    for (int i = 0; i < 180 * 140; i++) large[i] = (uint32_t)(i % 180) << 16 | (uint32_t)(i / 180) << 8 | 40u | (uint32_t)(i / 180 > 60 && i % 180 < 20 ? 0 : 255) << 24;
}

static void style(lv_obj_t *o) {
    const bool layered = one_in(6);
    lv_obj_set_style_bg_color(o, color(), 0);
    lv_obj_set_style_bg_opa(o, one_in(3) ? (lv_opa_t)rnd(0, 255) : LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, one_in(2) ? 0 : one_in(4) ? LV_RADIUS_CIRCLE : rnd(1, 30), 0);
    if (one_in(3)) {
        /* LVGL draws a border differently from one time to the next if it is wider than the widget */
        lv_obj_set_style_border_width(o, rnd(1, LV_CLAMP(1, LV_MIN(lv_obj_get_style_width(o, 0), lv_obj_get_style_height(o, 0)) / 2, 8)), 0);
        lv_obj_set_style_border_color(o, color(), 0);
        lv_obj_set_style_border_opa(o, one_in(2) ? LV_OPA_COVER : LV_OPA_50, 0);
        if (one_in(3)) lv_obj_set_style_border_side(o, (lv_border_side_t)rnd(1, 15), 0);
    } else lv_obj_set_style_border_width(o, 0, 0);
    if (one_in(5)) { lv_obj_set_style_outline_width(o, rnd(1, 5), 0); lv_obj_set_style_outline_pad(o, rnd(0, 4), 0); lv_obj_set_style_outline_color(o, color(), 0); }
    if (one_in(5)) {
        lv_obj_set_style_shadow_width(o, rnd(2, 30), 0);
        lv_obj_set_style_shadow_offset_x(o, rnd(-8, 8), 0);
        lv_obj_set_style_shadow_offset_y(o, rnd(-8, 8), 0);
        lv_obj_set_style_shadow_spread(o, rnd(0, 4), 0);
        lv_obj_set_style_shadow_color(o, color(), 0);
    }
    if (one_in(4)) {
        lv_obj_set_style_bg_grad_color(o, color(), 0);
        lv_obj_set_style_bg_grad_dir(o, one_in(2) ? LV_GRAD_DIR_HOR : LV_GRAD_DIR_VER, 0);
        /* LVGL forgets that this one is transparent when it decides about the layer */
        if (one_in(3) && !layered) lv_obj_set_style_bg_grad_opa(o, (lv_opa_t)rnd(0, 255), 0);
    }
    lv_obj_set_style_opa_layered(o, layered ? (lv_opa_t)rnd(20, 240) : LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad_opa(o, layered ? LV_OPA_COVER : lv_obj_get_style_bg_grad_opa(o, 0), 0);
    if (one_in(6)) lv_obj_set_style_opa(o, (lv_opa_t)rnd(20, 240), 0);
    if (one_in(6)) lv_obj_set_style_clip_corner(o, true, 0);
    if (!plain && one_in(8)) {
        if (one_in(2)) lv_obj_set_style_transform_rotation(o, rnd(0, 3599), 0);
        else lv_obj_set_style_transform_scale(o, rnd(150, 400), 0);
    }
    if (getenv("ODD")) {
        lv_obj_set_style_transform_skew_x(o, one_in(6) ? rnd(-300, 300) : 0, 0);
        lv_obj_set_style_blend_mode(o, one_in(6) ? (lv_blend_mode_t)rnd(0, LV_BLEND_MODE_DIFFERENCE) : LV_BLEND_MODE_NORMAL, 0);
    }
}

static lv_obj_t *make(lv_obj_t *parent) {
    lv_obj_t *o;
    switch (rnd(0, 9)) {
        case 0: case 1: {
            o = lv_label_create(parent);
            lv_obj_set_style_text_font(o, one_in(2) ? &lv_font_montserrat_14 : &lv_font_montserrat_24, 0);
            lv_obj_set_style_text_color(o, color(), 0);
            if (one_in(4)) lv_obj_set_style_text_decor(o, LV_TEXT_DECOR_UNDERLINE, 0);
            if (one_in(3)) { lv_obj_set_width(o, rnd(40, 160)); lv_label_set_long_mode(o, (lv_label_long_mode_t)rnd(0, 1)); lv_obj_set_style_text_align(o, (lv_text_align_t)rnd(0, 3), 0); }
            lv_label_set_text(o, one_in(2) ? "Quick brown foxes " LV_SYMBOL_OK " jump over 1234 lazy dogs" : "PicoGPU");
            if (one_in(4)) { lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0); lv_obj_set_style_bg_color(o, color(), 0); }
            break;
        }
        case 2: {
            o = lv_image_create(parent);
            lv_image_set_src(o, &images[rnd(0, 3)]);
            if (one_in(3)) { lv_obj_set_style_image_recolor(o, color(), 0); lv_obj_set_style_image_recolor_opa(o, (lv_opa_t)rnd(0, 255), 0); }
            if (one_in(3)) lv_obj_set_style_image_opa(o, (lv_opa_t)rnd(30, 255), 0);
            if (one_in(3)) lv_obj_set_style_radius(o, rnd(1, 40), 0);
            else if (!plain && one_in(3)) lv_image_set_rotation(o, rnd(0, 3599));
            else if (!plain && one_in(3)) lv_image_set_scale(o, (uint32_t)rnd(100, 700));
            break;
        }
        case 3:
            o = lv_arc_create(parent);
            lv_obj_set_size(o, rnd(40, 140), rnd(40, 140));
            lv_arc_set_value(o, rnd(0, 100));
            break;
        case 4:
            o = lv_slider_create(parent);
            lv_obj_set_size(o, rnd(40, 200), rnd(6, 20));
            lv_slider_set_value(o, rnd(0, 100), LV_ANIM_OFF);
            break;
        case 5: {
            static lv_point_precise_t points[4][6];
            static int next;
            lv_point_precise_t *p = points[next++ % 4];
            for (int i = 0; i < 6; i++) p[i] = (lv_point_precise_t){ rnd(0, 120), rnd(0, 90) };
            o = lv_line_create(parent);
            lv_line_set_points(o, p, 6);
            lv_obj_set_style_line_width(o, rnd(1, 6), 0);
            lv_obj_set_style_line_color(o, color(), 0);
            lv_obj_set_style_line_rounded(o, one_in(3), 0);
            break;
        }
        default:
            o = lv_obj_create(parent);
            lv_obj_set_size(o, rnd(1, 260), rnd(1, 200));
            style(o);
            break;
    }
    lv_obj_set_pos(o, rnd(-30, 500), rnd(-30, 300));
    if (lv_obj_get_parent(o) != lv_screen_active()) lv_obj_set_pos(o, rnd(-20, 120), rnd(-20, 100));
    return o;
}

static void change(void) {
    lv_obj_t *o = obj[rnd(0, count - 1)];
    switch (rnd(0, 6)) {
        case 0: case 1: case 2: lv_obj_set_x(o, lv_obj_get_x(o) + rnd(-20, 20)); lv_obj_set_y(o, lv_obj_get_y(o) + rnd(-20, 20)); break;
        case 3: if (lv_obj_check_type(o, &lv_obj_class)) style(o); break;
        case 4: lv_obj_set_flag(o, LV_OBJ_FLAG_HIDDEN, one_in(3)); break;
        case 5: argb[rnd(0, 1199)] = 0xFF000000u | (uint32_t)rnd(0, 0xFFFFFF); large[rnd(0, 180 * 140 - 1)] = (uint32_t)rnd(0, 0xFFFFFF); lv_obj_invalidate(lv_screen_active()); break;
        default: if (lv_obj_check_type(o, &lv_label_class)) lv_label_set_text_fmt(o, "Number %d", rnd(0, 9999)); else if (lv_obj_check_type(o, &lv_arc_class)) lv_arc_set_value(o, rnd(0, 100)); break;
    }
}

int main(int argc, char **argv) {
    host_start(argc, argv);
    host_always_alpha = !host_gpu;
    int from = 1, to = 24;
    if (getenv("SEEDS")) sscanf(getenv("SEEDS"), "%d-%d", &from, &to);
    plain = getenv("PLAIN") != NULL;
    for (int seed = from; seed <= to; seed++) {
        state = 0x9E3779B9u * (uint32_t)seed;
        lv_obj_clean(lv_screen_active());
        paint();
        lv_obj_set_style_bg_color(lv_screen_active(), color(), 0);
        count = 0;
        for (int i = 0; i < MOST / 2; i++) {
            lv_obj_t *parent = count > 0 && one_in(2) ? obj[rnd(0, count - 1)] : lv_screen_active();
            if (!lv_obj_check_type(parent, &lv_obj_class)) parent = lv_screen_active();
            obj[count++] = make(parent);
        }
        for (int k = 0; k < 4; k++) {
            host_run(30);
            printf("PICTURE %s-%d-%d\n", plain ? "plain" : "random", seed, k);
            host_record();
            for (int i = rnd(1, 8); i > 0; i--) change();
        }
    }
    host_finish();
    return 0;
}
