"""Puts the functions that LVGL uses most into the ESP32-S3's RAM.

The program runs from flash through a cache of 16 KB, but LVGL's most used functions are
four times that. So the CPU often waits for the flash. In platformio.ini:

    extra_scripts = post:../PicoGPU_LVGL_Driver/tools/fast_code.py
    custom_fast_code = 48     ; KB of RAM, 48 if this line is missing

fast_code.txt lists the functions, the most worthwhile ones first. It comes from
test/benchmark/run.py --profile.
"""
Import("env")  # noqa: F821, from PlatformIO
import inspect
import pathlib
import re
import shutil
import subprocess

FAST = ".iram1.fast."  # the linker script puts everything that begins with .iram1 there
HERE = pathlib.Path(inspect.getfile(inspect.currentframe())).resolve().parent


def tool(env, name):
    found = shutil.which(re.sub(r"g?cc$", name, env.subst("$CC")), path=env["ENV"]["PATH"])
    if not found:
        env.Exit(f"fast_code.py: no {name} next to the compiler")
    return found


def base(name):  # without what the compiler appends to parts and variants of a function
    return re.split(r"[.$]", name)[0]


def move(target, source, env):
    limit = float(env.GetProjectOption("custom_fast_code", "48")) * 1024
    rank = {}
    for line in (HERE / "fast_code.txt").read_text().split():
        rank.setdefault(line, len(rank))
    archives = [a for a in pathlib.Path(env.subst("$BUILD_DIR")).rglob("lib*.a") if re.search("lvgl", a.name, re.I)]
    sizes = {}    # of what is in question
    present = {}  # archive: its functions, and whether they are in RAM already
    for a in archives:
        text = subprocess.run([tool(env, "objdump"), "-h", str(a)], capture_output=True, text=True).stdout
        present[a] = {}
        for m in re.finditer(r"^\s*\d+ (\.text\.|\.iram1\.fast\.)(\S+)\s+([0-9a-f]{8}) ", text, re.M):
            if base(m[2]) in rank and not m[2].endswith(".literal"):
                present[a][m[2]] = m[1] == FAST
                sizes[m[2]] = max(sizes.get(m[2], 0), int(m[3], 16) + 16)  # and some constants
    chosen, used = set(), 0
    for name in sorted(sizes, key=lambda n: rank[base(n)]):
        if used + sizes[name] <= limit:
            used += sizes[name]
            chosen.add(name)
    for a, names in present.items():
        rename = []
        for name, fast in names.items():
            if fast == (name in chosen):
                continue
            old, new = ((".literal." + name, FAST + name + ".literal"), (".text." + name, FAST + name))
            for x, y in (old, new):
                rename += ["--rename-section", f"{y}={x}" if fast else f"{x}={y}"]
        if rename:
            args = pathlib.Path(env.subst("$BUILD_DIR")) / "fast_code.args"
            args.write_text("\n".join(rename))
            if subprocess.run([tool(env, "objcopy"), "@" + args.as_posix(), str(a)]).returncode:
                env.Exit("fast_code.py: objcopy failed")
    print(f"fast_code.py: {len(chosen)} functions in RAM, {used / 1024:.0f} KB")


env.AddPreAction("$BUILD_DIR/${PROGNAME}.elf", move)  # noqa: F821
