"""Server-rendered 400x300 1bpp E-Ink card renderer for Note4 Card 4 (BLE kStream).

Produces exact 15,000-byte MSB-first 1bpp frames (bit 1 = white, bit 0 = black)
ready for PackBits RLE compression (~2-4 KB) and <150 ms BLE streaming:
  - `render_climate_card_1bpp`: Zero-dependency Swiss 24h temperature sparkline
    + 3-column room sensor matrix (Panel D in MAIN_UI_REDESIGN_ARCHITECTURE.md).
  - `render_image_file_1bpp`: Converts any PNG/JPEG/BMP (TRMNL or Lovelace snapshot)
    into crisp 400x300 Atkinson-dithered 1bpp via Pillow if installed.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Sequence

CARD_WIDTH = 400
CARD_HEIGHT = 300
CARD_STRIDE = CARD_WIDTH // 8  # 50 bytes/row
CARD_BYTES = CARD_STRIDE * CARD_HEIGHT  # 15,000 bytes

# Compact 5x7 uppercase/ASCII bitmap glyphs (MSB = leftmost pixel of 5 columns).
_FONT_5X7: dict[str, tuple[int, ...]] = {
    " ": (0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
    "-": (0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00),
    ".": (0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C),
    ":": (0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00),
    "/": (0x01, 0x02, 0x04, 0x08, 0x10, 0x00, 0x00),
    "%": (0x19, 0x1A, 0x04, 0x04, 0x0B, 0x13, 0x00),
    "°": (0x06, 0x09, 0x09, 0x06, 0x00, 0x00, 0x00),
    "·": (0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00),
    "+": (0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00),
    "0": (0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E),
    "1": (0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E),
    "2": (0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F),
    "3": (0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E),
    "4": (0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02),
    "5": (0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E),
    "6": (0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E),
    "7": (0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08),
    "8": (0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E),
    "9": (0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C),
    "A": (0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    "B": (0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E),
    "C": (0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E),
    "D": (0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C),
    "E": (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F),
    "F": (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10),
    "G": (0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F),
    "H": (0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    "I": (0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E),
    "J": (0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C),
    "K": (0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11),
    "L": (0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F),
    "M": (0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11),
    "N": (0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11),
    "O": (0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    "P": (0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10),
    "Q": (0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D),
    "R": (0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11),
    "S": (0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E),
    "T": (0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04),
    "U": (0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    "V": (0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04),
    "W": (0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11),
    "X": (0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11),
    "Y": (0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04),
    "Z": (0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F),
}


@dataclass(frozen=True)
class RoomReading:
    name: str
    primary: str
    secondary: str = ""


class Canvas1Bpp:
    """Minimal pure-Python 400x300 1bpp canvas (bit 1 = white, bit 0 = black)."""

    def __init__(self, width: int = CARD_WIDTH, height: int = CARD_HEIGHT) -> None:
        self.width = width
        self.height = height
        self.stride = width // 8
        self.buf = bytearray(b"\xff" * (self.stride * height))

    def pixel(self, x: int, y: int, black: bool = True) -> None:
        if x < 0 or x >= self.width or y < 0 or y >= self.height:
            return
        idx = y * self.stride + (x >> 3)
        mask = 0x80 >> (x & 7)
        if black:
            self.buf[idx] &= (~mask) & 0xFF
        else:
            self.buf[idx] |= mask

    def fill_rect(self, x: int, y: int, w: int, h: int, black: bool = True) -> None:
        x0 = max(0, x)
        y0 = max(0, y)
        x1 = min(self.width, x + w)
        y1 = min(self.height, y + h)
        for py in range(y0, y1):
            for px in range(x0, x1):
                self.pixel(px, py, black)

    def hline(self, x0: int, x1: int, y: int, black: bool = True, dotted: bool = False) -> None:
        step = 3 if dotted else 1
        for x in range(min(x0, x1), max(x0, x1) + 1, step):
            self.pixel(x, y, black)

    def vline(self, x: int, y0: int, y1: int, black: bool = True, dotted: bool = False) -> None:
        step = 3 if dotted else 1
        for y in range(min(y0, y1), max(y0, y1) + 1, step):
            self.pixel(x, y, black)

    def line(self, x0: int, y0: int, x1: int, y1: int, black: bool = True, thickness: int = 1) -> None:
        dx = abs(x1 - x0)
        dy = -abs(y1 - y0)
        sx = 1 if x0 < x1 else -1
        sy = 1 if y0 < y1 else -1
        err = dx + dy
        while True:
            if thickness <= 1:
                self.pixel(x0, y0, black)
            else:
                self.fill_rect(x0, y0, thickness, thickness, black)
            if x0 == x1 and y0 == y1:
                break
            e2 = 2 * err
            if e2 >= dy:
                err += dy
                x0 += sx
            if e2 <= dx:
                err += dx
                y0 += sy

    def rounded_rect(self, x: int, y: int, w: int, h: int, black: bool = True) -> None:
        if w < 4 or h < 4:
            return
        x1 = x + w - 1
        y1 = y + h - 1
        self.hline(x + 2, x1 - 2, y, black)
        self.hline(x + 2, x1 - 2, y1, black)
        self.vline(x, y + 2, y1 - 2, black)
        self.vline(x1, y + 2, y1 - 2, black)
        for cx, cy in ((x + 1, y + 1), (x1 - 1, y + 1), (x + 1, y1 - 1), (x1 - 1, y1 - 1)):
            self.pixel(cx, cy, black)

    def text(self, x: int, y: int, text: str, scale: int = 2, black: bool = True) -> None:
        cursor = x
        for ch in text.upper():
            glyph = _FONT_5X7.get(ch)
            if glyph is None:
                glyph = _FONT_5X7[" "]
            for row, bits in enumerate(glyph):
                for col in range(5):
                    if bits & (0x10 >> col):
                        self.fill_rect(cursor + col * scale, y + row * scale, scale, scale, black)
            cursor += 6 * scale

    def text_width(self, text: str, scale: int = 2) -> int:
        return max(0, len(text) * 6 * scale - scale)

    def to_bytes(self) -> bytes:
        return bytes(self.buf)


def render_climate_card_1bpp(
    *,
    title: str = "HOME CLIMATE 24H",
    badge: str = "HA PUSH",
    samples: Sequence[float] = (),
    rooms: Sequence[RoomReading] = (),
) -> bytes:
    """Render Panel D: crisp 400x300 24h temperature sparkline + 3 room cells."""
    c = Canvas1Bpp(CARD_WIDTH, CARD_HEIGHT)

    # Outer Swiss header
    c.text(16, 12, title[:22], scale=2)
    bw = c.text_width(badge[:10], scale=1)
    c.text(CARD_WIDTH - 16 - bw, 16, badge[:10], scale=1)
    c.hline(16, CARD_WIDTH - 17, 32)

    # Chart frame (y = 44..186)
    gx0, gy0, gw, gh = 48, 48, 334, 124
    gx1, gy1 = gx0 + gw, gy0 + gh

    pts = [float(v) for v in samples if v is not None]
    if len(pts) < 2:
        pts = [21.6, 21.3, 21.0, 20.8, 21.2, 22.1, 23.0, 23.8, 24.4, 23.9, 23.1, 22.4, 21.9]

    v_min = min(pts)
    v_max = max(pts)
    span = max(2.0, v_max - v_min)
    lo = int(v_min - span * 0.25)
    hi = int(v_max + span * 0.25) + 1
    if hi <= lo:
        hi = lo + 4
    mid = (lo + hi) / 2.0

    # Horizontal dotted grid lines & Y axis labels
    for frac, label in ((0.0, f"{hi}°"), (0.5, f"{mid:.0f}°"), (1.0, f"{lo}°")):
        y = int(gy0 + frac * gh)
        c.hline(gx0, gx1, y, dotted=(frac < 1.0))
        lw = c.text_width(label, scale=1)
        c.text(gx0 - 6 - lw, y - 3, label, scale=1)
    c.vline(gx0, gy0, gy1)

    # X axis ticks
    for frac, label in ((0.0, "00:00"), (0.25, "06:00"), (0.5, "12:00"), (0.75, "18:00"), (1.0, "24:00")):
        tx = int(gx0 + frac * gw)
        c.vline(tx, gy1, gy1 + 3)
        lw = c.text_width(label, scale=1)
        lx = max(gx0, min(CARD_WIDTH - 14 - lw, tx - lw // 2))
        c.text(lx, gy1 + 7, label, scale=1)

    # Crisp 2px temperature curve
    n = len(pts)
    coords: list[tuple[int, int]] = []
    for i, val in enumerate(pts):
        x = int(gx0 + (i * gw) / (n - 1))
        norm = max(0.0, min(1.0, (val - lo) / float(hi - lo)))
        y = int(gy1 - norm * gh)
        coords.append((x, y))
    for i in range(len(coords) - 1):
        c.line(coords[i][0], coords[i][1], coords[i + 1][0], coords[i + 1][1], thickness=2)
    # Mark latest reading with solid 5x5 dot
    lx, ly = coords[-1]
    c.fill_rect(lx - 2, ly - 2, 5, 5, True)

    # Bottom 3-column room sensor matrix (y = 200..264, leaves room for bottom dots)
    box_x, box_y, box_w, box_h = 16, 200, CARD_WIDTH - 32, 64
    c.rounded_rect(box_x, box_y, box_w, box_h)
    cards = list(rooms[:3])
    while len(cards) < 3:
        cards.append(RoomReading(name=f"ZONE {len(cards) + 1}", primary="--", secondary=""))
    col_w = box_w // 3
    for i, room in enumerate(cards):
        cx = box_x + i * col_w
        if i > 0:
            c.vline(cx, box_y + 6, box_y + box_h - 7)
        c.text(cx + 8, box_y + 10, room.name[:11], scale=1)
        c.text(cx + 8, box_y + 26, room.primary[:9], scale=2)
        if room.secondary:
            c.text(cx + 8, box_y + 46, room.secondary[:14], scale=1)

    return c.to_bytes()


def render_image_file_1bpp(image_path: str) -> bytes:
    """Convert any PNG/JPEG/BMP image into crisp 400x300 Atkinson-dithered 1bpp."""
    from PIL import Image  # Optional dependency (bundled in Home Assistant core)

    with Image.open(image_path) as raw:
        img = raw.convert("L").resize((CARD_WIDTH, CARD_HEIGHT))
        pixels = list(img.getdata())

    # Atkinson error diffusion: preserves crisp high-contrast edges on 120-PPI E-Ink
    # without the muddy mid-gray scatter of Floyd-Steinberg.
    grid = [float(p) for p in pixels]
    out = bytearray(b"\xff" * CARD_BYTES)
    for y in range(CARD_HEIGHT):
        row_off = y * CARD_WIDTH
        for x in range(CARD_WIDTH):
            old = grid[row_off + x]
            new = 255.0 if old >= 128.0 else 0.0
            if new < 128.0:
                idx = y * CARD_STRIDE + (x >> 3)
                out[idx] &= (~(0x80 >> (x & 7))) & 0xFF
            err = (old - new) / 8.0
            for dx, dy in ((1, 0), (2, 0), (-1, 1), (0, 1), (1, 1), (0, 2)):
                nx, ny = x + dx, y + dy
                if 0 <= nx < CARD_WIDTH and 0 <= ny < CARD_HEIGHT:
                    grid[ny * CARD_WIDTH + nx] += err
    return bytes(out)
