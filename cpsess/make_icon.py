"""Writes icon.h: the car for the button in CarPlay (own drawing, in the three sizes that CarPlay uses) and a phone (own drawing) for the button in the car's menu.
python make_icon.py [folder for pictures to look at]"""
import io, sys
from pathlib import Path
from PIL import Image, ImageDraw
HERE = Path(__file__).parent; Z = 8; BACK, FRONT = (28, 32, 40), (255, 255, 255); GREEN = (52, 199, 89)

def car(n):
    """A car from the front in a square of n pixels, drawn on a grid of 120."""
    im = Image.new("RGB", (n * Z, n * Z), BACK); d = ImageDraw.Draw(im); r = lambda *v: tuple(x * n * Z / 120 for x in v); k = lambda v: v * n * Z / 120
    d.rounded_rectangle(r(27, 78, 41, 95), k(5), fill=FRONT); d.rounded_rectangle(r(79, 78, 93, 95), k(5), fill=FRONT)            # wheels
    roof = [(43, 33), (77, 33), (86, 58), (34, 58)]; d.polygon([(k(x), k(y)) for x, y in roof], fill=FRONT)
    for (x, y), (u, v) in zip(roof, roof[1:] + roof[:1]): d.line((k(x), k(y), k(u), k(v)), fill=FRONT, width=int(k(12))); d.ellipse(r(x - 6, y - 6, x + 6, y + 6), fill=FRONT)            # round corners
    d.rounded_rectangle(r(22, 53, 98, 86), k(10), fill=FRONT)                                                                   # body
    d.polygon(r(47, 38, 73, 38, 79, 55, 41, 55), fill=BACK)                                                                     # window
    for x in (36, 84): d.ellipse(r(x - 6, 63, x + 6, 75), fill=BACK)                                                            # lights
    return im.resize((n, n), Image.BOX).quantize(12).convert("RGB")                                                       # few colours make a small file

def rows(values): return "".join("    " + ", ".join(map(str, values[i:i + 32])) + ",\n" for i in range(0, len(values), 32))

out = "/* Made by make_icon.py */\n"
for n in (120, 180, 256):
    b = io.BytesIO(); car(n).save(b, "PNG", optimize=True); out += "static const u8 CAR_%d[%d] = {\n%s};\n" % (n, len(b.getvalue()), rows(b.getvalue())); print(n, len(b.getvalue()), "bytes")
def phone(n, back, color):
    """A phone in a square of n pixels, drawn on a grid of 64. back: a colour, or a picture of that size"""
    m = Image.new("L", (n * Z, n * Z)); d = ImageDraw.Draw(m); k = lambda v: v * n * Z / 64; w = round(k(4))
    d.rounded_rectangle((k(16), k(4), k(48), k(60)), k(7), outline=255, width=w)
    d.rounded_rectangle((k(26), k(49), k(38), k(52)), k(1.5), fill=255)
    im = back if isinstance(back, Image.Image) else Image.new("RGB", (n, n), back); im.paste(color, (0, 0, n, n), m.resize((n, n), Image.BOX)); return im
def glass(n, top):
    """The piece of the button that lies behind its icon, as tab_paint in live.c draws it"""
    im = Image.new("RGB", (n, n)); d = ImageDraw.Draw(im)
    for y in range(n): i = y + top; light = 70 * (31 - i) // 31 if i < 31 else 0; glow = (i - 43) ** 2 if i > 43 else 0; d.line((0, y, n, y), fill=tuple(light + c * glow // 340 for c in GREEN))
    return im

for name, n, back, color in (("ICON", 48, glass(48, 6), FRONT), ("LOGO", 96, (0, 0, 0), GREEN)):             # on the button, and on the start screen
    icon = phone(n, back, color); out += "#define %s %d\nstatic const u16 %s_PIXELS[%s * %s] = {\n%s};\n" % (name, n, name, name, name, rows([(r >> 3) << 11 | (g >> 2) << 5 | b >> 3 for r, g, b in icon.get_flattened_data()]))
(HERE / "icon.h").write_text(out, encoding="ascii")
if len(sys.argv) > 1: car(256).save(Path(sys.argv[1]) / "car.png"); icon.save(Path(sys.argv[1]) / "icon.png")
