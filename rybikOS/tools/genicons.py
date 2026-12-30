#!/usr/bin/env python3
"""Generates src/icons.h: 64x64 8-bit alpha masks for the toolbar icons (drawn here with simple shapes, 4x supersampled).
Run once; the generated header is committed, so building rybikOS does not need this script (or Pillow)."""
import math, sys
from PIL import Image, ImageDraw, ImageFont

OUT = sys.argv[1] if len(sys.argv) > 1 else "src/icons.h"
SS = 4                 # supersampling
N = 64 * SS            # canvas
U = N / 64.0           # one icon unit (64 units across)
BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"

class Ic:
    def __init__(self):
        self.im = Image.new("L", (N, N), 0)
        self.d = ImageDraw.Draw(self.im)
    def P(self, pts): return [(x * U, y * U) for x, y in pts]
    def line(self, pts, w=5, round=True):
        pts = self.P(pts)
        self.d.line(pts, fill=255, width=int(w * U), joint="curve")
        if round:
            for x, y in (pts[0], pts[-1]):
                r = w * U / 2
                self.d.ellipse([x - r, y - r, x + r, y + r], fill=255)
    def poly(self, pts): self.d.polygon(self.P(pts), fill=255)
    def rect(self, x0, y0, x1, y1, r=0, fill=True, w=5):
        box = [x0 * U, y0 * U, x1 * U, y1 * U]
        if fill: self.d.rounded_rectangle(box, radius=r * U, fill=255)
        else: self.d.rounded_rectangle(box, radius=r * U, outline=255, width=int(w * U))
    def circle(self, cx, cy, r, fill=True, w=5):
        box = [(cx - r) * U, (cy - r) * U, (cx + r) * U, (cy + r) * U]
        if fill: self.d.ellipse(box, fill=255)
        else: self.d.ellipse(box, outline=255, width=int(w * U))
    def arc(self, cx, cy, r, a0, a1, w=5):
        box = [(cx - r) * U, (cy - r) * U, (cx + r) * U, (cy + r) * U]
        self.d.arc(box, a0, a1, fill=255, width=int(w * U))
    def cut(self, fn):   # erase with a shape
        m = Ic(); fn(m)
        self.im = Image.composite(Image.new("L", (N, N), 0), self.im, m.im)
        self.d = ImageDraw.Draw(self.im)
    def text(self, x, y, s, size):
        f = ImageFont.truetype(BOLD, int(size * U))
        self.d.text((x * U, y * U), s, font=f, fill=255, anchor="mm")
    def out(self):
        return self.im.resize((64, 64), Image.LANCZOS)

icons = {}
def icon(name):
    def deco(fn):
        ic = Ic(); fn(ic); icons[name] = ic.out(); return fn
    return deco

def arrow(i, x0, y0, x1, y1, w=6, head=14):
    i.line([(x0, y0), (x1, y1)], w)
    a = math.atan2(y1 - y0, x1 - x0)
    for s in (-1, 1):
        b = a + math.pi + s * 0.7
        i.line([(x1, y1), (x1 + head * math.cos(b), y1 + head * math.sin(b))], w)

@icon("back")
def _(i): arrow(i, 52, 32, 12, 32)
@icon("forward")
def _(i): arrow(i, 12, 32, 52, 32)
@icon("up")
def _(i): arrow(i, 32, 52, 32, 12)
@icon("down")
def _(i): arrow(i, 32, 12, 32, 52)
@icon("go")
def _(i):
    i.circle(32, 32, 26, fill=True)
    i.cut(lambda m: (m.line([(20, 32), (42, 32)], 6), m.line([(33, 23), (43, 32), (33, 41)], 6)))
@icon("home")
def _(i):
    i.poly([(32, 8), (58, 32), (50, 32), (50, 54), (38, 54), (38, 38), (26, 38), (26, 54), (14, 54), (14, 32), (6, 32)])
@icon("reload")
def _(i):
    i.arc(32, 33, 20, 40, 340, 6)
    i.poly([(46, 6), (54, 24), (34, 22)])
@icon("stop")
def _(i):
    i.line([(14, 14), (50, 50)], 8); i.line([(50, 14), (14, 50)], 8)
@icon("folder")
def _(i):
    i.rect(6, 14, 28, 24, 3); i.rect(6, 20, 58, 52, 4)
@icon("folder_new")
def _(i):
    i.rect(4, 12, 24, 22, 3); i.rect(4, 18, 52, 52, 4)
    i.cut(lambda m: (m.line([(28, 28), (28, 44)], 5, False), m.line([(20, 36), (36, 36)], 5, False)))
    i.line([(49, 8), (49, 26)], 5); i.line([(40, 17), (58, 17)], 5)
@icon("file")
def _(i):
    i.poly([(14, 6), (40, 6), (52, 18), (52, 58), (14, 58)])
    i.cut(lambda m: m.poly([(38, 6), (38, 20), (52, 20)]))
    i.poly([(40, 10), (40, 18), (48, 18)])
@icon("file_new")
def _(i):
    i.poly([(10, 6), (34, 6), (46, 18), (46, 58), (10, 58)])
    i.cut(lambda m: m.poly([(32, 6), (32, 20), (46, 20)]))
    i.poly([(34, 10), (34, 18), (42, 18)])
    i.line([(51, 8), (51, 26)], 5); i.line([(42, 17), (60, 17)], 5)
@icon("file_py")
def _(i):
    i.poly([(10, 4), (38, 4), (54, 20), (54, 60), (10, 60)])
    i.cut(lambda m: (m.poly([(36, 4), (36, 22), (54, 22)]), ))
    i.poly([(38, 8), (38, 20), (50, 20)])
    i.cut(lambda m: m.text(31, 42, "py", 17))
@icon("open")
def _(i):
    i.rect(4, 12, 24, 22, 3)
    i.rect(4, 18, 50, 28, 3, fill=False, w=5)
    i.poly([(14, 30), (62, 30), (52, 54), (4, 54)])
@icon("save")
def _(i):
    i.rect(8, 8, 56, 56, 5)
    i.cut(lambda m: (m.rect(18, 8, 44, 24, 0), m.rect(16, 36, 48, 56, 2)))
    i.rect(34, 11, 41, 21, 1)
@icon("trash")
def _(i):
    i.rect(10, 14, 54, 20, 2); i.rect(24, 6, 40, 14, 3)
    i.poly([(14, 24), (50, 24), (46, 58), (18, 58)])
    i.cut(lambda m: [m.line([(26, 30), (27, 52)], 4, False), m.line([(38, 30), (37, 52)], 4, False), m.line([(32, 30), (32, 52)], 4, False)])
@icon("rename")
def _(i):
    i.poly([(40, 8), (56, 24), (24, 56), (8, 56), (8, 40)])
    i.cut(lambda m: m.line([(14, 50), (50, 14)], 3, False))
    i.poly([(36, 12), (52, 28), (44, 20)])
@icon("eye")
def _(i):
    i.arc(32, 52, 38, 235, 305, 6); i.arc(32, 12, 38, 55, 125, 6)
    i.circle(32, 32, 9, True)
@icon("eye_off")
def _(i):
    i.arc(32, 52, 38, 235, 305, 6); i.arc(32, 12, 38, 55, 125, 6)
    i.circle(32, 32, 9, True)
    i.line([(10, 54), (54, 10)], 6)
@icon("disk")
def _(i):
    i.rect(6, 22, 58, 48, 5); i.cut(lambda m: (m.circle(48, 35, 3.5, True), m.line([(14, 35), (34, 35)], 4, False)))
@icon("play")
def _(i): i.poly([(18, 8), (54, 32), (18, 56)])
@icon("pause")
def _(i): i.rect(12, 8, 26, 56, 3); i.rect(38, 8, 52, 56, 3)
@icon("spk")
def _(i):
    i.poly([(6, 24), (18, 24), (32, 10), (32, 54), (18, 40), (6, 40)])
@icon("vol_minus")
def _(i):
    i.poly([(4, 24), (14, 24), (26, 12), (26, 52), (14, 40), (4, 40)])
    i.line([(38, 32), (58, 32)], 6)
@icon("vol_plus")
def _(i):
    i.poly([(2, 24), (12, 24), (24, 12), (24, 52), (12, 40), (2, 40)])
    i.line([(36, 32), (60, 32)], 6); i.line([(48, 20), (48, 44)], 6)
@icon("mute")
def _(i):
    i.poly([(4, 24), (14, 24), (26, 12), (26, 52), (14, 40), (4, 40)])
    i.line([(38, 24), (58, 40)], 5); i.line([(58, 24), (38, 40)], 5)
@icon("wide")
def _(i):
    for (a, b, c, d) in ((8, 8, 24, 8), (8, 8, 8, 24)): i.line([(a, b), (c, d)], 6)
    i.line([(56, 8), (40, 8)], 6); i.line([(56, 8), (56, 24)], 6)
    i.line([(8, 56), (24, 56)], 6); i.line([(8, 56), (8, 40)], 6)
    i.line([(56, 56), (40, 56)], 6); i.line([(56, 56), (56, 40)], 6)
@icon("small")
def _(i):
    i.line([(24, 8), (24, 24)], 6); i.line([(8, 24), (24, 24)], 6)
    i.line([(40, 8), (40, 24)], 6); i.line([(56, 24), (40, 24)], 6)
    i.line([(24, 56), (24, 40)], 6); i.line([(8, 40), (24, 40)], 6)
    i.line([(40, 56), (40, 40)], 6); i.line([(56, 40), (40, 40)], 6)
@icon("scan")
def _(i):
    i.circle(26, 26, 17, False, 6); i.line([(39, 39), (56, 56)], 8)
@icon("wifi")
def _(i):
    for r in (14, 26, 38): i.arc(32, 50, r, 225, 315, 6)
    i.circle(32, 50, 4.5, True)
@icon("plug")
def _(i):
    i.rect(16, 18, 48, 36, 5); i.rect(22, 6, 28, 20, 1); i.rect(36, 6, 42, 20, 1)
    i.line([(32, 36), (32, 46)], 6); i.line([(32, 46), (32, 58)], 6)
@icon("unplug")
def _(i):
    i.rect(16, 18, 48, 36, 5); i.rect(22, 6, 28, 20, 1); i.rect(36, 6, 42, 20, 1)
    i.line([(32, 36), (32, 50)], 6)
    i.line([(6, 58), (58, 8)], 6)
@icon("log")
def _(i):
    for y in (14, 28, 42, 56): i.line([(10, y), (54, y)], 5)
@icon("undo")
def _(i):
    i.arc(34, 38, 18, 180, 80, 6); i.poly([(4, 30), (24, 20), (22, 42)])
@icon("redo")
def _(i):
    i.arc(30, 38, 18, 100, 360, 6); i.poly([(60, 30), (40, 20), (42, 42)])
@icon("eraser")
def _(i):
    i.poly([(24, 8), (58, 26), (40, 56), (6, 38)])
    i.cut(lambda m: m.line([(16, 26), (48, 44)], 3, False))
    i.rect(2, 54, 62, 60, 2)
@icon("plus")
def _(i): i.line([(32, 10), (32, 54)], 8); i.line([(10, 32), (54, 32)], 8)
@icon("minus")
def _(i): i.line([(10, 32), (54, 32)], 8)
@icon("flag")
def _(i):
    i.line([(18, 6), (18, 58)], 6); i.poly([(20, 8), (54, 20), (20, 34)])
@icon("new")
def _(i):
    i.circle(32, 32, 24, False, 6); i.line([(32, 20), (32, 44)], 6); i.line([(20, 32), (44, 32)], 6)
@icon("terminal")
def _(i):
    i.rect(4, 8, 60, 56, 6, fill=False, w=5)
    i.line([(14, 22), (26, 32), (14, 42)], 5); i.line([(32, 44), (48, 44)], 5)
@icon("run")
def _(i):
    i.circle(32, 32, 27, True); i.cut(lambda m: m.poly([(25, 18), (47, 32), (25, 46)]))
@icon("copy")
def _(i):
    i.rect(22, 4, 58, 44, 5, fill=False, w=5)
    i.rect(6, 18, 42, 60, 5)
@icon("cut")
def _(i):
    i.line([(18, 8), (42, 40)], 5); i.line([(46, 8), (22, 40)], 5)
    i.circle(18, 48, 8, False, 5); i.circle(46, 48, 8, False, 5)
@icon("paste")
def _(i):
    i.rect(8, 10, 56, 58, 5)
    i.cut(lambda m: (m.rect(15, 20, 49, 52, 2),))
    i.rect(20, 4, 44, 16, 4)
    i.line([(22, 32), (42, 32)], 4); i.line([(22, 42), (42, 42)], 4)
@icon("search")
def _(i): i.circle(26, 26, 17, False, 6); i.line([(39, 39), (56, 56)], 8)
@icon("gear")
def _(i):
    i.circle(32, 32, 17, True)
    for k in range(8):
        a = k * math.pi / 4
        c, s = math.cos(a), math.sin(a)
        i.poly([(32 + c * 14 - s * 6, 32 + s * 14 + c * 6), (32 + c * 27 - s * 5, 32 + s * 27 + c * 5), (32 + c * 27 + s * 5, 32 + s * 27 - c * 5), (32 + c * 14 + s * 6, 32 + s * 14 - c * 6)])
    i.cut(lambda m: m.circle(32, 32, 7, True))
@icon("close")
def _(i): i.line([(14, 14), (50, 50)], 8); i.line([(50, 14), (14, 50)], 8)
@icon("check")
def _(i): i.line([(10, 34), (26, 50), (56, 14)], 8)
@icon("calendar")
def _(i):
    i.rect(6, 10, 58, 58, 6); i.cut(lambda m: m.rect(12, 26, 52, 52, 2))
    i.rect(16, 4, 22, 16, 2); i.rect(42, 4, 48, 16, 2)
    for (x, y) in ((20, 34), (32, 34), (44, 34), (20, 44), (32, 44)): i.rect(x - 3, y - 3, x + 3, y + 3, 1)
@icon("bluetooth")
def _(i):
    i.line([(18, 20), (46, 44), (32, 56), (32, 8), (46, 20), (18, 44)], 5)
@icon("usb")
def _(i):
    i.line([(32, 56), (32, 12)], 5); i.poly([(32, 4), (24, 16), (40, 16)])
    i.line([(32, 40), (46, 30), (46, 22)], 4); i.rect(42, 14, 50, 22, 1)
    i.line([(32, 34), (18, 26), (18, 20)], 4); i.circle(18, 18, 5, True); i.circle(32, 58, 5, True)
@icon("download")
def _(i):
    arrow(i, 32, 8, 32, 42); i.line([(10, 54), (54, 54)], 6)
@icon("info")
def _(i):
    i.circle(32, 32, 26, True); i.cut(lambda m: (m.line([(32, 28), (32, 46)], 6, False), m.circle(32, 19, 3.6, True)))
@icon("user")
def _(i): i.circle(32, 20, 12, True); i.poly([(8, 58), (12, 40), (22, 34), (42, 34), (52, 40), (56, 58)])
@icon("lock")
def _(i): i.rect(10, 28, 54, 58, 5); i.arc(32, 28, 12, 180, 360, 6); i.cut(lambda m: m.circle(32, 42, 4, True))
@icon("image")
def _(i):
    i.rect(6, 10, 58, 54, 4, fill=False, w=5); i.circle(20, 24, 5, True); i.poly([(10, 50), (26, 32), (36, 44), (44, 36), (56, 50)])
@icon("music")
def _(i):
    i.line([(24, 46), (24, 10), (52, 6), (52, 42)], 5); i.circle(17, 48, 9, True); i.circle(45, 44, 9, True)
@icon("film")
def _(i):
    i.rect(6, 8, 58, 56, 4)
    i.cut(lambda m: [m.rect(11 + 11 * k, 12, 17 + 11 * k, 18, 1) or m.rect(11 + 11 * k, 46, 17 + 11 * k, 52, 1) for k in range(4)] + [m.rect(14, 24, 50, 40, 2)])
@icon("sun")
def _(i):
    i.circle(32, 32, 11, True)
    for k in range(8):
        a = k * math.pi / 4
        i.line([(32 + 19 * math.cos(a), 32 + 19 * math.sin(a)), (32 + 27 * math.cos(a), 32 + 27 * math.sin(a))], 5)
@icon("monitor")
def _(i):
    i.rect(4, 8, 60, 44, 4, fill=False, w=5); i.rect(26, 44, 38, 54, 1); i.rect(16, 52, 48, 58, 2)
@icon("download_box")
def _(i):
    i.rect(8, 6, 56, 58, 5)
    i.cut(lambda m: (m.line([(32, 14), (32, 38)], 6, False), m.poly([(20, 32), (44, 32), (32, 46)]), m.line([(18, 50), (46, 50)], 5, False)))
@icon("star")
def _(i):
    pts = []
    for k in range(10):
        r = 27 if k % 2 == 0 else 11
        a = -math.pi / 2 + k * math.pi / 5
        pts.append((32 + r * math.cos(a), 33 + r * math.sin(a)))
    i.poly(pts)

@icon("pencil")
def _(i):
    i.poly([(44, 6), (58, 20), (22, 56), (6, 58), (8, 42)])
    i.cut(lambda m: m.line([(14, 48), (50, 12)], 3, False))
    i.poly([(40, 10), (54, 24), (47, 17)])
@icon("line_tool")
def _(i):
    i.line([(14, 50), (50, 14)], 6); i.circle(12, 52, 7, True); i.circle(52, 12, 7, True)
@icon("rect_tool")
def _(i): i.rect(8, 14, 56, 50, 3, fill=False, w=6)
@icon("oval_tool")
def _(i): i.d.ellipse([8 * U, 14 * U, 56 * U, 50 * U], outline=255, width=int(6 * U))
@icon("bucket")
def _(i):
    i.poly([(30, 8), (54, 32), (34, 54), (8, 30)])
    i.cut(lambda m: m.line([(14, 30), (46, 30)], 3, False))
    i.poly([(56, 40), (62, 52), (50, 52)]); i.circle(56, 54, 5, True)
@icon("solid")
def _(i): i.rect(10, 12, 54, 52, 4)
@icon("outline")
def _(i): i.rect(10, 12, 54, 52, 4, fill=False, w=6)
@icon("power")
def _(i):
    i.arc(32, 34, 22, 300, 240, 6); i.line([(32, 6), (32, 32)], 6)
@icon("clock")
def _(i):
    i.circle(32, 32, 26, False, 5); i.line([(32, 16), (32, 32), (44, 38)], 5)
@icon("globe")
def _(i):
    i.circle(32, 32, 26, False, 5); i.d.ellipse([18 * U, 6 * U, 46 * U, 58 * U], outline=255, width=int(4 * U))
    i.line([(6, 32), (58, 32)], 4); i.line([(10, 19), (54, 19)], 3); i.line([(10, 45), (54, 45)], 3)
@icon("keyboard")
def _(i):
    i.rect(4, 14, 60, 50, 5, fill=False, w=5)
    for r in range(3):
        for c in range(5): i.rect(10 + c * 9, 21 + r * 9, 14 + c * 9, 25 + r * 9, 1)
@icon("grid")
def _(i):
    for (x, y) in ((8, 8), (36, 8), (8, 36), (36, 36)): i.rect(x, y, x + 20, y + 20, 4)
@icon("battery")
def _(i):
    i.rect(4, 18, 54, 46, 5, fill=False, w=5); i.rect(56, 28, 62, 36, 1); i.rect(10, 24, 40, 40, 2)
@icon("skip_prev")
def _(i):
    i.rect(10, 10, 16, 54, 2); i.poly([(54, 10), (54, 54), (20, 32)])
@icon("skip_next")
def _(i):
    i.rect(48, 10, 54, 54, 2); i.poly([(10, 10), (10, 54), (44, 32)])
@icon("square")
def _(i): i.rect(12, 12, 52, 52, 4)
@icon("list")
def _(i):
    for y in (14, 32, 50):
        i.circle(10, y, 4, True); i.line([(20, y), (56, y)], 5)
@icon("wifi_off")
def _(i):
    for r in (14, 26, 38): i.arc(32, 50, r, 225, 315, 6)
    i.circle(32, 50, 4.5, True); i.line([(8, 56), (56, 8)], 6)
@icon("mouse")
def _(i):
    i.rect(16, 4, 48, 60, 16, fill=False, w=5); i.line([(32, 4), (32, 26)], 4); i.line([(16, 26), (48, 26)], 4)
@icon("touchpad")
def _(i):
    i.rect(6, 10, 58, 54, 5, fill=False, w=5); i.line([(6, 42), (58, 42)], 4); i.line([(32, 42), (32, 54)], 4)

@icon("calculator")
def _(i):
    i.rect(10, 4, 54, 60, 6)
    i.cut(lambda m: [m.rect(16, 10, 48, 22, 2)] + [m.rect(17 + 12 * c, 29 + 11 * r, 24 + 12 * c, 36 + 11 * r, 2) for r in range(3) for c in range(3)])
@icon("mine")
def _(i):
    i.circle(32, 32, 15, True)
    for k in range(8):
        a = k * math.pi / 4
        i.line([(32 + 12 * math.cos(a), 32 + 12 * math.sin(a)), (32 + 26 * math.cos(a), 32 + 26 * math.sin(a))], 5)
    i.cut(lambda m: m.circle(26, 26, 4, True))
@icon("snake")
def _(i):
    i.line([(52, 12), (14, 12), (14, 32), (46, 32), (46, 52), (14, 52)], 9)
    i.circle(52, 12, 7, True); i.cut(lambda m: m.circle(54, 10, 2.2, True))
@icon("palette")
def _(i):
    i.circle(32, 32, 27, True)
    i.cut(lambda m: [m.circle(20, 28, 5, True), m.circle(32, 17, 5, True), m.circle(45, 28, 5, True), m.circle(42, 44, 7, True)])
@icon("pause_circle")
def _(i):
    i.circle(32, 32, 27, True); i.cut(lambda m: (m.rect(21, 18, 28, 46, 2), m.rect(36, 18, 43, 46, 2)))

names = list(icons)
with open(OUT, "w") as f:
    f.write("/* Generated by tools/genicons.py: 64x64 alpha masks of the toolbar icons. */\n")
    f.write("enum {\n" + "".join("    IC_%s,\n" % n.upper() for n in names) + "    IC_COUNT\n};\n")
    f.write("static const char *const icon_names[IC_COUNT] = {" + ",".join('"%s"' % n for n in names) + "};\n")
    f.write("static const unsigned char icon_data[IC_COUNT][64 * 64] = {\n")
    for n in names:
        px = list(icons[n].tobytes())
        f.write("{" + ",".join(str(v) for v in px) + "},\n")
    f.write("};\n")
print(len(names), "icons")

if "--sheet" in sys.argv:
    cols = 10
    rows = (len(names) + cols - 1) // cols
    sheet = Image.new("RGB", (cols * 72, rows * 72), (32, 35, 46))
    for k, n in enumerate(names):
        sheet.paste((226, 231, 242), (4 + (k % cols) * 72, 4 + (k // cols) * 72), icons[n])
    sheet.save("/tmp/iconsheet.png")
