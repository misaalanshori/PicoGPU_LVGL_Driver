#pragma once
/* Runs an LVGL program with either renderer and records what the screen shows:
 *   program sw|gpu OUT      frames of 640 x 360 RGB332 pixels, one after another */
#include "lvgl.h"

void host_open(int argc, char **argv);
void host_display(void);      /* after lv_init() */
void host_start(int argc, char **argv); /* both, with lv_init() and a clock for host_run() */
void host_run(uint32_t ms);   /* let time pass; LVGL works every 5 ms */
void host_record(void);       /* append the screen to OUT */
void host_finish(void);
extern bool host_gpu;
