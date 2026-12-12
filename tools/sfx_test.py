"""连续触发音效，看 ISR 超窗口次数会不会跟着涨。

用法: python tools/sfx_test.py [COM4] [settle_s] [次数]
"""
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM4"
SETTLE = float(sys.argv[2]) if len(sys.argv) > 2 else 12.0
N = int(sys.argv[3]) if len(sys.argv) > 3 else 3

s = serial.Serial(PORT, 115200, timeout=0.2)
time.sleep(SETTLE)
s.reset_input_buffer()


def drain():
    t0 = time.time()
    while time.time() - t0 < 1.5:
        line = s.readline()
        if line:
            print(line.decode("utf-8", "replace").rstrip())


def stats(tag):
    s.write(b"p")
    time.sleep(1.2)
    print(f"--- {tag} ---")
    drain()


stats("baseline")
for i in range(N):
    for _ in range(25):  # 每 0.2s 一次，覆盖整个统计窗口
        s.write(b"s")
        time.sleep(0.2)
    stats(f"while buzzing #{i + 1}")
s.close()
