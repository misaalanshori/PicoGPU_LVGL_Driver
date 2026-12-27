/**
 * @file lv_picogpu_list.c
 * What LVGL draws, as a list of commands.
 *
 * The GPU has memory for a few dozen rows off-screen. If LVGL drew only as much at a
 * time, it would go through all widgets, styles and texts again for each of these bands.
 * That takes far longer than the drawing. So LVGL draws everything in one pass; the
 * commands are kept here, and then played for one band after the other.
 *
 * Often several small places change at once. LVGL draws the whole area around them in one
 * pass if that is less work, and only the bands of these places are played.
 *
 * If there is no room for all commands or for what they need in VRAM, the first band
 * is drawn with those that there are, and the rest of the pass goes directly to the GPU,
 * as far as it lies in that band. LVGL then has to draw the other bands again, in
 * smaller areas (see draw_rest() in lv_picogpu.c).
 */
#include "lv_picogpu_private.h"
#include <stdlib.h>
#include <string.h>

enum { RECT, IMAGE, LETTERS, PIECES, PUSH, POP };

/*Each command begins with this. All coordinates are those of the screen.*/
typedef struct {
    uint8_t type, words;     /*size of the command in words of 32 bits*/
    int16_t y1, y2;          /*rows that it touches*/
    uint16_t color;
    uint8_t opa, format;
    int16_t x1, x2;          /*columns; for letters and pieces only the clip rectangle's*/
} head_t;

typedef struct {
    head_t h;
    int16_t x, y;
    uint16_t w, h_, src_w, src_h, stride;
    uint8_t flags, cut;      /*cut: something of the image lies outside of the rows and columns above*/
    uint32_t offset;
    gpu_transform_t transform; /*only with TRANSFORMED in the flags*/
} image_t;
#define TRANSFORMED 0x80u

typedef struct {
    head_t h;
    int16_t clip_y1, clip_y2;
    uint16_t count, cut;
    pg_letter_t letter[PG_LETTERS];
} letters_t;

typedef struct {
    head_t h;
    uint16_t count, entry;
    pg_piece_t piece[PG_PIECES];
} pieces_t;

typedef struct {
    head_t h;
    uint32_t end;            /*where the list goes on after the matching POP; 0: not known yet*/
} push_t;

typedef struct {
    head_t h;
    uint16_t entry, corner;  /*alpha values of a round corner, or PG_NO_ENTRY*/
    int16_t mx1, my1, mx2, my2; /*the rounded rectangle*/
} pop_t;

#define LEVELS 4u
#define FIRST_SIZE 4096u
static struct {
    uint32_t * data;
    uint32_t used, size, limit; /*words*/
    uint32_t open[LEVELS], depth, most; /*PUSH without POP; how many, and at most in this pass*/
    uint32_t most_before;    /*in the pass before*/
} list;

/*The surface is divided into as many parts as there are layers in each other. Each one
 *holds the visible part of its layer.*/
static struct {
    uint32_t offset;
    lv_area_t band;
} level[LEVELS];
static uint32_t top, levels, level_size;
static letters_t text;       /*waiting for more of the same color, see pg_letter()*/
static const lv_area_t nowhere = { INT16_MAX, INT16_MAX, INT16_MIN, INT16_MIN };

/*=====================
 * To the GPU
 *====================*/
static bool clipped;      /*a clip rectangle is set on the GPU...*/
static lv_area_t clip_now; /*...this one*/

static void set_clip(const lv_area_t * clip)
{
    if(clipped && clip && lv_area_is_equal(&clip_now, clip)) return;
    if(clipped) gpu_pop_clip_rect();
    clipped = clip != NULL;
    if(clip == NULL) return;
    gpu_push_clip_rect((int16_t)(clip->x1 - pg.band.x1), (int16_t)(clip->y1 - pg.band.y1),
                       (int16_t)lv_area_get_width(clip), (int16_t)lv_area_get_height(clip));
    clip_now = *clip;
}

/*`a` has to be drawn completely, or is cut to size by the GPU*/
static void need(const lv_area_t * a, bool cut)
{
    if(cut) set_clip(a);
    else if(clipped && !lv_area_is_in(a, &clip_now, 0)) set_clip(NULL);
}

static bool visible(const head_t * h, lv_area_t * a)
{
    *a = (lv_area_t) { h->x1, h->y1, h->x2, h->y2 };
    return lv_area_intersect(a, a, &pg.band);
}

static void play_rect(const head_t * h)
{
    lv_area_t a;
    if(!visible(h, &a)) return;
    need(&a, false);
    const int32_t x = a.x1 - pg.band.x1, y = a.y1 - pg.band.y1, w = lv_area_get_width(&a), height = lv_area_get_height(&a);
    if(h->opa == 255) gpu_rect_filled((int16_t)x, (int16_t)y, (int16_t)w, (int16_t)height, h->color);
    else gpu_blend_rect((int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)height, h->color, h->opa);
}

static void play_image(const image_t * m)
{
    lv_area_t a;
    if(!visible(&m->h, &a)) return;
    gpu_image_t img = {
        .x = m->x, .y = m->y, .w = m->w, .h = m->h_, .offset = m->offset, .src_w = m->src_w, .src_h = m->src_h, .stride = m->stride,
        .format = m->h.format, .flags = m->flags & (uint8_t)~TRANSFORMED, .opacity = m->h.opa, .color = m->h.color,
    };
    bool cut = m->cut;
    if(m->flags & TRANSFORMED) img.transform = &m->transform;
    else if(cut) {
        /*An image at its own size, or stretched from a single pixel, can be cut by asking for
         *less of it. Not with RGB565A8: its alpha values are found from the number of rows.*/
        const int32_t left = a.x1 - img.x, top = a.y1 - img.y;
        /*Neither at the end of VRAM: from the new start on there have to be whole rows*/
        const bool any = img.format != GPU_IMAGE_RGB565A8 && img.offset + (uint32_t)img.stride * (img.src_h + 1u) <= pg.reserved;
        if(any && (img.src_w == 1 || (img.src_w == img.w && !(img.format == GPU_IMAGE_A4 && left % 2)))) {
            if(img.src_w > 1) {
                img.offset += (uint32_t)(img.format == GPU_IMAGE_A4 ? left / 2 : img.format == GPU_IMAGE_A8 ? left : left * 2);
                img.src_w = (uint16_t)lv_area_get_width(&a);
            }
            img.x = (int16_t)a.x1;
            img.w = (uint16_t)lv_area_get_width(&a);
        }
        if(any && (img.src_h == 1 || img.src_h == img.h)) {
            if(img.src_h > 1) {
                img.offset += (uint32_t)top * img.stride;
                img.src_h = (uint16_t)lv_area_get_height(&a);
            }
            img.y = (int16_t)a.y1;
            img.h = (uint16_t)lv_area_get_height(&a);
        }
        lv_area_t seen = { img.x, img.y, img.x + img.w - 1, img.y + img.h - 1 };
        cut = !lv_area_intersect(&seen, &seen, &pg.band) || !lv_area_is_equal(&seen, &a);
    }
    need(&a, cut);
    img.x = (int16_t)(img.x - pg.band.x1);
    img.y = (int16_t)(img.y - pg.band.y1);
    gpu_draw_image(&img);
}

static void play_letters(const letters_t * m)
{
    gpu_glyph_t glyph[PG_LETTERS];
    uint32_t n = 0;
    for(uint32_t i = 0; i < m->count; i++) {
        const pg_letter_t * l = &m->letter[i];
        const pg_entry_t * e = pg_vram_entry(l->entry);
        if(l->y > pg.band.y2 || l->y + e->h <= pg.band.y1) continue;
        glyph[n++] = (gpu_glyph_t) { (int16_t)(l->x - pg.band.x1), (int16_t)(l->y - pg.band.y1), e->w, e->h, pg.cache + e->at * 4u };
    }
    if(n == 0) return;
    lv_area_t clip = { m->h.x1, m->clip_y1, m->h.x2, m->clip_y2 };
    if(!lv_area_intersect(&clip, &clip, &pg.band)) return;
    if(m->cut) set_clip(&clip);
    else set_clip(NULL);
    gpu_draw_glyphs(m->h.color, m->h.opa, m->h.format, glyph, (uint16_t)n);
}

static void play_pieces(const pieces_t * m)
{
    gpu_glyph_t piece[PG_PIECES];
    const uint32_t offset = pg_vram_offset(m->entry);
    uint32_t n = 0;
    for(uint32_t i = 0; i < m->count; i++) {
        const pg_piece_t * p = &m->piece[i];
        if(p->y < pg.band.y1 || p->y > pg.band.y2) continue;
        piece[n++] = (gpu_glyph_t) { (int16_t)(p->x - pg.band.x1), (int16_t)(p->y - pg.band.y1), p->len, 1, offset + p->at };
    }
    if(n == 0) return;
    set_clip(NULL); /*they are cut to size already*/
    gpu_draw_glyphs(m->h.color, m->h.opa, GPU_IMAGE_A8, piece, (uint16_t)n);
}

static void use_level(uint32_t i)
{
    top = i;
    pg.band = level[i].band;
}

static void target(uint32_t offset, const lv_area_t * a)
{
    clipped = false; /*the GPU forgets it with each new target*/
    gpu_set_render_target(offset, (uint16_t)lv_area_get_width(a), (uint16_t)lv_area_get_height(a), GPU_PIXEL_FORMAT_RGB565);
}

/*Copy the part `a` of a level to (x, y) of the target*/
static void copy_from(uint32_t i, const lv_area_t * a, int32_t x, int32_t y, uint8_t opa, uint8_t flags)
{
    const uint32_t stride = (uint32_t)lv_area_get_width(&level[i].band) * 2u;
    const uint16_t w = (uint16_t)lv_area_get_width(a), h = (uint16_t)lv_area_get_height(a);
    const gpu_image_t img = {
        .x = (int16_t)x, .y = (int16_t)y, .w = w, .h = h, .src_w = w, .src_h = h, .stride = (uint16_t)stride, .format = GPU_IMAGE_RGB565,
        .offset = level[i].offset + (uint32_t)(a->y1 - level[i].band.y1) * stride + (uint32_t)(a->x1 - level[i].band.x1) * 2u, .opacity = opa, .flags = flags,
    };
    gpu_draw_image(&img);
}

static void play_push(const push_t * m)
{
    lv_area_t a;
    const bool seen = visible(&m->h, &a);
    const uint32_t i = top + 1;
    level[i].offset = pg.surface + i * level_size;
    level[i].band = seen ? a : nowhere;
    if(seen) {
        target(level[i].offset, &a);
        copy_from(top, &a, 0, 0, GPU_OPAQUE, 0);
    }
    use_level(i);
}

static void play_pop(const pop_t * m)
{
    const uint32_t from = top;
    const lv_area_t a = level[from].band;
    level[from].band = nowhere;
    if(a.x1 > a.x2) {
        use_level(from - 1);
        return;
    }
    level[from].band = a;
    const lv_area_t parent = level[from - 1].band;
    if(m->entry == PG_NO_ENTRY) {
        target(level[from - 1].offset, &parent);
        copy_from(from, &a, a.x1 - parent.x1, a.y1 - parent.y1, m->h.opa, 0);
        use_level(from - 1);
        return;
    }

    /*Round corners. The GPU has a format with color and alpha values behind each other. The
     *alpha values are there already, those of the top left corner. The colors of one corner
     *after the other are put in front of them, turned over like this one.*/
    const int32_t c = m->corner;
    const uint32_t offset = pg_vram_offset(m->entry);
    const lv_area_t tile = { 0, 0, c - 1, c - 1 };
    lv_area_t part;
    for(uint32_t i = 0; i < 4; i++) {
        const lv_area_t corner = {
            i & 1 ? m->mx2 - c + 1 : m->mx1, i & 2 ? m->my2 - c + 1 : m->my1, i & 1 ? m->mx2 : m->mx1 + c - 1, i & 2 ? m->my2 : m->my1 + c - 1,
        };
        if(!lv_area_intersect(&part, &corner, &a)) continue;
        const uint8_t flags = (uint8_t)((i & 1 ? GPU_IMAGE_HFLIP : 0) | (i & 2 ? GPU_IMAGE_VFLIP : 0));
        target(offset, &tile);
        copy_from(from, &part, i & 1 ? corner.x2 - part.x2 : part.x1 - corner.x1, i & 2 ? corner.y2 - part.y2 : part.y1 - corner.y1, GPU_OPAQUE, flags);
        target(level[from - 1].offset, &parent);
        use_level(from - 1);
        lv_area_t whole;
        lv_area_intersect(&whole, &corner, &parent);
        need(&part, !lv_area_is_equal(&whole, &part));
        const gpu_image_t img = {
            .x = (int16_t)(corner.x1 - parent.x1), .y = (int16_t)(corner.y1 - parent.y1), .w = (uint16_t)c, .h = (uint16_t)c,
            .src_w = (uint16_t)c, .src_h = (uint16_t)c, .offset = offset, .format = GPU_IMAGE_RGB565A8, .flags = flags, .opacity = m->h.opa,
        };
        gpu_draw_image(&img);
    }
    /*Between the corners, and below and above them*/
    target(level[from - 1].offset, &parent);
    use_level(from - 1);
    const lv_area_t rest[3] = {
        { m->mx1 + c, m->my1, m->mx2 - c, m->my1 + c - 1 }, { m->mx1, m->my1 + c, m->mx2, m->my2 - c }, { m->mx1 + c, m->my2 - c + 1, m->mx2 - c, m->my2 },
    };
    for(uint32_t i = 0; i < 3; i++) {
        if(rest[i].x1 > rest[i].x2 || rest[i].y1 > rest[i].y2 || !lv_area_intersect(&part, &rest[i], &a)) continue;
        copy_from(from, &part, part.x1 - parent.x1, part.y1 - parent.y1, m->h.opa, 0);
    }
}

static void play(const head_t * h)
{
    if(h->type == PUSH) {
        play_push((const push_t *)h);
        return;
    }
    if(h->type == POP) {
        play_pop((const pop_t *)h);
        return;
    }
    if(h->y1 > pg.band.y2 || h->y2 < pg.band.y1) return;
    switch(h->type) {
        case RECT: play_rect(h); break;
        case IMAGE: play_image((const image_t *)h); break;
        case LETTERS: play_letters((const letters_t *)h); break;
        case PIECES: play_pieces((const pieces_t *)h); break;
        default: break;
    }
}

/*=====================
 * Bands
 *====================*/
static void divide(uint32_t depth)
{
    levels = depth + 1u;
    level_size = pg.surface_size / levels & ~3u;
}

/*The first rows of `a`*/
static void begin_band(const lv_area_t * a)
{
    const int32_t rows = LV_MAX(2, (int32_t)(level_size / ((uint32_t)lv_area_get_width(a) * 2u)) & ~1); /*even, see refresh_cb()*/
    level[0].offset = pg.surface;
    level[0].band = (lv_area_t) { a->x1, a->y1, a->x2, LV_MIN(a->y1 + rows - 1, a->y2) };
    use_level(0);
    target(pg.surface, &pg.band);
    pg.stats.areas++;
}

static void end_band(void)
{
    const uint16_t w = (uint16_t)lv_area_get_width(&pg.band), h = (uint16_t)lv_area_get_height(&pg.band);
    gpu_set_render_target_screen();
    clipped = false;
    const gpu_image_t img = {
        .x = (int16_t)(pg.band.x1 + pg.ofs_x), .y = (int16_t)(pg.band.y1 + pg.ofs_y), .w = w, .h = h, .offset = pg.surface,
        .src_w = w, .src_h = h, .format = GPU_IMAGE_RGB565, .flags = (pg.config.allow_tearing || pg.double_buffered) ? 0 : GPU_IMAGE_NO_TEAR, .opacity = GPU_OPAQUE,
    };
    gpu_draw_image(&img);
    /*Let the GPU start. It accepts the next transfer while it has some 4 KB to do, so several
     *of medium size keep it busy without the host having to wait.*/
    if(gpu_batch_used() > 1024u) gpu_batch_flush();
}

static void play_all(void)
{
    for(uint32_t at = 0; at < list.used;) {
        const head_t * h = (const head_t *)(list.data + at);
        play(h);
        at += h->words;
        if(h->type == PUSH && pg.band.x1 > pg.band.x2) { /*nothing of this layer is in the band*/
            const uint32_t end = ((const push_t *)h)->end;
            if(end == 0) continue;
            use_level(top - 1);
            at = end;
        }
    }
}

/*Each place in `area` that changes*/
static bool next_place(uint32_t * i, lv_area_t * a)
{
    if(pg.dirty_count == 0) {
        *a = pg.area;
        return (*i)++ == 0;
    }
    while(*i < pg.dirty_count) if(lv_area_intersect(a, &pg.dirty[(*i)++], &pg.area)) return true;
    return false;
}

bool pg_changes(const lv_area_t * area, lv_area_t * clip)
{
    lv_area_t all, a, sum;
    if(!lv_area_intersect(&all, area, clip)) return false;
    if(pg.dirty_count == 0) return true;
    bool any = false;
    for(uint32_t i = 0; i < pg.dirty_count; i++) {
        if(!lv_area_intersect(&a, &pg.dirty[i], &all)) continue;
        if(any) lv_area_join(&sum, &sum, &a);
        else sum = a;
        any = true;
    }
    if(any) *clip = sum;
    return any;
}

void pg_list_begin(const lv_area_t * area)
{
    if(pg.mode != PG_IDLE) return;
    pg.area = *area;
    pg.mode = PG_RECORD;
    pg.pass++;
    pg_vram_new_pass();
    list.used = list.depth = 0;
    list.most_before = list.most;
    list.most = 0;
    list.limit = (pg.config.list_size ? pg.config.list_size : 32768u) / 4u;
    pg.stats.passes++;
}

void pg_list_end(void)
{
    if(pg.mode == PG_IDLE) return;
    pg_flush_letters();
    lv_area_t a;
    if(pg.mode == PG_RECORD) {
        divide(list.most);
        for(uint32_t i = 0; next_place(&i, &a);) {
            for(; a.y1 <= a.y2; a.y1 = pg.band.y2 + 1) {
                begin_band(&a);
                play_all();
                end_band();
            }
        }
    }
    else {
        end_band();
        for(uint32_t i = 0; next_place(&i, &a);) {
            if(i == 1) a.y1 = pg.band.y2 + 1; /*this one has been begun*/
            if(a.y1 > a.y2) continue;
            if(pg.rest_count < LV_INV_BUF_SIZE) pg.rest[pg.rest_count++] = a;
            else lv_area_join(&pg.rest[LV_INV_BUF_SIZE - 1], &pg.rest[LV_INV_BUF_SIZE - 1], &a);
        }
    }
    gpu_batch_flush(); /*let the GPU work while LVGL goes on*/
    pg_list_drop();
}

void pg_list_drop(void)
{
    pg.mode = PG_IDLE;
    list.used = 0;
    text.count = 0;
}

void pg_list_spill(void)
{
    if(pg.mode != PG_RECORD) return;
    divide(LV_MAX(list.most, list.most_before));
    lv_area_t a = pg.area;
    uint32_t i = 0;
    next_place(&i, &a);
    lv_picogpu_lock();
    begin_band(&a);
    play_all();
    lv_picogpu_unlock();
    list.used = 0;
    pg.mode = PG_DIRECT;
    pg.stats.spills++;
}

/*=====================
 * Into the list
 *====================*/
static void put_text(void);

static void add(head_t * h, uint32_t size)
{
    const uint32_t words = (size + 3u) / 4u;
    if(pg.mode == PG_RECORD && list.used + words > list.size) {
        /*Twice as much, as long as there is memory*/
        const uint32_t more = LV_MIN(list.limit, LV_MAX(list.size * 2u, FIRST_SIZE / 4u));
        uint32_t * data = more > list.size && more >= list.used + words ? realloc(list.data, more * 4u) : NULL;
        if(data) {
            list.data = data;
            list.size = more;
        }
        else pg_list_spill();
    }
    h->words = (uint8_t)words;
    if(pg.mode == PG_RECORD) {
        memcpy(list.data + list.used, h, size);
        list.used += words;
        if(list.used * 4u > pg.stats.list_bytes) pg.stats.list_bytes = list.used * 4u;
    }
    else if(pg.mode == PG_DIRECT) {
        lv_picogpu_lock();
        play(h);
        lv_picogpu_unlock();
    }
}

static void put(head_t * h, uint32_t size)
{
    put_text(); /*it is below*/
    add(h, size);
}

void pg_rect(const lv_area_t * area, const lv_area_t * clip, uint16_t color, uint8_t opa)
{
    lv_area_t a;
    if(opa <= LV_OPA_MIN || !lv_area_intersect(&a, area, clip) || !lv_area_intersect(&a, &a, &pg.area)) return;
    head_t h = {
        .type = RECT, .y1 = (int16_t)a.y1, .y2 = (int16_t)a.y2, .color = color, .opa = opa, .x1 = (int16_t)a.x1, .x2 = (int16_t)a.x2,
    };
    put(&h, sizeof(h));
}

void pg_image(const gpu_image_t * img, const lv_area_t * area, const lv_area_t * clip)
{
    lv_area_t a, whole;
    if(!lv_area_intersect(&whole, area, &pg.area) || !lv_area_intersect(&a, &whole, clip)) return;
    uint16_t stride = img->stride;
    if(stride == 0) stride = img->format == GPU_IMAGE_A4 ? (uint16_t)((img->src_w + 1) / 2) : img->format == GPU_IMAGE_A8 ? img->src_w : (uint16_t)(img->src_w * 2);
    image_t m = {
        .h = { .type = IMAGE, .y1 = (int16_t)a.y1, .y2 = (int16_t)a.y2, .color = img->color, .opa = img->opacity, .format = img->format, .x1 = (int16_t)a.x1, .x2 = (int16_t)a.x2 },
        .x = (int16_t)area->x1, .y = (int16_t)area->y1, .w = img->w, .h_ = img->h, .src_w = img->src_w, .src_h = img->src_h, .stride = stride,
        .flags = img->flags, .cut = !lv_area_is_equal(&a, &whole), .offset = img->offset,
    };
    if(img->transform) {
        m.transform = *img->transform;
        m.flags |= TRANSFORMED;
    }
    put(&m.h, img->transform ? sizeof(m) : offsetof(image_t, transform));
}

static void put_text(void)
{
    if(text.count == 0) return;
    const uint32_t size = offsetof(letters_t, letter) + text.count * sizeof(pg_letter_t);
    text.count = 0;
    letters_t m;
    memcpy(&m, &text, size);
    m.count = (uint16_t)((size - offsetof(letters_t, letter)) / sizeof(pg_letter_t));
    add(&m.h, size);
}

void pg_flush_letters(void)
{
    put_text();
}

void pg_letter(int32_t x, int32_t y, uint16_t entry, uint16_t color, uint8_t opa, uint8_t format, const lv_area_t * clip)
{
    const pg_entry_t * e = pg_vram_entry(entry);
    const lv_area_t box = { x, y, x + e->w - 1, y + e->h - 1 };
    lv_area_t whole, seen;
    if(opa <= LV_OPA_MIN || !lv_area_intersect(&whole, &box, &pg.area) || !lv_area_intersect(&seen, &whole, clip)) return;
    const bool cut = !lv_area_is_equal(&seen, &whole); /*what is beyond the surface is cut off by itself*/
    lv_area_t old = { text.h.x1, text.clip_y1, text.h.x2, text.clip_y2 };
    if(text.count > 0) {
        const bool same = text.count < PG_LETTERS && text.h.color == color && text.h.opa == opa && text.h.format == format &&
                          (cut ? text.cut && lv_area_is_equal(&old, clip) : !text.cut || lv_area_is_in(&whole, &old, 0));
        if(!same) put_text();
    }
    if(text.count == 0) {
        text.h = (head_t) {
            .type = LETTERS, .color = color, .opa = opa, .format = format, .y1 = (int16_t)seen.y1, .y2 = (int16_t)seen.y2,
        };
        text.cut = cut;
        lv_area_t c = pg.area;
        if(cut) c = *clip;
        text.h.x1 = (int16_t)c.x1;
        text.h.x2 = (int16_t)c.x2;
        text.clip_y1 = (int16_t)c.y1;
        text.clip_y2 = (int16_t)c.y2;
    }
    text.h.y1 = LV_MIN(text.h.y1, (int16_t)seen.y1);
    text.h.y2 = LV_MAX(text.h.y2, (int16_t)seen.y2);
    text.letter[text.count++] = (pg_letter_t) { (int16_t)x, (int16_t)y, entry };
}

void pg_pieces(const pg_piece_t * pieces, uint32_t count, uint16_t entry, uint16_t color, uint8_t opa)
{
    if(count == 0) return;
    pieces_t m = { .h = { .type = PIECES, .color = color, .opa = opa, .y1 = INT16_MAX, .y2 = INT16_MIN }, .count = (uint16_t)count, .entry = entry };
    for(uint32_t i = 0; i < count; i++) {
        m.h.y1 = LV_MIN(m.h.y1, pieces[i].y);
        m.h.y2 = LV_MAX(m.h.y2, pieces[i].y);
    }
    memcpy(m.piece, pieces, count * sizeof(pg_piece_t));
    put(&m.h, offsetof(pieces_t, piece) + count * sizeof(pg_piece_t));
}

/*=====================
 * Layers
 *====================*/
bool pg_can_push(uint32_t depth)
{
    if(pg.mode == PG_DIRECT) return top + depth < levels;
    const uint32_t all = list.depth + depth;
    if(all >= LEVELS || pg.surface_size / (all + 1u) < (uint32_t)lv_area_get_width(&pg.area) * 2u * 4u) return false;
    list.most = LV_MAX(list.most, all); /*the list may be full before the inner ones have begun*/
    return true;
}

void pg_push(const lv_area_t * area)
{
    push_t m = {
        .h = { .type = PUSH, .y1 = (int16_t)area->y1, .y2 = (int16_t)area->y2, .x1 = (int16_t)area->x1, .x2 = (int16_t)area->x2 },
    };
    put(&m.h, sizeof(m));
    if(pg.mode == PG_RECORD) list.open[list.depth++] = list.used - m.h.words;
}

/*The alpha values of the top left corner, behind room for as many colors*/
static uint16_t find_corner(const lv_area_t * a, int32_t c)
{
    const int32_t id[] = { 'M', c };
    const uint64_t key = pg_hash(PG_HASH_START, id, sizeof(id));
    uint16_t at = pg_vram_find(key);
    if(at != PG_NO_ENTRY) return at;
    const uint32_t size = (uint32_t)(c * c);
    uint8_t * alpha = malloc(size);
    if(alpha == NULL) return PG_NO_ENTRY;
    pg_render_corner(alpha, a, c, 255);
    at = pg_vram_add(key, size * 3u, NULL);
    if(at != PG_NO_ENTRY) pg_vram_upload(pg_vram_offset(at) + size * 2u, alpha, size);
    free(alpha);
    return at;
}

void pg_pop(uint8_t opa, const lv_area_t * mask, int32_t radius)
{
    pop_t m = { .h = { .type = POP, .opa = opa }, .entry = PG_NO_ENTRY };
    if(mask) {
        m.corner = (uint16_t)LV_MIN(radius, LV_MIN(lv_area_get_width(mask), lv_area_get_height(mask)) >> 1);
        if(m.corner > 0) m.entry = find_corner(mask, m.corner);
        m.mx1 = (int16_t)mask->x1;
        m.my1 = (int16_t)mask->y1;
        m.mx2 = (int16_t)mask->x2;
        m.my2 = (int16_t)mask->y2;
    }
    put(&m.h, sizeof(m));
    if(list.depth > 0) list.depth--;
    if(pg.mode == PG_RECORD) ((push_t *)(list.data + list.open[list.depth]))->end = list.used;
}
