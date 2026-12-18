"""场景在跑的前提下，逐层关掉图元，看哪一层在制造超窗尖峰。

用法: python tools/layers.py [PORT] [settle] [每层采样数]
"""
import re
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM4"
SETTLE = float(sys.argv[2]) if len(sys.argv) > 2 else 12.0
N = int(sys.argv[3]) if len(sys.argv) > 3 else 3

s = serial.Serial(PORT, 115200, timeout=0.2)
time.sleep(SETTLE)
s.reset_input_buffer()

for i in range(12):
    s.write(b"m")
    t0 = time.time()
    label = "?"
    while time.time() - t0 < 1.0:
        line = s.readline()
        if line:
            label = line.decode("utf-8", "replace").rstrip()
    time.sleep(1.5)

    over = mx = 0
    for _ in range(N):
        s.write(b"p")
        t0 = time.time()
        while time.time() - t0 < 1.5:
            line = s.readline().decode("utf-8", "replace")
            m = re.search(r"\bmax=([0-9.]+).*?\bover=([0-9.]+)", line)
            if m:
                mx = max(mx, int(float(m.group(1))))
                over += int(float(m.group(2)))
        time.sleep(2.5)
    print(f"{label:32s} over={over:5d}  max={mx}us", flush=True)
s.close()
