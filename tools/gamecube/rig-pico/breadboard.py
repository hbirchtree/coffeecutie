"""Draws breadboard.svg: the rig on a 30-row breadboard, module in C and H."""
from pathlib import Path

LEFT = ["GP0", "GP1", "GND", "GP2", "GP3", "GP4", "GP5", "GND",
        "GP6", "GP7", "GP8", "GP9", "GND", "GP10", "GP11", "GP12"]
RIGHT = ["VBUS", "VSYS", "GND", "PWR_EN", "3V3", "VREF", "GP28", "GND",
         "GP27", "GP26", "RUN", "GP22", "GND", "GP15", "GP14", "GP13"]
P = 40
X = {c: 580 + i * P for i, c in enumerate("ABCDE")} | {c: 860 + i * P for i, c in enumerate("FGHIJ")}
RED, BLUE, GREEN, ORANGE, VIOLET, DATA, DAT0, BLACK = (
    "#dc2626", "#0284c7", "#16a34a", "#ea580c", "#7c3aed", "#2563eb", "#059669", "#1f2937")
out = []
D = 490  # the breadboard's offset, leaving room on the left for what it connects to


def y(row):
    return 150 + (row - 1) * P


def text(x, yy, s, size=18, color="#111827", anchor="middle", weight="normal"):
    out.append(f'<text x="{x}" y="{yy}" font-size="{size}" fill="{color}" '
               f'text-anchor="{anchor}" font-weight="{weight}">{s}</text>')


def rect(x, yy, w, h, fill, r=4, stroke="none"):
    out.append(f'<rect x="{x}" y="{yy}" width="{w}" height="{h}" rx="{r}" fill="{fill}" '
               f'stroke="{stroke}" stroke-width="2"/>')


def line(x1, y1, x2, y2, color, w=6):
    out.append(f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{color}" '
               f'stroke-width="{w}" stroke-linecap="round"/>')


def hole(c, row, color):
    out.append(f'<circle cx="{X[c]}" cy="{y(row)}" r="10" fill="{color}" stroke="#fff" stroke-width="2"/>')


def wire(c, row, color, name, what):
    left = c in "AB"
    x = 520 if left else 1080
    line(X[c], y(row), x, y(row), color)
    hole(c, row, color)
    at, anchor = (x - 10, "end") if left else (x + 10, "start")
    text(at, y(row) - 1, f"{c}{row}  {name}", 18, color, anchor, "bold")
    text(at, y(row) + 16, what, 14, "#4b5563", anchor)


def resistor(c, a, b, value):
    line(X[c], y(a), X[c], y(b), "#9ca3af", 4)
    mid = (y(a) + y(b)) / 2
    rect(X[c] - 10, mid - 32, 20, 64, "#e7c98f", 8, "#8a6a2f")
    out.append(f'<text transform="translate({X[c] + 5},{mid}) rotate(-90)" font-size="14" '
               f'text-anchor="middle" font-weight="bold">{value}</text>')
    hole(c, a, "#8a6a2f")
    hole(c, b, "#8a6a2f")


def route(points, color, over=False):
    pts = " ".join(f"{x},{yy}" for x, yy in points)
    if over:  # drawn across another wire, with a gap around it
        out.append(f'<polyline points="{pts}" fill="none" stroke="#fff" stroke-width="14"/>')
    out.append(f'<polyline points="{pts}" fill="none" stroke="{color}" stroke-width="5" '
               'stroke-linejoin="round" stroke-linecap="round"/>')


def at(c, row):
    return X[c] + D, y(row)


def dot(x, yy, color):
    out.append(f'<circle cx="{x}" cy="{yy}" r="9" fill="{color}" stroke="#fff" stroke-width="2"/>')


def part(x0, y0, h, title, sub, pins, w=360):
    """A box of pins, one per row; pins are (name, colour, note), colour None if unused"""
    rect(x0, y0, w, h, "#f8fafc", 10, "#94a3b8")
    text(x0 + 16, y0 + 28, title, 18, anchor="start", weight="bold")
    text(x0 + 16, y0 + 48, sub, 14, "#4b5563", "start")
    rows = []
    for i, (name, color, note) in enumerate(pins):
        yy = y0 + 84 + i * 38
        rows.append(yy)
        used = color is not None
        if used:
            rect(x0 + 14, yy - 11, 22, 22, color, 4, "#334155")
        text(x0 + 46, yy + 6, name, 16, "#111827" if used else "#9ca3af", "start", "bold" if used else "normal")
        text(x0 + w - 16, yy + 6, note, 15, "#374151" if used else "#9ca3af", "end")
    return rows


def connections():
    L = 400  # right edge of the parts

    # Controller port 1, the cable cut off an extension
    pad = part(40, 110, 300, "Controller port 1 cable",
               "pin: usual wire colour. Check yours with a meter", [
                   ("3  GND", GREEN, "to A3"),
                   ("2  data", RED, "to A4"),
                   ("6  3.43 V", BLUE, "to B22"),
                   ("1  5 V (yellow)", None, "tape off"),
                   ("4  GND (white)", None, "spare"),
                   ("5", None, "none")])
    route([(L, pad[0]), (750, pad[0]), (750, y(3)), at("A", 3)], GREEN)
    route([(L, pad[1]), (710, pad[1]), (710, y(4)), at("A", 4)], RED)
    route([(40, pad[2]), (22, pad[2]), (22, y(22)), at("B", 22)], BLUE, True)

    # Reset: a switch channel of the EL817 board
    opto = part(40, 430, 170, "EL817 board, reset channel",
                "the one with 270 Ω (271) on its input", [
                    ("IN", ORANGE, "to A5"),
                    ("GND (input side)", BLACK, "to A8")])
    route([(L, opto[0]), (790, opto[0]), (790, y(5)), at("A", 5)], ORANGE)
    route([(L, opto[1]), (830, opto[1]), (830, y(8)), at("A", 8)], BLACK)
    text(56, 600 + 26, "Its C and E go across the reset button: see wiring.svg", 14, "#4b5563", "start")

    # USB Gecko: the microSD breakout in the GC2SD in slot B
    sd = part(40, 650, 300, "microSD breakout in the GC2SD",
              "pin names as printed on it; the order varies", [
                  ("VSS / GND", BLACK, "to A13"),
                  ("CLK / SCK", VIOLET, "to A14"),
                  ("CMD / DI / MOSI", DATA, "to A16"),
                  ("DAT0 / DO / MISO", DAT0, "47 Ω to J20"),
                  ("VDD 3.3 V", None, "never"),
                  ("CS, DAT1, DAT2", None, "none")])
    route([(L, sd[0]), (870, sd[0]), (870, y(13)), at("A", 13)], BLACK)
    route([(L, sd[1]), (910, sd[1]), (910, y(14)), at("A", 14)], VIOLET)
    route([(L, sd[2]), (950, sd[2]), (950, y(16)), at("A", 16)], DATA)
    under = 1372
    route([(L, sd[3]), (450, sd[3]), (450, under), (X["J"] + D + 50, under),
           (X["J"] + D + 50, y(20)), at("J", 20)], DAT0)
    # 3.43 V crosses DAT0's way down: drawn again over it
    route([(22, y(22) + 0.01), at("B", 22)], BLUE, True)

    for c, row, color in (("A", 3, GREEN), ("A", 4, RED), ("A", 5, ORANGE), ("A", 8, BLACK),
                          ("A", 13, BLACK), ("A", 14, VIOLET), ("A", 16, DATA),
                          ("B", 22, BLUE), ("J", 20, DAT0)):
        dot(*at(c, row), color)
    for yy, color in ((pad[0], GREEN), (pad[1], RED), (opto[0], ORANGE), (opto[1], BLACK),
                      (sd[0], BLACK), (sd[1], VIOLET), (sd[2], DATA), (sd[3], DAT0)):
        dot(L, yy, color)
    dot(40, pad[2], BLUE)
    text(X["J"] + D + 62, y(20) + 6, "J20: DAT0", 18, DAT0, "start", "bold")


rect(0, 0, 2090, 1470, "#fff", 0)
text(40, 48, "Rig breadboard", 32, anchor="start", weight="bold")
text(40, 78, "Seen from above. Console off and Pico unpowered while you wire.", 18, "#4b5563", "start")
out.append(f'<g transform="translate({D},0)">')
rect(545, 85, 510, 1260, "#f5f3ec", 10, "#c9c3b1")
for c, x in X.items():
    text(x, 112, c, 18, "#6b7280", weight="bold")
for row in range(1, 31):
    text(800, y(row) + 6, row, 15, "#9ca3af")
    for half in ("ABCDE", "FGHIJ"):
        rect(X[half[0]] - 14, y(row) - 13, 4 * P + 28, 26, "#e9e5d8", 13)
        for c in half:
            out.append(f'<circle cx="{X[c]}" cy="{y(row)}" r="5" fill="#8f8a7a"/>')

# The module
top, left, w = y(1) - 21, X["C"] - 25, X["H"] - X["C"] + 50
rect(left, top, w, 992, "#1e3a5f", 8, "#0f2440")
rect(800 - 70, top - 12, 140, 34, "#cbd5e1", 8, "#64748b")
text(800, top + 11, "USB-C", 16, weight="bold")
rect(800 - 126, y(19) - 8, 252, 330, "#cbd5e1", 4, "#64748b")
text(800, y(23), "RJ45 (Ethernet, PoE)", 19, weight="bold")
text(800, y(17) + 10, "RP2350-POE-ETH", 18, "#fff", weight="bold")
for i, (a, b) in enumerate(zip(LEFT, RIGHT), 1):
    for c, name, dx, anchor in (("C", a, 16, "start"), ("H", b, -16, "end")):
        out.append(f'<circle cx="{X[c]}" cy="{y(i)}" r="9" fill="#fbbf24"/>')
        text(X[c] + dx, y(i) + 6, name, 16, "#86efac" if name == "GND" else "#fff", anchor)
    text(800, y(i) + 6, i, 14, "#7f9cc0")

for first, last in ((9, 12), (15, 15)):  # GP6-9 and GP11 carry the Gecko inside the Pico
    out.append(f'<rect x="{X["A"] - 18}" y="{y(first) - 18}" width="{X["B"] - X["A"] + 36}" '
               f'height="{y(last) - y(first) + 36}" rx="8" fill="{RED}" fill-opacity="0.18" '
               f'stroke="{RED}" stroke-width="2"/>')
text(X["A"] - 26, y(11) + 6, "keep A9-B12 empty", 16, RED, "end", "bold")
text(X["A"] - 26, y(11) + 26, "GP6-9 are used inside", 14, "#7f1d1d", "end")
text(X["A"] - 26, y(15) + 6, "keep empty", 15, RED, "end", "bold")
line(X["B"], y(6), X["B"], y(18), BLUE, 5)
hole("B", 6, BLUE)
hole("B", 18, BLUE)
text(X["A"] - 26, y(7) + 6, "jumper B6-B18", 15, BLUE, "end", "bold")
resistor("A", 18, 22, "10k")
text(X["A"] - 24, y(20) + 6, "10 kΩ A18-A22", 16, "#8a6a2f", "end", "bold")
resistor("I", 16, 20, "47")
text(1090, y(18) + 6, "47 Ω from I16 to I20", 18, "#8a6a2f", "start", "bold")
rect(1110, 130, 450, 250, "#fef2f2", 10, RED)
text(1130, 165, "Not on the breadboard at all", 20, RED, "start", "bold")
for i, s in enumerate(("Port yellow wire: 5 V. Tape the end off.",
                       "GC2SD breakout VDD (3.3 V)",
                       "GC2SD breakout CS, DAT1, DAT2",
                       "Right side, rows 1-5: the Pico's own",
                       "power pins. Nothing goes there.")):
    text(1130, 202 + i * 34, s, 17, anchor="start")
text(800, 1430, "Nothing on the + / - rails. Rows 17-30 have no Pico pins, so the resistors can sit there.",
     17, "#4b5563")

out.append("</g>")
connections()
Path(__file__).with_suffix(".svg").write_text(
    '<svg xmlns="http://www.w3.org/2000/svg" width="2090" height="1470" viewBox="0 0 2090 1470" '
    'font-family="DejaVu Sans, sans-serif">' + "\n".join(out) + "</svg>\n")
