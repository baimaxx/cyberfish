# 连着「晃一下 → 立刻抓一帧」，抓鱼窜得最快的那几帧。
# 用法: python tools/burst.py [张数] [COM4]
import sys
import threading
import time
import numpy as np
import serial
from PIL import Image


def grab(s, timeout=6.0):
    s.reset_input_buffer()
    s.write(b"i")
    t0 = time.time()
    buf = b""
    while time.time() - t0 < timeout:
        line = s.readline()
        if not line:
            continue
        txt = line.decode("utf-8", "replace").strip()
        if txt.startswith("[img]"):
            w, h = (int(v) for v in txt.split()[1:3])
            need = w * h * 2
            while len(buf) < need:
                chunk = s.read(need - len(buf))
                if not chunk:
                    break
                buf += chunk
            if len(buf) < need:
                return None
            return np.frombuffer(buf[:need], dtype="<u2").reshape(h, w)
        if txt.startswith("[dump]"):
            print(txt)
            return None
    return None


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 8
    port = sys.argv[2] if len(sys.argv) > 2 else "COM4"

    s = serial.Serial(port, 115200, timeout=2.0)
    s.dtr = False
    s.rts = False
    time.sleep(13)  # 等开机注水结束

    # 抓帧要一秒左右，鱼早就停了。开个线程一直晃，才能抓到鱼还在窜的那几帧。
    stop = threading.Event()

    def shaker():
        while not stop.is_set():
            s.write(b"s")
            time.sleep(0.08)

    th = threading.Thread(target=shaker, daemon=True)
    th.start()

    frames = []
    for k in range(n):
        f = grab(s)
        if f is None:
            print("round %d: 抓帧失败" % k)
            continue
        frames.append(f)
        print("round %d ok" % k)

    stop.set()
    th.join(timeout=1.0)
    s.close()
    if not frames:
        return
    cols = 4
    rows = (len(frames) + cols - 1) // cols
    sheet = Image.new("RGB", (480 * cols, 640 * rows))
    for i, f in enumerate(frames):
        rgb = np.stack([(f >> 11) & 31, (f >> 5) & 63, f & 31], axis=-1)
        rgb = np.stack([rgb[..., 0] * 255 // 31, rgb[..., 1] * 255 // 63, rgb[..., 2] * 255 // 31],
                       axis=-1).astype("uint8")
        sheet.paste(Image.fromarray(rgb), ((i % cols) * 480, (i // cols) * 640))
        Image.fromarray(rgb).save("burst%d.png" % i)
    sheet.save("burst_sheet.png")
    print("saved burst_sheet.png (%d frames)" % len(frames))


if __name__ == "__main__":
    main()
