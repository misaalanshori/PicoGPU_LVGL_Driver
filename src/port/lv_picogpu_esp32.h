/**
 * @file lv_picogpu_esp32.h
 * Connects the driver to a PicoGPU wired to an ESP32-S3. Uses the ESP-IDF SPI
 * driver, which the Arduino core contains too.
 */
#ifndef LV_PICOGPU_ESP32_H
#define LV_PICOGPU_ESP32_H

#include "lv_picogpu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int8_t mosi, sck, miso, cs, dc, busy, te, reset;
    uint32_t write_hz;  /**< Highest SPI clock to try: up to 80 MHz. The init function measures
                         * the wiring and takes the fastest one without errors. */
    uint32_t read_hz;   /**< Clock for the few bytes that come back */
} lv_picogpu_esp32_config_t;

/** The wiring of PicoGPU_Demo. These are SPI2's direct pins, needed for 40 MHz and more. */
#define LV_PICOGPU_ESP32_CONFIG_DEFAULT() { \
        .mosi = 11, .sck = 12, .miso = 13, .cs = 10, .dc = 9, .busy = 8, .te = 3, .reset = 4, \
        .write_hz = 80000000, .read_hz = 8000000, \
    }

/** Reset the GPU, wait for it and measure the wiring.
 * @return NULL if the GPU does not answer */
const lv_picogpu_port_t * lv_picogpu_esp32_init(const lv_picogpu_esp32_config_t * config);

/** Pictures that the display has shown since the init function (60 per second) */
uint32_t lv_picogpu_esp32_frame_count(void);

/** When the last one was finished, from esp_timer_get_time() */
int64_t lv_picogpu_esp32_frame_time(void);

/** Pull the GPU's RESET pin and wait until it answers. For a program that has called
 * lv_picogpu_suspend(). */
bool lv_picogpu_esp32_reset(void);

/** The SPI clock in use */
uint32_t lv_picogpu_esp32_clock(void);

#ifdef __cplusplus
} /*extern "C"*/
#endif

#endif /*LV_PICOGPU_ESP32_H*/
