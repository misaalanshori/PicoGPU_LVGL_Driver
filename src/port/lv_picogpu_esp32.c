/**
 * @file lv_picogpu_esp32.c
 * See lv_picogpu_esp32.h.
 *
 * Commands go out with DMA from two buffers in turn: while one is on the wire,
 * LVGL fills the other. CS is raised in the interrupt at the end of a transfer,
 * so that the GPU can start on it whatever the CPU is doing.
 */
#if defined(ESP_PLATFORM)

#include "lv_picogpu_esp32.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>

static const char * TAG = "picogpu";

static lv_picogpu_esp32_config_t cfg;
static spi_device_handle_t writer, reader;
static spi_transaction_t in_flight;
static bool flying;
static uint32_t clock_hz;
static volatile uint32_t frames;
static volatile int64_t frame_time;
static SemaphoreHandle_t mutex;

DMA_ATTR static uint8_t buffers[2][(GPU_BATCH_MAX + 3) & ~3u];

/*=====================
 * Interrupts
 *====================*/
static void IRAM_ATTR transfer_done(spi_transaction_t * t)
{
    if(t->user) gpio_set_level(cfg.cs, 1);
}

static void IRAM_ATTR te_isr(void * arg)
{
    (void)arg;
    frames++;
    frame_time = esp_timer_get_time();
}

/*=====================
 * gpu_hal_*
 *====================*/
static void wait_for_dma(void)
{
    if(!flying) return;
    spi_transaction_t * done;
    spi_device_get_trans_result(writer, &done, portMAX_DELAY);
    flying = false;
}

static void transfer(spi_device_handle_t dev, const uint8_t * tx, uint8_t * rx, uint32_t len)
{
    /*The DMA can only reach some of the memory, so everything passes a buffer
     *that it can. This is the slow way for queries and before batches are used.*/
    static DMA_ATTR uint8_t bounce[256];
    while(len > 0) {
        const uint32_t n = len < sizeof(bounce) ? len : sizeof(bounce);
        spi_transaction_t t;
        memset(&t, 0, sizeof(t));
        t.length = n * 8;
        t.tx_buffer = bounce;
        if(tx) memcpy(bounce, tx, n);
        else memset(bounce, 0, n);
        if(rx) t.rx_buffer = bounce;
        spi_device_polling_transmit(dev, &t);
        if(rx) memcpy(rx, bounce, n);
        if(tx) tx += n;
        if(rx) rx += n;
        len -= n;
    }
}

void gpu_hal_spi_write(const uint8_t * data, uint32_t len)
{
    transfer(writer, data, NULL, len);
}

void gpu_hal_spi_read(uint8_t * buf, uint32_t len)
{
    transfer(reader, NULL, buf, len);
}

void gpu_hal_cs_assert(void)
{
    wait_for_dma();
    gpio_set_level(cfg.cs, 0);
}

void gpu_hal_cs_deassert(void)
{
    gpio_set_level(cfg.cs, 1);
}

/*BUSY is usually over in microseconds, so the SDK looks at it every 2 us at first. If it takes
 *longer the GPU has a lot to draw, and other tasks can have the CPU until BUSY falls.*/
static SemaphoreHandle_t not_busy;

static void IRAM_ATTR busy_isr(void * arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    gpio_intr_disable(cfg.busy);
    xSemaphoreGiveFromISR(not_busy, &woken);
    if(woken) portYIELD_FROM_ISR();
}

bool gpu_hal_busy(void)
{
    wait_for_dma(); /*BUSY means nothing before the end of the transfer*/
    return gpio_get_level(cfg.busy) != 0;
}

void gpu_hal_delay_us(uint32_t us)
{
    static int64_t ahead; /*the SDK adds up what it waits, so it has to be right on average*/
    if(us >= 1000) { /*between two attempts to find a GPU that is starting*/
        vTaskDelay(pdMS_TO_TICKS(us / 1000));
        return;
    }
    if(us < 10 || not_busy == NULL) {
        esp_rom_delay_us(us);
        return;
    }
    if(ahead >= us) {
        ahead -= us;
        return;
    }
    const int64_t from = esp_timer_get_time();
    xSemaphoreTake(not_busy, 0);
    gpio_intr_enable(cfg.busy);
    /*It may have fallen just before that*/
    if(gpio_get_level(cfg.busy) != 0) xSemaphoreTake(not_busy, 1);
    gpio_intr_disable(cfg.busy);
    ahead += esp_timer_get_time() - from - us;
    if(ahead < 0) ahead = 0;
}

static uint8_t * send(uint8_t * buf, uint32_t len)
{
    wait_for_dma();
    if(len == 0) return buf;
    gpu_wait_not_busy(0);
    gpio_set_level(cfg.cs, 0);
    memset(&in_flight, 0, sizeof(in_flight));
    in_flight.length = len * 8;
    in_flight.tx_buffer = buf;
    in_flight.user = &in_flight; /*raise CS*/
    flying = spi_device_queue_trans(writer, &in_flight, portMAX_DELAY) == ESP_OK;
    if(!flying) gpio_set_level(cfg.cs, 1);
    return buf == buffers[0] ? buffers[1] : buffers[0];
}

static void lock(void)
{
    xSemaphoreTakeRecursive(mutex, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGiveRecursive(mutex);
}

/*The part of the flash where the program keeps its constants, among them most images*/
extern int _rodata_start, _rodata_end;
static bool is_constant(const void * data)
{
    return data >= (const void *)&_rodata_start && data < (const void *)&_rodata_end;
}

/*=====================
 * Start
 *====================*/
static spi_device_handle_t add_device(uint32_t hz)
{
    spi_device_interface_config_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.clock_speed_hz = (int)hz;
    dev.mode = 0;
    dev.spics_io_num = -1;
    dev.queue_size = 1;
    dev.post_cb = transfer_done;
    spi_device_handle_t h = NULL;
    spi_bus_add_device(SPI2_HOST, &dev, &h);
    return h;
}

static void set_write_clock(uint32_t hz)
{
    if(writer) spi_bus_remove_device(writer);
    writer = add_device(hz);
    clock_hz = hz;
}

/*The GPU has to know when clocks come fast, and learns it at one that always works*/
#define KNOWN_CLOCK 40000000u /*what it expects otherwise*/
static bool announce(uint32_t hz)
{
    set_write_clock(2000000);
    const bool ok = gpu_set_link_clock(hz);
    set_write_clock(hz);
    return ok || hz <= KNOWN_CLOCK;
}

static void link_trouble(bool restarted)
{
    static uint32_t damages;
    if(clock_hz <= KNOWN_CLOCK) return;
    wait_for_dma();
    if(restarted) announce(clock_hz);
    else if(++damages == 3) {
        ESP_LOGW(TAG, "damaged transfers at %.0f MHz: going on with %.0f", clock_hz / 1e6, KNOWN_CLOCK / 1e6);
        announce(KNOWN_CLOCK);
    }
}

/*What wiring finds hardest: data that changes with every clock, long runs with a
 *single change, and noise*/
static bool clock_works(uint32_t hz)
{
    static uint8_t probe[1024];
    static uint32_t noise = 0x1234567;
    if(!announce(hz)) return false;
    /*Above that a rare error must not slip through*/
    const int packets = hz > KNOWN_CLOCK ? 600 : 60;
    for(int n = 0; n < packets; n++) {
        for(uint32_t i = 0; i < sizeof(probe); i++) {
            noise ^= noise << 13;
            noise ^= noise >> 17;
            noise ^= noise << 5;
            probe[i] = n % 3 == 0 ? (i & 1 ? 0xAA : 0x55) : n % 3 == 1 ? (i & 1 ? 0xFF : 0x00) : (uint8_t)noise;
        }
        if(gpu_link_probe(probe, sizeof(probe)) != GPU_LINK_OK) return false;
    }
    return true;
}

const lv_picogpu_port_t * lv_picogpu_esp32_init(const lv_picogpu_esp32_config_t * config)
{
    static const uint32_t clocks[] = { 80000000, 40000000, 26666666, 20000000, 16000000, 13333333, 10000000, 8000000, 5000000, 2000000 };
    static const lv_picogpu_port_t port = {
        .buffer = buffers[0], .buffer_size = GPU_BATCH_MAX, .send = send, .lock = lock, .unlock = unlock, .link_trouble = link_trouble,
        .is_constant = is_constant,
    };
    cfg = *config;
    mutex = xSemaphoreCreateRecursiveMutex();

    gpio_set_level(cfg.cs, 1);
    gpio_set_level(cfg.dc, 1);
    gpio_set_level(cfg.reset, 1);
    gpio_config_t io = { .pin_bit_mask = 1ull << cfg.cs | 1ull << cfg.dc | 1ull << cfg.reset, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&io);
    io = (gpio_config_t) { .pin_bit_mask = 1ull << cfg.busy | 1ull << cfg.te, .mode = GPIO_MODE_INPUT };
    gpio_config(&io);

    const spi_bus_config_t bus = {
        .mosi_io_num = cfg.mosi, .miso_io_num = cfg.miso, .sclk_io_num = cfg.sck, .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = sizeof(buffers[0]),
    };
    if(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        ESP_LOGE(TAG, "SPI2 is in use");
        return NULL;
    }
    /*Full strength makes jumper wires ring*/
    const int8_t outputs[] = { cfg.sck, cfg.mosi, cfg.cs, cfg.dc, cfg.reset };
    for(uint32_t i = 0; i < sizeof(outputs); i++) gpio_set_drive_capability(outputs[i], GPIO_DRIVE_CAP_1);

    reader = add_device(cfg.read_hz);
    set_write_clock(2000000);

    gpio_set_intr_type(cfg.te, GPIO_INTR_POSEDGE);
    gpio_set_intr_type(cfg.busy, GPIO_INTR_NEGEDGE);
    gpio_install_isr_service(0); /*it is no problem if the application did already*/
    gpio_isr_handler_add(cfg.te, te_isr, NULL);
    gpio_isr_handler_add(cfg.busy, busy_isr, NULL);
    gpio_intr_disable(cfg.busy);
    not_busy = xSemaphoreCreateBinary();

    /*A known state, also if only the ESP32 has been restarted*/
    if(!lv_picogpu_esp32_reset()) {
        ESP_LOGE(TAG, "no answer from the GPU: check its power and the wires");
        return NULL;
    }

    for(uint32_t i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
        if(clocks[i] <= cfg.write_hz && clock_works(clocks[i])) break;
    }
    ESP_LOGI(TAG, "SPI at %.1f MHz", clock_hz / 1e6);
    if(clock_hz < cfg.write_hz) ESP_LOGW(TAG, "the wiring does not allow the configured %.1f MHz", cfg.write_hz / 1e6);

    return &port;
}

bool lv_picogpu_esp32_reset(void)
{
    gpio_set_level(cfg.reset, 0);
    esp_rom_delay_us(200);
    gpio_set_level(cfg.reset, 1);
    return gpu_wait_ready(15000); /*if both boards were switched on together it is still booting*/
}

int64_t lv_picogpu_esp32_frame_time(void)
{
    return frame_time;
}

uint32_t lv_picogpu_esp32_frame_count(void)
{
    return frames;
}

uint32_t lv_picogpu_esp32_clock(void)
{
    return clock_hz;
}

#endif /*ESP_PLATFORM*/
