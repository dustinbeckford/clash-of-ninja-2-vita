"""Draws a game's bubble, start screen and loading picture (no art of the game's): python make_art.py <game>"""
import math, os, sys
from PIL import Image, ImageDraw, ImageFont
from games import GAMES
g = sys.argv[1]; G = GAMES[g]; O = f'out/{g}/sce_sys/'; A = O + 'livearea/contents/'
os.makedirs(A, exist_ok=True)
back, ink, line = {'cn2us': ((16, 36, 30), (240, 130, 40), (210, 245, 200)), 'cn2jp': ((34, 16, 26), (240, 130, 40), (255, 215, 190)), 'gnt3': ((30, 22, 46), (240, 120, 40), (255, 205, 120)), 'gnt4': ((18, 34, 44), (60, 170, 200), (190, 235, 245)), 'cn1us': ((40, 26, 14), (245, 150, 40), (255, 225, 150)), 'cn1jp': ((40, 26, 14), (245, 150, 40), (255, 225, 150)),
                   'scon4': ((44, 20, 20), (215, 60, 50), (255, 190, 150)), 'sc2gc': ((20, 24, 30), (190, 165, 90), (240, 225, 180)),
                   'rev3': ((40, 18, 24), (225, 110, 40), (255, 215, 150)), 'rev2': ((20, 34, 26), (90, 180, 90), (215, 245, 195)),
                   'eur': ((24, 26, 50), (90, 120, 230), (205, 215, 255)), 'sp': ((38, 20, 44), (190, 90, 200), (240, 205, 250))}[g]
font = lambda n: ImageFont.truetype(next(f for f in ('C:/Windows/Fonts/seguibl.ttf', 'C:/Windows/Fonts/arialbd.ttf', '/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf') if os.path.exists(f)), n)
def scene(w, h):
    im = Image.new('RGB', (w * 2, h * 2), back); d = ImageDraw.Draw(im)
    for i in range(24):   # rays from the lower left
        a = i * math.pi / 24 - math.pi / 2
        if i % 2: d.polygon([(0, h * 2), (4 * w * math.cos(a), h * 2 + 4 * w * math.sin(a)), (4 * w * math.cos(a + .13), h * 2 + 4 * w * math.sin(a + .13))], fill=tuple(int(c * 1.35) for c in back))
    return im.resize((w, h), Image.LANCZOS)
def text(im, s, y, n, fill):
    f = font(n)
    while f.getlength(s) > im.width * .9: n -= 1; f = font(n)
    ImageDraw.Draw(im).text(((im.width - f.getlength(s)) / 2, y), s, font=f, fill=fill)
def save(im, p): im.quantize(256).save(p, bits=8, optimize=True)
head, num = G['short'].rsplit(' ', 1)
i = Image.new('RGB', (512, 512), back); d = ImageDraw.Draw(i)
d.ellipse((20, 20, 492, 492), fill=ink); d.ellipse((52, 52, 460, 460), fill=back)
f = font(300 if len(num) == 1 else 260); d.text((256, 262), num, font=f, fill=line, anchor='mm')
save(i.resize((128, 128), Image.LANCZOS), O + 'icon0.png')
b = scene(840, 500); text(b, head, 40, 60, line); text(b, num, 110, 100, ink); save(b, A + 'bg0.png')
s = scene(280, 158); text(s, 'Start', 45, 50, line); save(s, A + 'startup.png')
p = scene(960, 544); text(p, head, 170, 76, line); text(p, num, 260, 130, ink); save(p, O + 'pic0.png')
open(A + 'template.xml', 'w', newline='\n').write('''<?xml version="1.0" encoding="utf-8"?>
<livearea style="a1" format-ver="01.00" content-rev="1">
  <livearea-background>
    <image>bg0.png</image>
  </livearea-background>
  <gate>
    <startup-image>startup.png</startup-image>
  </gate>
</livearea>
''')
