# /// script
# dependencies = ["cairosvg", "pillow"]
# ///
"""uv run sailfish/touchassets.py <icons-3.57.0.tgz> <Inter-4.1.zip>   draws the touch controls' icons and fonts.

The archives: https://registry.npmjs.org/@tabler/icons/-/icons-3.57.0.tgz (Tabler icons, MIT) and
https://github.com/rsms/inter/releases/download/v4.1/Inter-4.1.zip (Inter, SIL OFL 1.1). Writes white antialiased
pictures into wadsrc/static (they go into raze.pk3), each at the size it has on the 2272 x 1032 screen, so that the game
draws them pixel for pixel there: the icons into touch/, the letters into fonts/touchfont (labels) and
fonts/touchsmall (ammo and percentages), with both licenses in touch/. source/core/touchcontrols.cpp draws them."""

import io
import sys
import tarfile
import zipfile
from pathlib import Path

import cairosvg
from PIL import Image, ImageDraw, ImageFilter, ImageFont

STATIC = Path(__file__).resolve().parent.parent / "wadsrc" / "static"
# name in touch/: the Tabler icon and its size in pixels, 42% of the round button it sits on (touchgestures.h)
ICONS = {
    "fire": ("focus-2", 99),
    "jump": ("chevrons-up", 59),
    "crouch": ("arrow-bar-to-down", 59),
    "menu": ("menu-2", 46),
    "map": ("map", 46),
    "prev": ("chevron-left", 44),
    "next": ("chevron-right", 44),
    "pick": ("chevron-down", 36),
}
SHADOW = 3  # pixels around each icon for its shadow
# font folder: Inter's style and its size in pixels
FONTS = {"touchfont": ("SemiBold", 34), "touchsmall": ("Medium", 26)}


def icon(svg: bytes, size: int) -> Image.Image:
    """White lines with a soft shadow 1 pixel down, as the mockup's drop-shadow(0 1px 1px #0008)."""
    svg = svg.replace(b"currentColor", b"#ffffff")
    lines = Image.open(io.BytesIO(cairosvg.svg2png(bytestring=svg, output_width=size, output_height=size)))
    lines = lines.convert("RGBA")
    full = size + 2 * SHADOW
    alpha = Image.new("L", (full, full))
    alpha.paste(lines.getchannel("A"), (SHADOW, SHADOW + 1))
    shadow = alpha.filter(ImageFilter.GaussianBlur(1)).point(lambda a: a * 0x88 // 255)
    picture = Image.merge("RGBA", (*[Image.new("L", (full, full))] * 3, shadow))
    top = Image.new("RGBA", (full, full))
    top.paste(lines, (SHADOW, SHADOW))
    return Image.alpha_composite(picture, top)


def font(ttf: bytes, size: int, folder: Path) -> None:
    """One picture per letter, as wide as the letter moves the pen and as high as a line, the baselines level: the
    engine puts the pictures side by side."""
    face = ImageFont.truetype(io.BytesIO(ttf), size)
    ascent, descent = face.getmetrics()
    folder.mkdir(parents=True, exist_ok=True)
    for code in range(0x21, 0x7F):
        width = max(1, round(face.getlength(chr(code))))
        coverage = Image.new("L", (width, ascent + descent))
        ImageDraw.Draw(coverage).text((0, 0), chr(code), font=face, fill=255)
        white = Image.new("L", coverage.size, 255)
        Image.merge("RGBA", (white, white, white, coverage)).save(folder / f"{code:04X}.png", optimize=True)
    space = round(face.getlength(" "))
    (folder / "font.inf").write_text(f"SpaceWidth {space}\nFontHeight {ascent + descent}\n")


def main(icons: Path, inter: Path) -> None:
    touch = STATIC / "touch"
    touch.mkdir(parents=True, exist_ok=True)
    with tarfile.open(icons) as tar:
        for name, (tabler, size) in ICONS.items():
            svg = tar.extractfile(f"package/icons/outline/{tabler}.svg").read()
            icon(svg, size).save(touch / f"{name}.png", optimize=True)
        (touch / "LICENSE-Tabler.txt").write_bytes(tar.extractfile("package/LICENSE").read())
    with zipfile.ZipFile(inter) as zip:
        for folder, (style, size) in FONTS.items():
            font(
                zip.read(f"extras/ttf/Inter-{style}.ttf"),
                size,
                STATIC / "fonts" / folder,
            )
        (touch / "LICENSE-Inter.txt").write_bytes(zip.read("LICENSE.txt"))
    # every letter there, and each icon's lines white and opaque
    assert len(list((STATIC / "fonts" / "touchfont").glob("*.png"))) == 0x7F - 0x21
    for name in ICONS:
        assert Image.open(touch / f"{name}.png").getchannel("A").getextrema()[1] == 255, name


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(Path(sys.argv[1]), Path(sys.argv[2]))
