/**
 * @file lv_picogpu_draw.c
 * The draw unit: turns LVGL's draw tasks into GPU commands.
 *
 *   rectangles          filled by the GPU, with opacity if needed
 *   text                each letter is uploaded once, then drawn by reference
 *   rounded rectangles, LVGL renders the smallest example of the shape once; its
 *   borders, shadows    corners stay in VRAM, the straight parts are rectangles
 *   gradients           one line across it and its corners stay in VRAM
 *   images              uploaded when their pixels change; the GPU scales,
 *                       rotates and blends them
 *   layers              see lv_picogpu_layer.c
 *   everything else     see lv_picogpu_blend.c
 */
#include "lv_picogpu_private.h"
#include "src/draw/sw/lv_draw_sw_grad.h"
#include <stdlib.h>
#include <string.h>

#define UNIT_ID 40

static int32_t evaluate_cb(lv_draw_unit_t * unit, lv_draw_task_t * t);
static int32_t dispatch_cb(lv_draw_unit_t * unit, lv_layer_t * layer);
static void event_cb(lv_event_t * e);

void pg_draw_init(void)
{
    static bool created;
    if(created) return;
    created = true;
    lv_draw_unit_t * u = lv_draw_create_unit(sizeof(lv_draw_unit_t));
    u->name = "PicoGPU";
    u->evaluate_cb = evaluate_cb;
    u->dispatch_cb = dispatch_cb;
    u->event_cb = event_cb;
}

/*=====================
 * Letters
 *====================*/
/*Alpha values in 16 steps, two to a byte*/
static void pack_a4(uint8_t * out, const uint8_t * in, int32_t w, int32_t h, uint32_t stride)
{
    for(int32_t y = 0; y < h; y++, in += stride) {
        for(int32_t x = 0; x < w; x += 2) *out++ = (uint8_t)((in[x] & 0xF0) | (x + 1 < w ? in[x + 1] >> 4 : 0));
    }
}

/*Where the letter is in VRAM, after an upload if necessary*/
static uint16_t find_glyph(lv_draw_glyph_dsc_t * dsc, uint8_t * format)
{
    lv_font_glyph_dsc_t * g = dsc->g;
    const bool a4 = dsc->format == LV_FONT_GLYPH_FORMAT_A1 || dsc->format == LV_FONT_GLYPH_FORMAT_A2 ||
                    dsc->format == LV_FONT_GLYPH_FORMAT_A4;
    *format = a4 ? GPU_IMAGE_A4 : GPU_IMAGE_A8;

    struct {
        const void * font;
        uint32_t index, w, h;
    } id;
    memset(&id, 0, sizeof(id));
    id.font = g->resolved_font;
    id.index = g->gid.index;
    id.w = g->box_w;
    id.h = g->box_h;
    const uint64_t key = pg_hash(PG_HASH_START, &id, sizeof(id));
    uint16_t at = pg_vram_find(key);
    if(at != PG_NO_ENTRY) return at;

    const lv_draw_buf_t * bitmap = lv_font_get_glyph_bitmap(g, dsc->_draw_buf);
    if(bitmap == NULL) {
        LV_LOG_WARN("PicoGPU: couldn't get the bitmap of a letter");
        return PG_NO_ENTRY;
    }
    const int32_t w = g->box_w, h = g->box_h;
    const uint32_t row = a4 ? (uint32_t)(w + 1) / 2u : (uint32_t)w, size = row * (uint32_t)h;
    uint8_t * packed = malloc(size);
    if(packed == NULL) return PG_NO_ENTRY;
    if(a4) pack_a4(packed, bitmap->data, w, h, bitmap->header.stride);
    else for(int32_t y = 0; y < h; y++) memcpy(packed + y * w, bitmap->data + (uint32_t)y * bitmap->header.stride, (size_t)w);
    at = pg_vram_add(key, size, NULL);
    if(at != PG_NO_ENTRY) {
        pg_vram_entry(at)->w = (uint8_t)w;
        pg_vram_entry(at)->h = (uint8_t)h;
        pg_vram_upload(pg_vram_offset(at), packed, size);
    }
    free(packed);
    return at;
}

static void draw_fill(lv_draw_task_t * t, lv_draw_fill_dsc_t * dsc, const lv_area_t * coords);
static void slow_task(void);

static void letter_cb(lv_draw_task_t * t, lv_draw_glyph_dsc_t * dsc, lv_draw_fill_dsc_t * fill, const lv_area_t * fill_area)
{
    if(dsc) {
        const bool bitmap = dsc->format >= LV_FONT_GLYPH_FORMAT_A1 && dsc->format <= LV_FONT_GLYPH_FORMAT_A8;
        if(dsc->format == LV_FONT_GLYPH_FORMAT_NONE) {
#if LV_USE_FONT_PLACEHOLDER
            if(dsc->bg_coords) {
                lv_draw_border_dsc_t border;
                lv_draw_border_dsc_init(&border);
                border.opa = dsc->opa;
                border.color = dsc->color;
                border.width = 1;
                lv_draw_sw_border(t, &border, dsc->bg_coords);
            }
#endif
        }
        else if(bitmap && dsc->rotation % 3600 == 0 && dsc->g->box_w <= 255 && dsc->g->box_h <= 255) {
            lv_area_t seen;
            uint8_t format;
            uint16_t at = PG_NO_ENTRY;
            if(lv_area_intersect(&seen, dsc->letter_coords, &t->clip_area)) at = find_glyph(dsc, &format);
            if(at != PG_NO_ENTRY) {
                pg_letter(dsc->letter_coords->x1, dsc->letter_coords->y1, at, pg_color(dsc->color), pg_opa(dsc->opa), format, &t->clip_area);
            }
        }
        else if(bitmap || dsc->format == LV_FONT_GLYPH_FORMAT_IMAGE) {
            /*Rotated letters, and letters that are pictures*/
            slow_task();
            dsc->glyph_data = lv_font_get_glyph_bitmap(dsc->g, dsc->_draw_buf);
            lv_draw_image_dsc_t img;
            lv_draw_image_dsc_init(&img);
            img.rotation = dsc->rotation;
            img.opa = dsc->opa;
            img.src = dsc->glyph_data;
            img.recolor = dsc->color;
            img.pivot = (lv_point_t) { dsc->pivot.x, dsc->g->box_h + dsc->g->ofs_y };
            lv_draw_sw_image(t, &img, dsc->letter_coords);
            pg_blend_flush();
        }
    }
    if(fill && fill_area) {
        draw_fill(t, fill, fill_area);
    }
}

/*=====================
 * Shapes with corners
 *====================*/

/*A shape of one color whose middle rows and columns are all alike: rounded
 *rectangles, borders and shadows. VRAM holds the smallest one, `size` x `size`
 *alpha values with one row and column of middle. The straight parts are strips
 *of constant alpha.*/
#define STRIPS 4
#define SMALL  1024 /*pixels*/
typedef struct {
    uint8_t len, alpha;
} strip_t;
typedef struct {
    int32_t corner;         /*size == 2 * corner + 1*/
    uint8_t middle;         /*alpha of the inside*/
    bool drawn[4];          /*corners with anything in them: top left, top right, bottom left, bottom right*/
    bool strips[4];         /*false: this side has too many different alphas, use the image*/
    strip_t side[4][STRIPS];/*top, bottom, left, right; from the top or left; ends with len 0*/
} stencil_t;

static void find_strips(stencil_t * s, int32_t side, const uint8_t * a, int32_t step)
{
    int32_t n = 0;
    s->strips[side] = false;
    for(int32_t i = 0; i < s->corner; n++) {
        int32_t from = i;
        const uint8_t alpha = a[i * step];
        while(i < s->corner && a[i * step] == alpha) i++;
        if(n == STRIPS) return;
        s->side[side][n] = (strip_t) { (uint8_t)(i - from), alpha };
    }
    if(n < STRIPS) s->side[side][n].len = 0;
    s->strips[side] = true;
}

/*Rendered around `coords`, whose shape reaches `ext` pixels further*/
static uint16_t make_stencil(uint64_t key, lv_draw_task_t * t, pg_render_cb_t render, const void * dsc, int32_t corner,
                             int32_t ext, stencil_t ** out)
{
    const int32_t size = 2 * corner + 1;
    stencil_t * s = calloc(1, sizeof(stencil_t));
    uint8_t * buf = malloc((size_t)(size * size));
    if(s == NULL || buf == NULL || corner > 127) {
        free(s);
        free(buf);
        return PG_NO_ENTRY;
    }
    const lv_area_t area = { 0, 0, size - 1, size - 1 };
    const lv_area_t coords = { ext, ext, size - 1 - ext, size - 1 - ext };
    pg_capture(t, render, dsc, &coords, &area, buf);

    s->corner = corner;
    s->middle = buf[corner * size + corner];
    for(int32_t i = 0; i < 4; i++) {
        const uint8_t * at = buf + (i & 2 ? (corner + 1) * size : 0) + (i & 1 ? corner + 1 : 0);
        for(int32_t y = 0; y < corner && !s->drawn[i]; y++) {
            for(int32_t x = 0; x < corner; x++) if(at[y * size + x] != 0) s->drawn[i] = true;
        }
    }
    find_strips(s, 0, buf + corner, size);
    find_strips(s, 1, buf + (corner + 1) * size + corner, size);
    find_strips(s, 2, buf + corner * size, 1);
    find_strips(s, 3, buf + corner * size + corner + 1, 1);

    /*pg_vram_add() frees `s` if there is no room. One more row, because the GPU wants whole
     *rows also of the lower corners, and there may be nothing behind them.*/
    const uint16_t at = pg_vram_add(key, (uint32_t)(size * (size + 1)), s);
    if(at != PG_NO_ENTRY) {
        pg_vram_upload(pg_vram_offset(at), buf, (uint32_t)(size * size));
        *out = s;
    }
    free(buf);
    return at;
}

static void draw_stencil(uint32_t at, const stencil_t * s, const lv_area_t * a, const lv_area_t * clip, uint16_t color, uint8_t opa)
{
    const int32_t c = s->corner, size = 2 * c + 1;
    const lv_area_t inner = { a->x1 + c, a->y1 + c, a->x2 - c, a->y2 - c };
    gpu_image_t img = { .stride = (uint16_t)size, .format = GPU_IMAGE_A8, .opacity = opa, .color = color };

    if(c > 0) for(int32_t i = 0; i < 4; i++) {
        if(!s->drawn[i]) continue;
        lv_area_t part;
        part.x1 = i & 1 ? inner.x2 + 1 : a->x1;
        part.y1 = i & 2 ? inner.y2 + 1 : a->y1;
        part.x2 = part.x1 + c - 1;
        part.y2 = part.y1 + c - 1;
        img.offset = at + (uint32_t)((i & 2 ? (c + 1) * size : 0) + (i & 1 ? c + 1 : 0));
        img.w = img.h = img.src_w = img.src_h = (uint16_t)c;
        pg_image(&img, &part, clip);
    }

    for(int32_t i = 0; i < 4 && c > 0; i++) {
        const bool hor = i < 2; /*top or bottom*/
        lv_area_t part = hor ? (lv_area_t) { inner.x1, i == 0 ? a->y1 : inner.y2 + 1, inner.x2, 0 }
                             : (lv_area_t) { i == 2 ? a->x1 : inner.x2 + 1, inner.y1, 0, inner.y2 };
        if(hor ? inner.x1 > inner.x2 : inner.y1 > inner.y2) continue;
        if(!s->strips[i]) {
            /*One pixel wide in VRAM, and stretched*/
            if(hor) part.y2 = part.y1 + c - 1;
            else part.x2 = part.x1 + c - 1;
            img.offset = at + (uint32_t)(hor ? (i == 0 ? 0 : (c + 1) * size) + c : c * size + (i == 2 ? 0 : c + 1));
            img.src_w = (uint16_t)(hor ? 1 : c);
            img.src_h = (uint16_t)(hor ? c : 1);
            img.w = (uint16_t)lv_area_get_width(&part);
            img.h = (uint16_t)lv_area_get_height(&part);
            pg_image(&img, &part, clip);
            continue;
        }
        for(int32_t k = 0; k < STRIPS && s->side[i][k].len; k++) {
            if(hor) part.y2 = part.y1 + s->side[i][k].len - 1;
            else part.x2 = part.x1 + s->side[i][k].len - 1;
            if(s->side[i][k].alpha) pg_rect(&part, clip, color, pg_mix(s->side[i][k].alpha, opa));
            if(hor) part.y1 = part.y2 + 1;
            else part.x1 = part.x2 + 1;
        }
    }
    if(s->middle) pg_rect(&inner, clip, color, pg_mix(s->middle, opa));
}

static void render_fill(lv_draw_task_t * t, const void * dsc, const lv_area_t * coords)
{
    lv_draw_sw_fill(t, (lv_draw_fill_dsc_t *)dsc, coords);
}
static void render_border(lv_draw_task_t * t, const void * dsc, const lv_area_t * coords)
{
    lv_draw_sw_border(t, dsc, coords);
}
static void render_shadow(lv_draw_task_t * t, const void * dsc, const lv_area_t * coords)
{
    lv_draw_sw_box_shadow(t, dsc, coords);
}

/*Draws `coords`, enlarged by `ext`, with a stencil for the given numbers.
 *Returns false if there is no room for it.*/
static bool shape(lv_draw_task_t * t, pg_render_cb_t render, const void * dsc, const int32_t * id, uint32_t id_count,
                  int32_t corner, int32_t ext, const lv_area_t * coords, lv_color_t color, lv_opa_t opa)
{
    lv_area_t area = *coords;
    lv_area_increase(&area, ext, ext);
    if(lv_area_get_width(&area) < 2 * corner || lv_area_get_height(&area) < 2 * corner) return false;

    const uint64_t key = pg_hash(PG_HASH_START, id, id_count * sizeof(int32_t));
    stencil_t * s = NULL;
    uint16_t at = pg_vram_find(key);
    if(at != PG_NO_ENTRY) s = pg_vram_entry(at)->note;
    else at = make_stencil(key, t, render, dsc, corner, ext, &s);
    if(at == PG_NO_ENTRY) return false;
    draw_stencil(pg_vram_offset(at), s, &area, &t->clip_area, pg_color(color), pg_opa(opa));
    return true;
}

/*How often has this been asked for in a row, each time not long after the last one?*/
static uint32_t times_asked(uint64_t key)
{
    static struct { uint64_t key; uint32_t refresh_id, count; } last[64];
    static uint32_t next;
    for(uint32_t i = 0; i < 64; i++) {
        if(last[i].key != key) continue;
        last[i].count = pg.refresh_id - last[i].refresh_id < 20u ? last[i].count + 1u : 1u;
        last[i].refresh_id = pg.refresh_id;
        return last[i].count;
    }
    last[next].key = key;
    last[next].refresh_id = pg.refresh_id;
    last[next].count = 1;
    next = (next + 1u) % 64u;
    return 1;
}

/*A shape of one color that is kept as a whole: `size` alpha values, rendered as if its top
 *left corner were at (0, 0). Up to 255 x 255 it is drawn like a letter.
 *Returns false if there is no room for it.*/
static bool whole_shape(lv_draw_task_t * t, pg_render_cb_t render, const void * dsc, uint64_t key, const lv_area_t * area, lv_color_t color, lv_opa_t opa)
{
    const int32_t w = lv_area_get_width(area), h = lv_area_get_height(area);
    lv_area_t seen;
    if(!lv_area_intersect(&seen, area, &t->clip_area)) return true;
    uint16_t at = pg_vram_find(key);
    if(at == PG_NO_ENTRY) {
        const uint32_t size = (uint32_t)(w * h);
        uint8_t * buf = malloc(size);
        if(buf == NULL) return false;
        const lv_area_t own = { 0, 0, w - 1, h - 1 };
        pg_capture(t, render, dsc, &own, &own, buf);
        at = pg_vram_add(key, size, NULL);
        if(at != PG_NO_ENTRY) {
            pg_vram_entry(at)->w = (uint8_t)w;
            pg_vram_entry(at)->h = (uint8_t)h;
            pg_vram_upload(pg_vram_offset(at), buf, size);
        }
        free(buf);
        if(at == PG_NO_ENTRY) return false;
    }
    if(w <= 255 && h <= 255) pg_letter(area->x1, area->y1, at, pg_color(color), pg_opa(opa), GPU_IMAGE_A8, &t->clip_area);
    else {
        const gpu_image_t img = {
            .w = (uint16_t)w, .h = (uint16_t)h, .src_w = (uint16_t)w, .src_h = (uint16_t)h, .offset = pg_vram_offset(at),
            .format = GPU_IMAGE_A8, .opacity = pg_opa(opa), .color = pg_color(color),
        };
        pg_image(&img, area, &t->clip_area);
    }
    return true;
}

static int32_t real_radius(int32_t radius, const lv_area_t * a)
{
    return LV_MIN(radius, LV_MIN(lv_area_get_width(a), lv_area_get_height(a)) >> 1);
}

void pg_render_corner(uint8_t * out, const lv_area_t * a, int32_t c, uint8_t full)
{
    lv_draw_sw_mask_radius_param_t param;
    lv_draw_sw_mask_radius_init(&param, a, c, false);
    void * masks[2] = { &param, NULL };
    memset(out, full, (size_t)(c * c));
    for(int32_t y = 0; y < c; y++, out += c) {
        if(lv_draw_sw_mask_apply(masks, out, a->x1, a->y1 + y, c) == LV_DRAW_SW_MASK_RES_TRANSP) memset(out, 0, (size_t)c);
    }
    lv_draw_sw_mask_free_param(&param);
}

/*A gradient has the same color all along a row or a column. VRAM holds one line across it,
 *which the GPU stretches, and two corners, which it mirrors for the other two:
 *   colors and alpha values of the line, those of the first corner, those of the second
 *Returns false if there is no room for it.*/
static bool draw_gradient(lv_draw_task_t * t, const lv_draw_fill_dsc_t * dsc, const lv_area_t * coords)
{
    const int32_t w = lv_area_get_width(coords), h = lv_area_get_height(coords), c = real_radius(dsc->radius, coords);
    const bool hor = dsc->grad.dir == LV_GRAD_DIR_HOR;
    const uint32_t len = (uint32_t)(hor ? w : h), corner = (uint32_t)(c * c), size = 3u * len + (len & 1u) + 6u * (corner + (corner & 1u));
    const uint8_t opa = pg_opa(dsc->opa);
    if(size > pg.cache_size / 4u) return false;

    struct {
        int32_t type, len, c, opa;
        lv_grad_dsc_t grad;
    } id;
    memset(&id, 0, sizeof(id));
    id.type = hor ? 'H' : 'V';
    id.len = (int32_t)len;
    id.c = c;
    id.opa = opa;
    id.grad.stops_count = dsc->grad.stops_count;
    bool transparent = false;
    for(uint32_t i = 0; i < dsc->grad.stops_count; i++) {
        id.grad.stops[i].color = dsc->grad.stops[i].color;
        id.grad.stops[i].opa = dsc->grad.stops[i].opa;
        id.grad.stops[i].frac = dsc->grad.stops[i].frac;
        if(dsc->grad.stops[i].opa < LV_OPA_MAX) transparent = true;
    }
    const uint64_t key = pg_hash(PG_HASH_START, &id, sizeof(id));
    uint16_t at = pg_vram_find(key);
    if(at == PG_NO_ENTRY) {
        lv_draw_sw_grad_calc_t * grad = lv_draw_sw_grad_get(&dsc->grad, w, h);
        uint8_t * buf = calloc(1, size + corner);
        if(grad && buf) at = pg_vram_add(key, size, NULL);
        if(at != PG_NO_ENTRY) {
            uint16_t * color = (uint16_t *)(void *)buf;
            uint8_t * alpha = buf + 2u * len, * const mask = buf + size;
            for(uint32_t i = 0; i < len; i++) {
                color[i] = pg_color(grad->color_map[i]);
                alpha[i] = grad->opa_map[i] >= LV_OPA_MAX ? 255 : grad->opa_map[i];
            }
            if(c > 0) pg_render_corner(mask, coords, c, opa);
            for(uint32_t k = 0; k < 2 && c > 0; k++) {
                uint16_t * out = (uint16_t *)(void *)(buf + 3u * len + (len & 1u) + k * 3u * (corner + (corner & 1u)));
                uint8_t * out_alpha = (uint8_t *)(out + corner);
                for(uint32_t i = 0; i < corner; i++) {
                    /*Position in the line, and in the corner: the second one is turned over*/
                    const uint32_t across = hor ? i % (uint32_t)c : i / (uint32_t)c, n = k ? len - (uint32_t)c + across : across;
                    const uint32_t from = k == 0 ? i : hor ? i - across + (uint32_t)c - 1u - across : ((uint32_t)c - 1u - across) * (uint32_t)c + i % (uint32_t)c;
                    out[i] = color[n];
                    out_alpha[i] = alpha[n] == 255 ? mask[from] : LV_OPA_MIX2(mask[from], alpha[n]);
                }
            }
            pg_vram_upload(pg_vram_offset(at), buf, size);
        }
        free(buf);
        if(grad) lv_draw_sw_grad_cleanup(grad);
        if(at == PG_NO_ENTRY) return false;
    }

    /*The straight parts: all rows between the corners, and what is left and right of them*/
    const uint32_t offset = pg_vram_offset(at);
    gpu_image_t img = {
        .w = (uint16_t)w, .h = (uint16_t)h, .offset = offset, .src_w = (uint16_t)(hor ? w : 1), .src_h = (uint16_t)(hor ? 1 : h),
        .format = transparent ? GPU_IMAGE_RGB565A8 : GPU_IMAGE_RGB565, .opacity = opa,
    };
    const lv_area_t parts[3] = {
        { coords->x1 + c, coords->y1, coords->x2 - c, coords->y2 }, { coords->x1, coords->y1 + c, coords->x1 + c - 1, coords->y2 - c },
        { coords->x2 - c + 1, coords->y1 + c, coords->x2, coords->y2 - c },
    };
    lv_area_t seen;
    for(uint32_t i = 0; i < (c > 0 ? 3u : 1u); i++) {
        if(lv_area_get_width(&parts[i]) > 0 && lv_area_get_height(&parts[i]) > 0 && lv_area_intersect(&seen, &parts[i], &t->clip_area)) pg_image(&img, coords, &seen);
    }
    if(c == 0) return true;
    img = (gpu_image_t) { .w = (uint16_t)c, .h = (uint16_t)c, .src_w = (uint16_t)c, .src_h = (uint16_t)c, .format = GPU_IMAGE_RGB565A8, .opacity = GPU_OPAQUE };
    for(uint32_t i = 0; i < 4; i++) {
        const bool right = i & 1u, low = i & 2u;
        const lv_area_t a = { right ? coords->x2 - c + 1 : coords->x1, low ? coords->y2 - c + 1 : coords->y1, right ? coords->x2 : coords->x1 + c - 1, low ? coords->y2 : coords->y1 + c - 1 };
        img.offset = offset + 3u * len + (len & 1u) + ((hor ? right : low) ? 3u * (corner + (corner & 1u)) : 0u);
        img.flags = hor ? (low ? GPU_IMAGE_VFLIP : 0) : (right ? GPU_IMAGE_HFLIP : 0);
        pg_image(&img, &a, &t->clip_area);
    }
    return true;
}

static void draw_fill(lv_draw_task_t * t, lv_draw_fill_dsc_t * dsc, const lv_area_t * coords)
{
    lv_area_t seen;
    if(dsc->opa <= LV_OPA_MIN || !lv_area_intersect(&seen, coords, &t->clip_area)) return;
    if(dsc->grad.dir == LV_GRAD_DIR_NONE) {
        const int32_t r = real_radius(dsc->radius, coords);
        if(r <= 0) {
            pg_rect(coords, &t->clip_area, pg_color(dsc->color), pg_opa(dsc->opa));
            return;
        }
        /*LVGL rounds the corners of translucent rectangles in a way of its own, so
         *the opacity is part of the shape*/
        const int32_t id[] = { 'F', r, pg_opa(dsc->opa) };
        lv_draw_fill_dsc_t one = *dsc;
        one.radius = r;
        const int32_t w = lv_area_get_width(coords), h = lv_area_get_height(coords);
        if(w * h <= SMALL) {
            /*Dots, knobs, scroll bars*/
            const int32_t small[] = { 'f', r, pg_opa(dsc->opa), w, h };
            if(whole_shape(t, render_fill, &one, pg_hash(PG_HASH_START, small, sizeof(small)), coords, dsc->color, LV_OPA_COVER)) return;
        }
        if(shape(t, render_fill, &one, id, 3, r, 0, coords, dsc->color, LV_OPA_COVER)) return;
    }
    else if((dsc->grad.dir == LV_GRAD_DIR_HOR || dsc->grad.dir == LV_GRAD_DIR_VER) && draw_gradient(t, dsc, coords)) return;
    slow_task();
    lv_draw_sw_fill(t, dsc, coords);
    pg_blend_flush();
}

static void draw_border(lv_draw_task_t * t, const lv_draw_border_dsc_t * dsc, const lv_area_t * coords)
{
    lv_area_t seen;
    if(dsc->opa <= LV_OPA_MIN || dsc->width == 0 || dsc->side == LV_BORDER_SIDE_NONE || !lv_area_intersect(&seen, coords, &t->clip_area)) return;
    const int32_t r = real_radius(dsc->radius, coords);
    if(r > 0) {
        const int32_t id[] = { 'B', r, dsc->width, dsc->side & LV_BORDER_SIDE_FULL };
        lv_draw_border_dsc_t one = *dsc;
        one.radius = r;
        one.opa = LV_OPA_COVER;
        /*+ 1: LVGL fills an inside that is only one pixel wide*/
        if(shape(t, render_border, &one, id, 4, LV_MAX(r, dsc->width) + 1, 0, coords, dsc->color, dsc->opa)) return;
        slow_task();
    }
    lv_draw_sw_border(t, dsc, coords); /*without a radius: only rectangles*/
    pg_blend_flush();
}

static void draw_shadow(lv_draw_task_t * t, const lv_draw_box_shadow_dsc_t * dsc, const lv_area_t * coords)
{
    if(dsc->opa <= LV_OPA_MIN) return;
    const int32_t blur = dsc->width / 2 + 1;
    const int32_t ext = LV_MAX(0, blur + dsc->spread + LV_MAX(LV_ABS(dsc->ofs_x), LV_ABS(dsc->ofs_y)));
    lv_area_t area = *coords, seen;
    lv_area_increase(&area, ext, ext);
    if(!lv_area_intersect(&seen, &area, &t->clip_area)) return;

    /*The corner has to hold the blurred one, wherever the offset puts it, and the
     *one of the rectangle that is spared out*/
    const int32_t r = real_radius(dsc->radius, coords);
    const int32_t corner = ext + LV_MAX(r + 2, r + dsc->width + LV_MAX(LV_ABS(dsc->ofs_x), LV_ABS(dsc->ofs_y)));
    const int32_t id[] = { 'S', r, dsc->width, dsc->spread, dsc->ofs_x, dsc->ofs_y, dsc->bg_cover };
    lv_draw_box_shadow_dsc_t one = *dsc;
    one.radius = r;
    one.opa = LV_OPA_COVER;
    /*A radius that is limited by the size is another one for the enlarged shadow*/
    const bool limited = dsc->spread != 0 && dsc->radius > r;
    if(!limited && shape(t, render_shadow, &one, id, 7, corner, ext, coords, dsc->color, dsc->opa)) return;
    slow_task();
    lv_draw_sw_box_shadow(t, dsc, coords);
    pg_blend_flush();
}

static void render_line(lv_draw_task_t * t, const void * dsc, const lv_area_t * coords)
{
    LV_UNUSED(coords);
    lv_draw_sw_line(t, dsc);
}

/*Charts and the like have many short lines, and draw them again and again*/
static void draw_line(lv_draw_task_t * t, const lv_draw_line_dsc_t * dsc)
{
    const int32_t x1 = (int32_t)dsc->p1.x, y1 = (int32_t)dsc->p1.y, x2 = (int32_t)dsc->p2.x, y2 = (int32_t)dsc->p2.y;
    const int32_t dx = x2 - x1, dy = y2 - y1, ext = dsc->width + 1, w = LV_ABS(dx) + 2 * ext + 1, h = LV_ABS(dy) + 2 * ext + 1;
    /*Rounded ends lie on top of the line. Horizontal and vertical lines are rectangles.*/
    const bool simple = !dsc->round_start && !dsc->round_end && dsc->dash_width == 0 && dx != 0 && dy != 0 &&
                        dsc->p1.x == x1 && dsc->p1.y == y1 && dsc->p2.x == x2 && dsc->p2.y == y2;
    if(simple && dsc->opa > LV_OPA_MIN && w <= 255 && h <= 255 && w * h <= 3 * SMALL) {
        const int32_t id[] = { 'L', dx, dy, dsc->width, dsc->raw_end };
        const lv_area_t area = { LV_MIN(x1, x2) - ext, LV_MIN(y1, y2) - ext, LV_MAX(x1, x2) + ext, LV_MAX(y1, y2) + ext };
        lv_draw_line_dsc_t one = *dsc;
        one.p1.x = x1 - area.x1;
        one.p1.y = y1 - area.y1;
        one.p2.x = x2 - area.x1;
        one.p2.y = y2 - area.y1;
        one.opa = LV_OPA_COVER;
        if(whole_shape(t, render_line, &one, pg_hash(PG_HASH_START, id, sizeof(id)), &area, dsc->color, dsc->opa)) return;
    }
    slow_task();
    lv_draw_sw_line(t, dsc);
    pg_blend_flush();
}

static void render_arc(lv_draw_task_t * t, const void * dsc, const lv_area_t * coords)
{
    lv_draw_sw_arc(t, dsc, coords);
}

/*Arcs that move are different ones each time, and their pieces are less to send than the
 *whole. The ring that they move on stays the same.*/
static void draw_arc(lv_draw_task_t * t, const lv_draw_arc_dsc_t * dsc, const lv_area_t * coords)
{
    const int32_t r = dsc->radius;
    if(dsc->img_src == NULL && dsc->opa > LV_OPA_MIN && r > 0 && (uint32_t)(4 * r * r) <= pg.cache_size / 5u) {
        struct {
            int32_t type, r, width, rounded;
            lv_value_precise_t from, to;
        } id;
        memset(&id, 0, sizeof(id));
        id.type = 'A';
        id.r = r;
        id.width = dsc->width;
        id.rounded = dsc->rounded;
        id.from = dsc->start_angle;
        id.to = dsc->end_angle;
        const uint64_t key = pg_hash(PG_HASH_START, &id, sizeof(id));
        if(times_asked(key) > 4) {
            const lv_area_t area = { dsc->center.x - r, dsc->center.y - r, dsc->center.x + r - 1, dsc->center.y + r - 1 };
            lv_draw_arc_dsc_t one = *dsc;
            one.center.x = one.center.y = r;
            one.opa = LV_OPA_COVER;
            if(whole_shape(t, render_arc, &one, key, &area, dsc->color, dsc->opa)) return;
        }
    }
    slow_task();
    lv_draw_sw_arc(t, dsc, coords);
    pg_blend_flush();
}

/*=====================
 * Images
 *====================*/

/*Images whose pixels are in VRAM. The application may change them at any time, so
 *every refresh compares them with checksums of what has been uploaded.*/
typedef struct {
    uint32_t refresh_id; /*when it was compared last*/
    bool opaque;         /*without alpha values, although the image has some*/
    bool unknown;        /*it was not worth the time to compute the sums*/
    uint32_t sum[];      /*one per row*/
} known_t;

/*Pixels in read-only memory never change*/
static bool constant(const void * p)
{
    return pg.port.is_constant && pg.port.is_constant(p);
}

static uint32_t row_sum(const uint8_t * p, uint32_t n)
{
    uint32_t h = 0x811C9DC5u, v;
    for(; n >= 4; n -= 4, p += 4) {
        memcpy(&v, p, 4);
        h = (h ^ v) * 0x01000193u;
        h ^= h >> 15;
    }
    while(n--) h = (h ^ *p++) * 0x01000193u;
    return h;
}

static uint32_t rows_of(lv_color_format_t cf, uint8_t * format, bool * plain)
{
    *plain = true; /*VRAM holds the same bytes*/
    switch(cf) {
        case LV_COLOR_FORMAT_RGB565:   *format = GPU_IMAGE_RGB565; return 2;
        case LV_COLOR_FORMAT_A8:       *format = GPU_IMAGE_A8; return 1;
        case LV_COLOR_FORMAT_RGB565A8: *format = GPU_IMAGE_RGB565A8; return 3;
        default: break;
    }
    *plain = false;
    uint16_t c;
    const uint8_t px[4] = { 0 };
    if(!pg_convert(cf, px, 1, &c, NULL)) return 0;
    *format = lv_color_format_has_alpha(cf) ? GPU_IMAGE_RGB565A8 : GPU_IMAGE_RGB565;
    return lv_color_format_has_alpha(cf) ? 3 : 2;
}

/*Rows of an image that lie together in VRAM: all of them, or a strip of a large image*/
typedef struct {
    const lv_draw_buf_t * src;
    uint32_t from, rows;
    uint32_t color_bytes, alpha_bytes; /*of a row in VRAM*/
    bool plain;
} strip_of_t;

/*Has a row no transparent pixels?*/
static bool opaque_row(const strip_of_t * s, uint32_t y)
{
    const uint32_t w = s->src->header.w, stride = s->src->header.stride;
    const uint8_t * p = s->src->data + y * stride;
    uint32_t step;
    switch(s->src->header.cf) {
        case LV_COLOR_FORMAT_ARGB8888: p += 3; step = 4; break;
        case LV_COLOR_FORMAT_AL88: p += 1; step = 2; break;
        case LV_COLOR_FORMAT_RGB565A8: p = s->src->data + s->src->header.h * stride + y * (stride / 2u); step = 1; break;
        default: return false;
    }
    for(uint32_t x = 0; x < w; x++, p += step) if(*p != 255) return false;
    return true;
}

/*Smoothing mixes the colors of neighbours, also that of a transparent pixel, which is mostly
 *black. Around a turned image that would be a dark line. So these pixels get the color of
 *one next to them that can be seen.*/
static void color_edges(const strip_of_t * s, uint32_t y, uint16_t * color, const uint8_t * alpha)
{
    if(s->src->header.cf != LV_COLOR_FORMAT_ARGB8888) return;
    const int32_t w = s->src->header.w, h = s->src->header.h, stride = (int32_t)s->src->header.stride;
    const uint8_t * p = s->src->data + (int32_t)y * stride;
    for(int32_t x = 0; x < w; x++, p += 4) {
        if(alpha[x] != 0) continue;
        const uint8_t * n = NULL;
        if(x > 0 && p[-1] != 0) n = p - 4;
        else if(x + 1 < w && p[7] != 0) n = p + 4;
        else if(y > 0 && p[3 - stride] != 0) n = p - stride;
        else if((int32_t)y + 1 < h && p[3 + stride] != 0) n = p + stride;
        if(n) color[x] = lv_color_to_u16(lv_color_make(n[2], n[1], n[0]));
    }
}

static void upload_rows(uint32_t at, const strip_of_t * s, const uint8_t * changed)
{
    const uint32_t stride = s->src->header.stride, end = s->from + s->rows;
    const uint8_t * data = s->src->data, * alpha = data + stride * s->src->header.h; /*of RGB565A8*/
    const uint32_t alphas = at + s->rows * s->color_bytes;
    uint8_t * line = NULL;
    if(!s->plain && (line = malloc(s->src->header.w * 3u)) == NULL) return;
    for(uint32_t y = s->from; y < end; y++) {
        const uint32_t row = y - s->from;
        if(changed && !changed[row]) continue;
        if(s->plain) {
            /*Neighbouring rows without gaps in one go*/
            uint32_t n = 1;
            while(stride == s->color_bytes && y + n < end && (!changed || changed[row + n])) n++;
            pg_vram_upload(at + row * s->color_bytes, data + y * stride, n * s->color_bytes);
            for(uint32_t k = 0; k < n && s->alpha_bytes; k++) {
                pg_vram_upload(alphas + (row + k) * s->alpha_bytes, alpha + (y + k) * (stride / 2), s->alpha_bytes);
            }
            y += n - 1;
        }
        else {
            uint8_t * line_alpha = s->alpha_bytes ? line + s->color_bytes : NULL;
            pg_convert(s->src->header.cf, data + y * stride, s->src->header.w, (uint16_t *)(void *)line, line_alpha);
            if(line_alpha) color_edges(s, y, (uint16_t *)(void *)line, line_alpha);
            pg_vram_upload(at + row * s->color_bytes, line, s->color_bytes);
            if(line_alpha) pg_vram_upload(alphas + row * s->alpha_bytes, line_alpha, s->alpha_bytes);
        }
    }
    free(line);
}

/*Bring pixels to VRAM that are not needed again; or a layer, whose contents are known as `key`*/
static uint16_t add_image(strip_of_t * s, uint64_t key)
{
    const uint32_t size = (s->color_bytes + s->alpha_bytes) * s->rows;
    if(size > pg.cache_size) return PG_NO_ENTRY;
    const uint16_t at = pg_vram_add(key, size, NULL);
    if(at != PG_NO_ENTRY) upload_rows(pg_vram_offset(at), s, NULL);
    return at;
}

/*Bring pixels to VRAM that may be needed again, as far as they have changed. `format` is set
 *to that without alpha values if there is nothing transparent.*/
static uint16_t find_image(strip_of_t * s, uint8_t * format)
{
    const lv_image_header_t * const header = &s->src->header;
    struct {
        const void * data;
        uint32_t w, h, stride, cf, from, rows;
    } id;
    memset(&id, 0, sizeof(id));
    id.data = s->src->data;
    id.w = header->w;
    id.h = header->h;
    id.stride = header->stride;
    id.cf = header->cf;
    id.from = s->from;
    id.rows = s->rows;
    const uint64_t key = pg_hash(PG_HASH_START, &id, sizeof(id));

    uint16_t at = pg_vram_find(key);
    known_t * known = at == PG_NO_ENTRY ? NULL : pg_vram_entry(at)->note;
    if(known && known->opaque) *format = GPU_IMAGE_RGB565;
    if(known && (known->refresh_id == pg.refresh_id || constant(s->src->data))) return at;

    uint8_t * changed = malloc(s->rows + sizeof(uint32_t) * s->rows);
    if(changed == NULL) return PG_NO_ENTRY;
    uint32_t * sum = (uint32_t *)(void *)changed; /*and behind them:*/
    uint8_t * const flag = changed + sizeof(uint32_t) * s->rows;
    const uint32_t bytes = id.w * lv_color_format_get_size(header->cf == LV_COLOR_FORMAT_RGB565A8 ? LV_COLOR_FORMAT_RGB565 : header->cf);
    bool any = false, opaque = s->alpha_bytes > 0;
    /*If it is gone again although it was here a moment ago, it will not stay this time either*/
    const bool in_vain = known == NULL && times_asked(key) > 1u;
    for(uint32_t i = 0; i < s->rows; i++) {
        const uint32_t y = s->from + i;
        if(in_vain) sum[i] = 0;
        else sum[i] = row_sum(s->src->data + y * id.stride, bytes);
        if(!in_vain && header->cf == LV_COLOR_FORMAT_RGB565A8) sum[i] ^= row_sum(s->src->data + id.h * id.stride + y * (id.stride / 2), id.w) * 31u;
        flag[i] = known == NULL || known->unknown || known->sum[i] != sum[i];
        any |= flag[i];
        if(flag[i] && opaque) opaque = opaque_row(s, y);
    }
    if(known && any && known->opaque && !opaque) known = NULL; /*it needs alpha values now: start anew*/
    if(known == NULL) {
        known = malloc(sizeof(known_t) + s->rows * sizeof(uint32_t));
        if(known == NULL) {
            free(changed);
            return PG_NO_ENTRY;
        }
        known->opaque = opaque;
        if(opaque) s->alpha_bytes = 0;
        at = pg_vram_add(key, (s->color_bytes + s->alpha_bytes) * s->rows, known); /*which frees `known` if there is no room*/
        memset(flag, 1, s->rows);
    }
    if(at != PG_NO_ENTRY) {
        known->refresh_id = pg.refresh_id;
        known->unknown = in_vain;
        memcpy(known->sum, sum, s->rows * sizeof(uint32_t));
        *format = s->alpha_bytes == 0 || known->opaque ? (*format == GPU_IMAGE_RGB565A8 ? GPU_IMAGE_RGB565 : *format) : *format;
        if(known->opaque) s->alpha_bytes = 0;
        upload_rows(pg_vram_offset(at), s, flag);
    }
    free(changed);
    return at;
}

/*Where an image that is scaled or rotated gets its pixels from. (x, y) is relative
 *to the image at its original size and place; the results are in 1/65536 pixels.
 *The same steps as in LVGL's transform_point_upscaled(), which rounds to 1/256.*/
typedef struct {
    int32_t sinma, cosma, scale_x, scale_y;
    lv_point_t pivot;
    bool rotated;
} turn_t;

static void source_of(const turn_t * m, int32_t x, int32_t y, int32_t * u, int32_t * v)
{
    x -= m->pivot.x;
    y -= m->pivot.y;
    int64_t a = (int64_t)x * 0x1000000, b = (int64_t)y * 0x1000000;
    if(m->rotated) {
        a = (int64_t)((m->cosma * x - m->sinma * y) >> 2) * 0x10000;
        b = (int64_t)((m->sinma * x + m->cosma * y) >> 2) * 0x10000;
    }
    *u = (int32_t)(a / m->scale_x) + m->pivot.x * 0x10000 + 0x8000;
    *v = (int32_t)(b / m->scale_y) + m->pivot.y * 0x10000 + 0x8000;
}

static void init_turn(turn_t * m, const lv_draw_image_dsc_t * dsc)
{
    *m = (turn_t) { .scale_x = dsc->scale_x, .scale_y = dsc->scale_y, .pivot = dsc->pivot, .rotated = dsc->rotation != 0 };
    const int32_t angle = -dsc->rotation, low = angle / 10, rem = angle - low * 10;
    m->sinma = ((lv_trigo_sin((int16_t)low) * (10 - rem) + lv_trigo_sin((int16_t)(low + 1)) * rem) / 10) >> (LV_TRIGO_SHIFT - 10);
    m->cosma = ((lv_trigo_sin((int16_t)(low + 90)) * (10 - rem) + lv_trigo_sin((int16_t)(low + 91)) * rem) / 10) >> (LV_TRIGO_SHIFT - 10);
}

/*Draw the part `a` of the image, which lies at `coords` when it is not transformed*/
static void draw_transformed(gpu_image_t * img, const lv_draw_image_dsc_t * dsc, const lv_area_t * coords, const lv_area_t * a)
{
    turn_t m;
    gpu_transform_t tr;
    init_turn(&m, dsc);
    img->transform = &tr;
    img->flags = dsc->antialias ? GPU_IMAGE_SMOOTH : 0;

    const int32_t x1 = a->x1 - coords->x1, y1 = a->y1 - coords->y1, w = lv_area_get_width(a), h = lv_area_get_height(a);
    lv_area_t part = *a;
    int32_t u2, v2;
    if(m.rotated) {
        source_of(&m, x1, y1, &tr.u, &tr.v);
        source_of(&m, x1 + w - 1, y1, &u2, &v2);
        tr.ux = w > 1 ? (u2 - tr.u) / (w - 1) : 0;
        tr.vx = w > 1 ? (v2 - tr.v) / (w - 1) : 0;
        source_of(&m, x1, y1 + h - 1, &u2, &v2);
        tr.uy = h > 1 ? (u2 - tr.u) / (h - 1) : 0;
        tr.vy = h > 1 ? (v2 - tr.v) / (h - 1) : 0;
    }
    else {
        /*LVGL does not go beyond the center of the last pixel, where the image
         *would start to fade: the rest of the area repeats it. It stretches a
         *row over its width, and works on a few rows at a time.*/
        const int32_t x_max = (((img->src_w - 1 - dsc->pivot.x) * dsc->scale_x) >> 8) + dsc->pivot.x;
        const int32_t y_max = (((img->src_h - 1 - dsc->pivot.y) * dsc->scale_y) >> 8) + dsc->pivot.y;
        source_of(&m, LV_MIN(x1, x_max), LV_MIN(y1, y_max), &tr.u, &tr.v);
        source_of(&m, LV_MIN(x1 + w - 1, x_max), y1, &u2, &v2);
        tr.ux = w > 1 ? (int32_t)((u2 - tr.u) / (w - 1)) : 0;
        tr.vx = tr.uy = 0;
        tr.vy = 0x1000000 / dsc->scale_y;
        const int32_t rows = y_max - y1 + 1; /*up to the center of the last one*/
        if(rows < h) {
            lv_area_t rest = part;
            if(rows > 0) {
                rest.y1 += rows;
                part.y2 = rest.y1 - 1;
            }
            gpu_transform_t last = tr;
            source_of(&m, 0, y_max, &u2, &last.v);
            last.vy = 0;
            img->transform = &last;
            img->w = (uint16_t)w;
            img->h = (uint16_t)lv_area_get_height(&rest);
            pg_image(img, &rest, &rest);
            if(rows <= 0) return;
            img->transform = &tr;
        }
    }
    img->w = (uint16_t)w;
    img->h = (uint16_t)lv_area_get_height(&part);
    pg_image(img, &part, &part);
}

static void draw_from_vram(const lv_draw_image_dsc_t * dsc, uint16_t at, uint32_t w, uint32_t h, uint8_t format, const lv_area_t * coords, const lv_area_t * seen)
{
    gpu_image_t img = {
        .offset = pg_vram_offset(at), .src_w = (uint16_t)w, .src_h = (uint16_t)h, .format = format,
        .opacity = pg_opa(dsc->opa), .color = pg_color(dsc->recolor),
    };
    if(dsc->rotation == 0 && dsc->scale_x == LV_SCALE_NONE && dsc->scale_y == LV_SCALE_NONE) {
        const lv_area_t area = { coords->x1, coords->y1, coords->x1 + (int32_t)w - 1, coords->y1 + (int32_t)h - 1 };
        img.w = img.src_w;
        img.h = img.src_h;
        pg_image(&img, &area, seen);
    }
    else {
        draw_transformed(&img, dsc, coords, seen);
    }
}

#define STRIP_SIZE 8192u /*bytes of VRAM, for larger images*/

/*`keep`: the pixels may be needed again. Otherwise `layer` is what they are known as, or 0.
 *Returns false if the GPU cannot do it.*/
static bool draw_pixels(const lv_draw_image_dsc_t * dsc, const lv_draw_buf_t * src, const lv_area_t * coords, const lv_area_t * seen, bool keep, uint64_t layer)
{
    uint8_t format;
    strip_of_t s = { .src = src };
    const uint32_t bytes = rows_of(src->header.cf, &format, &s.plain), w = src->header.w, h = src->header.h;
    if(bytes == 0 || w == 0 || h == 0) return false;
    if(s.plain && format == GPU_IMAGE_RGB565A8 && src->header.stride % 2) return false;
    s.color_bytes = format == GPU_IMAGE_A8 ? w : w * 2u;
    s.alpha_bytes = format == GPU_IMAGE_RGB565A8 ? w : 0;
    s.rows = h;
    const bool as_it_is = dsc->rotation == 0 && dsc->scale_x == LV_SCALE_NONE && dsc->scale_y == LV_SCALE_NONE;
    if(!keep || !as_it_is || bytes * w * h <= pg.cache_size / 3u) {
        if(bytes * w * h > pg.cache_size) return false;
        const uint16_t at = keep ? find_image(&s, &format) : add_image(&s, layer);
        if(at == PG_NO_ENTRY) return false;
        draw_from_vram(dsc, at, w, h, format, coords, seen);
        return true;
    }
    /*Only those strips of a large image that can be seen*/
    const uint32_t rows = LV_CLAMP(1u, STRIP_SIZE / (bytes * w), h);
    for(uint32_t y = 0; y < h; y += rows) {
        strip_of_t one = s;
        one.from = y;
        one.rows = LV_MIN(rows, h - y);
        const lv_area_t place = { coords->x1, coords->y1 + (int32_t)y, coords->x1 + (int32_t)w - 1, coords->y1 + (int32_t)(y + one.rows) - 1 };
        lv_area_t part;
        if(!lv_area_intersect(&part, &place, seen)) continue;
        uint8_t strip_format = format;
        const uint16_t at = find_image(&one, &strip_format);
        if(at == PG_NO_ENTRY) LV_LOG_WARN("PicoGPU: no memory for a part of an image");
        else draw_from_vram(dsc, at, w, one.rows, strip_format, &place, &part);
    }
    return true;
}

static bool special_image(const lv_draw_image_dsc_t * dsc, lv_color_format_t cf)
{
    return (dsc->recolor_opa > LV_OPA_MIN && cf != LV_COLOR_FORMAT_A8) || dsc->colorkey || dsc->clip_radius > 0 ||
           dsc->blend_mode != LV_BLEND_MODE_NORMAL || dsc->bitmap_mask_src || dsc->skew_x || dsc->skew_y;
}

static bool image_failed;

static void image_cb(lv_draw_task_t * t, const lv_draw_image_dsc_t * dsc, const lv_image_decoder_dsc_t * decoder,
                     lv_draw_image_sup_t * sup, const lv_area_t * coords, const lv_area_t * seen)
{
    LV_UNUSED(sup);
    lv_area_t a;
    if(!lv_area_intersect(&a, seen, &t->clip_area)) return;
    const lv_draw_buf_t * src = decoder->decoded;
    /*Some formats are decoded row by row, always into the same buffer*/
    const bool whole = src && src->header.w == dsc->header.w && src->header.h == dsc->header.h;
    if(src == NULL || special_image(dsc, src->header.cf) || !draw_pixels(dsc, src, coords, &a, whole, 0)) {
        image_failed = true;
    }
}

/*Images of two colors, like QR codes: a rectangle in one of them, and the other one
 *through a mask. Returns false if it is not such an image, or a transformed one.*/
static bool draw_two_colors(lv_draw_task_t * t, const lv_draw_image_dsc_t * dsc, const lv_area_t * coords)
{
    if(dsc->header.cf != LV_COLOR_FORMAT_I1 || lv_image_src_get_type(dsc->src) != LV_IMAGE_SRC_VARIABLE) return false;
    if(dsc->tile || dsc->rotation || dsc->scale_x != LV_SCALE_NONE || dsc->scale_y != LV_SCALE_NONE) return false;
    if(dsc->header.flags & LV_IMAGE_FLAGS_COMPRESSED) return false;
    const lv_image_dsc_t * src = dsc->src;
    const uint32_t w = src->header.w, h = src->header.h, row = (w + 1) / 2;
    const uint32_t stride = src->header.stride ? src->header.stride : (w + 7) / 8;
    lv_color32_t color[2]; /*first in the data, then the bits*/
    memcpy(color, src->data, sizeof(color));
    const uint8_t * bits = src->data + sizeof(color);
    lv_area_t seen;
    if(!lv_area_intersect(&seen, coords, &t->clip_area)) return true;

    const uint32_t size[2] = { w, h };
    const uint64_t key = pg_hash(pg_hash(PG_HASH_START, size, sizeof(size)), bits, stride * h);
    uint16_t at = pg_vram_find(key);
    if(at == PG_NO_ENTRY) {
        uint8_t * line = malloc(row);
        if(line) at = pg_vram_add(key, row * h, NULL);
        for(uint32_t y = 0; y < h && at != PG_NO_ENTRY; y++) {
            memset(line, 0, row);
            for(uint32_t x = 0; x < w; x++) {
                if(bits[y * stride + x / 8] >> (7 - x % 8) & 1) line[x / 2] |= x % 2 ? 0x0F : 0xF0;
            }
            pg_vram_upload(pg_vram_offset(at) + y * row, line, row);
        }
        free(line);
        if(at == PG_NO_ENTRY) return false;
    }
    const uint8_t opa = pg_opa(dsc->opa);
    if(color[0].alpha) {
        /*Where the other color comes on top this must not shine through*/
        if(pg_mix(color[1].alpha, opa) != 255) return false;
        pg_rect(&seen, &seen, lv_color_to_u16(lv_color_make(color[0].red, color[0].green, color[0].blue)), pg_mix(color[0].alpha, opa));
    }
    if(color[1].alpha) {
        gpu_image_t img = {
            .w = (uint16_t)w, .h = (uint16_t)h, .offset = pg_vram_offset(at), .src_w = (uint16_t)w, .src_h = (uint16_t)h, .stride = (uint16_t)row,
            .format = GPU_IMAGE_A4, .opacity = pg_mix(color[1].alpha, opa), .color = lv_color_to_u16(lv_color_make(color[1].red, color[1].green, color[1].blue)),
        };
        const lv_area_t area = { coords->x1, coords->y1, coords->x1 + (int32_t)w - 1, coords->y1 + (int32_t)h - 1 };
        pg_image(&img, &area, &seen);
    }
    return true;
}

/*Images with round corners, in another color, or with a color that is not there: LVGL
 *renders them once, and then they are images like any others.
 *Returns false if it cannot be done that way.*/
static bool draw_changed_image(lv_draw_task_t * t, const lv_draw_image_dsc_t * dsc, const lv_area_t * coords)
{
    if(lv_image_src_get_type(dsc->src) != LV_IMAGE_SRC_VARIABLE || dsc->tile || dsc->skew_x || dsc->skew_y || dsc->bitmap_mask_src ||
       dsc->blend_mode != LV_BLEND_MODE_NORMAL || dsc->rotation || dsc->scale_x != LV_SCALE_NONE || dsc->scale_y != LV_SCALE_NONE) return false;
    const lv_image_dsc_t * src = dsc->src;
    const uint32_t w = dsc->header.w, h = dsc->header.h, size = w * h * 3u;
    lv_area_t seen;
    if(w == 0 || h == 0 || size > pg.cache_size) return false;
    if(!lv_area_intersect(&seen, coords, &t->clip_area)) return true;

    struct {
        uint32_t type, w, h, cf, stride, recolor, opa;
        int32_t radius;
        const void * data;
        lv_area_t area;
        lv_image_colorkey_t colorkey;
    } id;
    memset(&id, 0, sizeof(id));
    id.type = 'I';
    id.w = w;
    id.h = h;
    id.cf = dsc->header.cf;
    id.stride = dsc->header.stride;
    id.recolor = lv_color_to_u32(dsc->recolor);
    id.opa = dsc->recolor_opa;
    id.radius = dsc->clip_radius;
    id.data = src->data;
    id.area = dsc->image_area;
    lv_area_move(&id.area, -coords->x1, -coords->y1);
    if(dsc->colorkey) id.colorkey = *dsc->colorkey;
    const uint64_t key = pg_hash(PG_HASH_START, &id, sizeof(id));

    uint16_t at = pg_vram_find(key);
    /*If it has been made a moment ago and is gone already, there is not enough room for all
     *that is needed, and it is faster to do without*/
    if(at == PG_NO_ENTRY && times_asked(key) > 1) return false;
    known_t * known = at == PG_NO_ENTRY ? NULL : pg_vram_entry(at)->note;
    bool same = known && (known->refresh_id == pg.refresh_id || constant(src->data));
    if(!same) {
        const uint32_t sum = row_sum(src->data, src->data_size);
        same = known && known->sum[0] == sum;
        if(known == NULL) {
            known = malloc(sizeof(known_t) + sizeof(uint32_t));
            if(known == NULL) return false;
            known->sum[0] = sum;
            at = pg_vram_add(key, size, known);
            if(at == PG_NO_ENTRY) return false;
        }
        known->sum[0] = sum;
        known->refresh_id = pg.refresh_id;
    }
    const uint32_t offset = pg_vram_offset(at);
    if(!same) {
        /*A few rows at a time, on a layer of their own*/
        const uint32_t rows = LV_CLAMP(1u, 8192u / (w * 4u), h);
        lv_draw_buf_t * buf = lv_draw_buf_create(w, rows, LV_COLOR_FORMAT_ARGB8888, 0);
        uint16_t * line = malloc(w * 3u);
        if(buf == NULL || line == NULL) {
            if(buf) lv_draw_buf_destroy(buf);
            free(line);
            known->refresh_id = 0;
            known->sum[0]++; /*do not take what is there for the image*/
            return false;
        }
        lv_draw_image_dsc_t one = *dsc;
        one.opa = LV_OPA_COVER;
        lv_layer_t layer = *t->target_layer;
        layer.draw_buf = buf;
        layer.color_format = LV_COLOR_FORMAT_ARGB8888;
        lv_draw_task_t task = *t;
        task.target_layer = &layer;
        task.draw_dsc = &one;
        slow_task();
        for(uint32_t y = 0; y < h; y += rows) {
            const uint32_t n = LV_MIN(rows, h - y);
            layer.buf_area = (lv_area_t) { coords->x1, coords->y1 + (int32_t)y, coords->x1 + (int32_t)w - 1, coords->y1 + (int32_t)(y + n) - 1 };
            task.clip_area = layer.buf_area;
            lv_draw_buf_clear(buf, NULL);
            lv_draw_sw_image(&task, &one, coords);
            for(uint32_t k = 0; k < n; k++) {
                pg_convert(LV_COLOR_FORMAT_ARGB8888, buf->data + k * buf->header.stride, (int32_t)w, line, (uint8_t *)(line + w));
                pg_vram_upload(offset + (y + k) * w * 2u, (const uint8_t *)line, w * 2u);
                pg_vram_upload(offset + w * h * 2u + (y + k) * w, (const uint8_t *)(line + w), w);
            }
        }
        lv_draw_buf_destroy(buf);
        free(line);
    }
    draw_from_vram(dsc, at, w, h, GPU_IMAGE_RGB565A8, coords, &seen);
    return true;
}

static void draw_image(lv_draw_task_t * t, const lv_draw_image_dsc_t * dsc, const lv_area_t * coords)
{
    if(dsc->opa <= LV_OPA_MIN) return;
    image_failed = special_image(dsc, (lv_color_format_t)dsc->header.cf);
    if(image_failed && draw_changed_image(t, dsc, coords)) return;
    if(!image_failed && draw_two_colors(t, dsc, coords)) return;
    if(!image_failed) {
        if(dsc->tile) lv_draw_image_tiled_helper(t, dsc, coords, image_cb, NULL);
        else lv_draw_image_normal_helper(t, dsc, coords, image_cb, NULL);
    }
    if(image_failed) {
        slow_task();
        lv_draw_sw_image(t, dsc, coords);
        pg_blend_flush();
    }
}

/*The part of a layer that can be seen on the screen*/
static bool layer_seen(const lv_draw_task_t * t, const lv_draw_image_dsc_t * dsc, const lv_area_t * coords, lv_area_t * a)
{
    *a = *coords;
    if(dsc->rotation || dsc->scale_x != LV_SCALE_NONE || dsc->scale_y != LV_SCALE_NONE) {
        lv_image_buf_get_transformed_area(a, lv_area_get_width(coords), lv_area_get_height(coords), dsc->rotation,
                                          (uint16_t)dsc->scale_x, (uint16_t)dsc->scale_y, &dsc->pivot);
        lv_area_move(a, coords->x1, coords->y1);
    }
    return lv_area_intersect(a, a, &t->clip_area);
}

bool pg_draw_known_layer(lv_draw_task_t * t, uint64_t key)
{
    const lv_draw_image_dsc_t * dsc = t->draw_dsc;
    const lv_layer_t * layer = dsc->src;
    uint8_t format;
    bool plain;
    if(special_image(dsc, layer->color_format) || rows_of(layer->color_format, &format, &plain) == 0) return false;
    const uint16_t at = pg_vram_find(key);
    if(at == PG_NO_ENTRY) return false;
    lv_area_t a;
    if(dsc->opa > LV_OPA_MIN && layer_seen(t, dsc, &t->area, &a)) {
        draw_from_vram(dsc, at, (uint32_t)lv_area_get_width(&layer->buf_area), (uint32_t)lv_area_get_height(&layer->buf_area), format, &t->area, &a);
    }
    return true;
}

static void draw_layer(lv_draw_task_t * t, const lv_draw_image_dsc_t * dsc, const lv_area_t * coords)
{
    const lv_layer_t * layer = dsc->src;
    if(layer->draw_buf == NULL || dsc->opa <= LV_OPA_MIN || pg_layer_is_drawn(layer)) return;
    if(!special_image(dsc, (lv_color_format_t)layer->draw_buf->header.cf)) {
        lv_area_t a;
        if(!layer_seen(t, dsc, coords, &a)) return;
        if(draw_pixels(dsc, layer->draw_buf, coords, &a, false, pg_layer_key(layer))) return;
    }
    slow_task();
    lv_draw_sw_layer(t, dsc, coords);
    pg_blend_flush();
}

/*=====================
 * The unit
 *====================*/
static bool counted;
static void slow_task(void)
{
    if(!counted) pg.stats.slow_tasks++;
    counted = true;
}

/*What goes directly to the screen. For layers, which hold transparent or transformed
 *widgets, see lv_picogpu_layer.c.*/
static bool is_ours(const lv_layer_t * layer)
{
    return pg.disp && layer->color_format == PG_COLOR_FORMAT && layer == pg.disp->layer_head;
}

static int32_t evaluate_cb(lv_draw_unit_t * unit, lv_draw_task_t * t)
{
    LV_UNUSED(unit);
    if(is_ours(t->target_layer) || pg_layer_is_ours(t->target_layer)) {
        t->preference_score = 0;
        t->preferred_draw_unit_id = UNIT_ID;
    }
    return 0;
}

void pg_ask_other_units(lv_draw_task_t * t)
{
    for(lv_draw_unit_t * u = LV_GLOBAL_DEFAULT()->draw_info.unit_head; u; u = u->next) {
        if(u->evaluate_cb && u->evaluate_cb != evaluate_cb) u->evaluate_cb(u, t);
    }
}

static void event_cb(lv_event_t * e)
{
    if(lv_event_get_code(e) == LV_EVENT_CHILD_DELETED) pg_layer_deleted(lv_event_get_param(e));
}

void pg_execute(lv_draw_task_t * t)
{
    /*What will not be drawn need not be computed*/
    if(!pg_changes(&t->_real_area, &t->clip_area)) return;
    if(pg.mode == PG_DIRECT && !lv_area_intersect(&t->clip_area, &t->clip_area, &pg.band)) return;
    counted = false;
    pg.stats.tasks++;
    switch(t->type) {
        case LV_DRAW_TASK_TYPE_FILL:
            draw_fill(t, t->draw_dsc, &t->area);
            return;
        case LV_DRAW_TASK_TYPE_BORDER:
            draw_border(t, t->draw_dsc, &t->area);
            return;
        case LV_DRAW_TASK_TYPE_BOX_SHADOW:
            draw_shadow(t, t->draw_dsc, &t->area);
            return;
        case LV_DRAW_TASK_TYPE_LABEL: {
                const lv_draw_label_dsc_t * dsc = t->draw_dsc;
                if(dsc->opa <= LV_OPA_MIN) return;
                lv_draw_label_iterate_characters(t, dsc, &t->area, letter_cb);
                return;
            }
        case LV_DRAW_TASK_TYPE_IMAGE:
            draw_image(t, t->draw_dsc, &t->area);
            return;
        case LV_DRAW_TASK_TYPE_LAYER:
            draw_layer(t, t->draw_dsc, &t->area);
            return;
        case LV_DRAW_TASK_TYPE_LETTER:
            slow_task();
            lv_draw_sw_letter(t, t->draw_dsc, &t->area);
            break;
        case LV_DRAW_TASK_TYPE_LINE:
            lv_draw_line_iterate(t, t->draw_dsc, draw_line);
            return;
        case LV_DRAW_TASK_TYPE_ARC:
            draw_arc(t, t->draw_dsc, &t->area);
            return;
        case LV_DRAW_TASK_TYPE_TRIANGLE:
            slow_task();
            lv_draw_sw_triangle(t, t->draw_dsc);
            break;
        case LV_DRAW_TASK_TYPE_MASK_RECTANGLE:
            break; /*changes the transparency of a layer: the screen has none*/
        default:
            LV_LOG_WARN("PicoGPU: draw task type %d is only supported inside of layers", t->type);
            break;
    }
    pg_blend_flush();
}

static int32_t dispatch_cb(lv_draw_unit_t * unit, lv_layer_t * layer)
{
    LV_UNUSED(unit);
    if(!is_ours(layer)) {
        return pg_layer_is_ours(layer) ? pg_layer_dispatch(layer) : LV_DRAW_UNIT_IDLE;
    }
    int32_t taken = 0;
    lv_draw_task_t * t;
    while((t = lv_draw_get_next_available_task(layer, NULL, UNIT_ID)) != NULL) {
        pg_list_begin(&layer->buf_area);
        t->state = LV_DRAW_TASK_STATE_IN_PROGRESS;
        pg_execute(t);
        t->state = LV_DRAW_TASK_STATE_FINISHED;
        taken++;
    }
    if(taken == 0) {
        pg_layer_watch();
        return LV_DRAW_UNIT_IDLE;
    }
    lv_draw_dispatch_request();
    return taken;
}
