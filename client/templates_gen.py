"""
Built-in crisp E-ink Card, Memo, & Live Calendar/Countdown composer for 3.7" Blu-Eink.

Uses pure native E-ink palette colors so text, borders, and accents render razor-sharp
without dithering speckle, supporting both Chinese (Traditional/Simplified) and English.
"""

from __future__ import annotations

import base64
import io
import hk_calendar
import datetime as dt
from PIL import Image, ImageDraw, ImageOps

from dither import EPD_HEIGHT, EPD_WIDTH, NAMED_BG_COLORS, load_cjk_font

BLACK = NAMED_BG_COLORS["black"]
WHITE = NAMED_BG_COLORS["white"]
RED = NAMED_BG_COLORS["red"]
YELLOW = NAMED_BG_COLORS["yellow"]
BLUE = NAMED_BG_COLORS["blue"]
GREEN = NAMED_BG_COLORS["green"]

ACCENT_MAP: dict[str, tuple[tuple[int, int, int], tuple[int, int, int]]] = {
    "red": (RED, WHITE),
    "blue": (BLUE, WHITE),
    "green": (GREEN, WHITE),
    "yellow": (YELLOW, BLACK),
    "black": (BLACK, WHITE),
}


def _canvas_size(orientation: str) -> tuple[int, int]:
    return (EPD_HEIGHT, EPD_WIDTH) if orientation.startswith("portrait") else (EPD_WIDTH, EPD_HEIGHT)


def _wrap_text(draw: ImageDraw.ImageDraw, text: str, font, max_width: int) -> list[str]:
    lines: list[str] = []
    for raw_line in text.splitlines() or [""]:
        raw_line = raw_line.strip()
        if not raw_line:
            lines.append("")
            continue
        cur = ""
        for ch in raw_line:
            test = cur + ch
            bbox = draw.textbbox((0, 0), test, font=font)
            if (bbox[2] - bbox[0]) <= max_width or not cur:
                cur = test
            else:
                lines.append(cur)
                cur = ch
        if cur:
            lines.append(cur)
    return lines


def _fit_font(draw: ImageDraw.ImageDraw, text: str, max_w: int, start_size: int, min_size: int, bold: bool = True):
    size = start_size
    font = load_cjk_font(size, bold=bold)
    while size > min_size:
        font = load_cjk_font(size, bold=bold)
        bbox = draw.textbbox((0, 0), text, font=font)
        if (bbox[2] - bbox[0]) <= max_w:
            break
        size -= 2
    return font, size


def _draw_visco_mark(draw: ImageDraw.ImageDraw, x: int, y: int, scale: float, fg: tuple[int, int, int]) -> None:
    def poly(pts, fill):
        draw.polygon([(x + int(round(px * scale)), y + int(round(py * scale))) for px, py in pts], fill=fill)

    poly([(0, 0), (11, 0), (40, 55), (60, 17), (71, 17), (40, 74)], fg)
    poly([(17, 0), (27, 0), (40, 25), (53, 0), (63, 0), (40, 43)], fg)
    poly([(64, 12), (73, 12), (81, 0), (72, 0)], YELLOW)


def _load_badge_photo(photo: Image.Image | str | None) -> Image.Image | None:
    if photo is None:
        return None
    if isinstance(photo, Image.Image):
        return photo.convert("RGB")
    if isinstance(photo, str) and photo.strip():
        raw = photo.strip()
        if raw.startswith("data:") and "," in raw:
            raw = raw.split(",", 1)[1]
            return Image.open(io.BytesIO(base64.b64decode(raw))).convert("RGB")
        return Image.open(raw).convert("RGB")
    return None


def _draw_badge_photo_frame(
    img: Image.Image,
    draw: ImageDraw.ImageDraw,
    fx: int,
    fy: int,
    frame_size: int,
    frame_r: int,
    accent_bg: tuple[int, int, int],
    photo_img: Image.Image | None,
) -> None:
    bw = 6
    right_top_color = RED if accent_bg == BLACK else accent_bg
    layer = Image.new("RGBA", (frame_size, frame_size), (0, 0, 0, 0))
    ldraw = ImageDraw.Draw(layer)
    # Build full rounded border in 3 quadrant masks
    half = frame_size // 2
    for color, box in (
        (BLACK, (0, 0, half, frame_size)),
        (right_top_color, (half, 0, frame_size, half)),
        (YELLOW, (half, half, frame_size, frame_size)),
    ):
        seg = Image.new("RGBA", (frame_size, frame_size), (0, 0, 0, 0))
        ImageDraw.Draw(seg).rounded_rectangle(
            [0, 0, frame_size - 1, frame_size - 1], radius=frame_r, outline=color + (255,), width=bw
        )
        crop = seg.crop(box)
        layer.paste(crop, box[:2], crop)
    img.paste(layer, (fx, fy), layer)

    inset = 12
    px, py, ps, pr = fx + inset, fy + inset, frame_size - inset * 2, max(8, frame_r - 10)
    mask = Image.new("L", (ps, ps), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, ps - 1, ps - 1], radius=pr, fill=255)
    if photo_img is not None:
        centering = (0.5, 0.25) if photo_img.height > photo_img.width else (0.5, 0.5)
        fitted = ImageOps.fit(photo_img, (ps, ps), method=Image.Resampling.LANCZOS, centering=centering)
        img.paste(fitted, (px, py), mask)
    else:
        placeholder = Image.new("RGB", (ps, ps), WHITE)
        pdraw = ImageDraw.Draw(placeholder)
        cx = ps // 2
        hr = int(ps * 0.17)
        hy = int(ps * 0.37)
        pdraw.ellipse([cx - hr, hy - hr, cx + hr, hy + hr], fill=BLACK)
        sr = int(ps * 0.36)
        sy = int(ps * 0.96)
        pdraw.pieslice([cx - sr, sy - sr, cx + sr, sy + sr], start=180, end=360, fill=BLACK)
        img.paste(placeholder, (px, py), mask)


def render_badge_card(
    title: str = "Henry Chan",
    subtitle: str = "SYSTEM ANALYST",
    org: str = "Visco Technology",
    footer: str = "www.visco.hk",
    dept: str = "IT & INFRASTRUCTURE DIVISION",
    footer_right: str = "SECURITY ACCESS ID",
    photo: Image.Image | str | None = None,
    accent: str = "red",
    orientation: str = "portrait",
) -> Image.Image:
    w, h = _canvas_size(orientation)
    img = Image.new("RGB", (w, h), WHITE)
    draw = ImageDraw.Draw(img)
    accent_bg, accent_fg = ACCENT_MAP.get(accent, ACCENT_MAP["red"])
    is_portrait = h > w

    hh = 132 if is_portrait else 88
    stripe_h = 11 if is_portrait else 8
    y_step_h = 14 if is_portrait else 10
    split_x = int(round(w * 0.69))

    # Header band
    draw.rectangle([0, 0, w, hh], fill=accent_bg)
    # Yellow stepped stripe at bottom-right of header
    draw.polygon([(split_x + 10, hh - y_step_h), (w, hh - y_step_h), (w, hh), (split_x, hh)], fill=YELLOW)
    # Blue stepped bar below-left of header
    draw.polygon([(0, hh), (split_x, hh), (split_x - 8, hh + stripe_h), (0, hh + stripe_h)],
                 fill=RED if accent_bg == BLUE else BLUE)

    # V logo + original-font company name
    mark_scale = 0.92 if is_portrait else 0.66
    mark_x = 26 if is_portrait else 22
    mark_y = int(round(((hh - y_step_h) - 74 * mark_scale) / 2)) + (4 if is_portrait else 2)
    _draw_visco_mark(draw, mark_x, mark_y, mark_scale, accent_fg)

    org_text = org.strip().upper()
    if org_text:
        text_x = mark_x + int(round(81 * mark_scale)) + (18 if is_portrait else 16)
        max_org_w = w - text_x - 18
        words = org_text.split()
        if len(words) >= 2:
            mid = 1 if len(words) == 2 else (len(words) + 1) // 2
            lines = [" ".join(words[:mid]), " ".join(words[mid:])]
        else:
            lines = [org_text]
        org_size = (28 if len(lines) == 2 else 30) if is_portrait else (21 if len(lines) == 2 else 24)
        while org_size > 14:
            org_font = load_cjk_font(org_size, bold=True)
            if all((draw.textbbox((0, 0), ln, font=org_font)[2] - draw.textbbox((0, 0), ln, font=org_font)[0]) <= max_org_w for ln in lines):
                break
            org_size -= 1
        org_font = load_cjk_font(org_size, bold=True)
        if len(lines) == 2:
            lh = int(org_size * 1.28)
            start_y = mark_y + int(round((74 * mark_scale - lh * 2) / 2))
            for i, line in enumerate(lines):
                draw.text((text_x, start_y + i * lh), line, fill=accent_fg, font=org_font)
        else:
            bbox = draw.textbbox((0, 0), lines[0], font=org_font)
            oy = mark_y + int(round((74 * mark_scale - (bbox[3] - bbox[1])) / 2)) - bbox[1]
            draw.text((text_x, oy), lines[0], fill=accent_fg, font=org_font)

    photo_img = _load_badge_photo(photo)
    name_text = title.strip()
    role_text = subtitle.strip()
    dept_text = dept.strip()
    foot_left = footer.strip()
    foot_right = footer_right.strip()

    if is_portrait:
        frame_size = 264
        fx = (w - frame_size) // 2
        fy = 174
        _draw_badge_photo_frame(img, draw, fx, fy, frame_size, 28, accent_bg, photo_img)

        if name_text:
            nf, _ = _fit_font(draw, name_text, w - 48, 48, 28, bold=True)
            nb = draw.textbbox((0, 0), name_text, font=nf)
            draw.text(((w - (nb[2] - nb[0])) // 2 - nb[0], 464 - nb[1]), name_text, fill=BLACK, font=nf)

        if role_text:
            rf, _ = _fit_font(draw, role_text, w - 120, 21, 14, bold=True)
            rb = draw.textbbox((0, 0), role_text, font=rf)
            tw = rb[2] - rb[0]
            pill_h = 42
            pill_w = min(w - 56, max(176, tw + 66))
            pill_x = (w - pill_w) // 2
            pill_y = 524
            draw.rounded_rectangle([pill_x, pill_y, pill_x + pill_w, pill_y + pill_h], radius=pill_h // 2, fill=BLUE)
            dcx, dcy, dr = pill_x + 24, pill_y + pill_h // 2, 6
            draw.ellipse([dcx - dr, dcy - dr, dcx + dr, dcy + dr], fill=RED)
            tx = pill_x + 36 + (pill_w - 52 - tw) // 2 - rb[0]
            ty = pill_y + (pill_h - (rb[3] - rb[1])) // 2 - rb[1]
            draw.text((tx, ty), role_text, fill=WHITE, font=rf)

        if dept_text:
            df, _ = _fit_font(draw, dept_text, w - 44, 18, 12, bold=True)
            db = draw.textbbox((0, 0), dept_text, font=df)
            dy = 584 if role_text else 540
            draw.text(((w - (db[2] - db[0])) // 2 - db[0], dy - db[1]), dept_text, fill=BLACK, font=df)
    else:
        frame_size = 244
        fx, fy = 36, 122
        _draw_badge_photo_frame(img, draw, fx, fy, frame_size, 26, accent_bg, photo_img)
        rx = fx + frame_size + 32
        max_rw = w - rx - 28

        if name_text:
            nf, _ = _fit_font(draw, name_text, max_rw, 46, 28, bold=True)
            nb = draw.textbbox((0, 0), name_text, font=nf)
            draw.text((rx - nb[0], 178 - nb[1]), name_text, fill=BLACK, font=nf)

        if role_text:
            rf, _ = _fit_font(draw, role_text, max_rw - 60, 20, 14, bold=True)
            rb = draw.textbbox((0, 0), role_text, font=rf)
            tw = rb[2] - rb[0]
            pill_h = 40
            pill_w = min(max_rw, max(168, tw + 62))
            pill_y = 238
            draw.rounded_rectangle([rx, pill_y, rx + pill_w, pill_y + pill_h], radius=pill_h // 2, fill=BLUE)
            dcx, dcy, dr = rx + 22, pill_y + pill_h // 2, 6
            draw.ellipse([dcx - dr, dcy - dr, dcx + dr, dcy + dr], fill=RED)
            ty = pill_y + (pill_h - (rb[3] - rb[1])) // 2 - rb[1]
            draw.text((rx + 38 - rb[0], ty), role_text, fill=WHITE, font=rf)

        if dept_text:
            df, _ = _fit_font(draw, dept_text, max_rw, 18, 12, bold=True)
            db = draw.textbbox((0, 0), dept_text, font=df)
            draw.text((rx - db[0], (298 if role_text else 252) - db[1]), dept_text, fill=BLACK, font=df)

    # Stepped dark footer + 4-color bottom edge strip
    bar_h = 10
    foot_bot = h - bar_h
    tab_top = foot_bot - (62 if is_portrait else 56)
    right_top = foot_bot - (34 if is_portrait else 32)
    tab_end = 168 if is_portrait else 238
    bevel = 24

    draw.polygon(
        [(0, tab_top), (tab_end, tab_top), (tab_end + bevel, right_top), (w, right_top), (w, foot_bot), (0, foot_bot)],
        fill=BLACK,
    )

    if foot_left:
        fl_font, _ = _fit_font(draw, foot_left, tab_end - 12 if foot_right else w - 48, 20 if is_portrait else 19, 13, bold=True)
        fb = draw.textbbox((0, 0), foot_left, font=fl_font)
        fy_l = foot_bot - (36 if is_portrait else 32) - fb[1]
        draw.text(((22 if is_portrait else 26) - fb[0], fy_l), foot_left, fill=WHITE, font=fl_font)

    if foot_right:
        fr_font, _ = _fit_font(draw, foot_right, w - tab_end - bevel - 28, 13, 10, bold=True)
        fb = draw.textbbox((0, 0), foot_right, font=fr_font)
        fw = fb[2] - fb[0]
        draw.text((w - (20 if is_portrait else 26) - fw - fb[0], foot_bot - 22 - fb[1]), foot_right, fill=WHITE, font=fr_font)

    seg_w = w // 4
    for i, color in enumerate((RED, YELLOW, GREEN, BLUE)):
        x0 = i * seg_w
        x1 = w if i == 3 else (i + 1) * seg_w
        draw.rectangle([x0, foot_bot, x1, h], fill=color)

    return img


def render_memo_card(
    heading: str = "Today's Memo",
    body: str = "• Review project milestones\n• Prepare E-ink display assets\n• Ship v2 release",
    accent: str = "yellow",
    orientation: str = "portrait",
    date_str: str | None = None,
) -> Image.Image:
    w, h = _canvas_size(orientation)
    img = Image.new("RGB", (w, h), WHITE)
    draw = ImageDraw.Draw(img)
    accent_bg, accent_fg = ACCENT_MAP.get(accent, ACCENT_MAP["yellow"])

    if date_str is None:
        date_str = dt.date.today().strftime("%Y-%m-%d")

    header_h = 84
    draw.rectangle([0, 0, w, header_h], fill=accent_bg)
    draw.line([0, header_h, w, header_h], fill=BLACK, width=3)
    draw.rectangle([0, 0, w - 1, h - 1], outline=BLACK, width=3)

    h_font = load_cjk_font(30, bold=True)
    d_font = load_cjk_font(20, bold=True)
    draw.text((28, 22), heading or "Memo", fill=accent_fg, font=h_font)

    db = draw.textbbox((0, 0), date_str, font=d_font)
    dw = db[2] - db[0]
    draw.text((w - dw - 28, 30), date_str, fill=accent_fg, font=d_font)

    body_font = load_cjk_font(26, bold=False)
    pad_x = 32
    lines = _wrap_text(draw, body, body_font, w - pad_x * 2)

    y = header_h + 28
    line_h = 44
    for line in lines:
        if y + line_h > h - 24:
            break
        if line:
            draw.text((pad_x, y), line, fill=BLACK, font=body_font)
        y += line_h if line else 22

    return img


def render_calendar_card(
    event_title: str = "",
    event_date: str = "",
    accent: str = "red",
    orientation: str = "portrait",
    today: dt.date | None = None,
) -> Image.Image:
    return hk_calendar.render(today or hk_calendar.hk_now().date(), _canvas_size(orientation),
                              accent, event_title.strip(), event_date.strip())


def render_template_card(kind: str, params: dict) -> Image.Image:
    orientation = params.get("orientation", "portrait")
    if orientation == "auto":
        orientation = "portrait" if kind in ("memo", "todo", "calendar") else "landscape"

    accent = params.get("accent", "red")
    if kind == "badge":
        return render_badge_card(
            title=params.get("title", ""),
            subtitle=params.get("subtitle", ""),
            org=params.get("org", "Visco Technology"),
            footer=params.get("footer", ""),
            dept=params.get("dept", ""),
            footer_right=params.get("footer_right", ""),
            photo=params.get("photo"),
            accent=accent,
            orientation=orientation,
        )
    if kind in ("memo", "todo"):
        return render_memo_card(
            heading=params.get("title", "Today's Memo"),
            body=params.get("body", ""),
            accent=accent,
            orientation=orientation,
        )
    if kind == "calendar":
        return render_calendar_card(
            event_title=params.get("event_title", ""),
            event_date=params.get("event_date", ""),
            accent=accent,
            orientation=orientation,
        )
    raise ValueError(f"Unknown template kind: {kind}")
