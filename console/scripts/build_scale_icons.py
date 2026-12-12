#!/usr/bin/env python3
"""Scale weight-state icons: one SVG source for the LCD and the web.

Writes
  firmware/src/ui/scale_icons.c        A8 (alpha-only) LVGL images, 40x32,
                                       recoloured at runtime (ui.cpp)
  frontend/src/components/dashboard/scaleIcons.ts
                                       the same SVG markup for the Dashboard

Shapes (viewBox 0 0 40 32, stroke = currentColor):
  empty      level beam, hollow pans
  loaded     level beam, solid ("full") pans
  tilt_l     loaded, left pan down    (settling animation frame 1)
  tilt_r     loaded, right pan down   (frame 2)
  uncal      empty + "!" at the right

Needs ImageMagick (`magick`) and Pillow. Re-run after editing a shape:
  python3 console/scripts/build_scale_icons.py
"""
import io
import math
import pathlib
import subprocess

from PIL import Image

ROOT = pathlib.Path(__file__).resolve().parent.parent
W, H = 40, 32
PIVOT = (16.0, 9.0)
ARM = 10.5
TILT_DEG = 12.0


def pan(cx: float, cy: float, loaded: bool) -> str:
    """Strings from the beam end (cx, cy) to a bowl; hollow = empty, solid = loaded."""
    by = cy + 10.5
    bowl = f'M{cx-5.5:.2f} {by:.2f} H{cx+5.5:.2f} A5.5 4.5 0 0 1 {cx-5.5:.2f} {by:.2f} Z'
    return (
        f'<path d="M{cx:.2f} {cy:.2f} L{cx-4.6:.2f} {by:.2f} M{cx:.2f} {cy:.2f} L{cx+4.6:.2f} {by:.2f}" stroke-width="1.5"/>'
        + (f'<path d="{bowl}" fill="currentColor" stroke-width="1.6"/>' if loaded
           else f'<path d="{bowl}" stroke-width="1.9"/>')
    )


def scale(tilt: float = 0.0, loaded: bool = False) -> str:
    """Hanging balance, 32 wide. tilt > 0 = left pan down."""
    px, py = PIVOT
    a = math.radians(tilt)
    lx, ly = px - ARM * math.cos(a), py + ARM * math.sin(a)
    rx, ry = px + ARM * math.cos(a), py - ARM * math.sin(a)
    return (
        f'<path d="M{px} {py} V29 M9.5 29.5 H22.5" stroke-width="2.6"/>'
        f'<circle cx="{px}" cy="{py-2.8}" r="2" fill="currentColor" stroke="none"/>'
        f'<path d="M{lx:.2f} {ly:.2f} L{rx:.2f} {ry:.2f}" stroke-width="2.4"/>'
        + pan(lx, ly, loaded)
        + pan(rx, ry, loaded)
    )


BANG = (
    '<path d="M36 6 V18" stroke-width="3"/>'
    '<circle cx="36" cy="24" r="1.9" fill="currentColor" stroke="none"/>'
)


def centred(inner: str) -> str:
    """The scale is 32 wide; centre it in the 40-wide box (no "!" beside it)."""
    return f'<g transform="translate(4 0)">{inner}</g>'


ICONS = {
    "empty": centred(scale()),
    "loaded": centred(scale(loaded=True)),
    "tilt_l": centred(scale(TILT_DEG, loaded=True)),
    "tilt_r": centred(scale(-TILT_DEG, loaded=True)),
    "uncal": scale() + BANG,
}

def svg(inner: str, color: str = "currentColor", w: int = W, h: int = H,
        vb: str = f"0 0 {W} {H}", sw: float = 1.6) -> str:
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="{vb}" '
            f'fill="none" stroke="currentColor" stroke-width="{sw}" stroke-linecap="round" '
            f'stroke-linejoin="round">{inner}</svg>').replace("currentColor", color)


def alpha(inner: str, w: int = W, h: int = H, vb: str = f"0 0 {W} {H}", sw: float = 1.6) -> bytes:
    """Rasterise at 8x, downsample, keep alpha -> w*h bytes."""
    png = subprocess.run(
        ["magick", "-background", "none", "-density", str(72 * 8), "svg:-", "png:-"],
        input=svg(inner, "#ffffff", w, h, vb, sw).encode(), capture_output=True, check=True,
    ).stdout
    im = Image.open(io.BytesIO(png)).convert("RGBA").resize((w, h), Image.LANCZOS)
    return im.getchannel("A").tobytes()


# Spool-screen icons (LCD only), each (size, viewBox, stroke width, markup).
# AMS chip: a 4-slot tray with what is happening above it. Reel: an empty
# spool (two flanges + core), on the "Core" save button.
TRAY = '<rect x="4" y="16" width="24" height="12" rx="2.5"/><path d="M10 16v12M16 16v12M22 16v12"/>'
SMALL = {
    "ams_wait_a": (32, "0 0 32 32", 2.2, '<path d="M16 2v7M12 5l4 4 4-4"/>' + TRAY),
    "ams_wait_b": (32, "0 0 32 32", 2.2, '<path d="M16 3v9M12 8.5l4 4 4-4"/>' + TRAY),
    "ams_send":   (32, "0 0 32 32", 2.2, '<path d="M7 7h14M17 3l4 4-4 4"/>' + TRAY),
    "ams_ok":     (32, "0 0 32 32", 2.2, '<path d="M10.5 7.5l3.5 3.5 7-7"/>' + TRAY),
    "ams_fail":   (32, "0 0 32 32", 2.2, '<path d="M12 3l8 8M20 3l-8 8"/>' + TRAY),
    "reel":       (24, "0 0 24 24", 2.0,
                   '<rect x="2.5" y="3" width="4" height="18" rx="1.5"/>'
                   '<rect x="17.5" y="3" width="4" height="18" rx="1.5"/>'
                   '<path d="M6.5 10.5h11M6.5 13.5h11"/>'),
    # Info strip: tag id, and filament used since the last weigh (printer + part).
    "tag":        (24, "0 0 24 24", 2.0,
                   '<path d="M3 11.5V4.5A1.5 1.5 0 0 1 4.5 3h7l9.5 9.5-8.5 8.5L3 11.5z"/>'
                   '<circle cx="8" cy="8" r="1.7" fill="currentColor" stroke="none"/>'),
    "used":       (24, "0 0 24 24", 2.0,   # printer with a part on the bed
                   '<rect x="3" y="2.5" width="18" height="19" rx="2"/><path d="M3 7.5h18"/>'
                   '<path d="M9.5 7.5v3.5h5V7.5"/><path d="M12 11v1"/>'
                   '<rect x="8.5" y="13.5" width="7" height="4" rx="0.8" fill="currentColor" stroke="none"/>'
                   '<path d="M6 17.5h12"/>'),
    # Print job view: temperature rows + layer count (18 px).
    "nozzle":     (18, "0 0 24 24", 2.2,
                   '<rect x="6" y="3" width="12" height="9" rx="1.5"/><path d="M9 12h6l-1.5 5h-3z"/><path d="M12 17v3"/>'),
    "bed":        (18, "0 0 24 24", 2.2,
                   '<rect x="3" y="16" width="18" height="4" rx="1"/>'
                   '<path d="M7 13c0-1.5 1.5-1.5 1.5-3S7 8.5 7 7M12 13c0-1.5 1.5-1.5 1.5-3S12 8.5 12 7M17 13c0-1.5 1.5-1.5 1.5-3S17 8.5 17 7"/>'),
    "chamber":    (18, "0 0 24 24", 2.2,
                   '<rect x="3" y="3" width="18" height="18" rx="2.5"/><path d="M12 7v6.5"/><circle cx="12" cy="16" r="2.2"/>'),
    "speed":      (18, "0 0 24 24", 2.2, '<path d="M4 17a8 8 0 1 1 16 0"/><path d="M12 17l4.5-5"/>'),
    "layers":     (16, "0 0 24 24", 2.2, '<path d="M12 3l9 5-9 5-9-5z"/><path d="M3 12.5l9 5 9-5"/>'),
    "fan":        (18, "0 0 24 24", 2.0, '<circle cx="12" cy="12" r="2"/><path d="M12 10c-1-3 0-6 3-7 2 2 1 5-1 7M14 12c3-1 6 0 7 3-2 2-5 1-7-1M12 14c1 3 0 6-3 7-2-2-1-5 1-7M10 12c-3 1-6 0-7-3 2-2 5-1 7 1"/>'),
}


def write_c() -> None:
    out = [
        "// GENERATED by console/scripts/build_scale_icons.py - do not edit.",
        "// Scale weight-state + spool-screen icons, A8 (alpha only), recoloured at runtime.",
        '#include <lvgl.h>',
        "",
    ]
    entries = [(n, alpha(i), W, H) for n, i in ICONS.items()]
    entries += [(n, alpha(i, sz, sz, vb, sw), sz, sz) for n, (sz, vb, sw, i) in SMALL.items()]
    for name, a, w, h in entries:
        rows = [", ".join(f"0x{b:02x}" for b in a[i:i + w]) for i in range(0, len(a), w)]
        out.append(f"static const uint8_t scale_icon_{name}_map[] = {{")
        out += [f"    {r}," for r in rows]
        out.append("};")
        out.append(f"const lv_image_dsc_t scale_icon_{name} = {{")
        out.append("    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, "
                   f".flags = 0, .w = {w}, .h = {h}, .stride = {w}, .reserved_2 = 0}},")
        out.append(f"    .data_size = sizeof(scale_icon_{name}_map),")
        out.append(f"    .data = scale_icon_{name}_map,")
        out.append("    .reserved = NULL,")
        out.append("};")
        out.append("")
    p = ROOT / "firmware/src/ui/scale_icons.c"
    p.write_text("\n".join(out))
    print("wrote", p)


def write_ts() -> None:
    lines = [
        "// GENERATED by console/scripts/build_scale_icons.py - do not edit.",
        "// Same shapes as the console LCD's scale strip (firmware/src/ui/scale_icons.c).",
        f"export const SCALE_ICON_VIEWBOX = '0 0 {W} {H}';",
        "export const SCALE_ICONS = {",
    ]
    for name, inner in ICONS.items():
        lines.append(f"  {name}: '{inner}',")
    lines.append("} as const;")
    lines.append("export type ScaleIconName = keyof typeof SCALE_ICONS;")
    p = ROOT / "frontend/src/components/dashboard/scaleIcons.ts"
    p.write_text("\n".join(lines) + "\n")
    print("wrote", p)


if __name__ == "__main__":
    import sys
    write_c()
    write_ts()
    if len(sys.argv) < 2:
        sys.exit(0)
    # Optional preview sheet (argv[1]) for eyeballing; not used by the build.
    items = [(alpha(i), W, H) for i in ICONS.values()]
    items += [(alpha(i, sz, sz, vb, sw), sz, sz) for sz, vb, sw, i in SMALL.values()]
    sheet = Image.new("L", (len(items) * (W * 4 + 8), H * 4), 0)
    for k, (a, w, h) in enumerate(items):
        im = Image.frombytes("L", (w, h), a).resize((w * 4, h * 4), Image.NEAREST)
        sheet.paste(im, (k * (W * 4 + 8), 0))
    sheet.save(sys.argv[1])
