// Draws some pictures of each scene as fast as possible and prints the time for one:
// all of it, and how much of that the ESP32 stood still because of the GPU or the SPI.
#include <Arduino.h>
#include "driver/spi_master.h"
#include "lv_picogpu_esp32.h"
#include "profile.h"
#include "scenes.h"

SET_LOOP_TASK_STACK_SIZE(16 * 1024);

enum { WARM_UP = 6, PICTURES = 60, LONGEST = 2500000 /*us for a scene*/, STEP = 33 /*ms on LVGL's clock*/ };

static uint32_t s_now;

// The linker puts these in front of what the driver calls when it has to wait
static uint32_t s_waited;
extern "C" {
void __real_gpu_hal_delay_us(uint32_t us);
void __wrap_gpu_hal_delay_us(uint32_t us) {
    const uint32_t from = micros();
    __real_gpu_hal_delay_us(us);
    s_waited += micros() - from;
}
esp_err_t __real_spi_device_get_trans_result(spi_device_handle_t h, spi_transaction_t **t, TickType_t ticks);
esp_err_t __wrap_spi_device_get_trans_result(spi_device_handle_t h, spi_transaction_t **t, TickType_t ticks) {
    const uint32_t from = micros();
    const esp_err_t e = __real_spi_device_get_trans_result(h, t, ticks);
    s_waited += micros() - from;
    return e;
}
}

// From the first widget to the last command: what a display driver has an influence on
static uint32_t s_drawing;
static void drawing_cb(lv_event_t *e) {
    s_drawing += lv_event_get_code(e) == LV_EVENT_RENDER_START ? 0u - micros() : micros();
}

static void picture(void) {
    s_now += STEP;
    scenes_step();
    lv_timer_handler();
}

// Until the GPU has drawn everything
static void finish(void) {
    lv_picogpu_lock();
    gpu_get_status();
    lv_picogpu_unlock();
}

static void measure(int scene) {
    scenes_open(scene);
    for (int i = 0; i < WARM_UP; i++) picture();
    finish();
    const lv_picogpu_stats_t before = *lv_picogpu_get_stats();
    s_waited = s_drawing = 0;
    profile_start();
    const uint32_t from = micros();
    float n = 0;
    while (n < PICTURES && micros() - from < LONGEST) { picture(); n++; }
    const uint32_t mine = micros() - from - s_waited, drawing = s_drawing;
    finish();
    const uint32_t all = micros() - from;
    const lv_picogpu_stats_t *now = lv_picogpu_get_stats();
    printf("[LVGL] %-26s %8.2f ms, host %7.2f ms, drawing %7.2f ms, areas %5.1f, tasks %6.1f, slow %6.1f, uploads %6.1f, %8.0f bytes, lost %u\r\n",
           scenes_name(scene), all / n / 1000, mine / n / 1000, drawing / n / 1000, (now->areas - before.areas) / n, (now->tasks - before.tasks) / n,
           (now->slow_tasks - before.slow_tasks) / n, (now->vram_misses - before.vram_misses) / n, (now->upload_bytes - before.upload_bytes) / n, (unsigned)now->lost_transfers);
    profile_print();
}

void setup() {
    Serial.begin(115200);
    Serial.setTxTimeoutMs(20);
    FILE *out = funopen(nullptr, nullptr, [](void *, const char *text, int len) { Serial.write((const uint8_t *)text, (size_t)len); return len; }, nullptr, nullptr);
    setvbuf(out, nullptr, _IOLBF, 256);
    stdout = out;
    delay(300);

    lv_init();
    lv_tick_set_cb([]() { return s_now; });
    const lv_picogpu_esp32_config_t wiring = LV_PICOGPU_ESP32_CONFIG_DEFAULT();
    const lv_picogpu_port_t *port = lv_picogpu_esp32_init(&wiring);
    lv_picogpu_config_t config = {};
    config.profile = GPU_PROFILE_640x480_SINGLE;
    config.hor_res = 640;
    config.ver_res = 480;
#ifdef SURFACE
    config.surface_size = SURFACE;
#endif
    config.allow_tearing = true; // the display would only add its 60 Hz to the numbers
    if (!port || !lv_picogpu_create(port, &config)) { printf("[LVGL] no PicoGPU\r\n"); return; }
    lv_display_add_event_cb(lv_display_get_default(), drawing_cb, LV_EVENT_RENDER_START, nullptr);
    lv_display_add_event_cb(lv_display_get_default(), drawing_cb, LV_EVENT_RENDER_READY, nullptr);
    printf("[LVGL] SPI at %.1f MHz, heap %u\r\n", lv_picogpu_esp32_clock() / 1e6, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

// A line starts it. It says which scenes: those with this text in their name, "" for all
void loop() {
    static char line[32];
    static size_t used;
    delay(5);
    if (!lv_picogpu_esp32_clock() || !Serial.available()) return;
    const char c = (char)Serial.read();
    if (c != '\n') { if (used < sizeof line - 1) line[used++] = c; return; }
    line[used] = 0;
    used = 0;
    for (int i = 0; i < scenes_count(); i++) if (strstr(scenes_name(i), line)) measure(i);
    printf("[LVGL] done, heap %u\r\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}
