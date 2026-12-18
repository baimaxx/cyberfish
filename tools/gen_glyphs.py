# 生成 src/glyphs.h：把 HUD 用到的中英文字形渲染成 1bit 点阵。
# 固件启动时把点阵拷进内部 RAM，ISR 渲染文字时不碰 flash。
import os
from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "src", "glyphs.h")

ASCII_FONT = r"C:\Windows\Fonts\consola.ttf"
CJK_FONT = r"C:\Windows\Fonts\msyhbd.ttc"
SIZE = 20
CELL_H = 26
BASE_Y = 20          # 基线在 cell 里的 y

STRINGS = [
    "赛博鱼缸", "CYBER AQUARIUM", "饥饿", "水质", "金币", "心情",
    "喂食", "换水", "灯光", "孵化", "亮度", "声音", "开", "关", "设置",
    "白天", "夜晚", "自动", "霓虹",
    "新鱼诞生", "鱼饿了", "水该换了", "变成幽灵", "复活",
    "成长", "等级", "系统启动", "正在注水",
    "点击水面投喂", "摇晃设备", "清洁", "浑浊",
    "你好", "恭喜", "夜", "昼", "鱼苗", "鱼蛋",
    "金币不足", "鱼缸已满", "水已换好", "晚安", "早安",
    "养鱼", "条", "秒", "分", "时", "天",
    "发现旋律", "再来一遍", "小星星", "两只老虎", "五声上行", "五声下行", "五声合奏",
    "图鉴", "小丑鱼", "黄金吊", "蓝吊", "锦鲤", "霓虹灯鱼", "孔雀鱼", "斗鱼", "神仙鱼",
    "未发现", "重复", "集齐",
]

# 界面只用到数字、大写字母和少量符号；小写字母和其余标点不渲染，省下内部 RAM 留给光晕/图鉴
ASCII_CHARS = " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ/+-.?%"


def collect():
    chars = list(ASCII_CHARS)
    seen = set(chars)
    for s in STRINGS:
        for ch in s:
            if ch not in seen:
                seen.add(ch)
                chars.append(ch)
    return chars


def render_glyph(ch, font):
    adv = int(round(font.getlength(ch)))
    if adv <= 0:
        adv = SIZE // 2
    w = adv + 6
    img = Image.new("L", (w, CELL_H), 0)
    d = ImageDraw.Draw(img)
    d.text((2, BASE_Y), ch, font=font, fill=255, anchor="ls")
    px = img.load()
    x0, y0, x1, y1 = w, CELL_H, -1, -1
    for y in range(CELL_H):
        for x in range(w):
            if px[x, y] > 110:
                x0 = min(x0, x)
                x1 = max(x1, x)
                y0 = min(y0, y)
                y1 = max(y1, y)
    if x1 < 0:  # 空白字形
        return adv, 0, 0, 0, []
    gw, gh = x1 - x0 + 1, y1 - y0 + 1
    if gw > 24:
        raise SystemExit("glyph too wide: %r (%d)" % (ch, gw))
    rows = []
    for y in range(y0, y1 + 1):
        bits = 0
        for x in range(gw):
            if px[x0 + x, y] > 110:
                bits |= 1 << (31 - x)
        rows.append(bits)
    return adv, gw, gh, y0, rows


def main():
    f_ascii = ImageFont.truetype(ASCII_FONT, SIZE)
    f_cjk = ImageFont.truetype(CJK_FONT, SIZE)
    chars = collect()

    glyphs = []
    bits = []
    for ch in chars:
        font = f_ascii if ord(ch) < 128 else f_cjk
        adv, gw, gh, yoff, rows = render_glyph(ch, font)
        off = len(bits)
        bits.extend(rows)
        glyphs.append((off, gw, gh, adv, yoff, ch))

    lines = []
    lines.append("// 自动生成，勿手改。tools/gen_glyphs.py")
    lines.append("#pragma once")
    lines.append("#include <stdint.h>")
    lines.append("")
    lines.append("#define GLYPH_CELL_H %d" % CELL_H)
    lines.append("#define GLYPH_COUNT %d" % len(glyphs))
    lines.append("#define GBITS_LEN %d" % len(bits))
    lines.append("")
    lines.append("struct Glyph { uint16_t off; uint8_t w, h, adv, yoff; };")
    lines.append("")
    lines.append("static const Glyph GLYPHS[GLYPH_COUNT] = {")
    for i in range(0, len(glyphs), 4):
        chunk = glyphs[i:i + 4]
        lines.append("    " + " ".join("{%d,%d,%d,%d,%d}," % g[:5] for g in chunk))
    lines.append("};")
    lines.append("")
    lines.append("static const uint32_t GBITS[GBITS_LEN] = {")
    for i in range(0, len(bits), 8):
        chunk = bits[i:i + 8]
        lines.append("    " + " ".join("0x%08Xu," % b for b in chunk))
    lines.append("};")
    lines.append("")
    lines.append("// UTF-8 键，和 GLYPHS 下标一一对应")
    lines.append("static const char *const GLYPH_KEYS[GLYPH_COUNT] = {")
    for i in range(0, len(glyphs), 8):
        chunk = glyphs[i:i + 8]
        lines.append("    " + " ".join('"%s",' % g[5].replace("\\", "\\\\").replace('"', '\\"') for g in chunk))
    lines.append("};")

    with open(OUT, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("glyphs=%d bits=%d bytes=%d -> %s" % (len(glyphs), len(bits), len(bits) * 4, OUT))


if __name__ == "__main__":
    main()
