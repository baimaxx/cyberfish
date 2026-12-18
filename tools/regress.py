#!/usr/bin/env python3
"""一键回归：功能全套 / 底部压测 / 连点探测 / 抓帧结构检查。

用法:
  python tools/regress.py [--port COM4] [--suite all|functional|stress|probe|frame]
                          [--settle 7] [--no-reset] [--dump-dir DIR]

串口诊断协议：`[tag] key=value key=value ...`，按 key 名解析，不依赖字段顺序。
退出码 0 = 全部通过（over / miss / bad 全 0、fps 正常、抓帧结构正常），1 = 有失败。
"""
import argparse
import os
import re
import sys
import time

import numpy as np
import serial

KV_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=(-?[0-9]+(?:\.[0-9]+)?)")

# [lb] 字段名冻结：缺任何一个都算失败（防止改代码时把字段弄丢/改名）
REQUIRED_LB = [
    "t", "fps", "isr", "cpf", "max", "lat", "lat_px0", "lat_px1", "blk0", "over", "miss", "bad",
    "fish", "heap", "ovf", "fpool", "fpool_cap", "hudrace", "hudempty", "hudms", "fishskip",
    "fishskip_pool", "fishband", "fishhud", "sideflip", "straddle", "loopavg", "loopmax",
    "pollavg", "pollmax", "period", "fishhole", "deg_spark", "deg_ripple", "deg_glow",
    "deg_part", "rowblk", "rowblk_cap", "tod", "night", "codex", "codex_all",
]
ZERO_KEYS = ["over", "miss", "bad", "ovf", "hudrace", "fishband", "fishhud",
             "fishskip", "fishskip_pool", "fishhole"]
DEG_KEYS = ["deg_spark", "deg_ripple", "deg_glow", "deg_part"]


def parse_kv(line):
    return {k: float(v) for k, v in KV_RE.findall(line)}


class Rig:
    def __init__(self, port, settle, do_reset):
        self.s = serial.Serial(port, 115200, timeout=0.05)
        self.s.dtr = False
        self.s.rts = False
        self.failures = []
        self.worst_lb_max = 0.0
        self.worst_blk = (None, 0.0)
        self.settle = settle
        if do_reset:
            self.reset()

    def fail(self, msg):
        self.failures.append(msg)
        print("[FAIL] " + msg)

    def lines_until(self, pred, timeout):
        out = []
        t0 = time.time()
        while time.time() - t0 < timeout:
            raw = self.s.readline()
            if not raw:
                continue
            txt = raw.decode("utf-8", "replace").strip()
            if not txt:
                continue
            out.append(txt)
            if pred(txt):
                break
        return out

    def reset(self):
        s = self.s
        s.setDTR(False)
        s.setRTS(True)
        time.sleep(0.1)
        s.setDTR(True)
        s.setRTS(False)
        time.sleep(0.1)
        s.setDTR(False)
        s.setRTS(False)
        lines = self.lines_until(lambda t: t.startswith("[sys] ready"), 25.0)
        if not any(t.startswith("[sys] ready") for t in lines):
            self.fail("boot: 等不到 [sys] ready（收到 %d 行）" % len(lines))
            return
        print("[boot] ready")
        time.sleep(self.settle)

    def drain(self):
        self.s.reset_input_buffer()

    def write(self, data):
        self.s.write(data if isinstance(data, bytes) else data.encode())

    def key(self, ch, wait=0.25):
        self.write(ch)
        time.sleep(wait)

    def check_lb(self, label, lb):
        ok = True
        before = len(self.failures)
        for k in REQUIRED_LB:
            if k not in lb:
                self.fail("%s: [lb] 缺字段 %s" % (label, k))
                ok = False
        for k in ZERO_KEYS:
            v = lb.get(k)
            if v is not None and v != 0:
                self.fail("%s: %s=%g（应为 0）" % (label, k, v))
                ok = False
        fps = lb.get("fps", 0)
        if not (45.0 <= fps <= 70.0):
            self.fail("%s: fps=%.1f 超出 45..70" % (label, fps))
            ok = False
        if lb.get("fpool", 0) > lb.get("fpool_cap", 0):
            self.fail("%s: fpool=%g 超过 fpool_cap=%g" % (label, lb["fpool"], lb["fpool_cap"]))
            ok = False
        if lb.get("fish", 0) < 1:
            self.fail("%s: fish=%g" % (label, lb["fish"]))
            ok = False
        self.worst_lb_max = max(self.worst_lb_max, lb.get("max", 0))
        return ok and len(self.failures) == before

    def sample(self, label, blocks=True, allow_deg=False):
        """发 'p' 收 [lb]/[pf] 并断言；发 'g' 收 [blk] 并断言 over==0。"""
        self.drain()
        self.write(b"p")
        lines = self.lines_until(lambda t: t.startswith("[pf]"), 4.0)
        lb_txt = next((t for t in lines if t.startswith("[lb]")), None)
        if lb_txt is None:
            self.fail("%s: 没收到 [lb]（收到 %d 行）" % (label, len(lines)))
            return None
        lb = parse_kv(lb_txt)
        ok = self.check_lb(label, lb)
        if not allow_deg:
            for k in DEG_KEYS:
                v = int(lb.get(k, 0))
                if v:
                    self.fail("%s: %s=%d（正常操作不应触发预算降级）" % (label, k, v))
                    ok = False
        worst_y, worst_us = None, 0.0
        if blocks:
            self.drain()
            self.write(b"g")
            bl = self.lines_until(lambda t: t.startswith("[blk] frames="), 1.5)
            bl += self.lines_until(lambda t: False, 0.35)
            for t in bl:
                if not t.startswith("[blk]") or "y=" not in t:
                    continue
                b = parse_kv(t)
                if b.get("over", 0) > 0:
                    self.fail("%s: 块 y=%d over=%d" % (label, int(b["y"]), int(b["over"])))
                    ok = False
                if b.get("us", 0) > worst_us:
                    worst_us, worst_y = b["us"], int(b["y"])
            if worst_y is not None and worst_us > self.worst_blk[1]:
                self.worst_blk = (worst_y, worst_us)
        tag = "[ok]" if ok else "[FAIL]"
        hole = int(lb.get("fishhole", 0))
        deg = sum(int(lb.get(k, 0)) for k in DEG_KEYS)
        print("%s %-14s over=%d miss=%d bad=%d fps=%.1f max=%.0fus worst_blk=%s:%dus hole=%d deg=%d" %
              (tag, label, int(lb.get("over", 0)), int(lb.get("miss", 0)), int(lb.get("bad", 0)),
               lb.get("fps", 0), lb.get("max", 0), worst_y, int(worst_us), hole, deg))
        return lb

    # ---------------- 场景 ----------------
    def suite_functional(self):
        """功能全套：底栏/设置面板/大尺寸鱼/连续喂食（原 b18）。"""
        self.sample("BASE")
        self.key("B", 1.3)
        self.sample("SET_OPEN")
        self.key("B", 1.0)
        self.sample("SET_CLOSE")
        self.write("K75\n")
        time.sleep(1.0)
        self.drain()
        self.write(b"Q")
        qlines = self.lines_until(lambda t: False, 0.8)
        fishst = [t for t in qlines if t.startswith("[fishst]")]
        if not fishst:
            self.fail("functional: Q 没有输出 [fishst]")
        else:
            lens = [float(m.group(1)) for t in fishst for m in [re.search(r"len=([0-9.]+)", t)] if m]
            if not lens or max(lens) < 74:
                self.fail("functional: K75 后体长异常 %s" % lens)
        self.sample("BIG")
        for rnd in (1, 2):
            for _ in range(20):
                self.write(b"f")
                time.sleep(0.25)
            time.sleep(0.4)
            self.sample("FEED%d" % rnd)
            time.sleep(3.0)
            self.sample("FEED%dB" % rnd)
        self.key("B", 1.3)
        self.sample("SETBIG")
        self.key("B", 1.0)

    def suite_stress(self):
        """底部抢食压测（原 b20）：20 连点 ×2 轮，5 条 75px 鱼挤底部。"""
        self.write("K75\n")
        time.sleep(1.0)
        self.sample("PRE", allow_deg=True)
        xs = (120, 240, 360)
        for rnd in (1, 2):
            for i in range(20):
                self.write("T%d 500\n" % xs[i % 3])
                time.sleep(0.25)
            time.sleep(0.4)
            self.sample("BOT%d" % rnd, allow_deg=True)
            time.sleep(2.0)
            self.sample("BOT%dB" % rnd, allow_deg=True)

    def suite_probe(self, n=10):
        """连点后逐窗采样（原 probe_over）：连续 20 次点 y=500，跟踪后续超窗。"""
        self.write("K75\n")
        time.sleep(1.0)
        xs = (120, 240, 360)
        for i in range(20):
            self.write("T%d 500\n" % xs[i % 3])
            time.sleep(0.25)
        for k in range(n):
            time.sleep(0.4)
            self.sample("PROBE%d" % k, blocks=False, allow_deg=True)

    def capture_frame(self):
        self.drain()
        self.write(b"i")
        lines = self.lines_until(lambda t: t.startswith("[img]"), 8.0)
        hdr = next((t for t in lines if t.startswith("[img]")), None)
        if hdr is None:
            raise RuntimeError("没收到 [img] 帧头")
        parts = hdr.split()
        w, h = int(parts[1]), int(parts[2])
        need = w * h * 2
        data = b""
        t0 = time.time()
        while len(data) < need and time.time() - t0 < 15.0:
            chunk = self.s.read(min(8192, need - len(data)))
            if chunk:
                data += chunk
        if len(data) < need:
            raise RuntimeError("抓帧短读 %d/%d" % (len(data), need))
        self.lines_until(lambda t: t.startswith("[imgend]"), 1.0)
        a = np.frombuffer(data, dtype="<u2").reshape(h, w)
        r = ((a >> 11) & 31).astype(np.uint16) * 255 // 31
        g = ((a >> 5) & 63).astype(np.uint16) * 255 // 63
        b = (a & 31).astype(np.uint16) * 255 // 31
        return np.stack([r, g, b], -1).astype(np.uint8)

    def capture_burst(self, n=4):
        """用 I/J 抓连续 n 帧（4 倍抽样）：ISR 边抄边照常刷新，主循环不被卡住。"""
        self.drain()
        self.write(b"I")
        time.sleep(0.8)
        self.write(b"J")
        lines = self.lines_until(lambda t: t.startswith("[capn]"), 5.0)
        if not any(t.startswith("[capn]") for t in lines):
            raise RuntimeError("没收到 [capn]")
        frames = []
        for _ in range(n):
            hdr_lines = self.lines_until(lambda t: t.startswith("[img]"), 5.0)
            hdr = next((t for t in hdr_lines if t.startswith("[img]")), None)
            if hdr is None:
                raise RuntimeError("没收到 [img] 帧头")
            parts = hdr.split()
            w, h = int(parts[1]), int(parts[2])
            need = w * h * 2
            data = bytearray()
            t0 = time.time()
            while len(data) < need and time.time() - t0 < 15.0:
                chunk = self.s.read(min(8192, need - len(data)))
                if chunk:
                    data += chunk
            if len(data) < need:
                raise RuntimeError("抓帧短读 %d/%d" % (len(data), need))
            frames.append(np.frombuffer(bytes(data), dtype="<u2").reshape(h, w))
            self.lines_until(lambda t: t.startswith("[imgend]"), 1.0)
        return frames

    def suite_frame(self, dump_dir=None):
        """抓帧结构 sanity：非空、HUD 条带在、帧间差正常；不做金样比对（允许重基线）。"""
        f1 = self.capture_frame()
        time.sleep(0.8)
        f2 = self.capture_frame()
        ok = True
        h, w = f1.shape[:2]
        if f1.shape != f2.shape:
            self.fail("frame: 两帧尺寸不一致 %s vs %s" % (f1.shape, f2.shape))
            return
        mean = float(f1.mean())
        if not (8.0 <= mean <= 235.0):
            self.fail("frame: 平均亮度 %.1f 异常" % mean)
            ok = False
        q = (f1 // 8).reshape(-1, 3)
        uniq = int(np.unique(q, axis=0).shape[0])
        if uniq < 24:
            self.fail("frame: 颜色种类太少 uniq=%d" % uniq)
            ok = False
        # 抓帧是 4 倍抽样（480x640 -> 120x160），坐标按比例换算后再切条带
        top_n = max(1, (54 * h + 639) // 640)
        bot_y = 596 * h // 640
        mid0, mid1 = 80 * h // 640, 520 * h // 640
        top = f1[:top_n]
        top_bright = int((top.max(axis=-1) > 140).sum())
        if top.std() < 15.0 or top_bright < 150:
            self.fail("frame: 顶部 HUD 条带内容异常 std=%.1f bright=%d" % (top.std(), top_bright))
            ok = False
        bot = f1[bot_y:]
        bot_bright = int((bot.max(axis=-1) > 140).sum())
        if bot.std() < 10.0 or bot_bright < 40:
            self.fail("frame: 底部按钮条带内容异常 std=%.1f bright=%d" % (bot.std(), bot_bright))
            ok = False
        mid = f1[mid0:mid1]
        if mid.std() < 10.0 or float((mid.max(axis=-1) > 40).mean()) < 0.3:
            self.fail("frame: 水体区域异常 std=%.1f" % mid.std())
            ok = False
        diff = float(np.abs(f1.astype(np.int16) - f2.astype(np.int16)).mean())
        if not (0.01 <= diff <= 30.0):
            self.fail("frame: 帧间差 %.3f 异常（静止或花屏）" % diff)
            ok = False
        # 连续 4 帧帧间差：某块突然大变大变（撕裂/缺块），或某块像素「亮一帧又回去」（闪）
        burst = self.capture_burst(4)
        bh, bw = burst[0].shape
        area = 16 * bw
        worst_blk = 0
        worst_rev = 0
        for i in range(3):
            d = burst[i] != burst[i + 1]
            per = [int(d[y:y + 16].sum()) for y in range(0, bh, 16)]
            worst_blk = max(worst_blk, max(per))
        for i in range(2):
            a, b, c = burst[i], burst[i + 1], burst[i + 2]
            rev = (a == c) & (a != b)
            per = [int(rev[y:y + 16].sum()) for y in range(0, bh, 16)]
            worst_rev = max(worst_rev, max(per))
        if worst_blk > area * 0.4:
            self.fail("frame: 连帧块变化过大 %d/%d" % (worst_blk, area))
            ok = False
        if worst_rev > area * 0.05:
            self.fail("frame: 连帧出现整块回闪 %d/%d" % (worst_rev, area))
            ok = False
        if dump_dir:
            try:
                from PIL import Image
                os.makedirs(dump_dir, exist_ok=True)
                Image.fromarray(f1).save(os.path.join(dump_dir, "regress_frame1.png"))
                Image.fromarray(f2).save(os.path.join(dump_dir, "regress_frame2.png"))
            except Exception as e:  # 没装 Pillow 不影响判定
                print("[warn] 保存抓帧失败: %s" % e)
        print("%s %-14s %dx%d mean=%.1f uniq=%d hudtop_bright=%d hudbot_bright=%d diff=%.3f "
              "burst_blk=%d/%d burst_rev=%d/%d" %
              ("[ok]" if ok else "[FAIL]", "FRAME", w, h, mean, uniq, top_bright, bot_bright, diff,
               worst_blk, area, worst_rev, area))


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    ap = argparse.ArgumentParser(description="CyberFish 一键回归")
    ap.add_argument("--port", default="COM4")
    ap.add_argument("--suite", default="all",
                    choices=["all", "functional", "stress", "probe", "frame"])
    ap.add_argument("--settle", type=float, default=7.0, help="复位后等注水动画结束的秒数")
    ap.add_argument("--no-reset", action="store_true", help="不复位板子（默认先复位等 [sys] ready）")
    ap.add_argument("--dump-dir", default=None, help="保存抓帧 PNG 的目录（可选）")
    args = ap.parse_args()

    try:
        rig = Rig(args.port, args.settle, not args.no_reset)
    except serial.SerialException as e:
        print("[FAIL] 打不开串口 %s: %s" % (args.port, e))
        return 1

    def run(name, fn):
        print("--- %s ---" % name)
        try:
            fn()
        except Exception as e:
            rig.fail("%s: 异常 %r" % (name, e))

    try:
        if args.suite in ("all", "functional"):
            run("functional", rig.suite_functional)
        if args.suite in ("all", "stress"):
            run("stress", rig.suite_stress)
        if args.suite in ("all", "probe"):
            run("probe", rig.suite_probe)
        if args.suite in ("all", "frame"):
            run("frame", lambda: rig.suite_frame(args.dump_dir))
    finally:
        rig.s.close()

    print("=== 汇总: worst_lb_max=%.0fus worst_blk=%s:%dus failures=%d ===" %
          (rig.worst_lb_max, rig.worst_blk[0], int(rig.worst_blk[1]), len(rig.failures)))
    if rig.failures:
        for f in rig.failures[:20]:
            print("  - " + f)
        print("=== RESULT: FAIL ===")
        return 1
    print("=== RESULT: PASS ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
