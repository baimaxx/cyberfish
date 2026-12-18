# 边折腾边要统计：点水、晃设备，然后立刻要一次 [lb]。
# lat/blk0/over/miss/bad 能看出交互时有没有哪一块供数晚了。
# 用法: python tools/stress.py [轮数] [COM4]
import sys
import time
import serial


def main():
    rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 20
    port = sys.argv[2] if len(sys.argv) > 2 else "COM4"

    s = serial.Serial(port, 115200, timeout=3.0)
    s.dtr = False
    s.rts = False
    time.sleep(12)  # 等开机注水结束

    def stats():
        s.reset_input_buffer()
        s.write(b"p")
        t0 = time.time()
        while time.time() - t0 < 2.5:
            line = s.readline()
            if not line:
                break
            txt = line.decode("utf-8", "replace").strip()
            if txt.startswith("[lb]"):
                return txt
        return None

    for r in range(rounds):
        # 一轮里连点十下再晃一下，中间不留空档
        for k in range(10):
            s.write(b"f")
            time.sleep(0.02)
        s.write(b"s")
        line = stats()
        if not line:
            print("round %d: no stats" % r)
            continue
        out = []
        for key in ("max=", "lat=", "blk0=", "over=", "miss=", "bad=", "fishskip=",
                    "fishskip_pool=", "fishband=", "fishhud=", "fpool=", "hudrace=", "hudms="):
            i = line.find(key)
            if i < 0:
                continue
            j = i + len(key)
            while j < len(line) and line[j] not in " \t":
                j += 1
            out.append(key + line[i + len(key):j])
        print("r%02d %s" % (r, "  ".join(out)))
    s.close()


if __name__ == "__main__":
    main()
