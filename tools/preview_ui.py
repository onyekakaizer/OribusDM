#!/usr/bin/env python3
"""Render a mock-up of the OribusDM dashboard at 1920x1080.

This mirrors the layout code in src/main.cpp using the generated bitmap font so
the dashboard can be reviewed (and regression checked) without a PS4 attached.

Output: docs/dashboard.png (also docs/dashboard_keyboard.png)
"""
import re
from pathlib import Path

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
FONT_HEADER = ROOT / "include" / "font8x8.hpp"
OUT_DIR = ROOT / "docs"

# Keep the mock in lockstep with the application version.
_ORIBUS_HPP = (ROOT / "include" / "oribus.hpp").read_text()
APP_VERSION = re.search(r'kAppVersion\s*=\s*"([^"]+)"', _ORIBUS_HPP).group(1)

# Must match ui.hpp theme values.
BG = (0x0B, 0x0F, 0x16)
PANEL = (0x14, 0x1B, 0x26)
PANEL_ALT = (0x1B, 0x25, 0x34)
PANEL_DEEP = (0x0E, 0x14, 0x1D)
LINE = (0x26, 0x32, 0x42)
TEXT = (0xE8, 0xEE, 0xF7)
TEXT_DIM = (0x8A, 0x9B, 0xB2)
TEXT_FAINT = (0x5D, 0x6C, 0x80)
ACCENT = (0x4C, 0x8D, 0xFF)
ACCENT_DEEP = (0x2F, 0x6F, 0xE0)
SUCCESS = (0x22, 0xC7, 0x8A)
WARNING = (0xFF, 0xB0, 0x20)
DANGER = (0xFF, 0x5F, 0x6D)
WHITE = (0xFF, 0xFF, 0xFF)

WIDTH, HEIGHT = 1920, 1080
MARGIN = 40
HEADER_H = 120
FOOTER_H = 100
LEFT_X, LEFT_W = MARGIN, 1160
RIGHT_X = LEFT_X + LEFT_W + 40
RIGHT_W = WIDTH - RIGHT_X - MARGIN
PANEL_Y = HEADER_H + 20
PANEL_H = HEIGHT - FOOTER_H - PANEL_Y - 20
ROW_H = 90
MAX_ROWS = 8


def load_font():
    text = FONT_HEADER.read_text()
    width = int(re.search(r"kGlyphWidth\s*=\s*(\d+)", text).group(1))
    height = int(re.search(r"kGlyphHeight\s*=\s*(\d+)", text).group(1))
    first = int(re.search(r"kGlyphFirst\s*=\s*(\d+)", text).group(1))
    glyphs = []
    for line in text.splitlines():
        if not line.strip().startswith("{") or "0x" not in line:
            continue
        values = re.findall(r"0x([0-9A-Fa-f]+)", line.split("//")[0])
        glyphs.append([int(v, 16) for v in values])
    assert len(glyphs) == 95, len(glyphs)
    return width, height, first, glyphs


GW, GH, GFIRST, GLYPHS = load_font()


class Canvas:
    def __init__(self):
        self.image = Image.new("RGB", (WIDTH, HEIGHT), BG)
        self.draw = ImageDraw.Draw(self.image)

    def rect(self, x, y, w, h, color):
        if w <= 0 or h <= 0:
            return
        self.draw.rectangle([x, y, x + w - 1, y + h - 1], fill=color)

    def border(self, x, y, w, h, color, thickness=1):
        self.draw.rectangle([x, y, x + w - 1, y + h - 1], outline=color, width=thickness)

    def text(self, x, y, scale, color, value):
        cursor = x
        for ch in value:
            code = ord(ch)
            if code < GFIRST or code >= GFIRST + len(GLYPHS):
                code = ord("?")
            rows = GLYPHS[code - GFIRST]
            for gy, bits in enumerate(rows):
                for gx in range(GW):
                    if bits & (1 << (GW - 1 - gx)):
                        px = cursor + gx * scale
                        py = y + gy * scale
                        self.rect(px, py, scale, scale, color)
            cursor += GW * scale

    def text_width(self, scale, value):
        return len(value) * GW * scale

    def text_right(self, right_x, y, scale, color, value):
        self.text(right_x - self.text_width(scale, value), y, scale, color, value)

    def text_center(self, center_x, y, scale, color, value):
        self.text(center_x - self.text_width(scale, value) // 2, y, scale, color, value)

    def text_clipped(self, x, y, scale, max_width, color, value):
        char_w = GW * scale
        max_chars = max(1, max_width // char_w)
        if len(value) > max_chars:
            value = value[: max_chars - 3] + "..." if max_chars > 3 else value[:max_chars]
        self.text(x, y, scale, color, value)

    def progress(self, x, y, w, h, fraction, color, track):
        fraction = max(0.0, min(1.0, fraction))
        self.rect(x, y, w, h, track)
        self.rect(x, y, int(w * fraction), h, color)


def plan_ratio(x, y, width, height):
    """16:10-ish tile with a little gap."""
    return x, y, width, height


def draw_job_row(c, index, job, x, y, width, height, selected):
    active = job["state"] in ("Downloading", "Probing", "Extracting")
    c.rect(x, y, width, height, PANEL_ALT if selected else PANEL_DEEP)
    if selected:
        c.rect(x, y, 6, height, ACCENT)
        c.border(x, y, width, height, ACCENT_DEEP, 1)
    else:
        c.rect(x, y + height - 1, width, 1, LINE)

    colors = {
        "Completed": SUCCESS,
        "Failed": DANGER,
        "Cancelled": DANGER,
        "Paused": WARNING,
        "Downloading": ACCENT,
        "Probing": ACCENT,
        "Extracting": ACCENT,
        "Queued": TEXT_DIM,
    }
    state_color = colors.get(job["state"], TEXT_DIM)

    text_x = x + 24
    c.text_clipped(text_x, y + 12, 2, width - 260, TEXT, job["name"])
    c.text_right(x + width - 24, y + 14, 2, state_color, job["state"])

    fraction = job["done"] / job["total"] if job["total"] else 0.0
    bar_color = SUCCESS if job["state"] == "Completed" else (
        DANGER if job["state"] in ("Failed", "Cancelled") else (
            WARNING if job["state"] == "Paused" else ACCENT))
    c.progress(text_x, y + 48, width - 48, 8, fraction, bar_color, PANEL_ALT)

    details = job.get("details", "")
    c.text_clipped(text_x, y + 64, 1, width - 48,
                   DANGER if job["state"] == "Failed" else TEXT_DIM, details)


def draw_header(c, web_url):
    c.rect(0, 0, WIDTH, HEADER_H, PANEL)
    c.rect(0, HEADER_H - 2, WIDTH, 2, LINE)

    c.rect(MARGIN, 26, 68, 68, ACCENT)
    c.rect(MARGIN + 6, 32, 56, 56, PANEL)
    c.text_center(MARGIN + 34, 46, 2, ACCENT, "OD")

    c.text(MARGIN + 88, 26, 3, TEXT, "OribusDM")
    c.text(MARGIN + 90, 82, 1, TEXT_DIM,
           f"PS4 download manager  v{APP_VERSION}  -  title ORBD00001")

    c.text_right(WIDTH - MARGIN, 30, 1, TEXT_DIM, "PASTE LINKS FROM YOUR PC OR PHONE")
    c.text_right(WIDTH - MARGIN, 52, 2, ACCENT, web_url)
    c.text_right(WIDTH - MARGIN, 88, 1, TEXT_FAINT, "open it on any PC or phone on this network")


def draw_left(c, jobs, selected):
    c.rect(LEFT_X, PANEL_Y, LEFT_W, PANEL_H, PANEL)
    c.border(LEFT_X, PANEL_Y, LEFT_W, PANEL_H, LINE, 1)

    c.text(LEFT_X + 24, PANEL_Y + 18, 2, TEXT, f"DOWNLOADS  ({len(jobs)})")
    summary = "1 active   1 queued   6 total"
    c.text_right(LEFT_X + LEFT_W - 24, PANEL_Y + 22, 1, TEXT_DIM, summary)
    c.rect(LEFT_X + 24, PANEL_Y + 56, LEFT_W - 48, 1, LINE)

    first_row_y = PANEL_Y + 72
    for index, job in enumerate(jobs[:MAX_ROWS]):
        draw_job_row(c, index, job, LEFT_X + 16, first_row_y + index * ROW_H,
                     LEFT_W - 32, ROW_H - 8, index == selected)


def draw_right(c, jobs, selected):
    c.rect(RIGHT_X, PANEL_Y, RIGHT_W, PANEL_H, PANEL)
    c.border(RIGHT_X, PANEL_Y, RIGHT_W, PANEL_H, LINE, 1)

    x = RIGHT_X + 24
    stat_right = x + (RIGHT_W - 48)
    y = PANEL_Y + 18

    def stat(label, value, color=TEXT):
        c.text(x, y, 1, TEXT_DIM, label)
        c.text_right(stat_right, y, 1, color, value)

    c.text(x, y, 2, TEXT, "DOWNLOAD STATUS")
    y += 44

    stat("TOTAL SPEED", "20.1 MB/s")
    y += 24
    stat("ACTIVE JOBS", "1")
    y += 24
    stat("QUEUED", "1")
    y += 24
    stat("FINISHED", "3")
    y += 40

    c.rect(x, y, RIGHT_W - 48, 1, LINE)
    y += 18

    c.text(x, y, 2, TEXT, "STORAGE")
    y += 34
    c.text(x, y, 1, TEXT_DIM, "/data/pkg")
    c.text_right(stat_right, y, 1, TEXT, "312.4 GB free of 1.8 TB")
    y += 20
    c.text(x, y, 1, TEXT_DIM, "/mnt/usb0")
    c.text_right(stat_right, y, 1, TEXT, "1.1 TB free of 2.0 TB")
    y += 34

    c.text(x, y, 1, TEXT_DIM, "SAVE TO")
    c.text_right(stat_right, y, 1, ACCENT, "/data/pkg/")
    y += 20
    c.text(x, y, 1, TEXT_DIM, "AUTO EXTRACT ZIP")
    c.text_right(stat_right, y, 1, SUCCESS, "ON")
    y += 44

    c.rect(x, y, RIGHT_W - 48, 1, LINE)
    y += 18

    c.text(x, y, 2, TEXT, "SELECTED")
    y += 34

    job = jobs[selected]
    c.text_clipped(x, y, 1, RIGHT_W - 48, TEXT, job["name"])
    y += 20
    c.text_clipped(x, y, 1, RIGHT_W - 48, TEXT_FAINT, job.get("path", ""))
    y += 20
    c.text_clipped(x, y, 1, RIGHT_W - 48, TEXT_DIM, job.get("connection", ""))
    y += 20
    if job.get("error"):
        c.text_clipped(x, y, 1, RIGHT_W - 48, DANGER, job["error"])

    y = PANEL_Y + PANEL_H - 196
    c.rect(x, y, RIGHT_W - 48, 1, LINE)
    y += 14
    c.text(x, y, 1, TEXT_DIM, "ACTIVITY")
    y += 22
    activity = [
        "[INFO] resolved cdn.example.net -> 151.101.1.1",
        "[INFO] downloading Example_Game.pkg (16 connections)",
        "[WARN] retrying update-image.bin chunk 3, attempt 1/6",
        "[INFO] extracted homebrew-tools.zip (14 files)",
    ]
    for index, line in enumerate(activity):
        c.text_clipped(x, y + index * 18, 1, RIGHT_W - 48, TEXT_FAINT, line)
    c.text_clipped(x, PANEL_Y + PANEL_H - 40, 1, RIGHT_W - 48, ACCENT,
                   "Queued: Sample_Title.pkg")


def draw_footer(c):
    y = HEIGHT - FOOTER_H
    c.rect(0, y, WIDTH, FOOTER_H, PANEL)
    c.rect(0, y, WIDTH, 2, LINE)
    c.text(MARGIN, y + 22, 1, TEXT_DIM,
           "[D-PAD] select    [CROSS] pause / resume    [SQUARE] cancel    [TRIANGLE] extract ZIP")
    c.text(MARGIN, y + 46, 1, TEXT_DIM,
           "[CIRCLE] cancel / delete (twice)    [L2] saved files    [L3] auto-extract    [R1] resume all    [R2] clear finished")
    c.text(MARGIN, y + 70, 1, ACCENT,
           "[L1] pause all    [OPTIONS] system keyboard    [TOUCHPAD] built-in on-screen keyboard")


def draw_keyboard(c):
    c.rect(0, 0, WIDTH, HEIGHT, BG)
    panel_x, panel_y = 220, 150
    panel_w, panel_h = 1480, 780

    c.rect(panel_x, panel_y, panel_w, panel_h, PANEL)
    c.border(panel_x, panel_y, panel_w, panel_h, LINE, 2)
    c.text(panel_x + 32, panel_y + 26, 3, TEXT, "DOWNLOAD URL")
    c.text(panel_x + 34, panel_y + 84, 1, TEXT_DIM,
           "Type the direct link, then press SQUARE to queue it on this console.")

    field_x, field_y = panel_x + 32, panel_y + 118
    field_w, field_h = panel_w - 64, 74
    c.rect(field_x, field_y, field_w, field_h, PANEL_DEEP)
    c.border(field_x, field_y, field_w, field_h, ACCENT_DEEP, 2)
    c.text_clipped(field_x + 20, field_y + 22, 2, field_w - 40, TEXT,
                   "https://example.com/game.pkg")

    rows = [
        ["1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "."],
        ["q", "w", "e", "r", "t", "y", "u", "i", "o", "p", ":", "/"],
        ["a", "s", "d", "f", "g", "h", "j", "k", "l", "_", "?", "="],
        ["z", "x", "c", "v", "b", "n", "m", "&", "%", "#", "~", "+"],
        ["SPACE", "BACK", "CLEAR", "HTTPS://", "DONE"],
    ]
    grid_x = panel_x + 32
    grid_y = panel_y + 220
    gap = 10
    for row_index, keys in enumerate(rows):
        key_w = (field_w - gap * (len(keys) - 1)) // len(keys)
        for column, label in enumerate(keys):
            selected = (row_index == 2 and column == 5)
            key_x = grid_x + column * (key_w + gap)
            c.rect(key_x, grid_y, key_w, 92, ACCENT if selected else PANEL_ALT)
            if selected:
                c.border(key_x, grid_y, key_w, 92, WHITE, 2)
            scale = 1 if len(label) > 4 else 2
            c.text_center(key_x + key_w // 2, grid_y + (92 - GH * scale) // 2, scale,
                          WHITE if selected else TEXT, label)
        grid_y += 92 + gap

    c.text(panel_x + 32, panel_y + panel_h - 52, 1, TEXT_DIM,
           "[D-PAD] move    [CROSS] type    [CIRCLE] backspace    [R1] queue download    [OPTIONS] close")


def main():
    OUT_DIR.mkdir(exist_ok=True)

    jobs = [
        {"name": "Example_Game.pkg", "state": "Downloading", "done": 5200936960,
         "total": 32400000000, "path": "/data/pkg/Example_Game.pkg",
         "connection": "16 parallel connections   HTTP 206",
         "details": "4.8 GB / 30.2 GB   20.1 MB/s   ETA 22:41   16 conn"},
        {"name": "RetroArch.zip", "state": "Queued", "done": 0, "total": 0,
         "path": "/data/pkg/RetroArch.zip", "connection": "waiting for a free slot",
         "details": "waiting"},
        {"name": "Sample_Title.pkg", "state": "Paused", "done": 8900000000,
         "total": 42000000000, "path": "/data/pkg/Sample_Title.pkg",
         "connection": "16 parallel connections   HTTP 206",
         "details": "8.3 GB / 39.1 GB   paused"},
        {"name": "homebrew-tools.zip", "state": "Completed", "done": 184000000,
         "total": 184000000, "path": "/data/pkg/homebrew-tools.zip",
         "connection": "16 parallel connections   HTTP 206",
         "details": "175.5 MB   extracted"},
        {"name": "update-image.bin", "state": "Failed", "done": 1200000,
         "total": 1200000000, "path": "/data/pkg/update-image.bin",
         "connection": "single stream   HTTP 200",
         "details": "server closed the connection", "error": "download interrupted"},
        {"name": "example-tool.pkg", "state": "Cancelled", "done": 0, "total": 0,
         "path": "/data/pkg/example-tool.pkg", "connection": "single stream",
         "details": "cancelled"},
    ]

    dashboard = Canvas()
    draw_header(dashboard, "http://192.168.1.100:8080")
    draw_left(dashboard, jobs, 0)
    draw_right(dashboard, jobs, 0)
    draw_footer(dashboard)
    dashboard.image.save(OUT_DIR / "dashboard.png")
    print(f"wrote {OUT_DIR / 'dashboard.png'}")

    keyboard = Canvas()
    draw_keyboard(keyboard)
    keyboard.image.save(OUT_DIR / "dashboard_keyboard.png")
    print(f"wrote {OUT_DIR / 'dashboard_keyboard.png'}")


if __name__ == "__main__":
    main()
