"""Builds LVGL programs for this PC and compares both renderers' pictures."""
import concurrent.futures as cf, hashlib, os, pathlib, re, shutil, subprocess, sys, threading

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
OUT = HERE / "out"
W = 640
# 32 bits, like the microcontroller: LVGL's memory pool then holds as much as there
TARGET = ["-target", "x86-windows-gnu" if os.name == "nt" else "x86-linux-musl"]


# Two things in LVGL 9.5 depend on the size of its buffer or on what was in memory before.
# They are corrected here, or both renderers could not be compared:
# - Transparent and transformed widgets of which exactly one row lies in the area that LVGL
#   draws are left out.
# - Some widgets count as covering everything although parts of them are transparent. Their
#   layer is not cleared. With host_always_alpha there is always one with alpha values.
FIXES = {"core/lv_refr.c": [
    ("while(layer_area_act.y2 < layer_area_full.y2) {", "for(layer_area_act.y2--; layer_area_act.y2 < layer_area_full.y2;) {"),
    ("bool area_need_alpha = bitmap_mask_src ||", "extern bool host_always_alpha; bool area_need_alpha = host_always_alpha || bitmap_mask_src ||"),
]}


def run(cmd, env=None):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, encoding="utf8", errors="replace", env={**os.environ, **(env or {})})
    return r.returncode, r.stdout + r.stderr


def compile_all(jobs):
    """jobs: (source, object, flags). Compiles what is older than its source."""
    todo = [j for j in jobs if not j[1].exists() or j[1].stat().st_mtime < j[0].stat().st_mtime]
    with cf.ThreadPoolExecutor(max(2, (os.cpu_count() or 4) - 2)) as ex:
        for (src, _, _), (code, text) in zip(todo, ex.map(lambda j: run(["zig", "cc", *TARGET, *j[2], "-c", "-o", j[1], j[0]]), todo)):
            if code:
                sys.exit(f"{src}:\n{text}")


ONE_AT_A_TIME = threading.Lock()  # programs with the same settings share LVGL's objects


def build(*args, **more):
    with ONE_AT_A_TIME:
        return build_now(*args, **more)


def build_now(name, lvgl, picogpu, conf_dir, sources, flags=(), cpp=()):
    """A program with LVGL, the driver, the GPU's drawing code and `sources`.
    cpp: more flags for those in C++."""
    lvgl, picogpu = lvgl.resolve(), picogpu.resolve()
    conf = (conf_dir / "lv_conf.h").read_bytes()
    lib = OUT / ("lvgl-" + hashlib.sha1(conf + str(lvgl).encode() + repr(FIXES).encode()).hexdigest()[:10])
    obj = OUT / name
    lib.mkdir(parents=True, exist_ok=True)
    shutil.rmtree(obj, ignore_errors=True)
    obj.mkdir(parents=True)
    base = ["-O2", "-w", "-DLV_CONF_INCLUDE_SIMPLE", f"-I{conf_dir}", f"-I{lvgl}", f"-I{lvgl / 'src'}", *flags]
    mine = [*base, f"-I{HERE}", f"-I{ROOT / 'src'}", f"-I{ROOT / 'src/host_sdk'}"]
    gpu = ["-O2", "-w", "-DFEATURE_TARGET_RP2350=1", "-DFEATURE_FPU_PRIMITIVES=1", f"-I{picogpu / 'include'}", f"-I{picogpu / 'src'}"]
    jobs = [(f, lib / (str(f.relative_to(lvgl)).replace(os.sep, "_") + ".o"), base) for f in sorted((lvgl / "src").rglob("*.c"))]
    for path, changes in FIXES.items():
        original = lvgl / "src" / path
        text, fixed = original.read_text(encoding="utf8"), lib / original.name
        for old, new in changes:
            if text.count(old) != 1:
                sys.exit(f"harness.py does not know this version of {path}")
            text = text.replace(old, new)
        if not fixed.exists():
            fixed.write_text(text, encoding="utf8")
        jobs = [(fixed, o, [*flags, f"-I{original.parent}"]) if f == original else (f, o, flags) for f, o, flags in jobs]
    jobs += [(f, obj / (f.name + ".o"), [*mine, *(cpp if f.suffix == ".cpp" else [])]) for f in [HERE / "host.c", *sources, *sorted((ROOT / "src").glob("*.c")), ROOT / "src/host_sdk/gpu_driver.c"]]
    jobs += [(HERE / "gpu.c", obj / "gpu.o", [*gpu, f"-I{HERE}", f"-I{ROOT / 'src/host_sdk'}"])]
    jobs += [(picogpu / "src" / f"{n}.c", obj / (pathlib.Path(n).name + "_fw.o"), gpu) for n in ("graphics/effects", "graphics/primitives", "graphics/primitives_fpu", "graphics/region", "graphics/scissor", "graphics/blit", "graphics/target", "graphics/image", "graphics/palette", "graphics/packed", "assets/vram") if (picogpu / "src" / f"{n}.c").exists()]
    jobs += [(f, obj / "both_cores_fw.o", gpu) for f in [picogpu / "sim/host/both_cores.c"] if f.exists()]  # both cores draw
    compile_all(jobs)
    archive = lib / "lvgl.a"
    objects = sorted(lib.glob("*.o"))
    if not archive.exists() or any(o.stat().st_mtime > archive.stat().st_mtime for o in objects):
        archive.unlink(missing_ok=True)
        rsp = lib / "objects.txt"
        rsp.write_text("\n".join(o.as_posix() for o in objects))
        code, text = run(["zig", "ar", "rcs", archive, f"@{rsp}"])
        if code:
            sys.exit(text)
    exe = OUT / (name + ".exe")
    code, text = run(["zig", "cc", *TARGET, "-O2", "-o", exe, *obj.glob("*.o"), archive])
    if code:
        sys.exit(text)
    return exe


def compare(exe, tolerance, names=None, shots=False, W=640, H=360, say=print, env=None, tag=""):
    """Runs both renderers. tolerance: by the scene's name, how many pixels may
    differ by one step in a channel, and how many by more. Others may not differ.
    names: of the pictures; None if the program prints them as "PICTURE name"."""
    from PIL import Image
    files = {k: OUT / f"{exe.stem}{tag}-{k}.bin" for k in ("sw", "gpu")}
    with cf.ThreadPoolExecutor(2) as ex:
        results = dict(zip(files, ex.map(lambda k: run([exe, k, files[k]], env), files)))
    for k, (code, text) in results.items():
        lines = text.strip().splitlines()
        found = [l.split(maxsplit=1)[1] for l in lines if l.startswith("PICTURE ")]
        say("\n  ".join([f"[{k}]", *[l for l in lines if l and not re.match(r"PICTURE |\[(?!Warn|Error)\w+\]", l)]]))
        names = names or found
        if code:
            say(f"FAIL: the {k} run ended with code {code}")
            return False
    a, b = (files[k].read_bytes() for k in ("sw", "gpu"))
    if len(a) != len(b) or len(a) != len(names) * W * H:
        say(f"FAIL: {len(a) / W / H} and {len(b) / W / H} pictures instead of {len(names)}")
        return False

    def rgb(raw):
        im = Image.frombytes("L", (W, H), raw)
        ch = [im.point(lambda v, f=f: f(v)) for f in (lambda v: (v >> 5) * 255 // 7, lambda v: (v >> 2 & 7) * 255 // 7, lambda v: (v & 3) * 85)]
        return Image.merge("RGB", ch)

    ok = True
    worst = {}
    for i, name in enumerate(names):
        x, y = a[i * W * H:(i + 1) * W * H], b[i * W * H:(i + 1) * W * H]
        parts = name.split("-")
        scene = next((p for p in parts if p in tolerance), parts[0])
        far = near = 0
        if x != y:
            for p, q in zip(x, y):
                if p != q:
                    d = max(abs((p >> 5) - (q >> 5)), abs((p >> 2 & 7) - (q >> 2 & 7)), abs((p & 3) - (q & 3)))
                    near += d == 1
                    far += d > 1
        most_near, most_far = tolerance.get(scene, (0, 0))
        bad = far > most_far or near > most_near
        worst[scene] = max(worst.get(scene, (0, 0)), (far, near))
        if bad:
            ok = False
            say(f"FAIL {name}: {near} pixels one step off, {far} further")
        if bad or shots:
            rgb(x).save(OUT / f"{exe.stem}{tag}-{name}-sw.png")
            rgb(y).save(OUT / f"{exe.stem}{tag}-{name}-gpu.png")
            if bad:
                Image.frombytes("L", (W, H), bytes(255 if p != q else 0 for p, q in zip(x, y))).save(OUT / f"{exe.stem}{tag}-{name}-diff.png")
    for scene, (far, near) in worst.items():
        say(f"  {scene:10} {'identical' if not near and not far else f'at most {near} of {W * H} pixels one step off' + (f', {far} further' if far else '')}")
    say("PASS" if ok else "FAIL")
    return ok
