/* Screens full of everything that the driver treats in its own way, plus things
 * that it leaves to LVGL. */
#include "host.h"
#include "gpu.h"
#include "lv_picogpu.h"
#include "lvgl_private.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static lv_obj_t *scr(void) { return lv_screen_active(); }

static lv_obj_t *box(int x, int y, int w, int h) {
    lv_obj_t *o = lv_obj_create(scr());
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *label(lv_obj_t *parent, int x, int y, const lv_font_t *font, const char *text) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_text_font(l, font, 0);
    lv_label_set_text(l, text);
    return l;
}

static void shapes(void) {
    for (int i = 0; i < 24; i++) {
        lv_obj_t *o = box(10 + i % 8 * 78, 10 + i / 8 * 78, 20 + i * 2, 66 - i);
        lv_obj_set_style_radius(o, i < 20 ? i : LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(o, i % 6, 0);
        lv_obj_set_style_border_color(o, lv_palette_main((lv_palette_t)(i % 19)), 0);
        lv_obj_set_style_border_opa(o, i % 5 == 4 ? 128 : 255, 0);
        lv_obj_set_style_bg_color(o, lv_palette_darken((lv_palette_t)((i * 7) % 19), 2), 0);
        lv_obj_set_style_bg_opa(o, i % 7 == 6 ? 100 : 255, 0);
        if (i % 11 == 10) lv_obj_set_style_border_side(o, LV_BORDER_SIDE_BOTTOM | LV_BORDER_SIDE_LEFT, 0);
        if (i % 4 == 3) { lv_obj_set_style_outline_width(o, 3, 0); lv_obj_set_style_outline_pad(o, 2, 0); lv_obj_set_style_outline_color(o, lv_color_white(), 0); }
    }
    /* cut off by a parent */
    lv_obj_t *p = box(20, 250, 300, 100);
    lv_obj_set_style_radius(p, 0, 0);
    for (int i = 0; i < 6; i++) {
        lv_obj_t *o = lv_obj_create(p);
        lv_obj_set_size(o, 70, 60);
        lv_obj_set_pos(o, i * 55 - 30, i * 14 - 35);
        lv_obj_set_style_radius(o, 14, 0);
        label(o, -8, -8, &lv_font_montserrat_24, "Cut");
    }
}

static void shadows(void) {
    static const lv_color_t c[2] = { LV_COLOR_MAKE(0, 0, 0), LV_COLOR_MAKE(255, 200, 0) };
    for (int i = 0; i < 18; i++) {
        lv_obj_t *o = box(30 + i % 6 * 100, 30 + i / 6 * 110, 60, 50);
        lv_obj_set_style_radius(o, i % 6 * 5, 0);
        lv_obj_set_style_shadow_width(o, 2 + i * 2, 0);
        lv_obj_set_style_shadow_color(o, c[i & 1], 0);
        lv_obj_set_style_shadow_opa(o, i % 3 ? 255 : 127, 0);
        lv_obj_set_style_shadow_offset_x(o, i % 5 - 2, 0);
        lv_obj_set_style_shadow_offset_y(o, i % 4 * 2, 0);
        lv_obj_set_style_shadow_spread(o, i > 11 ? i - 13 : 0, 0);
        if (i % 4 == 1) lv_obj_set_style_bg_opa(o, 0, 0);
    }
}

static void texts(void) {
    label(scr(), 5, 5, &lv_font_montserrat_14, "The quick brown fox jumps over the lazy dog. 0123456789 !\"#$%&/()=?");
    label(scr(), 5, 30, &lv_font_montserrat_18, "The quick brown fox jumps over the lazy dog. " LV_SYMBOL_OK LV_SYMBOL_HOME LV_SYMBOL_WIFI);
    label(scr(), 5, 60, &lv_font_montserrat_24, "The quick brown fox jumps over\nthe lazy dog. ÄÖ?");
    lv_obj_t *l = label(scr(), 5, 130, &lv_font_montserrat_18, "Half transparent, underlined");
    lv_obj_set_style_text_opa(l, 128, 0);
    lv_obj_set_style_text_decor(l, LV_TEXT_DECOR_UNDERLINE | LV_TEXT_DECOR_STRIKETHROUGH, 0);
    l = label(scr(), 5, 160, &lv_font_montserrat_18, "#ff0000 red# #00ff00 green# #4040ff blue# and none");
    lv_label_set_recolor(l, true);
    lv_obj_t *ta = lv_textarea_create(scr());
    lv_obj_set_pos(ta, 5, 200);
    lv_obj_set_size(ta, 300, 120);
    lv_textarea_set_text(ta, "Several lines of text that do not all fit into the box, so that it scrolls and letters are cut off at its edges.\nOne\nTwo\nThree\nFour\nFive");
    l = label(scr(), 330, 200, &lv_font_montserrat_24, "Selected text");
    lv_label_set_text_selection_start(l, 3);
    lv_label_set_text_selection_end(l, 9);
    lv_obj_set_style_bg_color(l, lv_palette_main(LV_PALETTE_RED), LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(l, 255, LV_PART_SELECTED);
    l = label(scr(), 330, 240, &lv_font_montserrat_14, "A long text that runs through its box in circles for ever and ever");
    lv_obj_set_width(l, 150);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
}

static uint16_t px565[60 * 40];
static uint8_t px8888[50 * 50 * 4], pxa8[40 * 40], px565a8[41 * 30 * 3];
static lv_image_dsc_t img565 = { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, .w = 60, .h = 40, .stride = 120 }, .data_size = sizeof px565, .data = (const uint8_t *)px565 };
static lv_image_dsc_t img8888 = { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = 50, .h = 50, .stride = 200 }, .data_size = sizeof px8888, .data = px8888 };
static lv_image_dsc_t imga8 = { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .w = 40, .h = 40, .stride = 40 }, .data_size = sizeof pxa8, .data = pxa8 };
static lv_image_dsc_t img565a8 = { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565A8, .w = 41, .h = 30, .stride = 82 }, .data_size = sizeof px565a8, .data = px565a8 };

static void paint(int t) {
    for (int i = 0; i < 60 * 40; i++) px565[i] = (uint16_t)((i % 60 / 2 + t) % 32 << 11 | (i / 60 + t) % 40 << 5 | (i % 60 ^ i / 60) % 32);
    for (int i = 0; i < 2500; i++) {
        const int x = i % 50 - 25, y = i / 50 - 25, d = x * x + y * y;
        uint8_t *p = px8888 + 4 * i;
        p[0] = (uint8_t)(x * 5 + 128); p[1] = (uint8_t)(y * 5 + 128); p[2] = (uint8_t)(200 + t); p[3] = (uint8_t)(d < 400 ? 255 : d < 625 ? 128 : 0);
    }
    for (int i = 0; i < 1600; i++) { const int x = i % 40 - 20, y = i / 40 - 20, d = x * x + y * y; pxa8[i] = (uint8_t)(d < 400 ? 255 - d / 2 : 0); }
    for (int i = 0; i < 41 * 30; i++) { const uint16_t c = (uint16_t)(i * 37); px565a8[2 * i] = (uint8_t)c; px565a8[2 * i + 1] = (uint8_t)(c >> 8); px565a8[41 * 30 * 2 + i] = (uint8_t)(i % 41 * 6); }
}

static lv_obj_t *image(const lv_image_dsc_t *d, int x, int y) {
    lv_obj_t *o = lv_image_create(scr());
    lv_image_set_src(o, d);
    lv_obj_set_pos(o, x, y);
    return o;
}

static lv_obj_t *turning, *changing;
/* Pictures with a palette. LVGL decodes them row by row. */
static void indexed(void) {
    enum { W = 61, H = 40 };
    static uint8_t two[8 + H * 8] __attribute__((aligned(4))), sixteen[64 + H * 31] __attribute__((aligned(4)));
    static const lv_image_dsc_t img1 = { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_I1, .w = W, .h = H, .stride = 8 }, .data_size = sizeof two, .data = two };
    static const lv_image_dsc_t img4 = { .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_I4, .w = W, .h = H, .stride = 31 }, .data_size = sizeof sixteen, .data = sixteen };
    const uint8_t colors[8] = { 200, 240, 255, 255, 60, 0, 20, 255 }; /* blue, green, red, alpha */
    memcpy(two, colors, 8);
    for (int i = 0; i < 16; i++) { sixteen[4 * i] = (uint8_t)(i * 17); sixteen[4 * i + 1] = (uint8_t)(255 - i * 9); sixteen[4 * i + 2] = (uint8_t)(i * 40); sixteen[4 * i + 3] = (uint8_t)(i == 3 ? 90 : 255); }
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) if ((x * x + y * y * 2) / 90 % 2) two[8 + y * 8 + x / 8] |= (uint8_t)(0x80 >> x % 8);
        for (int x = 0; x < 31; x++) sixteen[64 + y * 31 + x] = (uint8_t)(x * 5 + y * 7);
    }
    for (int i = 0; i < 3; i++) {
        image(&img1, 5 + i * 70, 5 + i * 9);
        image(&img4, 300 + i * 70, 5 + i * 9);
    }
    lv_obj_set_style_image_opa(image(&img4, 5, 120), 128, 0);
}

static void images(void) {
    paint(0);
    image(&img565, 5, 5);
    image(&img8888, 75, 5);
    lv_obj_t *o = image(&imga8, 135, 5);
    lv_obj_set_style_image_recolor(o, lv_palette_main(LV_PALETTE_ORANGE), 0);
    lv_obj_set_style_image_recolor_opa(o, 255, 0);
    image(&img565a8, 185, 5);
    o = image(&img565, 240, 5);
    lv_obj_set_style_image_opa(o, 100, 0);
    o = image(&img565, 310, 5);
    lv_obj_set_style_image_recolor(o, lv_color_white(), 0);
    lv_obj_set_style_image_recolor_opa(o, 120, 0);
    o = image(&img565, 380, 5);
    lv_obj_set_style_radius(o, 15, 0);
    lv_obj_set_style_clip_corner(o, true, 0);
    o = image(&img565, 460, 5);
    lv_obj_set_size(o, 170, 90);
    lv_image_set_inner_align(o, LV_IMAGE_ALIGN_TILE);
    changing = image(&img565, 20, 120);
    lv_obj_set_size(changing, 250, 200);
    lv_image_set_inner_align(changing, LV_IMAGE_ALIGN_STRETCH);
    o = image(&img8888, 300, 130);
    lv_image_set_scale(o, 400);
    o = image(&img565a8, 400, 130);
    lv_image_set_scale_x(o, 700);
    lv_image_set_scale_y(o, 150);
    turning = image(&img565, 520, 130);
    lv_image_set_rotation(turning, 300);
    o = image(&img565, 420, 250);
    lv_image_set_scale(o, 300);
    lv_image_set_rotation(o, 1234);
    o = image(&img565, 540, 260);
    lv_image_set_antialias(o, false);
    lv_image_set_scale(o, 450);
}
static void images_step(int i) {
    paint(i);
    lv_obj_invalidate(changing);
    lv_image_set_rotation(turning, 300 + i * 111);
}

static lv_obj_t *arc;
static void widgets(void) {
    lv_obj_t *o = lv_button_create(scr());
    lv_obj_set_pos(o, 10, 10);
    label(o, 0, 0, &lv_font_montserrat_14, "Button");
    o = lv_switch_create(scr()); lv_obj_set_pos(o, 110, 15); lv_obj_add_state(o, LV_STATE_CHECKED);
    o = lv_switch_create(scr()); lv_obj_set_pos(o, 180, 15);
    o = lv_checkbox_create(scr()); lv_obj_set_pos(o, 250, 15); lv_obj_add_state(o, LV_STATE_CHECKED);
    o = lv_slider_create(scr()); lv_obj_set_pos(o, 390, 25); lv_slider_set_value(o, 35, LV_ANIM_OFF);
    o = lv_bar_create(scr()); lv_obj_set_pos(o, 390, 50); lv_bar_set_value(o, 70, LV_ANIM_OFF);
    arc = lv_arc_create(scr()); lv_obj_set_pos(arc, 10, 70); lv_arc_set_value(arc, 30);
    o = lv_spinner_create(scr()); lv_obj_set_pos(o, 170, 70); lv_obj_set_size(o, 100, 100);
    o = lv_chart_create(scr()); lv_obj_set_pos(o, 300, 80); lv_obj_set_size(o, 160, 120);
    lv_chart_series_t *s = lv_chart_add_series(o, lv_palette_main(LV_PALETTE_RED), LV_CHART_AXIS_PRIMARY_Y);
    for (int i = 0; i < 10; i++) lv_chart_set_next_value(o, s, i * 37 % 90);
    static const lv_point_precise_t pt[] = { { 0, 0 }, { 40, 60 }, { 80, 10 }, { 130, 90 } };
    o = lv_line_create(scr()); lv_obj_set_pos(o, 480, 80); lv_line_set_points(o, pt, 4);
    lv_obj_set_style_line_width(o, 5, 0); lv_obj_set_style_line_color(o, lv_palette_main(LV_PALETTE_CYAN), 0); lv_obj_set_style_line_rounded(o, true, 0);
    o = lv_roller_create(scr()); lv_obj_set_pos(o, 480, 190); lv_roller_set_options(o, "One\nTwo\nThree\nFour\nFive", LV_ROLLER_MODE_NORMAL);
    o = lv_led_create(scr()); lv_obj_set_pos(o, 170, 200); lv_led_set_brightness(o, 200);
    /* gradients */
    o = box(230, 220, 100, 60); lv_obj_set_style_bg_grad_dir(o, LV_GRAD_DIR_VER, 0); lv_obj_set_style_bg_color(o, lv_color_hex(0xff0000), 0); lv_obj_set_style_bg_grad_color(o, lv_color_hex(0x0000ff), 0);
    o = box(350, 220, 100, 60); lv_obj_set_style_bg_grad_dir(o, LV_GRAD_DIR_HOR, 0); lv_obj_set_style_bg_color(o, lv_color_hex(0xffff00), 0); lv_obj_set_style_bg_grad_color(o, lv_color_hex(0x008000), 0);
    /* layers */
    o = lv_button_create(scr()); lv_obj_set_pos(o, 20, 260); lv_obj_set_size(o, 120, 50); lv_obj_set_style_opa_layered(o, 120, 0); label(o, 0, 0, &lv_font_montserrat_18, "Layer");
    o = lv_button_create(scr()); lv_obj_set_pos(o, 240, 300); lv_obj_set_size(o, 100, 40); lv_obj_set_style_transform_rotation(o, 150, 0); label(o, 0, 0, &lv_font_montserrat_18, "Turned");
    o = lv_button_create(scr()); lv_obj_set_pos(o, 380, 300); lv_obj_set_size(o, 80, 40); lv_obj_set_style_opa(o, 128, 0); label(o, 0, 0, &lv_font_montserrat_18, "Pale");
}
static void widgets_step(int i) { lv_arc_set_value(arc, 30 + i * 9); }

/* More letters and pictures than fit into VRAM at the same time */
static void crowded(void) {
    paint(3);
    static const lv_font_t *const fonts[3] = { &lv_font_montserrat_14, &lv_font_montserrat_18, &lv_font_montserrat_24 };
    for (int i = 0; i < 18; i++) label(scr(), 5, 5 + i * 28, fonts[i % 3], i & 1 ? "abcdefghijklmnopqrstuvwxyz [\\]^_`{|}~" : "ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789");
    for (int i = 0; i < 6; i++) image(i & 1 ? &img8888 : &img565a8, 560, i * 55);
    lv_obj_t *o = image(&img565, 400, 200);
    lv_image_set_scale(o, 500);
}
/* The transfers in which the third and fifth step are drawn get lost */
static void crowded_step(int i) {
    lv_obj_scroll_to_y(scr(), i * 7, LV_ANIM_OFF);
    if (host_gpu && i == 1) { /* the program uses the GPU for something else */
        lv_picogpu_suspend();
        gpu_system_config(GPU_PROFILE_320x240_DOUBLE, GPU_RESERVE_VM_NO);
        lv_obj_invalidate(scr());
        host_run(100);
        gpu_fill_screen(0x55);
        if (!lv_picogpu_resume()) printf("resume failed\n");
    }
    if (host_gpu && i == 2) test_gpu_damage = 1;
    if (host_gpu && i == 4) test_gpu_damage = 2;
}

int main(int argc, char **argv) {
    static const struct { void (*build)(void); void (*step)(int); const char *name; } scene[] = {
        { shapes, NULL, "shapes" }, { shadows, NULL, "shadows" }, { texts, NULL, "texts" }, { indexed, NULL, "indexed" }, { images, images_step, "images" }, { widgets, widgets_step, "widgets" }, { crowded, crowded_step, "crowded" },
    };
    host_start(argc, argv);
    for (int light = 0; light < 2; light++) {
        for (unsigned k = 0; k < sizeof scene / sizeof scene[0]; k++) {
            lv_display_set_theme(NULL, lv_theme_default_init(NULL, lv_palette_main(LV_PALETTE_BLUE), lv_palette_main(LV_PALETTE_RED), !light, LV_FONT_DEFAULT));
            lv_obj_t *old = lv_screen_active();
            lv_screen_load(lv_obj_create(NULL));
            lv_obj_delete(old);
            scene[k].build();
            for (int i = 0; i < 6; i++) {
                if (scene[k].step) scene[k].step(i);
                host_run(450); /* long enough for a lost transfer to be noticed and repaired */
                host_record();
            }
        }
    }
    host_finish();
    return 0;
}
