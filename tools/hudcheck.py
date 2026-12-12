# 一边触发各种操作（换水/灯光/设置/摇晃/喂食）一边抓帧，检查顶部 HUD 条带有没有某一行内容突然没了。
# 用法: python tools/hudcheck.py [每种操作抓几帧] [COM4]
import sys
import time
import numpy as np
import serial

CMDS = [("idle", b""), ("换水", b"w"), ("灯光", b"l"), ("设置", b"B"), ("摇晃", b"s"), ("喂食", b"f")]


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


def content_counts(a, rows=54):
    out = []
    for y in range(rows):
        vals, cnt = np.unique(a[y], return_counts=True)
        out.append(480 - int(cnt.max()))  # 不是底色的像素数
    return out


def main():
    per = int(sys.argv[1]) if len(sys.argv) > 1 else 4
    port = sys.argv[2] if len(sys.argv) > 2 else "COM4"
    s = serial.Serial(port, 115200, timeout=30.0)
    s.dtr = False
    s.rts = False
    time.sleep(12)
    s.reset_input_buffer()

    frames, tags = [], []
    for name, cmd in CMDS:
        if cmd:
            s.write(cmd)
            time.sleep(0.3)
        for _ in range(per):
            frames.append(content_counts(grab(s)))
            tags.append(name)
    s.close()

    med = np.median(np.array(frames), axis=0)
    bad = 0
    for k, f in enumerate(frames):
        holes = [y for y in range(54) if med[y] > 50 and f[y] < med[y] * 0.5]
        if holes:
            bad += 1
            print("%s 帧 %d: 内容明显变少的行 y=%s" % (tags[k], k, holes))
    print("有缺行现象的帧 %d / %d" % (bad, len(frames)))


if __name__ == "__main__":
    main()
