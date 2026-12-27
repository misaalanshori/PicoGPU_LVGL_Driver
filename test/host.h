#pragma once
/* Runs an LVGL program with either renderer and records what the screen shows:
 *   program sw|gpu OUT      frames of RGB332 pixels, one after another
 * They are 640 wide and HOST_HEIGHT high, 360 if that is not defined. */
#include "lvgl.h"
#include "lv_picogpu.h"

void host_open(int argc, char **argv);
void host_display(void);      /* after lv_init() */
bool host_reconfigure(const lv_picogpu_config_t *config);
void host_start(int argc, char **argv); /* both, with lv_init() and a clock for host_run() */
void host_run(uint32_t ms);   /* let time pass; LVGL works every 5 ms */
void host_record(void);       /* append the screen to OUT */
void host_finish(void);
extern bool host_gpu;
extern bool host_always_alpha; /* see FIXES in harness.py */
