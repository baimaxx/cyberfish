# 串口命令 'i' 把整帧（480x640 RGB565）收下来转成 PNG，抓之前可以先模拟几次触摸。
# 用法: python tools/dump.py out.png [COM4] [timeout_s] [settle_s] [T<x> <y> ...]
import sys
import time
import numpy as np
import serial
from PIL import Image


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "frame.png"
    port = sys.argv[2] if len(sys.argv) > 2 else "COM4"
    timeout = float(sys.argv[3]) if len(sys.argv) > 3 else 30.0
    settle = float(sys.argv[4]) if len(sys.argv) > 4 else 8.0
    taps = sys.argv[5:]

    s = serial.Serial(port, 115200, timeout=timeout)
    s.dtr = False
    s.rts = False
    s.reset_input_buffer()
    time.sleep(0.2)

    # 先要一次统计，确认板子在跑（顺便把 fps / 丢块数打出来）
    s.write(b"p")
    t0 = time.time()
    while time.time() - t0 < 3.0:
        line = s.readline()
        if not line:
            break
        txt = line.decode("utf-8", "replace").strip()
        if txt:
            print(txt)
        if txt.startswith("[lb2]"):
            break

    # 等开机动画（注水）结束再抓，否则抓到的是空缸
    time.sleep(settle)
    for t in taps:
        s.write(("T" + t + "\n").encode())
        time.sleep(1.2)
    s.reset_input_buffer()
    s.write(b"i")
    w = h = None
    while True:
        line = s.readline()
        if not line:
            raise SystemExit("timeout waiting for [img] header")
        txt = line.decode("utf-8", "replace").strip()
        if txt.startswith("[img]"):
            parts = txt.split()
            w, h = int(parts[1]), int(parts[2])
            break
    data = b""
    need = w * h * 2
    while len(data) < need:
        chunk = s.read(min(65536, need - len(data)))
        if not chunk:
            raise SystemExit("short read: %d / %d" % (len(data), need))
        data += chunk
    s.close()
    if len(data) != w * h * 2:
        raise SystemExit("short read: %d / %d" % (len(data), need))

    # RGB565 小端 → RGB8（PIL 的 raw 模式没有 16 位 RGB565）
    a = np.frombuffer(data, dtype="<u2").reshape(h, w)
    r = ((a >> 11) & 31).astype(np.uint16) * 255 // 31
    g = ((a >> 5) & 63).astype(np.uint16) * 255 // 63
    b = (a & 31).astype(np.uint16) * 255 // 31
    img = Image.fromarray(np.stack([r, g, b], -1).astype(np.uint8))
    img.save(out)
    print("saved %s (%dx%d)" % (out, w, h))


if __name__ == "__main__":
    main()
