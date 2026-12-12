# 抓连续几帧，逐块比较相邻两帧：闪是时间上的问题，单帧看不出来。
# 鱼游得慢，相邻两帧里同一块只该变一点；哪一块突然大变大变就是它在闪。
# 用法: python tools/seqdiff.py [帧数=4] [COM4]
import sys
import time
import numpy as np
import serial
from PIL import Image

W, H, BLK = 480, 640, 16


def grab(s, n, timeout=40.0):
    s.reset_input_buffer()
    s.write(b"I")  # 挂上钩子就返回，主循环照跑，鱼照动
    time.sleep(0.6)  # 4 帧 = 4 x 23ms，抄进 PSRAM 再慢也够了
    s.write(b"J")
    t0 = time.time()
    frames = []
    while time.time() - t0 < timeout and len(frames) < n:
        line = s.readline()
        if not line:
            continue
        txt = line.decode("utf-8", "replace").strip()
        if txt.startswith("[dump]"):
            print(txt)
            return frames
        if txt.startswith("[img]"):
            w, h = (int(v) for v in txt.split()[1:3])
            need = w * h * 2
            buf = b""
            while len(buf) < need:
                chunk = s.read(need - len(buf))
                if not chunk:
                    break
                buf += chunk
            if len(buf) < need:
                print("short read %d/%d" % (len(buf), need))
                return frames
            frames.append(np.frombuffer(buf[:need], dtype="<u2").reshape(h, w))
    return frames


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 4
    port = sys.argv[2] if len(sys.argv) > 2 else "COM4"

    s = serial.Serial(port, 115200, timeout=3.0)
    s.dtr = False
    s.rts = False
    time.sleep(13)  # 等开机注水结束

    frames = grab(s, n)
    s.close()
    print("拿到 %d 帧" % len(frames))
    if len(frames) < 2:
        return

    for i, f in enumerate(frames):
        rgb = np.stack([(f >> 11) & 31, (f >> 5) & 63, f & 31], axis=-1)
        rgb = np.stack([rgb[..., 0] * 255 // 31, rgb[..., 1] * 255 // 63, rgb[..., 2] * 255 // 31],
                       axis=-1).astype("uint8")
        Image.fromarray(rgb).save("sq%d.png" % i)

    # 逐块比较相邻两帧：每块里有多少像素变了
    print("\n相邻帧逐块变化像素数（每块 %d 行）：" % BLK)
    for i in range(len(frames) - 1):
        d = frames[i] != frames[i + 1]
        per = [int(d[y:y + BLK].sum()) for y in range(0, H, BLK)]
        print("  f%d->f%d: %s" % (i, i + 1, " ".join("%d" % v for v in per)))
        # 找出比上下邻居大得离谱的块
        bad = []
        for b in range(len(per)):
            nb = [per[k] for k in (b - 1, b + 1) if 0 <= k < len(per)]
            if not nb:
                continue
            ref = max(nb)
            if per[b] > 2500 and per[b] > ref * 4:
                bad.append((b, per[b], ref))
        if bad:
            print("    可疑块: " + ", ".join("块%d(行%d-%d) %d vs 邻居%d" % (b, b * BLK, b * BLK + BLK - 1, v, r)
                                          for b, v, r in bad))


if __name__ == "__main__":
    main()
