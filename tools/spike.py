"""压力下定位超窗发生在哪个块：乱按一阵，然后敲 g 看每块的超窗次数。

用法: python tools/spike.py [COM4] [settle_s] [乱按秒数]
"""
import random
import re
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM4"
SETTLE = float(sys.argv[2]) if len(sys.argv) > 2 else 12.0
SECS = float(sys.argv[3]) if len(sys.argv) > 3 else 60.0
ACTS = "fffffwwllhhs"

s = serial.Serial(PORT, 115200, timeout=0.3)
time.sleep(SETTLE)
s.reset_input_buffer()
s.write(b"g")  # 清零基准
time.sleep(1.5)
s.reset_input_buffer()

t0 = time.time()
while time.time() - t0 < SECS:
    s.write(random.choice(ACTS).encode())
    time.sleep(0.2)

s.reset_input_buffer()
s.write(b"g")
t1 = time.time()
while time.time() - t1 < 4.0:
    line = s.readline().decode("utf-8", "replace").rstrip()
    if line.startswith("[blk]"):
        print(line)
s.close()
