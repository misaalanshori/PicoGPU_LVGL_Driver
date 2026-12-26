/**
 * @file lv_picogpu_draw.c
 * The draw unit: turns LVGL's draw tasks into GPU commands.
 *
 *   rectangles          filled by the GPU, with opacity if needed
 *   text                each letter is uploaded once, then drawn by reference
 *   rounded rectangles, LVGL renders the smallest example of the shape once; its
 *   borders, shadows    corners stay in VRAM, the straight parts are rectangles
 *   images, layers      uploaded when their pixels change; the GPU scales,
 *                       rotates and blends them
 *   everything else     see lv_picogpu_blend.c
 */
#include "lv_picogpu_private.h"
#include <stdlib.h>
#include <string.h>

#define UNIT_ID 40

static int32_t evaluate_cb(lv_draw_unit_t * unit, lv_draw_task_t * t);
static int32_t dispatch_cb(lv_draw_unit_t * unit, lv_layer_t * layer);

void pg_draw_init(void)
{
    static bool created;
    if(created) return;
    created = true;
    lv_draw_unit_t * u = lv_draw_create_unit(sizeof(lv_draw_unit_t));
    u->name = "PicoGPU";
    u->evaluate_cb = evaluate_cb;
    u->dispatch_cb = dispatch_cb;
}

/*=====================
 * The surface
 *====================*/

/*The chunk of the screen that `layer` is drawing becomes the GPU's target*/
static void use_surface(const lv_layer_t * layer)
{
    if(pg.target_set) return;
    pg.chunk = layer->buf_area;
    gpu_set_render_target(pg.surface, (uint16_t)lv_area_get_width(&pg.chunk), (uint16_t)lv_area_get_height(&pg.chunk),
                          GPU_PIXEL_FORMAT_RGB565);
    pg.target_set = true;
    pg.clipped = false;
    pg.stats.areas++;
}

void pg_clip(const lv_area_t * clip)
{
    const bool needed = !lv_area_is_in(&pg.chunk, clip, 0);
    if(pg.clipped && needed && lv_area_is_equal(&pg.clip, clip)) return;
    if(pg.clipped) gpu_pop_clip_rect();
    if(needed) {
        gpu_push_clip_rect((int16_t)(clip->x1 - pg.chunk.x1), (int16_t)(clip->y1 - pg.chunk.y1),
                           (int16_t)lv_area_get_width(clip), (int16_t)lv_area_get_height(clip));
        pg.clip = *clip;
    }
    pg.clipped = needed;
}

void pg_rect(const lv_area_t * area, const lv_area_t * clip, uint16_t color, uint8_t opa)
{
    lv_area_t a;
    if(opa <= LV_OPA_MIN || !lv_area_intersect(&a, area, clip) || !lv_area_intersect(&a, &a, &pg.chunk)) return;
    if(pg.clipped && !lv_area_is_in(&a, &pg.clip, 0)) pg_clip(&pg.chunk);
    const int32_t x = a.x1 - pg.chunk.x1, y = a.y1 - pg.chunk.y1, w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    if(opa == 255) gpu_rect_filled((int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h, color);
    else gpu_blend_rect((int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h, color, opa);
}

void pg_image(gpu_image_t * img, const lv_area_t * area, const lv_area_t * clip)
{
    lv_area_t seen;
    if(!lv_area_intersect(&seen, area, clip) || !lv_area_intersect(&seen, &seen, &pg.chunk)) return;
    /*The surface's edges cut off by themselves, other ones need a clip rectangle*/
    lv_area_t in_chunk;
    lv_area_intersect(&in_chunk, area, &pg.chunk);
    if(!lv_area_is_in(&in_chunk, clip, 0)) pg_clip(clip);
    else if(pg.clipped && !lv_area_is_in(&in_chunk, &pg.clip, 0)) pg_clip(&pg.chunk);
    img->x = (int16_t)(area->x1 - pg.chunk.x1);
    img->y = (int16_t)(area->y1 - pg.chunk.y1);
    gpu_draw_image(img);
}

/*=====================
 * Letters
 *====================*/
static struct {
    gpu_glyph_t glyph[24];
    uint16_t count;
    uint16_t color;
    uint8_t opa, format;
} text;

void pg_flush_glyphs(void)
{
    if(text.count == 0) return;
    gpu_draw_glyphs(text.color, text.opa, text.format, text.glyph, text.count);
    text.count = 0;
}

/*Alpha values in 16 steps, two to a byte*/
static void pack_a4(uint8_t * out, const uint8_t * in, int32_t w, int32_t h, uint32_t stride)
{
    for(int32_t y = 0; y < h; y++, in += stride) {
        for(int32_t x = 0; x < w; x += 2) *out++ = (uint8_t)((in[x] & 0xF0) | (x + 1 < w ? in[x + 1] >> 4 : 0));
    }
}

/*Where the letter is in VRAM, after an upload if necessary*/
static uint32_t find_glyph(lv_draw_glyph_dsc_t * dsc, uint8_t * format)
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
    uint32_t at = pg_vram_find(key, NULL);
    if(at != PG_NO_VRAM) return at;

    const lv_draw_buf_t * bitmap = lv_font_get_glyph_bitmap(g, dsc->_draw_buf);
    if(bitmap == NULL) {
        LV_LOG_WARN("PicoGPU: couldn't get the bitmap of a letter");
        return PG_NO_VRAM;
    }
    const int32_t w = g->box_w, h = g->box_h;
    const uint32_t row = a4 ? (uint32_t)(w + 1) / 2u : (uint32_t)w, size = row * (uint32_t)h;
    uint8_t * packed = malloc(size);
    if(packed == NULL) return PG_NO_VRAM;
    if(a4) pack_a4(packed, bitmap->data, w, h, bitmap->header.stride);
    else for(int32_t y = 0; y < h; y++) memcpy(packed + y * w, bitmap->data + (uint32_t)y * bitmap->header.stride, (size_t)w);
    at = pg_vram_add(key, size, NULL);
    if(at != PG_NO_VRAM) pg_vram_upload(at, packed, size);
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
                pg_flush_glyphs();
                lv_draw_sw_border(t, &border, dsc->bg_coords);
            }
#endif
        }
        else if(bitmap && dsc->rotation % 3600 == 0 && dsc->g->box_w <= 255 && dsc->g->box_h <= 255) {
            lv_area_t seen;
            uint8_t format;
            uint32_t at = PG_NO_VRAM;
            if(lv_area_intersect(&seen, dsc->letter_coords, &t->clip_area)) at = find_glyph(dsc, &format);
            if(at != PG_NO_VRAM) {
                const uint16_t color = pg_color(dsc->color);
                const uint8_t opa = pg_opa(dsc->opa);
                if(text.count == 24 || (text.count && (text.color != color || text.opa != opa || text.format != format))) pg_flush_glyphs();
                if(text.count == 0) pg_clip(&t->clip_area);
                text.color = color;
                text.opa = opa;
                text.format = format;
                text.glyph[text.count++] = (gpu_glyph_t) {
                    (int16_t)(dsc->letter_coords->x1 - pg.chunk.x1), (int16_t)(dsc->letter_coords->y1 - pg.chunk.y1),
                    (uint8_t)dsc->g->box_w, (uint8_t)dsc->g->box_h, at
                };
            }
        }
        else if(bitmap || dsc->format == LV_FONT_GLYPH_FORMAT_IMAGE) {
            /*Rotated letters, and letters that are pictures*/
            pg_flush_glyphs();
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
        pg_flush_glyphs();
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
static uint32_t make_stencil(uint64_t key, lv_draw_task_t * t, pg_render_cb_t render, const void * dsc, int32_t corner,
                             int32_t ext, stencil_t ** out)
{
    const int32_t size = 2 * corner + 1;
    stencil_t * s = calloc(1, sizeof(stencil_t));
    uint8_t * buf = malloc((size_t)(size * size));
    if(s == NULL || buf == NULL || corner > 127) {
        free(s);
        free(buf);
        return PG_NO_VRAM;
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

    /*pg_vram_add() frees `s` if there is no room*/
    const uint32_t at = pg_vram_add(key, (uint32_t)(size * size), s);
    if(at != PG_NO_VRAM) {
        pg_vram_upload(at, buf, (uint32_t)(size * size));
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
    void * note = NULL;
    uint32_t at = pg_vram_find(key, &note);
    if(at != PG_NO_VRAM) s = note;
    else at = make_stencil(key, t, render, dsc, corner, ext, &s);
    if(at == PG_NO_VRAM) return false;
    draw_stencil(at, s, &area, &t->clip_area, pg_color(color), pg_opa(opa));
    return true;
}

static int32_t real_radius(int32_t radius, const lv_area_t * a)
{
    return LV_MIN(radius, LV_MIN(lv_area_get_width(a), lv_area_get_height(a)) >> 1);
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
        if(shape(t, render_fill, &one, id, 3, r, 0, coords, dsc->color, LV_OPA_COVER)) return;
    }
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

/*=====================
 * Images
 *====================*/

/*Images whose pixels are in VRAM. The application may change them at any time,
 *so every refresh compares them with checksums of what has been uploaded.*/
#define IMAGES 8
static struct image {
    uint64_t key;        /*0: unused*/
    uint32_t refresh_id; /*when it was compared last*/
    uint32_t * sums;     /*one per row*/
} images[IMAGES];
static uint32_t next_image;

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

static void upload_rows(uint32_t at, const lv_draw_buf_t * src, uint32_t row_bytes, bool plain, uint8_t format, const uint8_t * changed)
{
    const uint32_t w = src->header.w, h = src->header.h, stride = src->header.stride;
    const uint32_t color_bytes = format == GPU_IMAGE_A8 ? w : w * 2;
    const uint8_t * data = src->data, * alpha = data + stride * h; /*of RGB565A8*/
    uint8_t * line = NULL;
    if(!plain && (line = malloc(row_bytes)) == NULL) return;
    for(uint32_t y = 0; y < h; y++) {
        if(changed && !changed[y]) continue;
        if(plain) {
            /*Neighbouring rows without gaps in one go*/
            uint32_t n = 1;
            while(stride == color_bytes && y + n < h && (!changed || changed[y + n])) n++;
            pg_vram_upload(at + y * color_bytes, data + y * stride, n * color_bytes);
            if(format == GPU_IMAGE_RGB565A8) {
                for(uint32_t k = y; k < y + n; k++) pg_vram_upload(at + h * color_bytes + k * w, alpha + k * (stride / 2), w);
            }
            y += n - 1;
        }
        else {
            const bool transparent = format == GPU_IMAGE_RGB565A8;
            pg_convert(src->header.cf, data + y * stride, (int32_t)w, (uint16_t *)(void *)line, transparent ? line + color_bytes : NULL);
            pg_vram_upload(at + y * color_bytes, line, color_bytes);
            if(transparent) pg_vram_upload(at + h * color_bytes + y * w, line + color_bytes, w);
        }
    }
    free(line);
}

/*Bring the pixels to VRAM. `keep`: they may be needed again.*/
static uint32_t find_image(const lv_draw_buf_t * src, uint32_t row_bytes, bool plain, uint8_t format, bool keep)
{
    const uint32_t h = src->header.h;
    if(!keep) {
        const uint32_t at = pg_vram_add(0, row_bytes * h, NULL);
        if(at != PG_NO_VRAM) upload_rows(at, src, row_bytes, plain, format, NULL);
        return at;
    }

    struct {
        const void * data;
        uint32_t w, h, stride, cf;
    } id;
    memset(&id, 0, sizeof(id));
    id.data = src->data;
    id.w = src->header.w;
    id.h = h;
    id.stride = src->header.stride;
    id.cf = src->header.cf;
    const uint64_t key = pg_hash(PG_HASH_START, &id, sizeof(id));

    struct image * m = NULL;
    for(uint32_t i = 0; i < IMAGES; i++) if(images[i].key == key) m = &images[i];
    uint32_t at = pg_vram_find(key, NULL);
    if(at != PG_NO_VRAM && m && m->refresh_id == pg.refresh_id) return at;

    uint32_t * sums = malloc(h * sizeof(uint32_t));
    uint8_t * changed = malloc(h);
    if(sums == NULL || changed == NULL) {
        free(sums);
        free(changed);
        return PG_NO_VRAM;
    }
    const uint32_t bytes = id.w * lv_color_format_get_size(src->header.cf == LV_COLOR_FORMAT_RGB565A8 ? LV_COLOR_FORMAT_RGB565 : src->header.cf);
    for(uint32_t y = 0; y < h; y++) {
        sums[y] = row_sum(src->data + y * id.stride, bytes);
        if(src->header.cf == LV_COLOR_FORMAT_RGB565A8) sums[y] ^= row_sum(src->data + h * id.stride + y * (id.stride / 2), id.w) * 31u;
        changed[y] = at == PG_NO_VRAM || m == NULL || m->sums[y] != sums[y];
    }
    if(at == PG_NO_VRAM) at = pg_vram_add(key, row_bytes * h, NULL);
    if(at != PG_NO_VRAM) {
        upload_rows(at, src, row_bytes, plain, format, changed);
        if(m == NULL) m = &images[next_image++ % IMAGES];
        free(m->sums);
        *m = (struct image) { .key = key, .refresh_id = pg.refresh_id, .sums = sums };
        sums = NULL;
    }
    free(sums);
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

/*Returns false if the GPU cannot do it*/
static bool draw_pixels(lv_draw_task_t * t, const lv_draw_image_dsc_t * dsc, const lv_draw_buf_t * src, const lv_area_t * coords, const lv_area_t * seen, bool keep)
{
    uint8_t format;
    bool plain;
    const uint32_t row_px = rows_of(src->header.cf, &format, &plain);
    if(row_px == 0 || src->header.w == 0 || src->header.h == 0) return false;
    if(plain && format == GPU_IMAGE_RGB565A8 && src->header.stride % 2) return false;
    const uint32_t at = find_image(src, row_px * src->header.w, plain, format, keep);
    if(at == PG_NO_VRAM) return false;

    gpu_image_t img = {
        .offset = at, .src_w = (uint16_t)src->header.w, .src_h = (uint16_t)src->header.h, .format = format,
        .opacity = pg_opa(dsc->opa), .color = pg_color(dsc->recolor),
    };
    if(dsc->rotation == 0 && dsc->scale_x == LV_SCALE_NONE && dsc->scale_y == LV_SCALE_NONE) {
        lv_area_t area = { coords->x1, coords->y1, coords->x1 + (int32_t)src->header.w - 1, coords->y1 + (int32_t)src->header.h - 1 };
        img.w = img.src_w;
        img.h = img.src_h;
        pg_image(&img, &area, seen);
    }
    else {
        draw_transformed(&img, dsc, coords, seen);
    }
    LV_UNUSED(t);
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
    if(src == NULL || special_image(dsc, src->header.cf) || !draw_pixels(t, dsc, src, coords, &a, whole)) {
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
    uint32_t at = pg_vram_find(key, NULL);
    if(at == PG_NO_VRAM) {
        uint8_t * line = malloc(row);
        if(line) at = pg_vram_add(key, row * h, NULL);
        for(uint32_t y = 0; y < h && at != PG_NO_VRAM; y++) {
            memset(line, 0, row);
            for(uint32_t x = 0; x < w; x++) {
                if(bits[y * stride + x / 8] >> (7 - x % 8) & 1) line[x / 2] |= x % 2 ? 0x0F : 0xF0;
            }
            pg_vram_upload(at + y * row, line, row);
        }
        free(line);
        if(at == PG_NO_VRAM) return false;
    }
    const uint8_t opa = pg_opa(dsc->opa);
    if(color[0].alpha) {
        /*Where the other color comes on top this must not shine through*/
        if(pg_mix(color[1].alpha, opa) != 255) return false;
        pg_rect(&seen, &seen, lv_color_to_u16(lv_color_make(color[0].red, color[0].green, color[0].blue)), pg_mix(color[0].alpha, opa));
    }
    if(color[1].alpha) {
        gpu_image_t img = {
            .w = (uint16_t)w, .h = (uint16_t)h, .offset = at, .src_w = (uint16_t)w, .src_h = (uint16_t)h, .stride = (uint16_t)row,
            .format = GPU_IMAGE_A4, .opacity = pg_mix(color[1].alpha, opa), .color = lv_color_to_u16(lv_color_make(color[1].red, color[1].green, color[1].blue)),
        };
        const lv_area_t area = { coords->x1, coords->y1, coords->x1 + (int32_t)w - 1, coords->y1 + (int32_t)h - 1 };
        pg_image(&img, &area, &seen);
    }
    return true;
}

static void draw_image(lv_draw_task_t * t, const lv_draw_image_dsc_t * dsc, const lv_area_t * coords)
{
    if(dsc->opa <= LV_OPA_MIN) return;
    image_failed = special_image(dsc, (lv_color_format_t)dsc->header.cf);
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

static void draw_layer(lv_draw_task_t * t, const lv_draw_image_dsc_t * dsc, const lv_area_t * coords)
{
    const lv_layer_t * layer = dsc->src;
    if(layer->draw_buf == NULL || dsc->opa <= LV_OPA_MIN) return;
    if(!special_image(dsc, (lv_color_format_t)layer->draw_buf->header.cf)) {
        lv_area_t a = *coords;
        if(dsc->rotation || dsc->scale_x != LV_SCALE_NONE || dsc->scale_y != LV_SCALE_NONE) {
            lv_image_buf_get_transformed_area(&a, lv_area_get_width(coords), lv_area_get_height(coords), dsc->rotation,
                                              (uint16_t)dsc->scale_x, (uint16_t)dsc->scale_y, &dsc->pivot);
            lv_area_move(&a, coords->x1, coords->y1);
        }
        if(!lv_area_intersect(&a, &a, &t->clip_area)) return;
        if(draw_pixels(t, dsc, layer->draw_buf, coords, &a, false)) return;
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

/*Only what goes directly to the screen. Layers, which hold transparent or
 *transformed widgets, are rendered in the host's memory and drawn as an image.*/
static bool is_ours(const lv_layer_t * layer)
{
    return pg.disp && layer->color_format == PG_COLOR_FORMAT && layer == pg.disp->layer_head;
}

static int32_t evaluate_cb(lv_draw_unit_t * unit, lv_draw_task_t * t)
{
    LV_UNUSED(unit);
    if(is_ours(t->target_layer)) {
        t->preference_score = 0;
        t->preferred_draw_unit_id = UNIT_ID;
    }
    return 0;
}

static void execute(lv_draw_task_t * t)
{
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
                pg_flush_glyphs();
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
            slow_task();
            lv_draw_line_iterate(t, t->draw_dsc, lv_draw_sw_line);
            break;
        case LV_DRAW_TASK_TYPE_ARC:
            slow_task();
            lv_draw_sw_arc(t, t->draw_dsc, &t->area);
            break;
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
    if(!is_ours(layer)) return LV_DRAW_UNIT_IDLE;
    int32_t taken = 0;
    lv_draw_task_t * t;
    lv_picogpu_lock();
    while((t = lv_draw_get_next_available_task(layer, NULL, UNIT_ID)) != NULL) {
        use_surface(layer);
        t->state = LV_DRAW_TASK_STATE_IN_PROGRESS;
        execute(t);
        t->state = LV_DRAW_TASK_STATE_FINISHED;
        taken++;
    }
    lv_picogpu_unlock();
    if(taken == 0) return LV_DRAW_UNIT_IDLE;
    lv_draw_dispatch_request();
    return taken;
}
