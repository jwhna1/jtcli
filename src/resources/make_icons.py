"""ico01.png -> RGBA + multi-size .ico generator.

Author: 曾能混 <jwhna1@gmail.com>

The source ico01.png is already RGBA with a transparent background, so
we just trim, square-pad, and resize. Outputs:
  - icon.png : 512x512 RGBA, embedded as APPICON_PNG RCDATA, decoded at
                runtime by GDI+ for the in-app TitleBar / About dialog.
  - jtcli.ico: 16/24/32/48/64/128/256 sizes, the Win32 ICON resource
                Explorer / taskbar / Alt+Tab pick up.

Re-run after replacing ico01.png. Idempotent — overwrites outputs.
"""
from __future__ import annotations

from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "ico01.png"
OUT_PNG = ROOT / "src" / "resources" / "icon.png"
OUT_ICO = ROOT / "src" / "resources" / "jtcli.ico"


def square_trim(im: Image.Image) -> Image.Image:
    """Crop to the alpha bounding box, then pad to a square keeping the
    drawing centered. Keeps the icon's intrinsic aspect ratio while
    guaranteeing the .ico downsamples to perfectly square buckets."""
    if im.mode != "RGBA":
        im = im.convert("RGBA")
    bbox = im.getbbox()
    if not bbox:
        return im
    cropped = im.crop(bbox)
    w, h = cropped.size
    side = max(w, h)
    pad_w = (side - w) // 2
    pad_h = (side - h) // 2
    canvas = Image.new("RGBA", (side, side), (0, 0, 0, 0))
    canvas.paste(cropped, (pad_w, pad_h))
    return canvas


def main() -> None:
    src = Image.open(SRC).convert("RGBA")
    squared = square_trim(src)
    # Cap working size at 512 — big enough for the 256 ico bucket plus
    # downsampled 128, small enough to keep the binary lean.
    base = squared.resize((512, 512), Image.LANCZOS)
    base.save(OUT_PNG, format="PNG", optimize=True)

    sizes = [(s, s) for s in (16, 24, 32, 48, 64, 128, 256)]
    base.save(OUT_ICO, format="ICO", sizes=sizes)
    print(f"wrote {OUT_PNG} ({OUT_PNG.stat().st_size} bytes)")
    print(f"wrote {OUT_ICO} ({OUT_ICO.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
