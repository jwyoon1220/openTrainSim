#!/usr/bin/env python3
"""열차 안내 LED의 안내 문구 글자띠(msg_*.png)를 만듭니다.

한 줄은 192 × 16 LED(가로 12칸 × 16점, 텍스처 960 × 90 px, 점 간격 5 px)입니다. 글자는 Noto Sans CJK
굵은체를 칸 크기로 줄여 켜진 점만 둥근 LED로 찍습니다. 글자가 12자를 넘으면 칸을 줄입니다.
필요: Pillow, Noto Sans CJK Bold. 사용: python3 tools/TrainInfoGlyphs.py <textures 디렉터리>
"""
import sys
from PIL import Image, ImageDraw, ImageFont

FONT = "/usr/share/fonts/noto-cjk/NotoSansCJK-Bold.ttc"
GREEN, ORANGE, RED = (40, 235, 100), (255, 150, 30), (255, 45, 25)
PITCH, TOP = 5, 5  # px per LED, top margin

# 이름: (칸 수, [(글자, 색), …]); 공백은 한 칸
MESSAGES = {
    "msg_line_hang": (1, [("행", GREEN)]),
    "msg_line_express": (2, [("급행", GREEN)]),
    "msg_left": (12, [("열차가 ", GREEN), ("잠시후", RED), (" 도착합니다", GREEN)]),
    "msg_coming": (12, [("열차가 ", GREEN), ("들어오고", RED), (" 있습니다", GREEN)]),
    "msg_next_stop": (12, [("다음에 ", ORANGE), ("정차하는", RED), (" 역은", ORANGE)]),
    "msg_station_end": (5, [("역입니다", GREEN)]),
    "msg_board": (12, [("질서있게 ", ORANGE), ("승차하여", RED)]),
    "msg_please": (12, [("주시기 바랍니다", GREEN)]),
    "msg_just_left": (12, [("열차가 방금 ", GREEN), ("출발하였으니", RED)]),
    "msg_next_train": (12, [("다음열차를 ", ORANGE), ("이용하여", RED)]),
}


def glyph(font, ch, w, h):
    im = Image.new("L", (w * 8, h * 8))
    d = ImageDraw.Draw(im)
    box = d.textbbox((0, 0), ch, font=font)
    d.text(((w * 8 - (box[2] - box[0])) / 2 - box[0], (h * 8 - (box[3] - box[1])) / 2 - box[1]), ch, font=font, fill=255)
    return im.resize((w, h), Image.BOX)


def render(cells, runs):
    chars = [(c, col) for text, col in runs for c in text]
    dots = cells * 16
    width = sum(0.5 if c == " " else 1.0 for c, _ in chars)  # 공백은 반 칸
    pitch = min(16, int(dots // width))
    font = ImageFont.truetype(FONT, 15 * 8, index=1)  # KR
    on = {}
    at = 0
    for c, col in chars:
        if c == " ":
            at += pitch // 2
            continue
        g = glyph(font, c, pitch - 1, 15)
        for y in range(15):
            for x in range(pitch - 1):
                if g.getpixel((x, y)) > 110:
                    on[(at + x, y)] = col
        at += pitch
    im = Image.new("RGB", (dots * PITCH, 16 * PITCH + 2 * TOP))
    d = ImageDraw.Draw(im)
    for (x, y), col in on.items():
        cx, cy = x * PITCH + 2.5, TOP + y * PITCH + 2.5 + 0.5 * PITCH
        d.ellipse((cx - 2, cy - 2, cx + 2, cy + 2), fill=col)
    return im


if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "."
    for name, (cells, runs) in MESSAGES.items():
        render(cells, runs).save(f"{out}/{name}.png")
