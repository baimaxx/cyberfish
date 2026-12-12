"""长时间稳定性测试：每隔几秒取一次 [lb]，看有没有超窗口/丢块。

用法: python tools/soak.py [COM4] [settle_s] [轮数] [间隔_s] [先敲的命令串]
"""
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM4"
SETTLE = float(sys.argv[2]) if len(sys.argv) > 2 else 12.0
ROUNDS = int(sys.argv[3]) if len(sys.argv) > 3 else 10
GAP = float(sys.argv[4]) if len(sys.argv) > 4 else 4.0
PREFIX = sys.argv[5] if len(sys.argv) > 5 else ""

s = serial.Serial(PORT, 115200, timeout=0.2)
time.sleep(SETTLE)
s.reset_input_buffer()

for c in PREFIX:
    s.write(c.encode())
    time.sleep(0.4)

for i in range(ROUNDS):
    s.write(b"p")
    t0 = time.time()
    while time.time() - t0 < 2.0:
        line = s.readline()
        if line:
            print(line.decode("utf-8", "replace").rstrip())
    time.sleep(GAP)
s.close()
