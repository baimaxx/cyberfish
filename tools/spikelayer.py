"""重度乱按下，逐层关掉某类图元，看每块的超窗次数，定位偶发尖峰来自哪一层。

用法: python tools/spikelayer.py [COM4] [settle_s] [每档秒数] [mask 下标...]
mask 下标: 0=all 1=ripple 2=sand 3=plant 4=part 5=bubble 6=fish 7=food 8=spark 9=bar 10=text
"""
import random
import re
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM4"
SETTLE = float(sys.argv[2]) if len(sys.argv) > 2 else 12.0
SECS = float(sys.argv[3]) if len(sys.argv) > 3 else 60.0
MASKS = [int(a) for a in sys.argv[4:]] or [0, 1, 4, 8]
ACTS = "fffffwwllhhs"
PAT = re.compile(r"y=(\d+)\s+us=([0-9.]+).*?over=(\d+)\s+n=(\d+)")

s = serial.Serial(PORT, 115200, timeout=0.3)
time.sleep(SETTLE)
s.reset_input_buffer()

cur = 0


def set_mask(idx):
    global cur
    for _ in range((idx - cur) % 12):
        s.write(b"m")
        time.sleep(0.3)
    cur = idx
    time.sleep(0.5)
    s.reset_input_buffer()


for idx in MASKS:
    set_mask(idx)
    s.write(b"g")  # 清零基准
    time.sleep(1.5)
    s.reset_input_buffer()
    t0 = time.time()
    while time.time() - t0 < SECS:
        s.write(random.choice(ACTS).encode())
        time.sleep(0.1)
    s.reset_input_buffer()
    s.write(b"g")
    t1 = time.time()
    tot = 0
    hits = []
    while time.time() - t1 < 4.0:
        m = PAT.search(s.readline().decode("utf-8", "replace"))
        if m and int(m.group(3)) > 0:
            tot += int(m.group(3))
            hits.append(f"y{m.group(1)}:{m.group(3)}/{m.group(4)}")
    print(f"mask={idx:2d} over_total={tot:4d}  " + " ".join(hits), flush=True)
s.close()
