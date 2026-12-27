/**
 * @file lv_picogpu_layer.c
 * Widgets that are transparent as a whole, transformed, or cut off by round corners.
 *
 * LVGL draws such a widget on a layer of its own, and then the layer onto the screen.
 * Only that last task says how. So the tasks of a layer are held back until all of
 * them are there. Then there are three ways:
 *
 *   transparent, round corners   The GPU does everything. It copies what is behind the
 *                                widget, draws the widget onto the copy, and blends the
 *                                copy over the original. The result is the same as with a
 *                                layer that has alpha values, which the GPU cannot draw.
 *   the same tasks as last time  The layer is still in VRAM, and the GPU transforms it.
 *   everything else              LVGL's renderer draws the layer in the host's memory.
 */
#include "lv_picogpu_private.h"
#include <stdlib.h>
#include <string.h>

#define MANY_TASKS 64u     /*held back, unless there is plenty of memory*/

typedef enum {
    HELD,
    HOST,                  /*LVGL's renderer has the tasks*/
    DRAWN,                 /*nothing is left to do*/
} state_t;

typedef struct {
    state_t state;
    uint32_t count, limit; /*tasks*/
    uint64_t key;          /*of its contents; 0: unknown*/
    bool waiting;          /*for memory*/
} held_t;

static held_t * held_of(const lv_layer_t * layer)
{
    return layer->user_data;
}

bool pg_layer_is_ours(lv_layer_t * layer)
{
    if(pg.disp == NULL || layer->parent == NULL || layer->draw_buf) return false;
    const lv_layer_t * root = layer;
    while(root->parent) root = root->parent;
    if(root != pg.disp->layer_head || root->color_format != PG_COLOR_FORMAT) return false;
    if(layer->color_format != LV_COLOR_FORMAT_ARGB8888 && layer->color_format != LV_COLOR_FORMAT_RGB565) return false;
    if(layer->user_data == NULL) {
        /*What is in a layer that LVGL's renderer already has goes there too. It may also be the
         *first thing in that layer, and then nobody has asked about the outer one yet.*/
        if(layer->parent != root && !pg_layer_is_ours(layer->parent)) return false;
        held_t * h = calloc(1, sizeof(held_t));
        if(h) h->limit = MANY_TASKS;
        layer->user_data = h;
    }
    const held_t * h = layer->user_data;
    return h && h->state == HELD;
}

void pg_layer_deleted(lv_layer_t * layer)
{
    if(pg.disp == NULL || layer->parent == NULL) return;
    free(layer->user_data);
    layer->user_data = NULL;
}

static lv_layer_t * inner_layer(const lv_draw_task_t * t)
{
    return (lv_layer_t *)((lv_draw_image_dsc_t *)t->draw_dsc)->src;
}

/*LVGL deletes a layer together with the task that draws it, but not what is left in it: the
 *layer's own tasks, and further layers. So those have to go first.*/
static void end_inner_layer(lv_draw_task_t * t)
{
    lv_draw_dispatch_layer(pg.disp, inner_layer(t));
}

/*Nothing of a layer has to be drawn any more*/
static void finish(lv_layer_t * layer)
{
    for(lv_draw_task_t * t = layer->draw_task_head; t; t = t->next) {
        if(t->type == LV_DRAW_TASK_TYPE_LAYER) {
            finish(inner_layer(t));
            end_inner_layer(t);
        }
        t->state = LV_DRAW_TASK_STATE_FINISHED;
    }
    if(held_of(layer)) held_of(layer)->state = DRAWN;
}

/*Better a gap in the picture than LVGL waiting forever for memory*/
static void give_up(lv_layer_t * layer)
{
    LV_LOG_WARN("PicoGPU: no memory for a layer of %d x %d", (int)lv_area_get_width(&layer->buf_area), (int)lv_area_get_height(&layer->buf_area));
    finish(layer);
}

/*If there is no memory for a layer, LVGL tries again and again. But there may never be any: for
 *layers in each other, or if the one that has it can only be drawn after this one. Called
 *each time that nothing can be drawn on the screen.*/
void pg_layer_watch(void)
{
    static uint32_t before, same;
    uint32_t now = 0;
    lv_layer_t * waiting = NULL;
    for(lv_layer_t * l = pg.disp->layer_head->next; l; l = l->next) {
        for(const lv_draw_task_t * t = l->draw_task_head; t; t = t->next) now = now * 31u + (uint32_t)t->state + 1u;
        now = now * 31u + (l->draw_buf != NULL);
        const held_t * h = held_of(l);
        if(h && l->draw_buf == NULL && l->draw_task_head && (h->state == HOST || (h->state == HELD && h->waiting))) waiting = l;
    }
    same = now == before ? same + 1u : 0;
    before = now;
    if(same < 100u || waiting == NULL) return;
    same = 0;
    give_up(waiting);
    lv_draw_dispatch_request();
}

/*---------------------------------------------------
 * LVGL's renderer
 *--------------------------------------------------*/
static void to_host(lv_layer_t * layer)
{
    held_t * h = held_of(layer);
    if(h == NULL || h->state != HELD) return;
    h->state = HOST;
    if(layer->draw_buf == NULL) layer->color_format = LV_COLOR_FORMAT_ARGB8888; /*see pg_layer_dispatch()*/
    for(lv_draw_task_t * t = layer->draw_task_head; t; t = t->next) {
        if(t->state != LV_DRAW_TASK_STATE_WAITING && t->state != LV_DRAW_TASK_STATE_BLOCKED) continue;
        t->preference_score = 100;
        t->preferred_draw_unit_id = 0;
        pg_ask_other_units(t);
        const bool taken = t->preferred_draw_unit_id != 0; /*nobody can skew a widget, for example*/
        if(t->type == LV_DRAW_TASK_TYPE_LAYER) {
            if(taken) to_host(inner_layer(t));
            else {
                finish(inner_layer(t));
                end_inner_layer(t);
            }
        }
        if(!taken) t->state = LV_DRAW_TASK_STATE_FINISHED;
    }
    lv_draw_dispatch_request();
}

/*---------------------------------------------------
 * The GPU
 *--------------------------------------------------*/
static bool plain(const lv_draw_image_dsc_t * dsc)
{
    return dsc->rotation == 0 && dsc->scale_x == LV_SCALE_NONE && dsc->scale_y == LV_SCALE_NONE && dsc->skew_x == 0 && dsc->skew_y == 0 &&
           dsc->blend_mode == LV_BLEND_MODE_NORMAL && dsc->bitmap_mask_src == NULL && dsc->recolor_opa <= LV_OPA_MIN &&
           dsc->clip_radius == 0 && !dsc->colorkey && !dsc->tile;
}

/*Levels of layers in this one, itself included; 0: not for the GPU*/
static uint32_t depth_of(const lv_draw_task_t * task)
{
    const lv_draw_image_dsc_t * dsc = task->draw_dsc;
    const lv_layer_t * layer = dsc->src;
    if(!plain(dsc) || !lv_area_is_equal(&task->area, &layer->buf_area) || held_of(layer) == NULL || held_of(layer)->state != HELD) return 0;
    uint32_t most = 0;
    for(const lv_draw_task_t * t = layer->draw_task_head; t; t = t->next) {
        switch(t->type) {
            case LV_DRAW_TASK_TYPE_LAYER: {
                    const uint32_t d = depth_of(t);
                    if(d == 0) return 0;
                    most = LV_MAX(most, d);
                    break;
                }
            case LV_DRAW_TASK_TYPE_MASK_RECTANGLE: {
                    const lv_draw_mask_rect_dsc_t * m = t->draw_dsc;
                    const uint32_t r = (uint32_t)LV_MIN(m->radius, LV_MIN(lv_area_get_width(&m->area), lv_area_get_height(&m->area)) / 2);
                    if(t->next || m->keep_outside || r * r * 3u > pg.cache_size / 2u) return 0;
                    break;
                }
            case LV_DRAW_TASK_TYPE_IMAGE:
                if(((const lv_draw_image_dsc_t *)t->draw_dsc)->blend_mode != LV_BLEND_MODE_NORMAL) return 0;
                break;
            case LV_DRAW_TASK_TYPE_FILL:
            case LV_DRAW_TASK_TYPE_BORDER:
            case LV_DRAW_TASK_TYPE_BOX_SHADOW:
            case LV_DRAW_TASK_TYPE_LABEL:
            case LV_DRAW_TASK_TYPE_LETTER:
            case LV_DRAW_TASK_TYPE_LINE:
            case LV_DRAW_TASK_TYPE_ARC:
            case LV_DRAW_TASK_TYPE_TRIANGLE:
                break;
            default:
                return 0;
        }
    }
    return most + 1;
}

static void draw_on_gpu(const lv_draw_task_t * task)
{
    const lv_draw_image_dsc_t * dsc = task->draw_dsc;
    lv_layer_t * layer = (lv_layer_t *)dsc->src;
    const lv_draw_mask_rect_dsc_t * mask = NULL;

    /*LVGL's renderer has to take the layer for the screen, see lv_picogpu_blend.c*/
    lv_draw_buf_t no_buf = { .header.cf = PG_COLOR_FORMAT };
    lv_layer_t screen = *layer;
    screen.draw_buf = &no_buf;
    screen.color_format = PG_COLOR_FORMAT;

    lv_area_t seen;
    const bool visible = dsc->opa > LV_OPA_MIN && lv_area_intersect(&seen, &layer->buf_area, &task->clip_area);
    if(visible) pg_push(&seen);
    for(lv_draw_task_t * t = layer->draw_task_head; t; t = t->next) {
        if(t->type == LV_DRAW_TASK_TYPE_LAYER) {
            draw_on_gpu(t);
            end_inner_layer(t);
        }
        else if(t->type == LV_DRAW_TASK_TYPE_MASK_RECTANGLE) mask = t->draw_dsc;
        else if(visible) {
            t->target_layer = &screen;
            pg_execute(t);
            t->target_layer = layer;
        }
        t->state = LV_DRAW_TASK_STATE_FINISHED;
    }
    if(visible) pg_pop(pg_opa(dsc->opa), mask ? &mask->area : NULL, mask ? mask->radius : 0);
    held_of(layer)->state = DRAWN;
}

/*---------------------------------------------------
 * Known contents
 *--------------------------------------------------*/

/*Everything that decides about the pixels, relative to (x, y). Returns 0 if they may
 *change without the tasks changing.*/
static uint64_t hash_tasks(uint64_t h, const lv_layer_t * layer)
{
    const int32_t x = layer->buf_area.x1, y = layer->buf_area.y1;
    const int32_t size[] = { lv_area_get_width(&layer->buf_area), lv_area_get_height(&layer->buf_area), layer->color_format };
    h = pg_hash(h, size, sizeof(size));
    for(const lv_draw_task_t * t = layer->draw_task_head; t; t = t->next) {
        /*A copy in which pointers and places on the screen do not matter*/
        union {
            lv_draw_dsc_base_t base;
            lv_draw_fill_dsc_t fill;
            lv_draw_border_dsc_t border;
            lv_draw_box_shadow_dsc_t shadow;
            lv_draw_label_dsc_t label;
            lv_draw_letter_dsc_t letter;
            lv_draw_line_dsc_t line;
            lv_draw_arc_dsc_t arc;
            lv_draw_triangle_dsc_t triangle;
            lv_draw_mask_rect_dsc_t mask;
            uint32_t words[1];
        } d;
        lv_area_t a[2] = { t->area, t->clip_area };
        lv_area_move(&a[0], -x, -y);
        lv_area_move(&a[1], -x, -y);
        uint32_t bytes;
        #define COPY(field) (bytes = sizeof(d.field), memcpy(&d, t->draw_dsc, bytes))
        switch(t->type) {
            case LV_DRAW_TASK_TYPE_FILL: COPY(fill); break;
            case LV_DRAW_TASK_TYPE_BORDER: COPY(border); break;
            case LV_DRAW_TASK_TYPE_BOX_SHADOW: COPY(shadow); break;
            case LV_DRAW_TASK_TYPE_LABEL:
                COPY(label);
                h = pg_hash(h, d.label.text, (uint32_t)LV_MIN(lv_strlen(d.label.text), d.label.text_length));
                d.label.text = NULL;
                d.label.hint = NULL;
                break;
            case LV_DRAW_TASK_TYPE_LETTER: COPY(letter); break;
            case LV_DRAW_TASK_TYPE_LINE:
                COPY(line);
                if(d.line.points) h = pg_hash(h, d.line.points, (uint32_t)d.line.point_cnt * sizeof(d.line.points[0]));
                d.line.points = NULL;
                d.line.p1.x -= x;
                d.line.p1.y -= y;
                d.line.p2.x -= x;
                d.line.p2.y -= y;
                break;
            case LV_DRAW_TASK_TYPE_ARC:
                COPY(arc);
                if(d.arc.img_src) return 0;
                d.arc.center.x -= x;
                d.arc.center.y -= y;
                break;
            case LV_DRAW_TASK_TYPE_TRIANGLE:
                COPY(triangle);
                for(uint32_t i = 0; i < 3; i++) {
                    d.triangle.p[i].x -= x;
                    d.triangle.p[i].y -= y;
                }
                break;
            case LV_DRAW_TASK_TYPE_MASK_RECTANGLE:
                COPY(mask);
                lv_area_move(&d.mask.area, -x, -y);
                break;
            default:
                return 0; /*images: the program may change their pixels*/
        }
        #undef COPY
        h = pg_hash(h, &t->type, sizeof(t->type));
        h = pg_hash(h, a, sizeof(a));
        h = pg_hash(h, (const uint8_t *)&d + sizeof(d.base), bytes - (uint32_t)sizeof(d.base));
    }
    return h;
}

uint64_t pg_layer_key(const lv_layer_t * layer)
{
    const held_t * h = held_of(layer);
    return h ? h->key : 0;
}

bool pg_layer_is_drawn(const lv_layer_t * layer)
{
    const held_t * h = held_of(layer);
    return h && h->state == DRAWN;
}

/*---------------------------------------------------
 * The decision
 *--------------------------------------------------*/

/*Is everything below the layer drawn already?*/
static bool is_next(const lv_layer_t * parent, const lv_draw_task_t * task)
{
    lv_area_t a;
    for(const lv_draw_task_t * t = parent->draw_task_head; t != task; t = t->next) {
        if(t->state != LV_DRAW_TASK_STATE_FINISHED && lv_area_intersect(&a, &t->_real_area, &task->_real_area)) return false;
    }
    return true;
}

/*Memory for a layer, unless it is the last that LVGL has: its renderer needs some more for
 *what it draws, and stops for good if there is none.*/
#define LEAVE (16u * 1024u)
static bool get_memory(lv_layer_t * layer)
{
    lv_mem_monitor_t mem;
    lv_mem_monitor(&mem);
    const uint32_t need = lv_area_get_size(&layer->buf_area) * lv_color_format_get_size(layer->color_format);
    if(mem.total_size != 0 && mem.free_size < need + LEAVE) return false; /*0: LVGL uses malloc()*/
    return lv_draw_layer_alloc_buf(layer) != NULL;
}

int32_t pg_layer_dispatch(lv_layer_t * layer)
{
    held_t * h = held_of(layer);
    if(!layer->all_tasks_added) {
        uint32_t count = 0;
        for(const lv_draw_task_t * t = layer->draw_task_head; t; t = t->next) count++;
        if(count < h->limit) return LV_DRAW_UNIT_IDLE;
        lv_mem_monitor_t mem;
        lv_mem_monitor(&mem);
        if(mem.total_size == 0 || mem.free_biggest_size > 48u * 1024u) h->limit += MANY_TASKS; /*0: LVGL uses malloc()*/
        else {
            lv_layer_t * outer = layer;
            while(outer->parent->parent) outer = outer->parent;
            to_host(outer);
            to_host(layer);
        }
        return LV_DRAW_UNIT_IDLE;
    }
    if(layer->parent->parent) return LV_DRAW_UNIT_IDLE; /*the outer one decides*/

    lv_draw_task_t * task = layer->parent->draw_task_head;
    while(task && !(task->type == LV_DRAW_TASK_TYPE_LAYER && inner_layer(task) == layer)) task = task->next;
    if(task == NULL || layer->draw_task_head == NULL || !is_next(layer->parent, task)) return LV_DRAW_UNIT_IDLE;

    pg_list_begin(&pg.disp->layer_head->buf_area);
    if(!pg_changes(&task->_real_area, &task->clip_area)) {
        finish(layer);
        lv_draw_dispatch_request();
        return 1;
    }
    const uint32_t depth = depth_of(task);
    if(depth > 0 && pg_can_push(depth)) {
        draw_on_gpu(task);
        lv_draw_dispatch_request();
        return 1;
    }

    /*LVGL gives a layer no alpha values if it expects the widget to cover everything. It is
     *wrong about gradients with transparent parts, for example. Nothing has been drawn yet, so
     *that can be changed.*/
    const lv_color_format_t wanted = layer->color_format;
    layer->color_format = LV_COLOR_FORMAT_ARGB8888;
    h->key = hash_tasks(PG_HASH_START, layer);
    if(h->key != 0 && pg_draw_known_layer(task, h->key)) {
        finish(layer);
        lv_draw_dispatch_request();
        return 1;
    }
    if(!get_memory(layer) && wanted != LV_COLOR_FORMAT_ARGB8888) {
        /*There may be memory for half as much*/
        layer->color_format = wanted;
        h->key = 0;
        if(get_memory(layer)) lv_draw_buf_clear(layer->draw_buf, NULL);
    }
    if(layer->draw_buf == NULL) {
        /*Another layer may give its memory back soon*/
        for(const lv_layer_t * l = pg.disp->layer_head->next; l; l = l->next) if(l->draw_buf) h->waiting = true;
        if(h->waiting) return LV_DRAW_UNIT_IDLE;
        give_up(layer);
        lv_draw_dispatch_request();
        return 1;
    }
    to_host(layer);
    return LV_DRAW_UNIT_IDLE;
}
