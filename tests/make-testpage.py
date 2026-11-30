#!/usr/bin/env python3
"""Write a one-page PDF test chart (text, CMYK/RGB patches, gray ramp,
alignment border) for the MP560 driver. Usage: make-testpage.py out.pdf [letter|a4] [pages]"""
import sys

out = sys.argv[1]
size = sys.argv[2] if len(sys.argv) > 2 else "letter"
npages = int(sys.argv[3]) if len(sys.argv) > 3 else 1
W, H = (612, 792) if size == "letter" else (595, 842)

ops = []
def rect(x, y, w, h, rgb, fill=True):
    ops.append("%.3f %.3f %.3f rg %.3f %.3f %.3f RG" % (rgb + rgb))
    ops.append("%g %g %g %g re %s" % (x, y, w, h, "f" if fill else "S"))

def text(x, y, s, size=12):
    s = s.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")
    ops.append("0 0 0 rg BT /F1 %d Tf %g %g Td (%s) Tj ET" % (size, x, y, s))

# border just inside the printable area (10pt left/right, 9pt top, 15pt bottom)
ops.append("0.5 w")
rect(12, 17, W - 24, H - 28, (0, 0, 0), fill=False)

text(40, H - 60, "Canon PIXMA MP560 - rastertomp560 test page", 20)
text(40, H - 85, "If this prints cleanly, the CUPS filter, PPD and queue all work.", 11)
text(40, H - 100, "The thin frame should sit just inside the paper edges on all four sides.", 11)

colors = [("Cyan", (0, 1, 1)), ("Magenta", (1, 0, 1)), ("Yellow", (1, 1, 0)),
          ("Black", (0, 0, 0)), ("Red", (1, 0, 0)), ("Green", (0, 1, 0)), ("Blue", (0, 0, 1))]
x = 40
for name, c in colors:
    rect(x, H - 200, 70, 70, c)
    text(x, H - 215, name, 9)
    x += 76

# gray ramp
for i in range(21):
    g = i / 20.0
    rect(40 + i * 25, H - 300, 25, 50, (g, g, g))
text(40, H - 315, "Gray ramp 0% .. 100% white", 9)

# colour gradient
for i in range(60):
    t = i / 59.0
    rect(40 + i * 8.75, H - 400, 8.75, 50, (1 - t, t * 0.6, t))
text(40, H - 415, "Colour gradient", 9)

# fine lines
for i in range(40):
    ops.append("0 0 0 RG %.2f w %g %g m %g %g l S" % (0.1 + i * 0.05, 40 + i * 13, H - 520, 40 + i * 13, H - 440))
text(40, H - 535, "Line weights 0.1pt .. 2.05pt", 9)

text(40, 120, "The quick brown fox jumps over the lazy dog. 0123456789", 14)
text(40, 100, "Small text: The quick brown fox jumps over the lazy dog.", 6)

base = list(ops)
# objects: 1 catalog, 2 pages, 3 font, then per page: page object + content
kids = " ".join("%d 0 R" % (4 + 2 * i) for i in range(npages))
objs = [
    b"<< /Type /Catalog /Pages 2 0 R >>",
    ("<< /Type /Pages /Kids [%s] /Count %d >>" % (kids, npages)).encode(),
    b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
]
for i in range(npages):
    ops = list(base)
    text(40, 50, "Page %d of %d  (this line is at the BOTTOM of the page)" % (i + 1, npages), 16)
    content = "\n".join(ops).encode("latin-1")
    objs.append(("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << /Font << /F1 3 0 R >> >> /Contents %d 0 R >>" % (W, H, 5 + 2 * i)).encode())
    objs.append(b"<< /Length %d >>\nstream\n" % len(content) + content + b"\nendstream")
pdf = bytearray(b"%PDF-1.4\n")
offs = []
for i, o in enumerate(objs, 1):
    offs.append(len(pdf))
    pdf += b"%d 0 obj\n" % i + o + b"\nendobj\n"
xref = len(pdf)
pdf += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
for o in offs:
    pdf += b"%010d 00000 n \n" % o
pdf += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objs) + 1, xref)
open(out, "wb").write(pdf)
