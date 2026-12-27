#!/usr/bin/env python3
"""Compare the driver's pictures with those of LVGL's own renderer. No hardware needed.

    python test/run.py --lvgl PATH    # an LVGL 9.5 folder, e.g. .pio/libdeps/*/lvgl

Both run on this PC: the driver talks to the PicoGPU firmware's own drawing code,
taken from ../PicoGPU. Needs the Zig compiler (zig) and Python with Pillow.
"""
import argparse, concurrent.futures as cf, pathlib, sys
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

names = [f"{theme}-{scene}-{i}" for theme in ("dark", "light") for scene in SCENES for i in range(6)]
SMALL = {"Multiple ARGB images": (150, 0), "Rotated ARGB images": (900, 250), "Containers": (150, 0), "Containers with overlay": (150, 0),
         "Containers with opa": (700, 0), "Containers with opa_layer": (700, 0), "Containers with scrolling": (200, 0), "Widgets demo": (100, 0),
         "Gradients": (10, 0), "Faded widgets": (12000, 0), "Turned widgets": (1400, 550), "Turned button": (450, 230), "Clipped widgets": (300, 5), "Portraits": (4000, 0)}


def widgets(say):
    exe = harness.build("widgets", a.lvgl, a.picogpu, harness.HERE, [harness.HERE / "widgets.c"])
    return harness.compare(exe, LIMITS, names, shots=a.shots, say=say)


def scenes(say):
    """Those of the benchmark"""
    bench = harness.HERE / "benchmark"
    demos = a.lvgl.resolve() / "demos"
    sources = [harness.HERE / "scenes_pc.c", bench / "src/scenes.c", demos / "lv_demos.c", *(demos / "widgets").glob("*.c"),
               *(demos / "widgets/assets").glob("*.c"), *(demos / "benchmark/assets").glob("img*.c")]
    exe = harness.build("scenes", a.lvgl, a.picogpu, bench / "include", sources, flags=[f"-I{demos.parent}", "-DHOST_HEIGHT=480"])
    return harness.compare(exe, SMALL, shots=a.shots, H=480, say=say)


# Both at the same time; what they print does not mix
with cf.ThreadPoolExecutor(2) as ex:
    texts = [[], []]
    results = [ex.submit(f, lambda *l, t=t: t.append(" ".join(map(str, l)))) for f, t in zip((widgets, scenes), texts)]
    ok = True
    for r, t in zip(results, texts):
        try:
            ok &= r.result()
        except SystemExit as e:
            ok = False
            t.append(str(e))
        print("\n".join(t))
print("PASS" if ok else "FAIL")
sys.exit(not ok)
