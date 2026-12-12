# 一边点屏幕一边抓帧，把顶部 HUD 条带（y 0..53）单独存成图，并统计每一行的内容像素数。
# 用法: python tools/tapcheck.py [点几次] [COM4]
import sys
import time
import numpy as np
import serial
from PIL import Image


def grab(s):
    s.write(b"i")
    w = h = None
    while True:
        line = s.readline()
        if not line:
            raise SystemExit("timeout waiting for [img]")
        txt = line.decode("utf-8", "replace").strip()
        if txt.startswith("[img]"):
            p = txt.split()
            w, h = int(p[1]), int(p[2])
            break
    need = w * h * 2
    data = b""
    while len(data) < need:
        c = s.read(min(65536, need - len(data)))
        if not c:
            raise SystemExit("short read")
        data += c
    return np.frombuffer(data, dtype="<u2").reshape(h, w)


def to_rgb(a):
    r = ((a >> 11) & 31).astype(np.uint16) * 255 // 31
    g = ((a >> 5) & 63).astype(np.uint16) * 255 // 63
    b = (a & 31).astype(np.uint16) * 255 // 31
    return np.stack([r, g, b], -1).astype(np.uint8)


def counts(a):
    out = []
    for y in range(54):
        vals, cnt = np.unique(a[y], return_counts=True)
        out.append(480 - int(cnt.max()))
    return out


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 6
    port = sys.argv[2] if len(sys.argv) > 2 else "COM4"
    s = serial.Serial(port, 115200, timeout=30.0)
    s.dtr = False
    s.rts = False
    time.sleep(12)
    s.reset_input_buffer()

    ref = counts(grab(s))
    print("参考帧各行内容像素数:", ref)
    spots = [(240, 300), (120, 200), (360, 400), (240, 120), (240, 500), (60, 300)]
    for k in range(n):
        x, y = spots[k % len(spots)]
        s.write(("T%d %d\n" % (x, y)).encode())
        a = grab(s)
        c = counts(a)
        diff = [(y2, ref[y2], c[y2]) for y2 in range(54) if abs(c[y2] - ref[y2]) > 30]
        print("点(%d,%d) 后: 变化明显的行 %s" % (x, y, diff))
        Image.fromarray(to_rgb(a[:54])).resize((960, 108), Image.NEAREST).save("tap%d.png" % k)
    s.close()


if __name__ == "__main__":
    main()
