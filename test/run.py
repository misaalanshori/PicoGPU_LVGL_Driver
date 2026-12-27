#!/usr/bin/env python3
"""Compare the driver's pictures with those of LVGL's own renderer. No hardware needed.

    python test/run.py --lvgl PATH    # an LVGL 9.5 folder, e.g. .pio/libdeps/*/lvgl

Both run on this PC: the driver talks to the PicoGPU firmware's own drawing code,
taken from ../PicoGPU. Needs the Zig compiler (zig) and Python with Pillow.
"""
import argparse, concurrent.futures as cf, os, pathlib, subprocess, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import harness

ap = argparse.ArgumentParser()
ap.add_argument("--lvgl", type=pathlib.Path, required=True)
ap.add_argument("--picogpu", type=pathlib.Path, default=harness.ROOT.parent / "PicoGPU")
ap.add_argument("--shots", action="store_true", help="also save all pictures to test/out")
ap.add_argument("--seeds", default="1-40", help="of the random widgets, e.g. 1-200")
a = ap.parse_args()

# LVGL blends 32-bit pixels with other formulas than 16-bit ones, and where it samples
# scaled and rotated images depends a little on the size of its buffer
LIMITS = {"indexed": (700, 0), "images": (2300, 160), "widgets": (700, 40), "crowded": (700, 130)}
SCENES = ("shapes", "shadows", "texts", "indexed", "images", "widgets", "crowded")

names = [f"{theme}-{scene}-{i}" for theme in ("dark", "light") for scene in SCENES for i in range(6)]
SMALL = {"Multiple ARGB images": (150, 0), "Rotated ARGB images": (700, 180), "Containers": (150, 0), "Containers with overlay": (150, 0),
         "Containers with opa": (700, 0), "Containers with opa_layer": (700, 0), "Containers with scrolling": (200, 0), "Widgets demo": (100, 0),
         "Gradients": (10, 0), "Faded widgets": (12000, 0), "Turned widgets": (1000, 300), "Turned button": (450, 120), "Clipped widgets": (300, 5), "Portraits": (4000, 0)}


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


# Random widgets: how many pixels may be off by one step, and how many by more. A few always
# are: they also change if LVGL's renderer gets another size of buffer.
RANDOM = {"plain": (60000, 4), "random": (60000, 1500)}
SCARCE = [("", {}), ("-vram", {"VRAM": "44000"}), ("-list", {"LIST": "1500"})]  # also with far too little memory


def anything(say):
    exe = harness.build("random", a.lvgl, a.picogpu, harness.HERE, [harness.HERE / "random.c"])
    cases = [(kind, tag, {**env, "SEEDS": a.seeds, **({"PLAIN": "1"} if kind == "plain" else {})}) for kind in RANDOM for tag, env in SCARCE]

    def one(case):
        kind, tag, env = case
        lines = []
        ok = harness.compare(exe, RANDOM, shots=a.shots, H=360, say=lambda *l: lines.append(" ".join(map(str, l))), env=env, tag=f"-{kind}{tag}")
        return ok, [f"{kind}{tag}:", *lines]

    with cf.ThreadPoolExecutor(3) as ex:
        results = list(ex.map(one, cases))
    for _, lines in results:
        say("\n".join(lines))
    # Too little memory for LVGL's layers, and what no renderer can do: it has to go on
    try:
        r = subprocess.run([exe, "gpu", harness.OUT / "scarce.bin"], env={**os.environ, "SEEDS": a.seeds, "EAT": "340000", "ODD": "1"}, capture_output=True, text=True, errors="replace", timeout=100)
        say(f"random, little memory and odd styles: {r.stdout.count('no memory for a layer')} gaps, {'PASS' if r.returncode == 0 else f'FAIL, code {r.returncode}'}")
        results.append((r.returncode == 0, []))
    except subprocess.TimeoutExpired:
        say("random, little memory and odd styles: FAIL, it hangs")
        results.append((False, []))
    return all(ok for ok, _ in results)


# All at the same time; what they print does not mix
PARTS = (widgets, scenes, anything)
with cf.ThreadPoolExecutor(len(PARTS)) as ex:
    texts = [[] for _ in PARTS]
    results = [ex.submit(f, lambda *l, t=t: t.append(" ".join(map(str, l)))) for f, t in zip(PARTS, texts)]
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
