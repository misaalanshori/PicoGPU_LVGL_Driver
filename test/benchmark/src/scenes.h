#pragma once
/* What the benchmark shows: the scenes of LVGL's own benchmark, and others for what
 * those do not contain. Everything moves with LVGL's clock, so each run is the same. */
#ifdef __cplusplus
extern "C" {
#endif

int scenes_count(void);
const char *scenes_name(int scene);
void scenes_open(int scene); /* instead of the one before */
void scenes_step(void);      /* before each picture */

#ifdef __cplusplus
}
#endif
