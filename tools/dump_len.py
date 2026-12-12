# 先把活着的鱼全设成指定体长（串口 'K'），再抓一帧。用法: python tools/dump_len.py out.png 300 [COM4]
import sys
import time
import numpy as np
import serial
from PIL import Image


def main():
    out = sys.argv[1]
    length = float(sys.argv[2])
    port = sys.argv[3] if len(sys.argv) > 3 else "COM4"

    s = serial.Serial(port, 115200, timeout=30.0)
    s.dtr = False
    s.rts = False
    s.reset_input_buffer()
    time.sleep(12)  # 等开机注水结束
    s.reset_input_buffer()
    s.write(("K%d\n" % int(length)).encode())
    time.sleep(3.0)
    s.reset_input_buffer()
    s.write(b"i")
    w = h = None
    while True:
        line = s.readline()
        if not line:
            raise SystemExit("timeout waiting for [img] header")
        txt = line.decode("utf-8", "replace").strip()
        if txt.startswith("[cap]") or txt.startswith("[fish]"):
            print(txt)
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

    a = np.frombuffer(data, dtype="<u2").reshape(h, w)
    r = ((a >> 11) & 31).astype(np.uint16) * 255 // 31
    g = ((a >> 5) & 63).astype(np.uint16) * 255 // 63
    b = (a & 31).astype(np.uint16) * 255 // 31
    Image.fromarray(np.stack([r, g, b], -1).astype(np.uint8)).save(out)
    print("saved %s" % out)


if __name__ == "__main__":
    main()
