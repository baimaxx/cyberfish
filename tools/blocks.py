"""连续敲 N 次 'g'，每次间隔 gap 秒，把每段的块耗时和超时次数打出来。

用法: python tools/blocks.py [PORT] [settle] [N] [gap]
"""
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM4"
SETTLE = float(sys.argv[2]) if len(sys.argv) > 2 else 12.0
N = int(sys.argv[3]) if len(sys.argv) > 3 else 6
GAP = float(sys.argv[4]) if len(sys.argv) > 4 else 6.0

s = serial.Serial(PORT, 115200, timeout=0.2)
time.sleep(SETTLE)
s.reset_input_buffer()

for i in range(N):
    s.write(b"g")
    time.sleep(GAP)
    t0 = time.time()
    while time.time() - t0 < 1.5:
        line = s.readline()
        if not line:
            continue
        print(line.decode("utf-8", "replace").rstrip())
s.close()
