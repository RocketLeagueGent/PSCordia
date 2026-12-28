#!/usr/bin/env python3
"""Generate a crisp 1280x420 README hero banner for PSCordia using the original hand-drawn logo."""

import sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter, ImageFont


def load_font(size: int, bold: bool = False):
    candidates = [
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" if bold else "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "C:/Windows/Fonts/segoeuib.ttf" if bold else "C:/Windows/Fonts/segoeui.ttf",
    ]
    for path in candidates:
        if Path(path).exists():
            return ImageFont.truetype(path, size)
    return ImageFont.load_default()


def rounded_mask(size, radius):
    mask = Image.new("L", size, 0)
    draw = ImageDraw.Draw(mask)
    draw.rounded_rectangle([(0, 0), (size[0] - 1, size[1] - 1)], radius=radius, fill=255)
    return mask


def main():
    icon_path = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("assets/ps4/sce_sys/icon0.png")
    out_path = Path(sys.argv[2]) if len(sys.argv) > 2 else Path("docs/images/banner.png")
    out_path.parent.mkdir(parents=True, exist_ok=True)

    W, H = 1280, 420
    img = Image.new("RGBA", (W, H), (20, 21, 28, 255))
    draw = ImageDraw.Draw(img)

    # Diagonal Discord/PlayStation dark gradient
    for y in range(H):
        t = y / (H - 1)
        r = int(20 + 12 * t)
        g = int(21 + 16 * t)
        b = int(32 + 28 * t)
        draw.line([(0, y), (W, y)], fill=(r, g, b, 255))

    # Subtle radial Blurple + PlayStation Blue glow accents
    glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse([(-80, -40), (540, 480)], fill=(88, 101, 242, 72))
    gd.ellipse([(880, 120), (1380, 560)], fill=(0, 118, 224, 58))
    glow = glow.filter(ImageFilter.GaussianBlur(70))
    img = Image.alpha_composite(img, glow)

    # Outer sleek border frame
    draw = ImageDraw.Draw(img)
    draw.rounded_rectangle([(12, 12), (W - 13, H - 13)], radius=24, outline=(88, 101, 242, 95), width=2)

    # Hand-drawn PSCordia logo on the left with soft glow
    if icon_path.exists():
        logo = Image.open(icon_path).convert("RGBA").resize((224, 224), Image.Resampling.LANCZOS)
        logo_glow = Image.new("RGBA", (276, 276), (0, 0, 0, 0))
        ImageDraw.Draw(logo_glow).rounded_rectangle([(26, 26), (250, 250)], radius=48, fill=(88, 101, 242, 120))
        logo_glow = logo_glow.filter(ImageFilter.GaussianBlur(24))
        img.alpha_composite(logo_glow, (58, 72))

        mask = rounded_mask((224, 224), 46)
        img.paste(logo, (84, 98), mask)
        ImageDraw.Draw(img).rounded_rectangle([(84, 98), (308, 322)], radius=46, outline=(181, 189, 255, 130), width=3)

    draw = ImageDraw.Draw(img)
    title_font = load_font(86, bold=True)
    sub_font = load_font(27, bold=False)
    tag_font = load_font(19, bold=True)
    pill_font = load_font(19, bold=True)

    tx = 356
    # Top mini pill
    draw.rounded_rectangle([(tx, 76), (tx + 332, 112)], radius=18, fill=(35, 165, 90, 48), outline=(35, 165, 90, 210), width=2)
    draw.text((tx + 20, 82), "NATIVE PS4 HOMEBREW  ·  v1.6.1", fill=(120, 232, 166, 255), font=tag_font)

    # Title & subtitle
    draw.text((tx, 128), "PSCordia", fill=(242, 243, 245, 255), font=title_font)
    draw.text((tx + 2, 234), "Native C++17 Discord client for jailbroken PS4 (GoldHEN)", fill=(196, 204, 220, 255), font=sub_font)

    # Feature pills
    pills = [
        ("FW 9.00–12.52+ Background Voice", (88, 101, 242, 70), (132, 144, 255, 220)),
        ("DAVE E2EE + libopus", (35, 165, 90, 58), (68, 202, 126, 220)),
        ("720p30 Watch Streams", (0, 118, 224, 62), (78, 174, 255, 220)),
        ("25K+ Rich Presence", (240, 178, 50, 52), (240, 194, 88, 220)),
    ]
    px = tx
    py = 294
    for label, fill_c, out_c in pills:
        bbox = draw.textbbox((0, 0), label, font=pill_font)
        pw = (bbox[2] - bbox[0]) + 30
        if px + pw > W - 40:
            px = tx
            py += 48
        draw.rounded_rectangle([(px, py), (px + pw, py + 38)], radius=19, fill=fill_c, outline=out_c, width=2)
        draw.text((px + 15, py + 7), label, fill=(242, 243, 245, 255), font=pill_font)
        px += pw + 12

    img.convert("RGB").save(out_path, "PNG", optimize=True)
    print(f"Saved banner: {out_path} ({W}x{H})")


if __name__ == "__main__":
    main()
