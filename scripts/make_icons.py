"""Rebuild the Windows app icon set from the upstream site favicon.

Source: assets/brand/logo.png (the 50x80 red "H" favicon copied verbatim from
Han1meViewer-Desktop/assets/brand/hanime1-favicon.png).  The favicon is
centred on a transparent square canvas so Windows can use it as an app icon
without stretching it.  Run from the repository root:

    python scripts/make_icons.py
"""
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / "assets" / "brand" / "logo.png"
OUT_DIR = ROOT / "assets" / "icons"

CANVAS = 256
ICON_HEIGHT = 224  # leave a small transparent margin around the glyph
ICO_SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]


def make_master() -> Image.Image:
    source = Image.open(SOURCE).convert("RGBA")
    width = round(source.width * ICON_HEIGHT / source.height)
    glyph = source.resize((width, ICON_HEIGHT), Image.Resampling.LANCZOS)
    canvas = Image.new("RGBA", (CANVAS, CANVAS), (0, 0, 0, 0))
    canvas.alpha_composite(glyph, ((CANVAS - width) // 2, (CANVAS - ICON_HEIGHT) // 2))
    return canvas


def main() -> None:
    master = make_master()

    # Standalone PNG previews / icon assets used by docs and taskbar previews.
    exports = {
        "32x32.png": 32,
        "64x64.png": 64,
        "128x128.png": 128,
        "128x128@2x.png": 256,
    }
    for name, size in exports.items():
        master.resize((size, size), Image.Resampling.LANCZOS).save(OUT_DIR / name)

    # Multi-resolution ICO.  Pillow encodes every frame as a PNG (Windows Vista+
    # accepts PNG-compressed icons at all sizes); verified that the Win32
    # loader and AppWindow.SetIcon render the 32 px frame correctly.
    master.save(
        OUT_DIR / "icon.ico",
        format="ICO",
        sizes=[(s, s) for s in ICO_SIZES],
    )
    print("wrote", OUT_DIR / "icon.ico", "and", ", ".join(exports))


if __name__ == "__main__":
    main()
