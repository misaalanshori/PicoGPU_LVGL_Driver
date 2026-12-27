/**
 * @file lv_picogpu_vram.c
 * What is in the GPU's memory: letters, corners, shadows, images, and pixels that are
 * needed only once.
 *
 * New things go behind the newest one, round and round, and push out what is in their
 * way. Commands that have been recorded but not drawn yet (see lv_picogpu_list.c) still
 * need their things, so these stay, and so does for a while what was used just now.
 * Whatever is pushed out too early is simply uploaded again.
 */
#include "lv_picogpu_private.h"
#include <stdlib.h>
#include <string.h>

#define ENTRIES 512u  /*power of 2*/
#define BUCKETS 512u  /*power of 2*/
#define NONE    PG_NO_ENTRY

static struct {
    pg_entry_t * entry;
    uint16_t * bucket;
    uint16_t first;     /*in memory*/
    uint16_t newest;    /*the next thing goes behind this one; NONE: to the start*/
    uint16_t free;      /*unused entries*/
    uint16_t loan;      /*the first thing of this pass that is needed only once*/
    uint32_t units;     /*size of the memory*/
} v;

bool pg_vram_init(void)
{
    if(v.entry == NULL) v.entry = malloc(ENTRIES * sizeof(pg_entry_t));
    if(v.bucket == NULL) v.bucket = malloc(BUCKETS * sizeof(uint16_t));
    if(v.entry == NULL || v.bucket == NULL) return false;
    for(uint32_t i = 0; i < ENTRIES; i++) v.entry[i] = (pg_entry_t) { .next = (uint16_t)(i + 1 < ENTRIES ? i + 1 : NONE) };
    memset(v.bucket, 0xFF, BUCKETS * sizeof(uint16_t));
    v.free = 0;
    v.first = v.newest = v.loan = NONE;
    return true;
}

static uint32_t bucket_of(const uint32_t key[2])
{
    return key[0] & (BUCKETS - 1);
}

static bool once(const pg_entry_t * e)
{
    return (e->key[0] | e->key[1]) == 0;
}

static uint32_t end_of(uint16_t i)
{
    return i == NONE ? 0 : (uint32_t)v.entry[i].at + v.entry[i].size;
}

static uint16_t after(uint16_t i)
{
    return i == NONE ? v.first : v.entry[i].after;
}

static void drop(uint16_t i)
{
    pg_entry_t * e = &v.entry[i];
    if(!once(e)) {
        uint16_t * link = &v.bucket[bucket_of(e->key)];
        while(*link != i) link = &v.entry[*link].next;
        *link = e->next;
    }
    if(e->before == NONE) v.first = e->after;
    else v.entry[e->before].after = e->after;
    if(e->after != NONE) v.entry[e->after].before = e->before;
    if(v.newest == i) v.newest = e->before;
    if(v.loan == i) v.loan = NONE;
    free(e->note);
    e->note = NULL;
    e->next = v.free;
    v.free = i;
}

void pg_vram_clear(void)
{
    while(v.first != NONE) drop(v.first);
    v.newest = v.loan = NONE;
    v.units = LV_MIN(pg.cache_size / 4u, 0xFFFFu);
}

uint16_t pg_vram_find(uint64_t key)
{
    const uint32_t k[2] = { (uint32_t)key, (uint32_t)(key >> 32) };
    for(uint16_t i = v.bucket[bucket_of(k)]; i != NONE; i = v.entry[i].next) {
        pg_entry_t * e = &v.entry[i];
        if(e->key[0] != k[0] || e->key[1] != k[1]) continue;
        /*What the whole refresh needs; each thing counts once*/
        if((int16_t)(e->pass - pg.first_pass) < 0) pg.needed += e->size;
        e->pass = pg.pass;
        pg.stats.vram_hits++;
        return i;
    }
    return NONE;
}

pg_entry_t * pg_vram_entry(uint16_t i)
{
    return &v.entry[i];
}

/*A new pass has begun: what was needed only once has been drawn. The next such things
 *take the same place again, instead of pushing out everything else in the course of time.*/
void pg_vram_new_pass(void)
{
    if(v.loan != NONE) v.newest = v.entry[v.loan].before;
    v.loan = NONE;
}

static bool may_go(const pg_entry_t * e, bool in_need)
{
    const bool waiting = pg.mode == PG_RECORD && e->pass == pg.pass; /*commands need it*/
    if(once(e)) return !waiting;
    if(!in_need) return (uint16_t)(pg.pass - e->pass) > (uint16_t)(pg.pass - pg.recent_pass);
    return !waiting;
}

/*Room for `size` units behind the entry that is returned in `prev`*/
static bool make_room(uint32_t size, bool in_need, uint16_t * prev)
{
    uint16_t p = v.newest, i = after(p);
    bool again = false;
    while((i == NONE ? v.units : v.entry[i].at) - end_of(p) < size) {
        if(i == NONE) {
            if(again) return false;
            again = true;
            p = NONE; /*from the start*/
        }
        else if(!may_go(&v.entry[i], in_need)) p = i;
        i = after(i);
    }
    for(uint16_t k = after(p); k != i;) {
        const uint16_t n = v.entry[k].after;
        drop(k);
        k = n;
    }
    *prev = p;
    return true;
}

static bool have_entry(void)
{
    if(v.free != NONE) return true;
    for(uint32_t n = 0; n < 2; n++) {
        for(uint16_t i = v.first; i != NONE; i = v.entry[i].after) {
            if(!may_go(&v.entry[i], n > 0)) continue;
            drop(i);
            return true;
        }
    }
    return false;
}

uint16_t pg_vram_add(uint64_t key, uint32_t size, void * note)
{
    const uint32_t units = (size + 3u) / 4u;
    if(units == 0 || units > v.units) {
        free(note);
        return NONE;
    }
    uint16_t prev = NONE;
    /*Letters that have been collected but not drawn yet may be pushed out*/
    if(pg.mode != PG_RECORD) pg_flush_letters();
    if(!have_entry() || (!make_room(units, false, &prev) && !make_room(units, true, &prev))) {
        /*Everything belongs to recorded commands*/
        pg_flush_letters();
        pg_list_spill();
        if(!have_entry() || !make_room(units, true, &prev)) {
            free(note);
            return NONE;
        }
    }

    const uint16_t i = v.free;
    pg_entry_t * e = &v.entry[i];
    v.free = e->next;
    *e = (pg_entry_t) {
        .key = { (uint32_t)key, (uint32_t)(key >> 32) }, .note = note, .at = (uint16_t)end_of(prev), .size = (uint16_t)units,
        .before = prev, .after = after(prev), .next = NONE, .pass = pg.pass,
    };
    if(e->after != NONE) v.entry[e->after].before = i;
    if(prev == NONE) v.first = i;
    else v.entry[prev].after = i;
    if(key != 0) {
        uint16_t * bucket = &v.bucket[bucket_of(e->key)];
        e->next = *bucket;
        *bucket = i;
    }
    else if(v.loan == NONE) v.loan = i;
    /*Things that are drawn at once and never again may use the same place in turn*/
    v.newest = key == 0 && pg.mode != PG_RECORD ? prev : i;
    pg.needed += units;
    pg.stats.vram_misses++;
    return i;
}

void pg_vram_upload(uint32_t offset, const uint8_t * data, uint32_t size)
{
    lv_picogpu_lock();
    gpu_upload_vram(offset, GPU_BLIT_RAW, data, size);
    lv_picogpu_unlock();
    pg.stats.upload_bytes += size;
}

/*Two sums of 32 bits, which is what the CPU can multiply*/
uint64_t pg_hash(uint64_t h, const void * data, uint32_t size)
{
    const uint8_t * p = data;
    uint32_t a = (uint32_t)h, b = (uint32_t)(h >> 32), w;
    for(; size > 0; p += 4) {
        w = 0;
        memcpy(&w, p, size < 4 ? size : 4);
        size -= size < 4 ? size : 4;
        a = (a ^ w) * 0x9E3779B1u;
        a ^= a >> 15;
        b = (b + w) * 0x85EBCA77u;
        b ^= b >> 13;
    }
    return (uint64_t)b << 32 | a;
}
