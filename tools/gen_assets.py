#!/usr/bin/env python3
"""Generate the PS4 system assets for OribusDM:
  sce_sys/icon0.png   512x512   (home screen tile)
  sce_sys/pic1.png    1920x1080 (background of the app page)
  sce_sys/pic0.png    1920x1080 (optional alternate background)
"""
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = Path(__file__).resolve().parent.parent
SCE = ROOT / "sce_sys"
SCE.mkdir(exist_ok=True)

FONT_BOLD = "/System/Library/Fonts/SFNS.ttf"
FONT_MONO = "/System/Library/Fonts/SFNSMono.ttf"
FALLBACK = "/System/Library/Fonts/Helvetica.ttc"

ACCENT = (76, 141, 255)
ACCENT_2 = (34, 199, 138)
BG_TOP = (14, 20, 30)
BG_BOTTOM = (7, 10, 16)

TITLE_COLOR = (240, 246, 255, 255)
SUBTITLE_COLOR = (140, 182, 246, 255)

# Accent rule that balances the lockup; part of the centred block.
RULE_RATIO = 0.22          # of the lockup width
RULE_MIN_W = 180
RULE_H = 6

SCREEN_W, SCREEN_H = 1920, 1080

# TV overscan safe area: 15% padding on every edge. Everything that must be
# readable lives inside this rectangle (1344x756 px on a 1080p canvas).
SAFE_FRACTION = 0.15
SAFE_X0 = round(SCREEN_W * SAFE_FRACTION)
SAFE_Y0 = round(SCREEN_H * SAFE_FRACTION)
SAFE_X1 = SCREEN_W - SAFE_X0
SAFE_Y1 = SCREEN_H - SAFE_Y0
SAFE_W = SAFE_X1 - SAFE_X0
SAFE_H = SAFE_Y1 - SAFE_Y0

SUBTITLE = "IDM-STYLE DOWNLOADS FOR PLAYSTATION 4"


def font(path: str, size: int):
    for candidate in (path, FALLBACK, "/System/Library/Fonts/Geneva.ttf"):
        try:
            return ImageFont.truetype(candidate, size)
        except OSError:
            continue
    return ImageFont.load_default()


def vertical_gradient(size, top, bottom) -> Image.Image:
    width, height = size
    gradient = Image.new("RGB", (1, height))
    for y in range(height):
        t = y / max(1, height - 1)
        gradient.putpixel((0, y), (
            round(top[0] + (bottom[0] - top[0]) * t),
            round(top[1] + (bottom[1] - top[1]) * t),
            round(top[2] + (bottom[2] - top[2]) * t),
        ))
    return gradient.resize((width, height), Image.BILINEAR)


def glow(size, center, radius, color, strength=90) -> Image.Image:
    layer = Image.new("RGB", size, (0, 0, 0))
    draw = ImageDraw.Draw(layer)
    cx, cy = center
    draw.ellipse([cx - radius, cy - radius, cx + radius, cy + radius], fill=color)
    layer = layer.filter(ImageFilter.GaussianBlur(radius * 0.55))
    # scale energy
    return Image.eval(layer, lambda v: min(255, int(v * strength / 255)))


def rounded_rect(size, radius, color):
    image = Image.new("RGBA", size, (0, 0, 0, 0))
    draw = ImageDraw.Draw(image)
    draw.rounded_rectangle([0, 0, size[0] - 1, size[1] - 1], radius=radius, fill=color)
    return image


def download_glyph(draw, cx, cy, scale, color):
    """Simple vector-style download arrow over a tray."""
    shaft_w = int(12 * scale)
    arrow_h = int(46 * scale)
    draw.rectangle([cx - shaft_w // 2, cy - arrow_h, cx + shaft_w // 2, cy], fill=color)
    draw.polygon([
        (cx - int(26 * scale), cy - int(2 * scale)),
        (cx + int(26 * scale), cy - int(2 * scale)),
        (cx, cy + int(30 * scale)),
    ], fill=color)
    tray_y = cy + int(46 * scale)
    tray_h = int(10 * scale)
    draw.rectangle([cx - int(40 * scale), tray_y, cx + int(40 * scale), tray_y + tray_h], fill=color)
    draw.rectangle([cx - int(40 * scale), tray_y - int(10 * scale), cx - int(28 * scale),
                    tray_y + tray_h], fill=color)
    draw.rectangle([cx + int(28 * scale), tray_y - int(10 * scale), cx + int(40 * scale),
                    tray_y + tray_h], fill=color)


def make_icon(path: Path):
    """Full-bleed 512x512 PS4 tile.

    The PS4 home screen draws its own rounded mask, so the artwork must be an
    opaque, edge-to-edge square: no squircle outline, no outer border, no
    transparent corners. The emblem and wordmark stay inside the central safe
    zone so the mask never clips them.
    """
    size = 512
    base = vertical_gradient((size, size), (22, 33, 52), (8, 12, 20)).convert("RGB")

    # Accent glows, still edge-to-edge underneath.
    base = Image.blend(base, glow((size, size), (150, 120), 280, ACCENT, 130), 0.55)
    base = Image.blend(base, glow((size, size), (392, 420), 250, ACCENT_2, 90), 0.45)

    draw = ImageDraw.Draw(base)

    # Emblem: a clean accent ring with the download glyph, centred.
    cx, cy, radius = size // 2, 176, 92
    draw.ellipse([cx - radius, cy - radius, cx + radius, cy + radius],
                 fill=(13, 20, 32), outline=ACCENT, width=6)
    download_glyph(draw, cx, cy + 8, 1.18, (245, 250, 255))

    title_font = font(FONT_BOLD, 68)
    title = "OribusDM"
    text_w = draw.textlength(title, font=title_font)
    draw.text(((size - text_w) / 2, 300), title, font=title_font, fill=(240, 246, 255))

    sub_font = font(FONT_MONO, 23)
    sub = "PS4 DOWNLOADER"
    sub_w = draw.textlength(sub, font=sub_font)
    draw.text(((size - sub_w) / 2, 392), sub, font=sub_font, fill=(132, 176, 244))

    # Small accent rule anchors the lockup without touching the tile edges.
    rule_w = round(max(text_w, sub_w) * 0.42)
    draw.rectangle([(size - rule_w) // 2, 430, (size + rule_w) // 2, 435], fill=ACCENT_2)

    # The art must stay inside the central safe zone (~88% of the tile).
    safe = 40
    content_box = (round((size - max(text_w, sub_w, 2 * radius)) / 2), cy - radius,
                   round((size + max(text_w, sub_w, 2 * radius)) / 2), 435)
    assert content_box[0] >= safe and content_box[1] >= safe
    assert content_box[2] <= size - safe and content_box[3] <= size - safe

    image = base.convert("RGB")
    assert image.size == (512, 512), "icon must be 512x512"
    assert image.mode == "RGB", "icon must be opaque RGB (no transparent corners)"
    for corner in ((0, 0), (size - 1, 0), (0, size - 1), (size - 1, size - 1)):
        pixel = image.getpixel(corner)
        assert sum(pixel) > 30, f"corner {corner} must be painted by the gradient, not empty"

    image.save(path, "PNG")
    print(f"wrote {path} ({size}x{size}, full-bleed RGB)")


def render_text(text: str, text_font, color) -> Image.Image:
    """Render one line on a transparent canvas and crop to its ink box."""
    box = text_font.getbbox(text)
    if box is None:
        return Image.new("RGBA", (1, 1), (0, 0, 0, 0))

    pad = 16
    width = max(1, box[2] - box[0]) + pad * 2
    height = max(1, box[3] - box[1]) + pad * 2

    image = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    ImageDraw.Draw(image).text((pad - box[0], pad - box[1]), text, font=text_font, fill=color)

    ink = image.getbbox()
    return image.crop(ink) if ink else image


def fit_text_block(title: str, subtitle: str):
    """Pick the largest type size whose whole lockup fits the safe area.

    The lockup is title + gap + subtitle + gap + accent rule, measured by ink
    extents, and is later centred as one unit so the visual centre matches the
    geometric centre of the frame.
    """
    target_w = int(SAFE_W * 0.88)
    target_h = int(SAFE_H * 0.80)

    chosen = None

    for title_size in range(320, 39, -2):
        subtitle_size = max(20, round(title_size * 0.26))
        gap = max(18, round(title_size * 0.22))
        rule_gap = max(14, round(title_size * 0.11))

        title_image = render_text(title, font(FONT_BOLD, title_size), TITLE_COLOR)
        subtitle_image = render_text(subtitle, font(FONT_MONO, subtitle_size), SUBTITLE_COLOR)

        rule_w = max(RULE_MIN_W, round(max(title_image.width, subtitle_image.width) * RULE_RATIO))
        block_w = max(title_image.width, subtitle_image.width, rule_w)
        block_h = title_image.height + gap + subtitle_image.height + rule_gap + RULE_H

        if block_w <= target_w and block_h <= target_h:
            chosen = (title_image, subtitle_image, gap, rule_gap, rule_w, block_w, block_h)
            break

    if chosen is None:
        title_image = render_text(title, font(FONT_BOLD, 40), TITLE_COLOR)
        subtitle_image = render_text(subtitle, font(FONT_MONO, 20), SUBTITLE_COLOR)
        rule_w = max(RULE_MIN_W, max(title_image.width, subtitle_image.width) // 4)
        chosen = (title_image, subtitle_image, 18, 14, rule_w,
                  max(title_image.width, subtitle_image.width, rule_w),
                  title_image.height + 18 + subtitle_image.height + 14 + RULE_H)

    return chosen


def soft_backdrop(size, center, radius, strength=110) -> Image.Image:
    """Dim, blurred ellipse used to lift the wordmark off the grid."""
    layer = Image.new("RGBA", size, (0, 0, 0, 0))
    draw = ImageDraw.Draw(layer)
    cx, cy = center
    draw.ellipse(
        [cx - radius[0], cy - radius[1], cx + radius[0], cy + radius[1]],
        fill=(4, 7, 12, strength),
    )
    return layer.filter(ImageFilter.GaussianBlur(radius[0] * 0.22))


def make_background(path: Path, title: str):
    base = vertical_gradient((SCREEN_W, SCREEN_H), BG_TOP, BG_BOTTOM)
    base = Image.blend(base, glow((SCREEN_W, SCREEN_H), (330, 250), 700, ACCENT, 95), 0.55)
    base = Image.blend(base, glow((SCREEN_W, SCREEN_H), (1650, 900), 720, (60, 110, 220), 70), 0.5)

    draw = ImageDraw.Draw(base)

    # Subtle grid (background only - never text).
    for x in range(0, SCREEN_W, 60):
        draw.line([(x, 0), (x, SCREEN_H)], fill=(18, 26, 38))
    for y in range(0, SCREEN_H, 60):
        draw.line([(0, y), (SCREEN_W, y)], fill=(18, 26, 38))

    # Fade the grid out with an overlay gradient.
    overlay = vertical_gradient((SCREEN_W, SCREEN_H), (11, 15, 22), (7, 10, 16)).convert("RGBA")
    overlay.putalpha(150)
    base = Image.alpha_composite(base.convert("RGBA"), overlay)

    # --- measured, auto-fitted, ink-centred lockup ------------------------
    title_image, subtitle_image, gap, rule_gap, rule_w, block_w, block_h = fit_text_block(title, SUBTITLE)

    block_left = (SCREEN_W - block_w) // 2
    block_top = (SCREEN_H - block_h) // 2

    # Soft dark halo behind the lockup for legibility over the grid.
    base = Image.alpha_composite(
        base,
        soft_backdrop((SCREEN_W, SCREEN_H), (SCREEN_W // 2, block_top + block_h // 2),
                      (block_w // 2 + 170, block_h // 2 + 120), 120),
    )

    title_x = (SCREEN_W - title_image.width) // 2
    subtitle_x = (SCREEN_W - subtitle_image.width) // 2
    rule_x = (SCREEN_W - rule_w) // 2

    title_y = block_top
    subtitle_y = title_y + title_image.height + gap
    rule_y = subtitle_y + subtitle_image.height + rule_gap

    base.alpha_composite(title_image, (title_x, title_y))
    base.alpha_composite(subtitle_image, (subtitle_x, subtitle_y))

    draw = ImageDraw.Draw(base)
    draw.rectangle([rule_x, rule_y, rule_x + rule_w, rule_y + RULE_H], fill=ACCENT)

    # No hard edge furniture: everything bright lives inside the safe area, so
    # overscan can crop the frame without ever cutting into the design.

    base.convert("RGB").save(path, "PNG")

    # --- verification: the whole lockup must respect the 15% safe area ----
    text_box = (
        min(title_x, subtitle_x, rule_x),
        title_y,
        max(title_x + title_image.width, subtitle_x + subtitle_image.width, rule_x + rule_w),
        rule_y + RULE_H,
    )

    margins = {
        "left": text_box[0],
        "top": text_box[1],
        "right": SCREEN_W - text_box[2],
        "bottom": SCREEN_H - text_box[3],
    }

    required_px = round(min(SCREEN_W, SCREEN_H) * SAFE_FRACTION)   # 162 px
    horizontal_padding = min(margins["left"], margins["right"]) / SCREEN_W
    vertical_padding = min(margins["top"], margins["bottom"]) / SCREEN_H
    centre_offset_x = (text_box[0] + text_box[2]) / 2 - SCREEN_W / 2
    centre_offset_y = (text_box[1] + text_box[3]) / 2 - SCREEN_H / 2

    print(f"wrote {path} ({SCREEN_W}x{SCREEN_H})")
    print(f"   lockup {block_w}x{block_h} at ({text_box[0]},{text_box[1]})")
    print(f"   margins px  L={margins['left']} R={margins['right']} "
          f"T={margins['top']} B={margins['bottom']}")
    print(f"   padding     horizontal {horizontal_padding * 100:.1f}%  "
          f"vertical {vertical_padding * 100:.1f}%")
    print(f"   centre offset  dx={centre_offset_x:.1f}px  dy={centre_offset_y:.1f}px")

    assert min(margins.values()) >= required_px, (
        f"{path.name}: content is {min(margins.values())}px from an edge, "
        f"needs >= {required_px}px (15%)"
    )
    assert horizontal_padding >= SAFE_FRACTION and vertical_padding >= SAFE_FRACTION, (
        f"{path.name}: safe-area padding below 15%"
    )
    assert abs(centre_offset_x) <= 2.0, f"{path.name}: lockup is not horizontally centred"
    assert abs(centre_offset_y) <= 2.0, f"{path.name}: lockup is not vertically centred"


def main() -> int:
    make_icon(SCE / "icon0.png")
    make_background(SCE / "pic1.png", "ORIBUS DM")
    make_background(SCE / "pic0.png", "ORIBUS DM")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
