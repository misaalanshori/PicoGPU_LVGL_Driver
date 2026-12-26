/**
 * @file lv_picogpu_vram.c
 * What is in the GPU's memory: letters, corners, shadows, images.
 *
 * The memory is used as a ring. New things go behind the newest one and push out
 * the oldest ones in their way, so it never fragments, and whatever is pushed out
 * too early is simply uploaded again.
 */
#include "lv_picogpu_private.h"
#include <stdlib.h>
#include <string.h>

#define ENTRIES 512u  /*power of 2*/
#define BUCKETS 1024u /*power of 2*/
#define NONE    0xFFFFu

typedef struct {
    uint64_t key;
    void * note;
    uint32_t offset, size;
    uint16_t next; /*in the same bucket*/
} entry_t;

static struct {
    entry_t * entry;    /*a ring as well: [oldest, oldest + count)*/
    uint16_t * bucket;
    uint32_t oldest, count;
    uint32_t at;        /*where the next thing goes*/
} v;

bool pg_vram_init(void)
{
    if(v.entry == NULL) v.entry = calloc(ENTRIES, sizeof(entry_t));
    if(v.bucket == NULL) v.bucket = calloc(BUCKETS, sizeof(uint16_t));
    if(v.entry == NULL || v.bucket == NULL) return false;
    pg_vram_clear();
    return true;
}

static uint32_t bucket_of(uint64_t key)
{
    return (uint32_t)(key ^ (key >> 32)) & (BUCKETS - 1);
}

static void drop_oldest(void)
{
    const uint32_t i = v.oldest;
    entry_t * e = &v.entry[i];
    if(e->key != 0) {
        uint16_t * link = &v.bucket[bucket_of(e->key)];
        while(*link != i) link = &v.entry[*link].next;
        *link = e->next;
    }
    free(e->note);
    e->note = NULL;
    v.oldest = (v.oldest + 1) & (ENTRIES - 1);
    v.count--;
}

void pg_vram_clear(void)
{
    /*The first time all fields are 0 and nothing can be linked*/
    if(v.count == 0) memset(v.bucket, 0xFF, BUCKETS * sizeof(uint16_t));
    while(v.count > 0) drop_oldest();
    v.at = 0;
}

uint32_t pg_vram_find(uint64_t key, void ** note)
{
    for(uint32_t i = v.bucket[bucket_of(key)]; i != NONE; i = v.entry[i].next) {
        entry_t * e = &v.entry[i];
        if(e->key != key) continue;
        if(note) *note = e->note;
        pg.stats.vram_hits++;
        return pg.cache + e->offset;
    }
    return PG_NO_VRAM;
}

uint32_t pg_vram_add(uint64_t key, uint32_t size, void * note)
{
    size = (size + 3u) & ~3u;
    if(size == 0 || size > pg.cache_size) {
        free(note);
        return PG_NO_VRAM;
    }

    /*Letters that have been collected but not drawn yet may be pushed out*/
    pg_flush_glyphs();

    /*Things lie in the order in which they came: the oldest one is next in the way*/
    if(v.at + size > pg.cache_size) {
        while(v.count > 0 && v.entry[v.oldest].offset >= v.at) drop_oldest();
        v.at = 0;
    }
    while(v.count > 0 && v.entry[v.oldest].offset >= v.at && v.entry[v.oldest].offset < v.at + size) drop_oldest();
    if(v.count == ENTRIES) drop_oldest();

    const uint32_t i = (v.oldest + v.count) & (ENTRIES - 1);
    entry_t * e = &v.entry[i];
    *e = (entry_t) { .key = key, .note = note, .offset = v.at, .size = size, .next = NONE };
    if(key != 0) {
        uint16_t * bucket = &v.bucket[bucket_of(key)];
        e->next = *bucket;
        *bucket = (uint16_t)i;
    }
    v.count++;
    v.at += size;
    pg.stats.vram_misses++;
    return pg.cache + e->offset;
}

void pg_vram_upload(uint32_t offset, const uint8_t * data, uint32_t size)
{
    gpu_upload_vram(offset, GPU_BLIT_RAW, data, size);
    pg.stats.upload_bytes += size;
}

uint64_t pg_hash(uint64_t h, const void * data, uint32_t size)
{
    const uint8_t * p = data;
    while(size--) h = (h ^ *p++) * 0x100000001b3ull;
    return h;
}
