#!/usr/bin/env python3
"""存档压测：连续触发保存 + 扇区擦除，同时周期采样屏幕统计。

用法:
  python tools/save_stress.py [--port COM4] [--secs 3600] [--period 0.5]

流程：打开串口（会硬复位）等 [sys] ready，静置 7 秒后续上统计基线，
发 'C' 打开固件里的压测开关：每 period 秒存一次档（368B 写），
槽位绕到扇区边界时擦一个 4KB 扇区；脚本周期发 'p' 检查
over/miss/bad 全 0、fps 在 45..70、[save] 行里记下最大耗时。
退出码 0 = 全程通过且确实发生过保存。
"""
import argparse
import re
import sys
import time

import serial

KV_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=(-?[0-9]+(?:\.[0-9]+)?)")


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    ap = argparse.ArgumentParser(description="CyberFish 存档压测")
    ap.add_argument("--port", default="COM4")
    ap.add_argument("--secs", type=float, default=3600.0)
    ap.add_argument("--period", type=float, default=0.5)
    ap.add_argument("--settle", type=float, default=7.0)
    args = ap.parse_args()

    try:
        s = serial.Serial(args.port, 115200, timeout=0.05)
    except serial.SerialException as e:
        print("[FAIL] 打不开串口 %s: %s" % (args.port, e))
        return 1
    s.dtr = False
    s.rts = False

    def readline():
        raw = s.readline()
        if not raw:
            return None
        return raw.decode("utf-8", "replace").strip()

    t0 = time.time()
    saw_reset = False
    booted = False
    while time.time() - t0 < 25.0:
        l = readline()
        if not l:
            continue
        if l.startswith("[sys] reset"):
            saw_reset = True
            print(l)
        elif l.startswith("[load]"):
            print(l)
        elif l.startswith("[sys] ready") and saw_reset:
            booted = True
            break
    if not booted:
        print("[FAIL] 等不到 [sys] ready")
        s.close()
        return 1
    time.sleep(args.settle)
    while readline() is not None:  # 清掉启动阶段输出
        pass
    # 先要一次 [lb] 把固件的统计基准立稳，丢掉这份样本再开始计时
    s.write(b"p")
    t1 = time.time()
    while time.time() - t1 < 2.0:
        l = readline()
        if l and l.startswith("[lb]"):
            break
    time.sleep(0.5)
    while readline() is not None:
        pass

    fails = []
    saves = 0
    erases = 0
    worst_cost = worst_write = worst_erase = 0
    t0 = time.time()
    last_p = t0 - 10.0
    last_progress = t0
    s.write(b"C")
    while time.time() - t0 < args.secs:
        l = readline()
        if l:
            if l.startswith("[save]"):
                if "stress=" in l:
                    print(l, flush=True)
                elif "slot=" in l:
                    m = {k: float(v) for k, v in KV_RE.findall(l)}
                    saves += 1
                    erases += int(m.get("erased", 0))
                    worst_cost = max(worst_cost, m.get("cost", 0))
                    worst_write = max(worst_write, m.get("write_ms", 0))
                    worst_erase = max(worst_erase, m.get("erase_ms", 0))
                    if int(m.get("erased", 0)):
                        print(l, flush=True)
                else:
                    print(l, flush=True)
            elif l.startswith("[lb]"):
                lb = {k: float(v) for k, v in KV_RE.findall(l)}
                over = int(lb.get("over", 0))
                miss = int(lb.get("miss", 0))
                bad = int(lb.get("bad", 0))
                fps = lb.get("fps", 0.0)
                if over or miss or bad or not (45.0 <= fps <= 70.0):
                    msg = "t=%.0fs over=%d miss=%d bad=%d fps=%.1f max=%.0fus lat=%.0fus" % (
                        time.time() - t0, over, miss, bad, fps, lb.get("max", 0), lb.get("lat", 0))
                    fails.append(msg)
                    print("[FAIL] " + msg, flush=True)
        now = time.time()
        if now - last_p >= 3.0:
            last_p = now
            s.write(b"p")
        if now - last_progress >= 300.0:
            last_progress = now
            print("[progress] %.0f/%.0fs saves=%d erases=%d worst_cost=%dms worst_write=%dms "
                  "worst_erase=%dms fails=%d" %
                  (now - t0, args.secs, saves, erases, worst_cost, worst_write, worst_erase,
                   len(fails)), flush=True)

    s.write(b"C")
    time.sleep(0.6)
    s.close()
    print("=== 存档压测: %.0fs saves=%d erases=%d worst_cost=%dms worst_write=%dms "
          "worst_erase=%dms failures=%d ===" %
          (args.secs, saves, erases, worst_cost, worst_write, worst_erase, len(fails)))
    if fails:
        for f in fails[:10]:
            print("  - " + f)
        print("=== RESULT: FAIL ===")
        return 1
    if saves == 0:
        print("[FAIL] 没有发生任何保存")
        print("=== RESULT: FAIL ===")
        return 1
    print("=== RESULT: PASS ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
