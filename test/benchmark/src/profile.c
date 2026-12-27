#include "profile.h"
#ifdef PROFILE
#include "driver/timer.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/xtensa_context.h"
#include <stdio.h>
#include <string.h>

/* A table of (address, caller) pairs and how often they were seen */
enum { SLOTS = 4096 };
typedef struct { uint32_t pc, from, count; } sample_t;
static sample_t *table;
static volatile bool running;

static bool IRAM_ATTR on_alarm(void *arg) {
    if (!running) return false;
    /* The first thing in the control block is the stack pointer of the interrupted task */
    const XtExcFrame *f = *(XtExcFrame **)xTaskGetCurrentTaskHandle();
    const uint32_t pc = (uint32_t)f->pc, from = ((uint32_t)f->a0 & 0x3FFFFFFFu) | 0x40000000u;
    for (uint32_t i = (pc * 2654435761u ^ from * 40503u) >> 20, n = 0; n < 64; i = (i + 1) % SLOTS, n++) {
        if (table[i].count && (table[i].pc != pc || table[i].from != from)) continue;
        table[i].pc = pc;
        table[i].from = from;
        table[i].count++;
        break;
    }
    return false;
}

void profile_start(void) {
    if (!table) {
        table = heap_caps_malloc(SLOTS * sizeof *table, MALLOC_CAP_INTERNAL);
        if (!table) { printf("[PROF] no memory\r\n"); return; }
        const timer_config_t c = { .alarm_en = TIMER_ALARM_EN, .counter_en = TIMER_PAUSE, .counter_dir = TIMER_COUNT_UP, .auto_reload = TIMER_AUTORELOAD_EN, .divider = 80 };
        timer_init(TIMER_GROUP_1, TIMER_0, &c);
        timer_set_counter_value(TIMER_GROUP_1, TIMER_0, 0);
        timer_set_alarm_value(TIMER_GROUP_1, TIMER_0, 97);
        timer_enable_intr(TIMER_GROUP_1, TIMER_0);
        timer_isr_callback_add(TIMER_GROUP_1, TIMER_0, on_alarm, NULL, ESP_INTR_FLAG_IRAM);
        timer_start(TIMER_GROUP_1, TIMER_0);
    }
    memset(table, 0, SLOTS * sizeof *table);
    running = true;
}

void profile_print(void) {
    running = false;
    if (!table) return;
    for (int i = 0; i < SLOTS; i++) {
        if (table[i].count) printf("[PROF] %08x %08x %u\r\n", (unsigned)table[i].pc, (unsigned)table[i].from, (unsigned)table[i].count);
    }
}
#else
void profile_start(void) {}
void profile_print(void) {}
#endif
