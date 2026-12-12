"""
Image conversion & dithering engine for 3.7" Blu-Eink (GDEH037E01 / HINK-T037A05, JD7601, 720x480).

Supports:
  - All 4 firmware display modes:
      * qual   : 48-color Spectra Quality (3-phase, 345,600 bytes, 1 byte/pixel index 0..63)
      * fast   : 48-color Spectra Fast    (2-phase, 345,600 bytes, 1 byte/pixel index 0..63)
      * 6color : Native JD7601 6-color    (4bpp packed, 172,800 bytes)
      * mono   : Fast B&W differential    (1bpp MSB-first, 43,200 bytes; 0=white, 1=black)
  - Upright Portrait (480x720) & Landscape (720x480) editing with automatic hardware buffer rotation
  - Interactive Zoom & Pan (pan_x, pan_y in [-1..1], zoom in [0.5..4.0])
  - Tone & sharpness controls + E-ink background fill colors
  - Dithering modes: floyd (Floyd-Steinberg), halftone (8x8 smooth halftone), bayer (4x4 ordered), none
  - Optional crisp CJK-capable caption banner overlay
"""

from __future__ import annotations

import os
import re
from pathlib import Path
from typing import Literal

import numpy as np
from PIL import Image, ImageDraw, ImageEnhance, ImageFont, ImageOps

EPD_WIDTH = 720
EPD_HEIGHT = 480

Mode = Literal["qual", "fast", "6color", "mono"]
FitMode = Literal["cover", "contain", "stretch"]
DitherMode = Literal["floyd", "halftone", "bayer", "none", "text"]
Orientation = Literal["auto", "landscape", "portrait", "landscape_180", "portrait_180"]

# Native 6-color JD7601 hardware codes and realistic measured display RGB values
NATIVE_6_CODES = [0x0, 0x1, 0x2, 0x3, 0x5, 0x6]
NATIVE_6_RGB = [
    (31, 25, 43),     # 0x0 Black
    (255, 255, 255),  # 0x1 White
    (240, 211, 7),    # 0x2 Yellow
    (196, 46, 33),    # 0x3 Red
    (25, 69, 170),    # 0x5 Blue
    (54, 103, 63),    # 0x6 Green
]

NAMED_BG_COLORS: dict[str, tuple[int, int, int]] = {
    "white": (255, 255, 255),
    "black": (25, 22, 32),
    "yellow": (240, 211, 7),
    "red": (196, 46, 33),
    "blue": (25, 69, 170),
    "green": (54, 103, 63),
}

MONO_RGB = [
    (255, 255, 255),  # bit 0 = White
    (20, 20, 20),     # bit 1 = Black
]

# 4x4 Bayer matrix normalized to [-0.5, 0.5]
_BAYER_4X4 = (
    np.array(
        [
            [0, 8, 2, 10],
            [12, 4, 14, 6],
            [3, 11, 1, 9],
            [15, 7, 13, 5],
        ],
        dtype=np.float32,
    )
    / 16.0
    - 0.5
)

# 8x8 clustered halftone / smooth ordered matrix normalized to [-0.5, 0.5]
_HALFTONE_8X8 = (
    np.array(
        [
            [24, 10, 12, 26, 35, 47, 49, 37],
            [8, 0, 2, 14, 45, 59, 61, 51],
            [22, 6, 4, 16, 43, 57, 63, 53],
            [30, 20, 18, 28, 33, 41, 55, 39],
            [34, 46, 48, 36, 25, 11, 13, 27],
            [44, 58, 60, 50, 9, 1, 3, 15],
            [42, 56, 62, 52, 23, 7, 5, 17],
            [32, 40, 54, 38, 31, 21, 19, 29],
        ],
        dtype=np.float32,
    )
    / 64.0
    - 0.5
)


def load_cjk_font(size: int, bold: bool = False) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    """Load a crisp CJK-capable system font on Windows/Linux/macOS."""
    win_fonts = Path(os.environ.get("WINDIR", r"C:\Windows")) / "Fonts"
    candidates = (
        [
            win_fonts / "msyhbd.ttc",
            win_fonts / "simhei.ttf",
            win_fonts / "segoeuib.ttf",
            win_fonts / "arialbd.ttf",
        ]
        if bold
        else [
            win_fonts / "msyh.ttc",
            win_fonts / "simsun.ttc",
            win_fonts / "segoeui.ttf",
            win_fonts / "arial.ttf",
        ]
    )
    for p in candidates:
        if p.is_file():
            try:
                return ImageFont.truetype(str(p), size=size)
            except OSError:
                continue
    return ImageFont.load_default()


def _find_waveform_header() -> Path:
    root = Path(__file__).resolve().parent.parent
    candidates = [
        root / "firmware" / "main" / "hal_epd_370_waveform.h",
        root / "doc" / "3.7Blu-Eink" / "48色源码" / "hal_epd_370_waveform.h",
    ]
    for p in candidates:
        if p.is_file():
            return p
    raise FileNotFoundError(
        "Could not find hal_epd_370_waveform.h in firmware/main/ or doc/3.7Blu-Eink/48色源码/"
    )


def _parse_c_byte_array(text: str, name: str) -> list[int]:
    m = re.search(rf"\b{re.escape(name)}\s*\[\d+\]\s*=\s*\{{([^}}]+)\}}", text)
    if not m:
        raise ValueError(f"Array '{name}' not found in hal_epd_370_waveform.h")
    return [int(tok, 16) for tok in re.findall(r"0x[0-9a-fA-F]+", m.group(1))]


def _load_spectra_palettes() -> dict[str, tuple[list[int], list[tuple[int, int, int]]]]:
    header_text = _find_waveform_header().read_text(encoding="utf-8", errors="ignore")

    palettes: dict[str, tuple[list[int], list[tuple[int, int, int]]]] = {}
    for mode, active_name, rgb_name in [
        ("qual", "active_qual", "rgb_qual"),
        ("fast", "active_fast", "rgb_fast"),
    ]:
        active = _parse_c_byte_array(header_text, active_name)
        rgb_flat = _parse_c_byte_array(header_text, rgb_name)

        # The RGB table also contains white placeholders for inactive codes.
        codes: list[int] = []
        colors: list[tuple[int, int, int]] = []
        seen_rgb = set()

        for idx in active:
            rgb = (rgb_flat[idx * 3], rgb_flat[idx * 3 + 1], rgb_flat[idx * 3 + 2])
            if rgb in seen_rgb:
                continue
            seen_rgb.add(rgb)
            codes.append(idx)
            colors.append(rgb)

        palettes[mode] = (codes, colors)
    return palettes


_SPECTRA_CACHE: dict[str, tuple[list[int], list[tuple[int, int, int]]]] | None = None


def get_palette(mode: Mode) -> tuple[list[int], list[tuple[int, int, int]]]:
    global _SPECTRA_CACHE
    if mode in ("qual", "fast"):
        if _SPECTRA_CACHE is None:
            _SPECTRA_CACHE = _load_spectra_palettes()
        return _SPECTRA_CACHE[mode]
    if mode == "6color":
        return NATIVE_6_CODES, NATIVE_6_RGB
    if mode == "mono":
        return [0, 1], MONO_RGB
    raise ValueError(f"Unsupported mode: {mode}")


def _build_pil_palette_image(colors: list[tuple[int, int, int]]) -> Image.Image:
    pal_img = Image.new("P", (1, 1))
    flat: list[int] = []
    for r, g, b in colors:
        flat.extend([r, g, b])
    last = colors[-1]
    while len(flat) < 768:
        flat.extend(last)
    pal_img.putpalette(flat)
    return pal_img


def resolve_orientation(img: Image.Image, orientation: str = "auto", rotate: str = "auto") -> str:
    """
    Resolve target display orientation:
      - 'landscape'     : 720x480 upright
      - 'portrait'      : 480x720 upright (rotated 90 CCW for 720x480 hardware)
      - 'landscape_180' : 720x480 upright (rotated 180 for hardware)
      - 'portrait_180'  : 480x720 upright (rotated 90 CW for hardware)
    """
    # Legacy CLI compatibility if rotate was explicitly passed as 90/180/270
    if orientation == "auto" and rotate in ("90", "180", "270"):
        return {"90": "portrait", "180": "landscape_180", "270": "portrait_180"}[rotate]

    if orientation in ("landscape", "portrait", "landscape_180", "portrait_180"):
        return orientation
    # Auto: match the natural aspect ratio of the photo so previews are ALWAYS right-side up!
    return "portrait" if img.height > img.width else "landscape"


def _caption_height(text: str) -> int:
    bbox = load_cjk_font(size=22, bold=True).getbbox(text.strip())
    return max(44, bbox[3] - bbox[1] + 20)


def _apply_caption_overlay(
    canvas: Image.Image,
    caption: str,
    caption_pos: str = "bottom",
    caption_theme: str = "dark",
) -> Image.Image:
    text = caption.strip()
    if not text:
        return canvas

    out = canvas.copy()
    draw = ImageDraw.Draw(out)
    w, h = out.size
    font = load_cjk_font(size=22, bold=True)

    themes = {
        "dark": ((25, 22, 32), (255, 255, 255)),
        "light": ((255, 255, 255), (25, 22, 32)),
        "red": ((196, 46, 33), (255, 255, 255)),
        "yellow": ((240, 211, 7), (25, 22, 32)),
        "blue": ((25, 69, 170), (255, 255, 255)),
    }
    bg_rgb, fg_rgb = themes.get(caption_theme, themes["dark"])

    bbox = draw.textbbox((0, 0), text, font=font)
    tw = bbox[2] - bbox[0]
    th = bbox[3] - bbox[1]
    bar_h = _caption_height(text)
    y0 = 0 if caption_pos == "top" else h - bar_h

    draw.rectangle([0, y0, w - 1, y0 + bar_h - 1], fill=bg_rgb)
    tx = max(14, (w - tw) // 2)
    ty = y0 + (bar_h - th) // 2 - bbox[1]
    draw.text((tx, ty), text, fill=fg_rgb, font=font)
    return out


def prepare_upright_canvas(
    img: Image.Image,
    orientation: str = "auto",
    rotate: str = "auto",
    image_turn: int = 0,
    fit: FitMode = "cover",
    zoom: float = 1.0,
    pan_x: float = 0.0,
    pan_y: float = 0.0,
    bg_color: str = "white",
    brightness: float = 1.0,
    contrast: float = 1.0,
    saturation: float = 1.0,
    sharpness: float = 1.0,
    caption: str = "",
    caption_pos: str = "bottom",
    caption_theme: str = "dark",
) -> tuple[Image.Image, str]:
    """
    Prepare an upright RGB image matching the physical display orientation:
      - (720, 480) for landscape / landscape_180
      - (480, 720) for portrait / portrait_180
    Returns (upright_rgb_image, resolved_orientation).
    """
    img = ImageOps.exif_transpose(img).convert("RGB")
    if image_turn % 360:
        img = img.rotate(-(image_turn % 360), expand=True)
    elif rotate in ("0", "90", "180", "270") and orientation != "auto":
        deg = int(rotate) % 360
        if deg:
            img = img.rotate(-deg, expand=True)

    resolved = resolve_orientation(img, orientation=orientation, rotate=rotate)
    target_w, target_h = (
        (EPD_HEIGHT, EPD_WIDTH) if resolved.startswith("portrait") else (EPD_WIDTH, EPD_HEIGHT)
    )

    bg_rgb = NAMED_BG_COLORS.get(bg_color, (255, 255, 255))
    zoom = max(0.4, min(4.0, float(zoom)))
    pan_x = max(-1.0, min(1.0, float(pan_x)))
    pan_y = max(-1.0, min(1.0, float(pan_y)))

    full_h = target_h
    reserved = _caption_height(caption) if fit == "contain" and caption.strip() else 0
    target_h -= reserved
    if fit == "stretch":
        scaled_w = max(1, int(round(target_w * zoom)))
        scaled_h = max(1, int(round(target_h * zoom)))
    elif fit == "contain":
        scale = min(target_w / img.width, target_h / img.height) * zoom
        scaled_w = max(1, int(round(img.width * scale)))
        scaled_h = max(1, int(round(img.height * scale)))
    else:  # cover
        scale = max(target_w / img.width, target_h / img.height) * zoom
        scaled_w = max(1, int(round(img.width * scale)))
        scaled_h = max(1, int(round(img.height * scale)))

    resized = img.resize((scaled_w, scaled_h), resample=Image.Resampling.LANCZOS)
    canvas = Image.new("RGB", (target_w, full_h), bg_rgb)

    # Panning shifts within excess margin (when image > canvas) or moves inside canvas (when image < canvas)
    dx_range = (scaled_w - target_w) / 2.0
    dy_range = (scaled_h - target_h) / 2.0
    center_x = (target_w - scaled_w) / 2.0 - pan_x * dx_range
    center_y = (target_h - scaled_h) / 2.0 - pan_y * dy_range

    if caption_pos == "top":
        center_y += reserved
    canvas.paste(resized, (int(round(center_x)), int(round(center_y))))

    # Tone & sharpness enhancements
    if abs(brightness - 1.0) > 1e-3:
        canvas = ImageEnhance.Brightness(canvas).enhance(brightness)
    if abs(contrast - 1.0) > 1e-3:
        canvas = ImageEnhance.Contrast(canvas).enhance(contrast)
    if abs(saturation - 1.0) > 1e-3:
        canvas = ImageEnhance.Color(canvas).enhance(saturation)
    if abs(sharpness - 1.0) > 1e-3:
        canvas = ImageEnhance.Sharpness(canvas).enhance(sharpness)

    if caption:
        canvas = _apply_caption_overlay(canvas, caption, caption_pos=caption_pos, caption_theme=caption_theme)

    return canvas, resolved


def quantize_upright(
    upright: Image.Image,
    mode: Mode = "qual",
    dither: DitherMode = "floyd",
) -> tuple[np.ndarray, Image.Image]:
    """Quantize an upright RGB canvas to palette indices and return (pal_idx_2d, upright_preview_rgb)."""
    codes, colors = get_palette(mode)
    pal_img = _build_pil_palette_image(colors)
    w, h = upright.size

    if dither == "text":
        # Include the darkest channel so thin blue and orange strokes survive resizing.
        rgb = np.asarray(upright, dtype=np.uint16)
        ink = (rgb.sum(axis=2) + 3 * rgb.min(axis=2)) < 6 * 165
        levels = np.sum(colors, axis=1)
        pal_idx = np.where(ink, levels.argmin(), levels.argmax()).astype(np.uint8)
        return pal_idx, Image.fromarray(np.asarray(colors, dtype=np.uint8)[pal_idx])
    if dither in ("bayer", "halftone"):
        mat = _BAYER_4X4 if dither == "bayer" else _HALFTONE_8X8
        mh, mw = mat.shape
        arr = np.asarray(upright, dtype=np.float32)
        reps_y = (h + mh - 1) // mh
        reps_x = (w + mw - 1) // mw
        tiled = np.tile(mat, (reps_y, reps_x))[:h, :w, None]
        spread = 34.0 if mode in ("qual", "fast") else 60.0
        arr = np.clip(arr + tiled * spread, 0, 255).astype(np.uint8)
        quantized = Image.fromarray(arr, mode="RGB").quantize(palette=pal_img, dither=Image.Dither.NONE)
    elif dither == "floyd":
        quantized = upright.quantize(palette=pal_img, dither=Image.Dither.FLOYDSTEINBERG)
    elif dither == "none":
        quantized = upright.quantize(palette=pal_img, dither=Image.Dither.NONE)
    else:
        raise ValueError(f"Unknown dither mode: {dither}")

    pal_idx = np.clip(np.asarray(quantized, dtype=np.uint8), 0, len(codes) - 1)
    preview = quantized.convert("RGB")
    return pal_idx, preview


def encode_hardware_payload(pal_idx: np.ndarray, mode: Mode, resolved_orientation: str) -> bytes:
    """Rotate upright palette index buffer into native 720x480 hardware scanlines and pack bytes."""
    if resolved_orientation == "portrait":
        # Upright 480x720 -> 90 CW for physical HINK-T037A05 panel mounting
        hw_pal = np.rot90(pal_idx, k=3)
    elif resolved_orientation == "portrait_180":
        # Upright 480x720 -> 90 CCW
        hw_pal = np.rot90(pal_idx, k=1)
    elif resolved_orientation == "landscape_180":
        hw_pal = pal_idx
    else:
        # Upright 720x480 -> 180 for physical HINK-T037A05 panel mounting
        hw_pal = np.rot90(pal_idx, k=2)

    if hw_pal.shape != (EPD_HEIGHT, EPD_WIDTH):
        raise ValueError(f"Unexpected hardware buffer shape {hw_pal.shape}, expected {(EPD_HEIGHT, EPD_WIDTH)}")

    codes, _ = get_palette(mode)
    if mode in ("qual", "fast"):
        lut = np.array(codes, dtype=np.uint8)
        return lut[hw_pal].tobytes()
    if mode == "6color":
        lut = np.array(codes, dtype=np.uint8)
        nibbles = lut[hw_pal]
        packed = (nibbles[:, 0::2] << 4) | nibbles[:, 1::2]
        return packed.tobytes()
    if mode == "mono":
        bits = (hw_pal == 1).astype(np.uint8)
        packed = np.packbits(bits, axis=1, bitorder="big")
        return packed.tobytes()
    raise ValueError(f"Unsupported mode: {mode}")


def convert_image_full(
    img: Image.Image,
    mode: Mode = "qual",
    fit: FitMode = "cover",
    rotate: str = "auto",
    orientation: str = "auto",
    image_turn: int = 0,
    dither: DitherMode = "floyd",
    zoom: float = 1.0,
    pan_x: float = 0.0,
    pan_y: float = 0.0,
    bg_color: str = "white",
    brightness: float = 1.0,
    contrast: float = 1.0,
    saturation: float = 1.0,
    sharpness: float = 1.0,
    caption: str = "",
    caption_pos: str = "bottom",
    caption_theme: str = "dark",
) -> dict:
    """
    Full Studio pipeline returning:
      - payload: bytes (exact 720x480 hardware buffer)
      - preview: PIL.Image (upright dithered preview)
      - original: PIL.Image (upright undithered crop for Before/After comparison)
      - orientation: str ('landscape' | 'portrait' | ...)
      - width, height: int (upright dimensions)
    """
    upright, resolved = prepare_upright_canvas(
        img,
        orientation=orientation,
        rotate=rotate,
        image_turn=image_turn,
        fit=fit,
        zoom=zoom,
        pan_x=pan_x,
        pan_y=pan_y,
        bg_color=bg_color,
        brightness=brightness,
        contrast=contrast,
        saturation=saturation,
        sharpness=sharpness,
        caption=caption,
        caption_pos=caption_pos,
        caption_theme=caption_theme,
    )
    pal_idx, preview = quantize_upright(upright, mode=mode, dither=dither)
    payload = encode_hardware_payload(pal_idx, mode=mode, resolved_orientation=resolved)
    return {
        "payload": payload,
        "preview": preview,
        "original": upright,
        "orientation": resolved,
        "width": preview.width,
        "height": preview.height,
    }


def convert_image(
    img: Image.Image,
    mode: Mode = "qual",
    fit: FitMode = "cover",
    rotate: str = "auto",
    dither: DitherMode = "floyd",
    brightness: float = 1.0,
    contrast: float = 1.0,
    saturation: float = 1.0,
) -> tuple[bytes, Image.Image]:
    """Backward-compatible wrapper used by cli.py."""
    res = convert_image_full(
        img,
        mode=mode,
        fit=fit,
        rotate=rotate,
        dither=dither,
        brightness=brightness,
        contrast=contrast,
        saturation=saturation,
    )
    return res["payload"], res["preview"]
