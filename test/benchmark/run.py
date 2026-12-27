#!/usr/bin/env python3
"""Run the benchmark on the board and compare it with an earlier run.

    pio run -d test/benchmark -t upload
    python test/benchmark/run.py [--save before.txt] [--compare before.txt] [--only Pages] [--port COM3]

    pio run -d test/benchmark -e profile -t upload
    python test/benchmark/run.py --profile [--hot tools/fast_code.txt]

Needs pyserial. "ms" is the time for one picture, "host" the part of it in which the ESP32
works; the rest it waits for the GPU or the SPI. "drawing" is what LVGL and the driver need
to draw; what is missing are animations, layout, and the program itself.

--profile shows in which functions the CPU was, and --hot writes them to a file, those first
that would gain most from faster memory for their size.
"""
import argparse, bisect, collections, math, pathlib, re, subprocess, sys, time
import serial, serial.tools.list_ports

LINE = re.compile(r"\[LVGL\] (.+?) +([\d.]+) ms, host +([\d.]+) ms, drawing +([\d.]+) ms, .*?(\d+) bytes")


HERE = pathlib.Path(__file__).resolve().parent


def profile(text):
    """Samples of each scene by function: {scene: {(name, size): count}}"""
    nm = next((pathlib.Path.home() / ".platformio/packages").glob("toolchain-xtensa*/bin/xtensa-esp32s3-elf-nm*"))
    out = subprocess.run([str(nm), "-S", "-n", str(HERE / ".pio/build/profile/firmware.elf")], capture_output=True, text=True).stdout
    symbols = [(int(p[0], 16), int(p[1], 16), p[3]) for p in map(str.split, out.splitlines()) if len(p) == 4 and p[2] in "tTwW"]
    starts = [s[0] for s in symbols]
    scenes = collections.defaultdict(collections.Counter)
    scene = None
    for line in text.splitlines():
        m = LINE.search(line)
        scene = m[1] if m else scene
        m = re.match(r"\[PROF\] (\w+) (\w+) (\d+)", line)
        if m:
            at = int(m[1], 16)
            i = bisect.bisect_right(starts, at) - 1
            known = i >= 0 and at < symbols[i][0] + symbols[i][1]
            scenes[scene][symbols[i] if known else (0, 0, "?")] += int(m[3])
    return scenes


def results(text):
    return {m[1]: (float(m[2]), float(m[3]), float(m[4]), int(m[5])) for m in LINE.finditer(text)}


ap = argparse.ArgumentParser()
ap.add_argument("--port")
ap.add_argument("--save", type=pathlib.Path)
ap.add_argument("--compare", type=pathlib.Path)
ap.add_argument("--only", action="append", help="scenes with this in their name")
ap.add_argument("--profile", action="store_true")
ap.add_argument("--hot", type=pathlib.Path)
a = ap.parse_args()
port = a.port or next((p.device for p in serial.tools.list_ports.comports() if p.vid == 0x303A), None)
if not port:
    sys.exit("no ESP32-S3 found")

s = serial.Serial(timeout=0.2)
s.port, s.baudrate = port, 115200
s.rts = False  # RTS without DTR resets the ESP32
s.open()
time.sleep(0.3)
s.reset_input_buffer()
text = ""
for only in a.only or [""]:
    s.write(only.encode() + b"\n")
    part, end = "", time.time() + 100
    while "[LVGL] done" not in part and time.time() < end and "Guru" not in part:
        part += s.read(4096).decode("utf8", "replace")
    text += part
    if "[LVGL] done" not in part:
        sys.exit(f"the board did not finish:\n{part[-2000:]}")
s.close()
now = results(text)
if a.save:
    a.save.write_text(text, encoding="utf8")

old = results(a.compare.read_text(encoding="utf8")) if a.compare else {}
total = [0.0, 0.0]
for name, (ms, host, drawing, size) in now.items():
    row = f"{name:26} {ms:7.2f} ms  host {host:7.2f}  drawing {drawing:7.2f}  {size:7} bytes up"
    if name in old:
        was = old[name]
        row += f"   before {was[0]:7.2f} ({was[0] / ms:4.2f}x)  {was[1]:7.2f} ({was[1] / host:4.2f}x)  {was[2]:7.2f} ({was[2] / drawing:4.2f}x)  {was[3]:7}"
    print(row)
if old:
    both = [n for n in now if n in old]
    ratio = lambda i: (lambda p: p ** (1 / len(both)))(math.prod(old[n][i] / now[n][i] for n in both))
    print(f"on average {ratio(0):.2f}x as fast, the ESP32's part {ratio(1):.2f}x, drawing {ratio(2):.2f}x")
for l in text.splitlines():
    if l.strip() and "[LVGL]" not in l and "[PROF]" not in l:
        print("  " + l)

if a.profile or a.hot:
    scenes = profile(text)
    if a.profile:
        for scene, counts in scenes.items():
            print(f"\n{scene}")
            for (_, size, name), n in counts.most_common(15):
                print(f"  {100 * n / counts.total():5.1f}%  {name} ({size} bytes)")
    if a.hot:
        weight = collections.Counter()  # each scene counts the same
        for counts in scenes.values():
            for symbol, n in counts.items():
                if symbol[0] >= 0x42000000:  # in flash
                    weight[symbol] += n / counts.total() / len(scenes)
        names = [re.split(r"[.$]", s[2])[0] for s, w in sorted(weight.items(), key=lambda x: -x[1] / (x[0][1] + 40)) if w > 0.0001]
        a.hot.write_text("\n".join(dict.fromkeys(names)) + "\n")
