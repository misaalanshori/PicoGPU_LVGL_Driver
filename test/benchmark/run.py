#!/usr/bin/env python3
"""Run the benchmark on the board and compare it with an earlier run.

    pio run -d test/benchmark -t upload
    python test/benchmark/run.py [--save before.txt] [--compare before.txt] [--only Pages] [--port COM3]

Needs pyserial. "ms" is the time for one picture, "host" the part of it in which the ESP32
works; the rest it waits for the GPU or the SPI. "drawing" is what LVGL and the driver need
to draw; what is missing are animations, layout, and the program itself.
"""
import argparse, pathlib, re, sys, time
import serial, serial.tools.list_ports

LINE = re.compile(r"\[LVGL\] (.+?) +([\d.]+) ms, host +([\d.]+) ms, drawing +([\d.]+) ms, .*?(\d+) bytes")


def results(text):
    return {m[1]: (float(m[2]), float(m[3]), float(m[4]), int(m[5])) for m in LINE.finditer(text)}


ap = argparse.ArgumentParser()
ap.add_argument("--port")
ap.add_argument("--save", type=pathlib.Path)
ap.add_argument("--compare", type=pathlib.Path)
ap.add_argument("--only", action="append", help="scenes with this in their name")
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
    ratio = lambda i: (lambda p: p ** (1 / len(both)))(__import__("math").prod(old[n][i] / now[n][i] for n in both))
    print(f"on average {ratio(0):.2f}x as fast, the ESP32's part {ratio(1):.2f}x, drawing {ratio(2):.2f}x")
for l in text.splitlines():
    if l.strip() and "[LVGL]" not in l:
        print("  " + l)
