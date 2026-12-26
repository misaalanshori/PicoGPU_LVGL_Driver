#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct { uint32_t transfers, bytes, commands[256], foreign; } test_gpu_stats_t;
extern test_gpu_stats_t test_gpu_stats;
extern int test_gpu_damage;           /* 1: lose the next transfer; 2: reset the GPU */
extern bool test_gpu_borrowed;        /* the program uses it: what it draws is not looked at */
const uint8_t *test_gpu_screen(void); /* 640 x 480, RGB332 */
