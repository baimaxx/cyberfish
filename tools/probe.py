"""开串口、等开机、然后敲一串命令并把输出收下来。

用法: python tools/probe.py "g" "p" "g" ...
打开串口会让板子复位，所以先等 settle 秒再发命令。
"""
import sys
import time

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM4"
SETTLE = float(sys.argv[2]) if len(sys.argv) > 2 else 9.0
CMDS = sys.argv[3:]

s = serial.Serial(PORT, 115200, timeout=0.2)
time.sleep(SETTLE)
s.reset_input_buffer()

for c in CMDS:
    s.write(c.encode())
    time.sleep(1.2)
    t0 = time.time()
    while time.time() - t0 < 1.5:
        line = s.readline()
        if not line:
            continue
        print(line.decode("utf-8", "replace").rstrip())
s.close()
