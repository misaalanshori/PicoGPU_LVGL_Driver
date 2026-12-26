#!/usr/bin/env python3
"""Compare the driver's pictures with those of LVGL's own renderer. No hardware needed.

    python test/run.py --lvgl PATH    # an LVGL 9.5 folder, e.g. .pio/libdeps/*/lvgl

Both run on this PC: the driver talks to the PicoGPU firmware's own drawing code,
taken from ../PicoGPU. Needs the Zig compiler (zig) and Python with Pillow.
"""
import argparse, pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import harness

ap = argparse.ArgumentParser()
ap.add_argument("--lvgl", type=pathlib.Path, required=True)
ap.add_argument("--picogpu", type=pathlib.Path, default=harness.ROOT.parent / "PicoGPU")
ap.add_argument("--shots", action="store_true", help="also save all pictures to test/out")
a = ap.parse_args()

# LVGL blends 32-bit pixels with other formulas than 16-bit ones, and where it samples
# scaled and rotated images depends a little on the size of its buffer
LIMITS = {"indexed": (700, 0), "images": (2300, 160), "widgets": (700, 40), "crowded": (700, 130)}
SCENES = ("shapes", "shadows", "texts", "indexed", "images", "widgets", "crowded")

exe = harness.build("widgets", a.lvgl, a.picogpu, harness.HERE, [harness.HERE / "widgets.c"])
names = [f"{theme}-{scene}-{i}" for theme in ("dark", "light") for scene in SCENES for i in range(6)]
ok = harness.compare(exe, LIMITS, names, shots=a.shots)
sys.exit(not ok)
