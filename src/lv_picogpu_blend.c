/**
 * @file lv_picogpu_blend.c
 * Everything that has no fast way of its own.
 *
 * LVGL's software renderer works out the shape of whatever it draws and leaves
 * the last step, blending pixels into the buffer, to a handler that depends on
 * the color format. Here that handler sends the pixels to the GPU, which blends
 * them with the same formulas. So arcs, lines, gradients and all the rest look
 * exactly like without a GPU; they only cost more SPI traffic than the shapes
 * that lv_picogpu_draw.c knows.
 */
#include "lv_picogpu_private.h"
#include <string.h>

static void blend_handler(lv_draw_task_t * t, const lv_draw_sw_blend_dsc_t * dsc);

/*Pieces of rows that wait to be drawn together*/
static struct {
    uint8_t data[2048];      /*alpha values*/
    uint32_t used;
    pg_piece_t piece[PG_PIECES];
    uint32_t count;
    int32_t y1, y2;          /*the rows they are in*/
    uint16_t color;
    uint8_t opa;
} w;

/*Set while a shape is rendered into a buffer of alpha values*/
static struct {
    uint8_t * buf;
    lv_area_t area;
} cap;

void pg_blend_init(void)
{
    lv_draw_sw_custom_blend_handler_t h = { .dest_cf = PG_COLOR_FORMAT, .handler = blend_handler };
    lv_draw_sw_register_blend_handler(&h);
    w.count = w.used = 0;
}

/*-----------------
 * Shapes
 *----------------*/
void pg_blend_flush(void)
{
    if(w.count == 0) return;
    const uint32_t count = w.count;
    w.count = 0;
    const uint16_t at = pg_vram_add(0, w.used, NULL);
    if(at != PG_NO_ENTRY) {
        pg_vram_upload(pg_vram_offset(at), w.data, w.used);
        pg_pieces(w.piece, count, at, w.color, w.opa);
    }
    w.used = 0;
}

/*`len` alpha values at (x, y) of the screen*/
static void piece(int32_t x, int32_t y, const uint8_t * mask, int32_t len, uint16_t color, uint8_t opa)
{
    if(w.count > 0 && (w.color != color || w.opa != opa)) pg_blend_flush();
    w.color = color;
    w.opa = opa;
    while(len > 0) {
        const int32_t n = LV_MIN(len, 255);
        if(w.count == PG_PIECES || w.used + (uint32_t)n > sizeof(w.data)) pg_blend_flush();
        if(w.count == 0) w.y1 = w.y2 = y;
        w.y1 = LV_MIN(w.y1, y);
        w.y2 = LV_MAX(w.y2, y);
        memcpy(w.data + w.used, mask, (size_t)n);
        w.piece[w.count++] = (pg_piece_t) { (int16_t)x, (int16_t)y, (uint16_t)w.used, (uint8_t)n };
        w.used += (uint32_t)n;
        x += n;
        mask += n;
        len -= n;
    }
}

/*A rectangle has to wait for pieces that lie below it*/
static void solid(const lv_area_t * a, const lv_area_t * clip, uint16_t color, uint8_t opa)
{
    if(w.count > 0 && a->y2 >= w.y1 && a->y1 <= w.y2) {
        for(uint32_t i = 0; i < w.count; i++) {
            const pg_piece_t * p = &w.piece[i];
            if(p->y >= a->y1 && p->y <= a->y2 && p->x <= a->x2 && p->x + p->len > a->x1) {
                pg_blend_flush();
                break;
            }
        }
    }
    pg_rect(a, clip, color, opa);
}

#define LONG_RUN 12 /*pixels of full opacity that are worth a command of their own*/

static void shape_row(int32_t x, int32_t y, const uint8_t * m, int32_t len, const lv_area_t * clip, uint16_t color, uint8_t opa)
{
    while(len > 0 && m[len - 1] == 0) len--;
    while(len > 0) {
        if(*m == 0) {
            m++;
            x++;
            len--;
            continue;
        }
        /*Up to the next gap or long run*/
        int32_t n = 0, run = 0;
        while(n < len && m[n] != 0) {
            run = m[n] == 255 ? run + 1 : 0;
            n++;
            if(run == LONG_RUN) break;
        }
        if(run == LONG_RUN) n -= run;
        if(n > 0) piece(x, y, m, n, color, opa);
        if(run == LONG_RUN) {
            int32_t end = n + run;
            while(end < len && m[end] == 255) end++;
            const lv_area_t a = { x + n, y, x + end - 1, y };
            solid(&a, clip, color, opa);
            n = end;
        }
        m += n;
        x += n;
        len -= n;
    }
}

/*-----------------
 * Images
 *----------------*/
static inline uint16_t rgb565(uint32_t r, uint32_t g, uint32_t b)
{
    return (uint16_t)((r & 0xF8u) << 8 | (g & 0xFCu) << 3 | b >> 3);
}

bool pg_convert(lv_color_format_t cf, const uint8_t * src, int32_t n, uint16_t * color, uint8_t * alpha)
{
    int32_t i;
    if(alpha && cf != LV_COLOR_FORMAT_ARGB8888 && cf != LV_COLOR_FORMAT_AL88) memset(alpha, 255, (size_t)n);
    switch(cf) {
        case LV_COLOR_FORMAT_RGB565:
            memcpy(color, src, (size_t)n * 2);
            return true;
        case LV_COLOR_FORMAT_RGB565_SWAPPED:
            for(i = 0; i < n; i++) color[i] = (uint16_t)(src[2 * i] << 8 | src[2 * i + 1]);
            return true;
        case LV_COLOR_FORMAT_RGB888:
            for(i = 0; i < n; i++, src += 3) color[i] = rgb565(src[2], src[1], src[0]);
            return true;
        case LV_COLOR_FORMAT_ARGB8888:
        case LV_COLOR_FORMAT_XRGB8888:
            /*LVGL aligns them, so that a pixel can be read at once*/
            if(((uintptr_t)src & 3u) == 0) {
                const uint32_t * p = (const uint32_t *)(const void *)src;
                for(i = 0; i < n; i++) {
                    const uint32_t c = p[i];
                    color[i] = (uint16_t)((c >> 8 & 0xF800u) | (c >> 5 & 0x07E0u) | (c >> 3 & 0x001Fu));
                    if(alpha && cf == LV_COLOR_FORMAT_ARGB8888) alpha[i] = (uint8_t)(c >> 24);
                }
                return true;
            }
            for(i = 0; i < n; i++, src += 4) {
                color[i] = rgb565(src[2], src[1], src[0]);
                if(alpha && cf == LV_COLOR_FORMAT_ARGB8888) alpha[i] = src[3];
            }
            return true;
        case LV_COLOR_FORMAT_L8:
            for(i = 0; i < n; i++) color[i] = rgb565(src[i], src[i], src[i]);
            return true;
        case LV_COLOR_FORMAT_AL88:
            for(i = 0; i < n; i++, src += 2) {
                color[i] = rgb565(src[0], src[0], src[0]);
                if(alpha) alpha[i] = src[1];
            }
            return true;
        default:
            return false;
    }
}

/*Pixels computed by LVGL, with an optional mask: send as many rows at a time as
 *fit into a batch*/
static void pixels(const lv_area_t * a, const lv_draw_sw_blend_dsc_t * dsc, const uint8_t * mask, int32_t mask_stride)
{
    static uint16_t color[4096 / 3]; /*one row, or several short ones*/
    static uint8_t alpha[4096 / 3];
    const int32_t total_w = lv_area_get_width(a);
    if(total_w > (int32_t)(sizeof(alpha))) {
        for(int32_t x = a->x1; x <= a->x2; x += (int32_t)sizeof(alpha)) {
            const lv_area_t sub = { x, a->y1, LV_MIN(x + (int32_t)sizeof(alpha) - 1, a->x2), a->y2 };
            pixels(&sub, dsc, mask ? mask + (x - a->x1) : NULL, mask_stride);
        }
        return;
    }
    const int32_t width = total_w;
    const uint32_t src_px = lv_color_format_get_bpp(dsc->src_color_format) / 8u;
    const uint8_t * src = (const uint8_t *)dsc->src_buf + (a->y1 - dsc->src_area->y1) * (int32_t)dsc->src_stride +
                          (a->x1 - dsc->src_area->x1) * (int32_t)src_px;
    const bool transparent = mask != NULL || lv_color_format_has_alpha(dsc->src_color_format);
    const int32_t rows = LV_MAX(1, (int32_t)sizeof(alpha) / width);

    pg_blend_flush();
    for(int32_t y = a->y1; y <= a->y2;) {
        const int32_t h = LV_MIN(rows, a->y2 - y + 1);
        for(int32_t r = 0; r < h; r++, src += dsc->src_stride) {
            uint8_t * const row_alpha = alpha + r * width;
            if(!pg_convert(dsc->src_color_format, src, width, color + r * width, transparent ? row_alpha : NULL)) return;
            if(mask) {
                for(int32_t x = 0; x < width; x++) row_alpha[x] = pg_mix(row_alpha[x], mask[x]);
                mask += mask_stride;
            }
        }
        const uint32_t px = (uint32_t)(width * h);
        const uint16_t entry = pg_vram_add(0, transparent ? px * 3 : px * 2, NULL);
        if(entry == PG_NO_ENTRY) return;
        const uint32_t at = pg_vram_offset(entry);
        pg_vram_upload(at, (const uint8_t *)color, px * 2);
        if(transparent) pg_vram_upload(at + px * 2, alpha, px);
        const gpu_image_t img = {
            .w = (uint16_t)width, .h = (uint16_t)h, .offset = at, .src_w = (uint16_t)width, .src_h = (uint16_t)h,
            .format = transparent ? GPU_IMAGE_RGB565A8 : GPU_IMAGE_RGB565, .opacity = pg_opa(dsc->opa),
        };
        const lv_area_t part = { a->x1, y, a->x2, y + h - 1 };
        pg_image(&img, &part, &part);
        y += h;
    }
}

/*-----------------
 * The handler
 *----------------*/
static void capture(const lv_area_t * a, const uint8_t * mask, int32_t mask_stride, uint8_t opa)
{
    const int32_t stride = lv_area_get_width(&cap.area), width = lv_area_get_width(a);
    uint8_t * out = cap.buf + (a->y1 - cap.area.y1) * stride + (a->x1 - cap.area.x1);
    for(int32_t y = a->y1; y <= a->y2; y++, out += stride) {
        if(mask == NULL) memset(out, opa, (size_t)width);
        else {
            for(int32_t x = 0; x < width; x++) out[x] = pg_mix(mask[x], opa);
            mask += mask_stride;
        }
    }
}

static void blend_handler(lv_draw_task_t * t, const lv_draw_sw_blend_dsc_t * dsc)
{
    lv_area_t a;
    if(!lv_area_intersect(&a, dsc->blend_area, &t->clip_area)) return;
    if(cap.buf == NULL && pg.mode == PG_DIRECT && !lv_area_intersect(&a, &a, &pg.band)) return;
    if(dsc->src_buf && !lv_area_intersect(&a, &a, dsc->src_area)) return;
    if(dsc->blend_mode != LV_BLEND_MODE_NORMAL) LV_LOG_WARN("PicoGPU: this blend mode is drawn as a normal one");

    const uint8_t * mask = dsc->mask_res == LV_DRAW_SW_MASK_RES_FULL_COVER ? NULL : dsc->mask_buf;
    int32_t mask_stride = 0;
    if(mask) {
        if(dsc->src_buf && !lv_area_intersect(&a, &a, dsc->mask_area)) return;
        mask_stride = dsc->mask_stride ? dsc->mask_stride : lv_area_get_width(dsc->mask_area);
        mask += mask_stride * (a.y1 - dsc->mask_area->y1) + (a.x1 - dsc->mask_area->x1);
    }

    const uint8_t opa = pg_opa(dsc->opa);
    if(cap.buf) {
        if(lv_area_intersect(&a, &a, &cap.area)) capture(&a, mask, mask_stride, opa);
    }
    else if(dsc->src_buf) {
        pixels(&a, dsc, mask, mask_stride);
    }
    else if(mask == NULL) {
        solid(&a, &t->clip_area, pg_color(dsc->color), opa);
    }
    else {
        for(int32_t y = a.y1; y <= a.y2; y++, mask += mask_stride) {
            shape_row(a.x1, y, mask, lv_area_get_width(&a), &t->clip_area, pg_color(dsc->color), opa);
        }
    }
}

void pg_capture(lv_draw_task_t * task, pg_render_cb_t render, const void * dsc, const lv_area_t * coords,
                const lv_area_t * area, uint8_t * buf)
{
    /*The same task, but on a layer of its own that is not cut off anywhere*/
    lv_draw_buf_t no_buf = { .header.cf = PG_COLOR_FORMAT };
    lv_layer_t layer = *task->target_layer;
    layer.draw_buf = &no_buf;
    layer.buf_area = *area;
    lv_draw_task_t t = *task;
    t.target_layer = &layer;
    t.clip_area = *area;

    memset(buf, 0, lv_area_get_size(area));
    cap.buf = buf;
    cap.area = *area;
    render(&t, dsc, coords);
    cap.buf = NULL;
}
