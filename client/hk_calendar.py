"""Hong Kong calendar shared with the offline browser editor."""
import datetime as dt
import json
import time
from functools import lru_cache
from pathlib import Path

import quickjs
import requests
from PIL import Image, ImageDraw
from dither import load_cjk_font

WEB = Path(__file__).resolve().parents[1] / "docs"
FEED = "https://www.1823.gov.hk/common/ical/tc.json"
HK = dt.timezone(dt.timedelta(hours=8), "HKT")
_feed = json.loads((WEB / "holidays.json").read_text(encoding="utf-8-sig"))
_refresh_at = 0


def hk_now():
    return dt.datetime.now(HK)


def holiday_feed():
    global _feed, _refresh_at
    if time.monotonic() >= _refresh_at:
        _refresh_at = time.monotonic() + 3600
        try:
            response = requests.get(FEED, timeout=3)
            response.raise_for_status()
            data = json.loads(response.content.decode("utf-8-sig"))
            events = data["vcalendar"][0]["vevent"]
            if events and all(len(e["dtstart"][0]) == 8 and e["summary"] for e in events):
                _feed = data
                _refresh_at = time.monotonic() + 86400
        except (requests.RequestException, KeyError, IndexError, TypeError, ValueError):
            pass
    return _feed


@lru_cache(maxsize=1)
def _scripts():
    return "\n".join((WEB / f).read_text(encoding="utf-8") for f in ("vendor/lunar.js", "calendar.js"))


def plan(date, size, accent, title, target):
    events = holiday_feed()["vcalendar"][0]["vevent"]
    options = dict(date=date.isoformat(), width=size[0], height=size[1], accent=accent,
                   title=title, target=target,
                   holidays={e["dtstart"][0]: e["summary"] for e in events})
    ctx = quickjs.Context()
    ctx.eval(_scripts())
    result = ctx.get("calendarPlan")(ctx.parse_json(json.dumps(options)))
    return json.loads(result.json())


def render(date, size, accent, title, target):
    image = Image.new("RGB", size, "white")
    draw = ImageDraw.Draw(image)
    fonts = {}
    for op, x, y, *args in plan(date, size, accent, title, target)["commands"]:
        if op == "box":
            w, h, color = args
            draw.rectangle((x, y, x+w-1, y+h-1), fill=color)
            continue
        points, color, text, limit, align = args
        while True:
            if points not in fonts:
                fonts[points] = load_cjk_font(points, bold=True)
            font = fonts[points]
            if draw.textlength(text, font=font) <= limit or points <= 12:
                break
            points -= 1
        while len(text) > 1 and draw.textlength(text, font=font) > limit:
            text = text[:-2] + "…"
        anchor = {"left":"lm", "center":"mm", "right":"rm"}[align]
        draw.text((round(x), round(y)), text, font=font, fill=color, anchor=anchor)
    return image
