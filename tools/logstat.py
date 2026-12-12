# 后台监控：每 2 秒要一次 [lb] 统计，追加到日志文件。
# 画面出问题的当下这些数字（blk0 / hudrace / over / miss / bad / span）能直接指到原因。
# 用法: python tools/logstat.py [秒数] [日志文件] [COM4]
import sys
import time
import serial


def main():
    secs = float(sys.argv[1]) if len(sys.argv) > 1 else 1800.0
    path = sys.argv[2] if len(sys.argv) > 2 else "stat.log"
    port = sys.argv[3] if len(sys.argv) > 3 else "COM4"

    s = serial.Serial(port, 115200, timeout=3.0)
    s.dtr = False
    s.rts = False
    time.sleep(12)  # 等开机注水结束
    t_end = time.time() + secs
    with open(path, "a", encoding="utf-8") as f:
        f.write("=== start %s ===\n" % time.strftime("%H:%M:%S"))
        while time.time() < t_end:
            s.reset_input_buffer()
            s.write(b"p")
            t0 = time.time()
            while time.time() - t0 < 2.5:
                line = s.readline()
                if not line:
                    break
                txt = line.decode("utf-8", "replace").strip()
                if txt.startswith("[lb]"):
                    f.write("%s %s\n" % (time.strftime("%H:%M:%S"), txt))
                    f.flush()
                    break
            time.sleep(2.0)
    s.close()


if __name__ == "__main__":
    main()
