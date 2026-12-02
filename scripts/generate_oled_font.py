"""Generate the 12 x 12 OLED glyph subset (requires Pillow and fonttools)."""

import argparse
from pathlib import Path
import re

from fontTools.ttLib import TTFont
from PIL import Image, ImageDraw, ImageFont


ROOT = Path(__file__).resolve().parent.parent
CELL_SIZE = 12
# Keep one pixel of separation between adjacent glyphs on the OLED.
INK_SIZE = CELL_SIZE - 1
THRESHOLD = 124
CPP_TOKEN = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/|"(?:[^"\\\n]|\\.)*"')


def character_subset(sources: list[Path]) -> list[str]:
    # The panel uses ordinary UTF-8 string literals. Ignore comments and ASCII.
    labels = {
        char
        for source in sources
        for token in CPP_TOKEN.findall(source.read_text(encoding="utf-8-sig"))
        if token.startswith('"')
        for char in token
        if ord(char) >= 0x80 and not char.isspace()
    }
    # GB2312 level-one ideographs cover common characters in custom station names.
    for first in range(0xB0, 0xD8):
        for second in range(0xA1, 0xFF):
            labels.update(bytes((first, second)).decode("gb2312", errors="ignore"))
    return sorted(labels)


def rasterize(font: ImageFont.FreeTypeFont, char: str) -> bytes:
    left, top, right, bottom = font.getbbox(char, anchor="ls")
    tile = Image.new("L", (right - left, bottom - top))
    ImageDraw.Draw(tile).text((-left, -top), char, font=font, fill=255, anchor="ls")
    ink = tile.getbbox()
    if ink is None:
        raise ValueError(f"Empty glyph for U+{ord(char):04X}")
    tile = tile.crop(ink)
    tile.thumbnail((INK_SIZE, INK_SIZE), Image.Resampling.LANCZOS)
    glyph = Image.new("L", (CELL_SIZE, CELL_SIZE))
    glyph.paste(tile, ((INK_SIZE - tile.width) // 2, (INK_SIZE - tile.height) // 2))
    bitmap = glyph.point(lambda level: 255 if level >= THRESHOLD else 0, mode="1").tobytes()
    if len(bitmap) != 24 or not any(bitmap):
        raise ValueError(f"Invalid 12 x 12 bitmap for U+{ord(char):04X}")
    return bitmap


def generate(font_path: Path, sources: list[Path], output: Path) -> None:
    characters = character_subset(sources)
    if not characters:
        raise ValueError("The source files contain no non-ASCII string literals")
    with TTFont(font_path) as tt_font:
        font_cmap = tt_font.getBestCmap()
        weight_axis = next((
            index for index, axis in enumerate(tt_font["fvar"].axes)
            if axis.axisTag == "wght"
        ), None) if "fvar" in tt_font else None
    missing = [f"U+{ord(char):04X}" for char in characters
               if ord(char) > 0xFFFF or ord(char) not in font_cmap]
    if missing:
        raise ValueError(f"Unsupported glyphs: {', '.join(missing)}")

    font = ImageFont.truetype(str(font_path), CELL_SIZE)
    if weight_axis is not None:
        axes = font.get_variation_axes()
        weights = [axis["default"] for axis in axes]
        weights[weight_axis] = 450
        font.set_variation_by_axes(weights)

    lines = [
        "#pragma once",
        "",
        "// Generated from panel labels, built-in radio names and common Chinese characters.",
        "// Noto Sans SC glyph subset. Copyright 2014-2021 Adobe.",
        "// SIL Open Font License 1.1. See licenses/oled-font-OFL.txt.",
        "#include <stdint.h>",
        "",
        "namespace OledFont {",
        "struct Glyph {",
        "  uint16_t codepoint;",
        "  uint8_t bitmap[24];",  # Two bytes per row, MSB first as in drawBitmap.
        "};",
        "",
        "constexpr Glyph glyphs[] = {",
    ]
    for char in characters:
        pixels = ", ".join(f"0x{byte:02X}" for byte in rasterize(font, char))
        lines.append(f"  {{0x{ord(char):04X}, {{{pixels}}}}},  // {char}")
    lines += ["};", "}  // namespace OledFont", ""]
    output.write_text("\n".join(lines), encoding="utf-8", newline="\n")
    print(f"Wrote {len(characters)} glyphs to {output}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("font", type=Path, help="Noto Sans SC TTF or OTF font file")
    parser.add_argument("--source", type=Path, action="append",
                        help="UTF-8 source to scan. Repeat for multiple files.")
    parser.add_argument("--output", type=Path, default=ROOT / "src/oled_font.h")
    args = parser.parse_args()
    try:
        sources = args.source or [ROOT / "src/front_panel.cpp", ROOT / "lib/radio/radio.cpp"]
        generate(args.font, sources, args.output)
    except (OSError, ValueError) as error:
        parser.exit(1, f"OLED font generation failed: {error}\n")


if __name__ == "__main__":
    main()
