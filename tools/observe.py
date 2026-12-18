#!/usr/bin/env python3
"""连续观测：周期采样诊断计数，并周期抓连续 4 帧做帧间差检查。

用法:
  python tools/observe.py [--port COM4] [--secs 1800] [--poll 1] [--burst 20]

每 --poll 秒发一次 'p'：over/miss/bad/ovf/hudrace/fishband/fishhud/fishskip/
fishskip_pool/fishhole 和预算降级计数 deg_spark/deg_ripple/deg_glow/deg_part
任一项非 0，或 fps 不在 45..70，都记为异常。
每 --burst 秒用 I/J 抓 4 连帧：相邻帧某 16 行块变化超过 40%，或出现
「第 1、3 帧一样、中间帧不同」的回闪像素超过 5%，记为差分异常。
退出码 0 = 全程无异常且确实观测过。
"""
import argparse
import re
import sys
import time

import numpy as np
import serial

KV_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=(-?[0-9]+(?:\.[0-9]+)?)")
ZERO_KEYS = ["over", "miss", "bad", "ovf", "hudrace", "fishband", "fishhud",
             "fishskip", "fishskip_pool", "fishhole",
             "deg_spark", "deg_ripple", "deg_glow", "deg_part"]
BURST_BLK_MAX = 0.40
BURST_REV_MAX = 0.05


def read_burst(s, n=4):
    s.reset_input_buffer()
    s.write(b"I")
    time.sleep(0.8)
    s.write(b"J")
    frames = []
    t0 = time.time()
    cap = False
    while len(frames) < n and time.time() - t0 < 15.0:
        raw = s.readline()
        if not raw:
            continue
        txt = raw.decode("utf-8", "replace").strip()
        if txt.startswith("[capn]"):
            cap = True
        if not txt.startswith("[img]"):
            continue
        parts = txt.split()
        w, h = int(parts[1]), int(parts[2])
        need = w * h * 2
        data = bytearray()
        while len(data) < need and time.time() - t0 < 20.0:
            chunk = s.read(min(8192, need - len(data)))
            if chunk:
                data += chunk
        if len(data) < need:
            break
        frames.append(np.frombuffer(bytes(data), dtype="<u2").reshape(h, w))
        t1 = time.time()
        while time.time() - t1 < 1.0:
            r2 = s.readline()
            if r2 and r2.decode("utf-8", "replace").strip().startswith("[imgend]"):
                break
    if not cap or len(frames) != n:
        raise RuntimeError("连帧抓取失败 (%d/%d)" % (len(frames), n))
    return frames


def burst_stats(frames):
    h, w = frames[0].shape
    area = 16 * w
    worst_blk = 0
    worst_rev = 0
    total = 0
    for i in range(len(frames) - 1):
        d = frames[i] != frames[i + 1]
        total += int(d.sum())
        per = [int(d[y:y + 16].sum()) for y in range(0, h, 16)]
        worst_blk = max(worst_blk, max(per))
    for i in range(len(frames) - 2):
        a, b, c = frames[i], frames[i + 1], frames[i + 2]
        rev = (a == c) & (a != b)
        per = [int(rev[y:y + 16].sum()) for y in range(0, h, 16)]
        worst_rev = max(worst_rev, max(per))
    return worst_blk, worst_rev, area, total


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    ap = argparse.ArgumentParser(description="CyberFish 连续观测")
    ap.add_argument("--port", default="COM4")
    ap.add_argument("--secs", type=float, default=1800.0)
    ap.add_argument("--poll", type=float, default=1.0)
    ap.add_argument("--burst", type=float, default=20.0)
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
    while readline() is not None:
        pass
    # 先要一次 [lb] 把固件的统计基准立稳，丢掉这份样本再开始计时
    s.write(b"p")
    t1 = time.time()
    while time.time() - t1 < 2.0:
        l = readline()
        if l and l.startswith("[lb]"):
            break
    time.sleep(0.3)
    while readline() is not None:
        pass

    fails = []
    polls = 0
    bursts = 0
    fps_lo, fps_hi = 999.0, 0.0
    worst_blk = worst_rev = 0
    area = 0
    t0 = time.time()
    t_end = t0 + args.secs
    next_poll = t0
    next_burst = t0 + (args.burst if args.burst > 0 else 1e18)
    last_progress = t0
    next_tick = t0
    while time.time() < t_end:
        now = time.time()
        if now >= next_poll or now >= next_burst:
            if now >= next_burst:
                try:
                    frames = read_burst(s)
                    wb, wr, ar, total = burst_stats(frames)
                    area = ar
                    worst_blk = max(worst_blk, wb)
                    worst_rev = max(worst_rev, wr)
                    bursts += 1
                    if total == 0:
                        msg = "t=%.0fs burst 画面完全静止" % (time.time() - t0)
                        fails.append(msg)
                        print("[FAIL] " + msg, flush=True)
                    if wb > ar * BURST_BLK_MAX:
                        msg = "t=%.0fs burst 块变化过大 %d/%d" % (time.time() - t0, wb, ar)
                        fails.append(msg)
                        print("[FAIL] " + msg, flush=True)
                    if wr > ar * BURST_REV_MAX:
                        msg = "t=%.0fs burst 整块回闪 %d/%d" % (time.time() - t0, wr, ar)
                        fails.append(msg)
                        print("[FAIL] " + msg, flush=True)
                except Exception as e:
                    msg = "t=%.0fs burst 异常 %r" % (time.time() - t0, e)
                    fails.append(msg)
                    print("[FAIL] " + msg, flush=True)
                next_burst = time.time() + args.burst
                while readline() is not None:
                    pass
                next_poll = time.time() + args.poll
                continue
            s.write(b"p")
            tt = time.time()
            got = False
            while time.time() - tt < 3.0:
                l = readline()
                if not l:
                    continue
                if l.startswith("[pf]"):
                    break
                if not l.startswith("[lb]"):
                    continue
                got = True
                polls += 1
                lb = {k: float(v) for k, v in KV_RE.findall(l)}
                fps = lb.get("fps", 0.0)
                fps_lo = min(fps_lo, fps)
                fps_hi = max(fps_hi, fps)
                bad = []
                for k in ZERO_KEYS:
                    v = int(lb.get(k, 0))
                    if v:
                        bad.append("%s=%d" % (k, v))
                if not (45.0 <= fps <= 70.0):
                    bad.append("fps=%.1f" % fps)
                if bad:
                    msg = "t=%.0fs %s" % (time.time() - t0, " ".join(bad))
                    fails.append(msg)
                    print("[FAIL] " + msg, flush=True)
            if not got:
                msg = "t=%.0fs 没收到 [lb]" % (time.time() - t0)
                fails.append(msg)
                print("[FAIL] " + msg, flush=True)
            next_poll = time.time() + args.poll
            continue
        now = time.time()
        if now - last_progress >= 300.0:
            last_progress = now
            print("[progress] %.0f/%.0fs polls=%d bursts=%d fps=%.1f..%.1f "
                  "burst_blk=%d/%d burst_rev=%d/%d fails=%d" %
                  (now - t0, args.secs, polls, bursts, fps_lo, fps_hi, worst_blk, area,
                   worst_rev, area, len(fails)), flush=True)
        time.sleep(0.01)

    s.close()
    print("=== 连续观测: %.0fs polls=%d bursts=%d fps=%.1f..%.1f "
          "burst_blk=%d/%d burst_rev=%d/%d failures=%d ===" %
          (args.secs, polls, bursts, fps_lo, fps_hi, worst_blk, area, worst_rev, area, len(fails)))
    if fails:
        for f in fails[:10]:
            print("  - " + f)
        print("=== RESULT: FAIL ===")
        return 1
    if polls == 0 or (args.burst > 0 and bursts == 0):
        print("[FAIL] 没有完成采样")
        print("=== RESULT: FAIL ===")
        return 1
    print("=== RESULT: PASS ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
