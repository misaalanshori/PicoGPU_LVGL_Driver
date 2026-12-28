# PicoGPU_LVGL_Driver

[LVGL](https://lvgl.io) 9.5 on a [PicoGPU](https://github.com/misaalanshori/PicoGPU),
an RP2350 that draws and shows the picture on an HDMI monitor. LVGL normally computes
every pixel on the CPU. With this driver most of its drawing tasks become short
commands over SPI, and the CPU has time for the rest of your program.

[PicoGPU_LVGL_Demo](https://github.com/misaalanshori/PicoGPU_LVGL_Demo) is a complete program that uses it.

## Use it

You need a PicoGPU with firmware 1.3.0 or newer. On an ESP32-S3 with PlatformIO, with
this folder next to your project:

```ini
lib_deps =
    symlink://../PicoGPU_LVGL_Driver
    lvgl/lvgl@9.5.0
```

```c
#include "lv_picogpu_esp32.h"

void setup(void) {
    lv_init();
    lv_tick_set_cb(millis);

    const lv_picogpu_esp32_config_t wiring = LV_PICOGPU_ESP32_CONFIG_DEFAULT();
    const lv_picogpu_config_t config = {
        .profile = GPU_PROFILE_640x480_SINGLE,
        .hor_res = 640,
        .ver_res = 480,
    };
    lv_display_t *disp = lv_picogpu_create(lv_picogpu_esp32_init(&wiring), &config);
    if (!disp) return;  // no GPU found

    // from here on ordinary LVGL
}

void loop(void) {
    lv_timer_handler();
    delay(1);
}
```

In `lv_conf.h`, set `LV_COLOR_DEPTH` to 16 (the driver draws in RGB565, also when the
screen has 8 bits per pixel) and leave `LV_USE_DRAW_SW` and
`LV_DRAW_SW_SUPPORT_RGB565_SWAPPED` on, as they are by default: LVGL's own renderer
helps with what the GPU cannot do.

`LV_PICOGPU_ESP32_CONFIG_DEFAULT()` is the wiring of [PicoGPU_Demo](https://github.com/misaalanshori/PicoGPU_Demo#esp32-s3--rp2350); [PicoGPU's pin table](https://github.com/misaalanshori/PicoGPU#pin-assignment) has the GPU's side.
At the start the driver measures the wires and takes the fastest SPI clock without
errors, up to 80 MHz (40 with firmware older than 1.5.0).

For sound or uploads next to LVGL, call the PicoGPU functions (`gpu_*`) between
`lv_picogpu_lock()` and `lv_picogpu_unlock()`. `reserve` in the configuration keeps a part
of the GPU's memory for you.

Other resolutions are a matter of `profile`, `hor_res` and `ver_res`. The larger the
picture, the fewer colors it has, and the less memory is left to put it together. These
work well; the [list of all profiles](https://github.com/misaalanshori/PicoGPU#output-profiles)
has the others:

| Profile | Screen | Colors | VRAM |
|---|---|---|---|
| `GPU_PROFILE_480x270_16BPP` | 480x270, in a 1920x1080 signal at 30 Hz | 65,536 | 171 KB |
| `GPU_PROFILE_400x300_16BPP` | 400x300 | 65,536 | 201 KB |
| `GPU_PROFILE_640x480_SINGLE` | 640x480 | 256 | 139 KB |
| `GPU_PROFILE_640x360_SINGLE` | 640x360, in a 1280x720 signal | 256 | 216 KB |
| `GPU_PROFILE_800x600_4BPP` | 800x600 | 16 | 191 KB |
| `GPU_PROFILE_1280x720_2BPP` | 1280x720 | 4 | 201 KB |

All but the two with 640 columns need firmware 1.4.0 or newer.

Do not take the `..._DEFERRED` profiles. The driver already draws off-screen, and it would
have to wait for the display before almost every upload.

With `dither` 16 colors look like many more. They can be your own, and then a theme in few
colors needs no dithering at all:

```c
static const uint16_t colors[16] = { 0x0000, 0xFFFF, 0x2A6F, 0xFD20, /* ... RGB565 */ };
const lv_picogpu_config_t config = {
    .profile = GPU_PROFILE_800x600_4BPP, .hor_res = 800, .ver_res = 600, .dither = true,
    .pixel_format = GPU_PIXEL_FORMAT_INDEX4, .palette = colors, .palette_size = 16,
};
```

## Make it faster

On an ESP32-S3 it is mostly the CPU that sets the pace, because LVGL looks up styles and
lays out text for every picture. Two things help a lot.

**Fast code.** The program runs from flash through a cache of 16 KB, but LVGL's most used
functions are several times that. A build script puts them into RAM:

```ini
extra_scripts = post:../PicoGPU_LVGL_Driver/tools/fast_code.py
custom_fast_code = 24        ; KB of RAM
```

| Time for one picture | Before 1.3.0 | 1.3.0 | with 24 KB of fast code | with 48 KB |
|---|---:|---:|---:|---:|
| 12 numbers change | 29.4 ms | 19.6 | 10.1 | 9.3 |
| A page with 12 cards slides past | 41.4 ms | 24.4 | 14.2 | 13.3 |
| LVGL's widgets demo | 89.6 ms | 56.0 | 37.5 | 35.4 |
| Chart with 3 x 60 points | 70.4 ms | 9.2 | 8.7 | 8.5 |
| 6 transparent cards | 112.5 ms | 21.2 | 10.3 | 10.1 |
| Lists with round corners scroll | 76.8 ms | 33.9 | 15.6 | 14.5 |
| Average of 28 scenes | 22.7 ms | 12.2 | 8.8 | 8.1 |

Measured with `test/benchmark` on 640x480 with firmware 1.7.1, without waiting for the
display. Leave enough RAM for the rest: Wi-Fi wants 30 KB or more.

**Settings in `lv_conf.h`:**

| | |
|---|---|
| `LV_OBJ_STYLE_CACHE 1` | Up to 10 % less time, for 8 bytes per widget |
| `LV_DRAW_LAYER_SIMPLE_BUF_SIZE (100 * 1024)` | Up to a quarter less for transparent widgets, because LVGL divides them into fewer pieces. Only if the GPU cannot draw one, LVGL needs that much of its memory |

The driver itself uses about 35 KB of RAM, and its list of commands grows to 32 KB if a
picture needs that. `list_size` in the configuration sets another limit.

## Borrow the GPU

To draw something without LVGL, for example in another video profile, borrow the GPU:

```c
lv_picogpu_suspend();
gpu_system_config(GPU_PROFILE_320x240_DOUBLE, GPU_RESERVE_VM_NO);
// draw whatever you like
lv_picogpu_resume();   // LVGL's picture comes back
```

## What the GPU does

| LVGL draws | How |
|---|---|
| Rectangles, with opacity | One command each |
| Text | Each letter is sent once and stays in the GPU's memory; then 10 bytes per letter |
| Dots, knobs, short lines, rings | Like letters |
| Rounded corners, borders, shadows | LVGL computes a small example of the shape once. The GPU draws the corners from it and fills the rest |
| Horizontal and vertical gradients | One line of colors is sent once, and the GPU stretches it |
| Images, also scaled, rotated or transparent | Sent once, and again only the rows whose pixels changed. Of large images only the strips that can be seen. The GPU scales, rotates and blends |
| Images with round corners or another color | LVGL computes them once, then they are images like others |
| QR codes and other images of two colors | A rectangle, and the second color through a mask that is sent once |
| Transparent widgets, round corners that cut off what is inside | The GPU draws the widget on a copy of what is behind it, and blends that over the original |
| Rotated and scaled widgets | LVGL draws the widget once. As long as only its angle or size changes, the GPU turns what it has |
| Moving arcs, long diagonal lines, triangles, other gradients | LVGL computes the shape, the GPU blends it |

LVGL goes through its widgets once for each picture. What it draws becomes a list of
commands, which is then played for a band of some 50 rows at a time: each band is put
together out of sight in the GPU's memory and copied to the screen while the display is
elsewhere. So nothing flickers, even though the profile with 640x480 has room for only one
picture. If several places change, LVGL draws the whole area around them in one pass if that
is less work, and only the bands of these places are played.

When something large moves, its bands can be one picture apart. `lv_picogpu_config_t` can
switch the waiting off (`allow_tearing`) and spread rounding errors of colors (`dither`).

If a picture needs more memory than there is, LVGL gets smaller areas for a while. That is
slower but looks the same. `spills` in `lv_picogpu_get_stats()` counts these cases.

The driver notices when a transfer was damaged on the wires or the GPU was reset, and
draws everything again. `lv_picogpu_get_stats()` counts such events and shows how much
work went to the GPU.

## Another host than the ESP32

Implement the six `gpu_hal_*` functions of the
[host SDK](https://github.com/misaalanshori/PicoGPU/blob/main/host_sdk/README.md) and fill
an `lv_picogpu_port_t` with a buffer. `test/host.c` is the shortest example,
`src/port/lv_picogpu_esp32.c` one with DMA.

`src/host_sdk` is a copy of `PicoGPU/host_sdk`. Update both together.

## Test

No hardware needed. The test compiles the driver, LVGL and the drawing code of the
PicoGPU firmware for your PC, draws with the driver and with LVGL's own renderer, and
compares the pictures: screens full of widgets, the scenes of the benchmark, and random
widgets with random styles, also with far too little memory. It also loses transfers and
resets the GPU in between.

```powershell
python test/run.py --lvgl ..\PicoGPU_LVGL_Demo\.pio\libdeps\esp32s3\lvgl
python test/run.py --lvgl ... --seeds 1000-1200   # other random widgets
```

Needs `PicoGPU` next to this folder, [Zig](https://ziglang.org), and Python with Pillow.
Shapes, shadows and text come out identical. Transparent widgets can be off by one step of
color, because LVGL mixes theirs with more bits. Scaled and rotated images differ in some
pixels: LVGL's own result depends on the size of its buffer.

The benchmark runs on the board. It shows LVGL's own benchmark and more, and prints the time
for one picture of each scene, how much of it the ESP32 works, and with `--profile` in which
functions:

```powershell
pio run -d test/benchmark -t upload
python test/benchmark/run.py --save before.txt
python test/benchmark/run.py --compare before.txt
```

## Files

| File | Contents |
|---|---|
| `src/lv_picogpu.h` | Everything a program needs |
| `src/lv_picogpu.c` | Display, how much LVGL draws at a time, recovery |
| `src/lv_picogpu_draw.c` | Drawing tasks to GPU commands |
| `src/lv_picogpu_layer.c` | Transparent and transformed widgets |
| `src/lv_picogpu_list.c` | The list of commands, and playing it band by band |
| `src/lv_picogpu_blend.c` | Shapes that LVGL computes and the GPU blends |
| `src/lv_picogpu_vram.c` | What is kept in the GPU's memory |
| `src/port/` | ESP32-S3: SPI with DMA, link test, frame counter |
| `tools/fast_code.py` | LVGL's most used functions into RAM |
| `test/benchmark/` | How fast it is |

## Related Repositories

| Repository | Description |
|---|---|
| [PicoGPU](https://github.com/misaalanshori/PicoGPU) | RP2350 GPU coprocessor firmware, host SDK, and PC timing simulator |
| [PicoGPU_LVGL_Demo](https://github.com/misaalanshori/PicoGPU_LVGL_Demo) | ESP32-S3 LVGL desktop with apps, HDMI sound, web remote, and GPU Lab |
| [PicoGPU_Demo](https://github.com/misaalanshori/PicoGPU_Demo) | ESP32-S3 direct-SDK demo exercising all GPU commands in 18 scenes |
| [pico_hdmi](https://github.com/misaalanshori/pico_hdmi) | RP2350 HSTX DVI/HDMI output library used by PicoGPU |
