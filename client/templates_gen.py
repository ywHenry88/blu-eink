"""
Built-in crisp E-ink Card, Memo, & Live Calendar/Countdown composer for 3.7" Blu-Eink.

Uses pure native E-ink palette colors so text, borders, and accents render razor-sharp
without dithering speckle, supporting both Chinese (Traditional/Simplified) and English.
"""

from __future__ import annotations

import calendar
import datetime as dt
from PIL import Image, ImageDraw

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


def render_badge_card(
    title: str = "Henry Chan",
    subtitle: str = "Product & Engineering",
    org: str = "BLU-EINK STUDIO",
    footer: str = "Please leave a message or tap to connect",
    accent: str = "red",
    orientation: str = "landscape",
) -> Image.Image:
    w, h = _canvas_size(orientation)
    img = Image.new("RGB", (w, h), WHITE)
    draw = ImageDraw.Draw(img)
    accent_bg, accent_fg = ACCENT_MAP.get(accent, ACCENT_MAP["red"])

    is_portrait = h > w
    header_h = 128 if is_portrait else 96
    draw.rectangle([0, 0, w, header_h], fill=accent_bg)

    # Outer border
    draw.rectangle([0, 0, w - 1, h - 1], outline=BLACK, width=3)

    org_font = load_cjk_font(26 if is_portrait else 24, bold=True)
    if org.strip():
        bbox = draw.textbbox((0, 0), org.strip(), font=org_font)
        oy = (header_h - (bbox[3] - bbox[1])) // 2 - bbox[1]
        draw.text((32, oy), org.strip(), fill=accent_fg, font=org_font)

    # Decorative corner pill in header
    draw.rounded_rectangle([w - 76, header_h // 2 - 8, w - 32, header_h // 2 + 8], radius=8, fill=accent_fg)

    # Main Title (auto-scale font size)
    pad_x = 36
    max_tw = w - pad_x * 2
    title_size = 64 if not is_portrait else 56
    title_font = load_cjk_font(title_size, bold=True)
    while title_size > 32:
        title_font = load_cjk_font(title_size, bold=True)
        lines = _wrap_text(draw, title or "Name / Title", title_font, max_tw)
        if len(lines) <= 2:
            break
        title_size -= 6

    title_lines = _wrap_text(draw, title or "Name / Title", title_font, max_tw)[:3]
    sub_font = load_cjk_font(28 if not is_portrait else 26, bold=False)
    sub_lines = _wrap_text(draw, subtitle, sub_font, max_tw)[:3] if subtitle.strip() else []

    y = header_h + (68 if is_portrait else 44)
    for line in title_lines:
        draw.text((pad_x, y), line, fill=BLACK, font=title_font)
        y += int(title_size * 1.28)

    if sub_lines:
        y += 12
        draw.rectangle([pad_x, y, pad_x + 64, y + 5], fill=accent_bg)
        y += 22
        for line in sub_lines:
            draw.text((pad_x, y), line, fill=BLACK, font=sub_font)
            y += 38

    if footer.strip():
        foot_font = load_cjk_font(20, bold=False)
        draw.line([pad_x, h - 64, w - pad_x, h - 64], fill=BLACK, width=2)
        draw.text((pad_x, h - 48), footer.strip(), fill=BLACK, font=foot_font)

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
    if today is None:
        today = dt.date.today()

    w, h = _canvas_size(orientation)
    img = Image.new("RGB", (w, h), WHITE)
    draw = ImageDraw.Draw(img)
    accent_bg, accent_fg = ACCENT_MAP.get(accent, ACCENT_MAP["red"])
    is_portrait = h > w

    # Parse optional countdown date
    countdown_text = ""
    if event_date.strip():
        try:
            target = dt.date.fromisoformat(event_date.strip())
            delta = (target - today).days
            label = event_title.strip() or "Event"
            if delta > 0:
                countdown_text = f"{label}: {delta} day{'s' if delta != 1 else ''} left ({target.isoformat()})"
            elif delta == 0:
                countdown_text = f"{label}: TODAY!"
            else:
                countdown_text = f"{label}: {abs(delta)} day{'s' if abs(delta) != 1 else ''} ago"
        except ValueError:
            countdown_text = event_title.strip()
    elif event_title.strip():
        countdown_text = event_title.strip()

    # Header banner
    header_h = 112 if is_portrait else 86
    draw.rectangle([0, 0, w, header_h], fill=accent_bg)
    draw.rectangle([0, 0, w - 1, h - 1], outline=BLACK, width=3)

    month_label = today.strftime("%B %Y")
    weekday_label = today.strftime("%A")
    day_num = str(today.day)

    m_font = load_cjk_font(32 if is_portrait else 28, bold=True)
    w_font = load_cjk_font(20, bold=False)
    big_day_font = load_cjk_font(62 if is_portrait else 50, bold=True)

    draw.text((28, 18 if is_portrait else 14), month_label, fill=accent_fg, font=m_font)
    draw.text((28, 64 if is_portrait else 50), weekday_label, fill=accent_fg, font=w_font)

    dbb = draw.textbbox((0, 0), day_num, font=big_day_font)
    dw = dbb[2] - dbb[0]
    draw.text((w - dw - 28, (header_h - (dbb[3] - dbb[1])) // 2 - dbb[1]), day_num, fill=accent_fg, font=big_day_font)

    # Calendar Grid
    cal = calendar.Calendar(firstweekday=6)  # Sunday first
    weeks = cal.monthdayscalendar(today.year, today.month)
    weekdays = ["SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"]

    pad_x = 22
    grid_top = header_h + (22 if is_portrait else 14)
    footer_h = 74 if countdown_text else 18
    grid_bottom = h - footer_h
    col_w = (w - pad_x * 2) / 7.0

    wd_font = load_cjk_font(17, bold=True)
    for col, wd in enumerate(weekdays):
        cx = pad_x + col * col_w + col_w / 2
        wb = draw.textbbox((0, 0), wd, font=wd_font)
        ww = wb[2] - wb[0]
        color = RED if col in (0, 6) else BLACK
        draw.text((cx - ww / 2, grid_top), wd, fill=color, font=wd_font)

    rows_top = grid_top + 32
    row_h = (grid_bottom - rows_top) / max(len(weeks), 5)
    num_font = load_cjk_font(24 if is_portrait else 22, bold=True)

    for r_idx, week in enumerate(weeks):
        for c_idx, d in enumerate(week):
            if d == 0:
                continue
            cx = pad_x + c_idx * col_w + col_w / 2
            cy = rows_top + r_idx * row_h + row_h / 2
            s = str(d)
            nb = draw.textbbox((0, 0), s, font=num_font)
            nw = nb[2] - nb[0]
            nh = nb[3] - nb[1]

            if d == today.day:
                rad = min(col_w, row_h) * 0.40
                draw.ellipse([cx - rad, cy - rad, cx + rad, cy + rad], fill=accent_bg)
                fg = accent_fg
            else:
                fg = RED if c_idx in (0, 6) else BLACK

            draw.text((cx - nw / 2, cy - nh / 2 - nb[1]), s, fill=fg, font=num_font)

    # Countdown / Event Footer
    if countdown_text:
        fy = h - footer_h + 6
        draw.rectangle([20, fy, w - 20, h - 16], fill=YELLOW, outline=BLACK, width=2)
        c_font = load_cjk_font(21, bold=True)
        cb = draw.textbbox((0, 0), countdown_text, font=c_font)
        cw = cb[2] - cb[0]
        ch = cb[3] - cb[1]
        tx = max(30, (w - cw) // 2)
        ty = fy + ((h - 16 - fy) - ch) // 2 - cb[1]
        draw.text((tx, ty), countdown_text, fill=BLACK, font=c_font)

    return img


def render_template_card(kind: str, params: dict) -> Image.Image:
    orientation = params.get("orientation", "portrait")
    if orientation == "auto":
        orientation = "portrait" if kind in ("memo", "calendar") else "landscape"

    accent = params.get("accent", "red")
    if kind == "badge":
        return render_badge_card(
            title=params.get("title", "Henry Chan"),
            subtitle=params.get("subtitle", "Product & Engineering"),
            org=params.get("org", "BLU-EINK STUDIO"),
            footer=params.get("footer", ""),
            accent=accent,
            orientation=orientation,
        )
    if kind == "memo":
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
