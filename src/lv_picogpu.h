/**
 * @file lv_picogpu.h
 * LVGL display on a PicoGPU. The GPU does the drawing: LVGL's draw tasks become
 * PicoGPU commands instead of pixels.
 */
#ifndef LV_PICOGPU_H
#define LV_PICOGPU_H

#include "lvgl.h"
#include "gpu_driver.h"

#ifdef __cplusplus
extern "C" {
#endif

/** What the driver needs from the host besides the gpu_hal_* functions of the
 * PicoGPU host SDK. For the ESP32 see port/lv_picogpu_esp32.h. */
typedef struct {
    uint8_t * buffer;        /**< Commands are collected here... */
    uint32_t buffer_size;    /**< ...at most GPU_BATCH_MAX bytes */
    gpu_batch_send_t send;   /**< Sends them, see gpu_batch_begin(); NULL: with gpu_hal_* */
    void (*lock)(void);      /**< Only one task may use the SDK at a time; NULL if there is one */
    void (*unlock)(void);
    void (*link_trouble)(bool restarted); /**< Transfers arrived damaged, or the GPU has started anew
                              * and knows nothing of a fast clock. NULL if there is nothing to do. */
    bool (*is_constant)(const void * data); /**< Is this read-only memory? Images there are not
                              * compared with what the GPU has. NULL: treat all alike */
} lv_picogpu_port_t;

typedef struct {
    uint8_t profile;         /**< GPU_PROFILE_*. One with a single buffer is enough: everything is
                              * put together off-screen. README.md lists good ones. */
    int32_t hor_res;         /**< Size of LVGL's screen. If the profile has a larger one, */
    int32_t ver_res;         /**< it is shown in the middle of a black screen. */
    uint32_t surface_size;   /**< Bytes of VRAM in which the picture is put together, some rows at a
                              * time; 0: half of it. The rest keeps letters, corners, shadows and
                              * images. With less than half, more of them stay there, but more
                              * moving things are cut by the display. */
    uint32_t reserve;        /**< Bytes at the end of VRAM that the driver leaves to you, for
                              * example for sound. See lv_picogpu_reserved(). */
    bool dither;             /**< Spread the rounding of colors, on profiles with fewer than 65,536 */
    bool allow_tearing;      /**< Do not wait for the display to be elsewhere */
    uint8_t pixel_format;    /**< GPU_PIXEL_FORMAT_*, for example GPU_PIXEL_FORMAT_INDEX4; 0: the
                              * one that the profile starts with */
    const uint16_t * palette; /**< RGB565 colors for an INDEX format; NULL: the GPU's own. They have
                              * to stay in memory. The first one also surrounds a small screen. */
    uint16_t palette_size;   /**< Number of colors */
    uint32_t list_size;      /**< Bytes that the list of drawing commands may grow to in the host's
                              * memory; 0: 32 KB. If it is full, LVGL draws smaller areas. */
} lv_picogpu_config_t;

/** Set up the GPU and create a display on it. Call after lv_init() and the port's
 * init function.
 * @return NULL if the GPU does not answer or its firmware is too old */
lv_display_t * lv_picogpu_create(const lv_picogpu_port_t * port, const lv_picogpu_config_t * config);

/** Around calls of gpu_* functions while the display exists */
void lv_picogpu_lock(void);
void lv_picogpu_unlock(void);

void lv_picogpu_set_dither(bool on);

/** Switch the display to another profile, resolution or palette at runtime.
 * @return false if the GPU rejected the profile; the previous configuration is restored */
bool lv_picogpu_reconfigure(const lv_picogpu_config_t * config);

/** Update the active palette of an indexed profile without reconfiguring the display */
void lv_picogpu_set_palette(const uint16_t * palette, uint16_t count);

/** Offset of the part of VRAM that the configuration reserves. After the GPU was reset
 * its contents are gone; lv_picogpu_stats_t.restarts tells. */
uint32_t lv_picogpu_reserved(void);

/** Stop drawing: the program has the GPU for itself until lv_picogpu_resume(), with
 * any profile and all of VRAM. LVGL goes on, but its picture does not change. The host
 * SDK sends each command at once then, unless the program calls gpu_batch_begin(). */
void lv_picogpu_suspend(void);

/** Set the display's profile again and draw everything.
 * @return false if the GPU does not answer. The display comes back when it does. */
bool lv_picogpu_resume(void);

/** Counters since the start, for tuning and tests */
typedef struct {
    uint32_t refreshes;
    uint32_t areas;          /**< bands of rows that were drawn off-screen and copied */
    uint32_t tasks;          /**< LVGL draw tasks */
    uint32_t slow_tasks;     /**< tasks for which LVGL computed the pixels, and the GPU only blended */
    uint32_t vram_hits;      /**< things found in VRAM... */
    uint32_t vram_misses;    /**< ...or uploaded */
    uint32_t upload_bytes;
    uint32_t lost_transfers; /**< damaged on the wire: everything was drawn again */
    uint32_t restarts;       /**< the GPU had been reset and was set up again */
    uint32_t passes;         /**< times that LVGL went through its widgets */
    uint32_t spills;         /**< passes that needed too much memory, so that a part was drawn again */
    uint32_t list_bytes;     /**< most that the list of commands has held */
} lv_picogpu_stats_t;

const lv_picogpu_stats_t * lv_picogpu_get_stats(void);

#ifdef __cplusplus
} /*extern "C"*/
#endif

#endif /*LV_PICOGPU_H*/
