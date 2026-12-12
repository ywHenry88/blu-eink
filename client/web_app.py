#!/usr/bin/env python3
"""
3.7" Blu-Eink Studio & Wi-Fi Pull Frame Server.

Run: python web_app.py
  - Studio Web UI   : http://127.0.0.1:5050
  - ESP32 Pull Meta : GET /frame/meta?bat_mv=...&bat_pct=...&rssi=...
  - ESP32 Pull Data : GET /frame/latest
"""

from __future__ import annotations

import base64
import threading
import zlib
from functools import wraps
import datetime as dt
import hashlib
import io
import json
import os
import socket
import time
import uuid
from pathlib import Path

import numpy as np
import requests
from flask import Flask, Response, jsonify, request, send_file
from PIL import Image, ImageDraw
from dither import load_cjk_font
from werkzeug.exceptions import HTTPException

from dither import EPD_HEIGHT, EPD_WIDTH, convert_image_full, get_palette
from discovery import start_discovery
from templates_gen import render_template_card
from hk_calendar import hk_now, holiday_feed

app = Flask(__name__)
app.config["MAX_CONTENT_LENGTH"] = 30 * 1024 * 1024  # 30 MB max upload
WEB = Path(__file__).resolve().parents[1] / "docs"


@app.errorhandler(413)
def err_too_large(_e):
    return jsonify({"error": "Image file is too large (max 30 MB)."}), 413


@app.errorhandler(Exception)
def err_unhandled(exc):
    if isinstance(exc, HTTPException):
        if request.path.startswith("/api/"):
            return jsonify({"error": exc.description}), exc.code
        return exc
    if request.path.startswith("/api/"):
        return jsonify({"error": f"Server error: {exc}"}), 500
    raise exc

FRAMES_DIR = Path(__file__).resolve().parent / "frames"
GALLERY_DIR = FRAMES_DIR / "gallery"
FRAMES_DIR.mkdir(exist_ok=True)
GALLERY_DIR.mkdir(exist_ok=True)

FRAME_BIN = FRAMES_DIR / "latest.bin"
FRAME_PREVIEW = FRAMES_DIR / "latest_preview.png"
FRAME_META = FRAMES_DIR / "meta.json"
DEVICE_STATE = FRAMES_DIR / "last_device.json"
STUDIO_CFG = FRAMES_DIR / "studio_config.json"
GALLERY_INDEX = GALLERY_DIR / "index.json"


def _local_lan_ips() -> list[str]:
    ips: list[str] = []
    try:
        for ip in socket.gethostbyname_ex(socket.gethostname())[2]:
            if not ip.startswith("127.") and ip not in ips:
                ips.append(ip)
    except OSError:
        pass
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("8.8.8.8", 80))
            primary = s.getsockname()[0]
            if primary not in ips:
                ips.insert(0, primary)
    except OSError:
        pass
    # Prefer 192.168.1.x if present (common home LAN)
    ips.sort(key=lambda x: (0 if x.startswith("192.168.1.") else 1, x))
    return ips or ["127.0.0.1"]


def _base_url(host: str) -> str:
    host = host.strip().rstrip("/")
    if not host.startswith(("http://", "https://")):
        return f"http://{host}"
    return host


def _read_json(path: Path, default=None):
    if default is None:
        default = {}
    if not path.is_file():
        return default
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except Exception:
        return default


def _write_json(path: Path, data) -> None:
    path.write_text(json.dumps(data, indent=2, ensure_ascii=False), encoding="utf-8")


DEFAULT_INTERVALS = {"photo": 3600, "playlist": 1800, "calendar": "midnight",
                     "todo": 7200, "badge": 0, "memo": 14400}


def _interval(value):
    if value == "midnight":
        return value
    seconds = int(value)
    if seconds != 0 and not 30 <= seconds <= 86400:
        raise ValueError("Use manual, midnight or 30–86400 seconds")
    return seconds


def _schedule(cfg):
    kind = {"playlist": "playlist", "live_calendar": "calendar"}.get(
        cfg["pull_source"], cfg["content_kind"])
    cfg["active_kind"] = kind
    interval = cfg["intervals"][kind]
    if interval == "midnight":
        now = hk_now()
        midnight = (now + dt.timedelta(days=1)).replace(hour=0, minute=0, second=0, microsecond=0)
        interval = max(30, int((midnight - now).total_seconds() + 0.999))
    cfg["sleep_sec"] = interval
    return cfg


def _get_studio_cfg() -> dict:
    cfg = _read_json(STUDIO_CFG, {})
    intervals = DEFAULT_INTERVALS.copy()
    if "intervals" not in cfg and "sleep_sec" in cfg and cfg.get("pull_source") == "single":
        intervals["photo"] = cfg["sleep_sec"]
    intervals.update(cfg.get("intervals", {}))
    return _schedule({
        "content_kind": cfg.get("content_kind", "photo"),
        "intervals": intervals,
        "pull_source": cfg.get("pull_source", "single"),  # single | playlist | live_calendar
        "playlist_cursor": int(cfg.get("playlist_cursor", 0)),
        "calendar_params": cfg.get("calendar_params", {}),
        "calendar_layout": cfg.get("calendar_layout", 1),
        "calendar_rendered_date": cfg.get("calendar_rendered_date", ""),
    })


def _activate(cfg, kind, params):
    cfg["content_kind"] = kind if kind in DEFAULT_INTERVALS else "photo"
    cfg["pull_source"] = "single"
    if kind == "calendar" and params.get("auto_daily_calendar", True):
        cfg["pull_source"] = "live_calendar"
        cfg["calendar_params"] = {k: params[k] for k in
            ("event_title", "event_date", "mode", "orientation", "accent") if k in params}
        cfg["calendar_layout"] = 2
        cfg["calendar_rendered_date"] = params.get("calendar_date") or hk_now().date().isoformat()
    _schedule(cfg)
    _write_json(STUDIO_CFG, cfg)


def _img_to_data_url(img: Image.Image) -> str:
    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return f"data:image/png;base64,{base64.b64encode(buf.getvalue()).decode('ascii')}"


def _parse_photo_params(form) -> dict:
    return {
        "mode": form.get("mode", "qual"),
        "fit": form.get("fit", "cover"),
        "orientation": form.get("orientation", "auto"),
        "image_turn": int(form.get("image_turn", "0")),
        "dither": form.get("dither", "floyd"),
        "zoom": float(form.get("zoom", "1.0")),
        "pan_x": float(form.get("pan_x", "0.0")),
        "pan_y": float(form.get("pan_y", "0.0")),
        "bg_color": form.get("bg_color", "white"),
        "brightness": float(form.get("brightness", "1.0")),
        "contrast": float(form.get("contrast", "1.0")),
        "saturation": float(form.get("saturation", "1.0")),
        "sharpness": float(form.get("sharpness", "1.0")),
        "caption": form.get("caption", ""),
        "caption_pos": form.get("caption_pos", "bottom"),
        "caption_theme": form.get("caption_theme", "dark"),
    }


def _save_active_frame(
    payload: bytes,
    preview: Image.Image,
    mode: str,
    orientation: str,
    sleep_sec: int,
    label: str = "",
) -> dict:
    version = hashlib.sha256(payload + mode.encode()).hexdigest()[:16]
    FRAME_BIN.write_bytes(payload)
    preview.save(FRAME_PREVIEW, format="PNG")
    meta = {
        "version": version,
        "mode": mode,
        "orientation": orientation,
        "width": preview.width,
        "height": preview.height,
        "size": len(payload),
        "sleep_sec": int(sleep_sec),
        "label": label,
        "updated_at": int(time.time()),
    }
    _write_json(FRAME_META, meta)
    return meta


def _maybe_refresh_dynamic_frame(is_esp32_pull: bool) -> dict:
    """Update active frame dynamically when pull_source is 'playlist' or 'live_calendar'."""
    cfg = _get_studio_cfg()
    source = cfg["pull_source"]
    sleep_sec = cfg["sleep_sec"]

    if source == "live_calendar":
        today_iso = hk_now().date().isoformat()
        meta = _read_json(FRAME_META, {})
        if (cfg.get("calendar_rendered_date") != today_iso or not FRAME_BIN.is_file()
                or cfg.get("calendar_layout") != 2):
            cparams = cfg.get("calendar_params") or {"orientation": "portrait", "accent": "red"}
            card_img = render_template_card("calendar", cparams)
            mode = cparams.get("mode", "6color")
            res = convert_image_full(
                card_img,
                mode=mode,
                orientation=cparams.get("orientation", "portrait"),
                dither="none",
            )
            meta = _save_active_frame(
                res["payload"],
                res["preview"],
                mode=mode,
                orientation=res["orientation"],
                sleep_sec=sleep_sec,
                label=f"Live Calendar ({today_iso})",
            )
            cfg["calendar_layout"] = 2
            cfg["calendar_rendered_date"] = today_iso
            _write_json(STUDIO_CFG, cfg)
        meta["sleep_sec"] = sleep_sec
        return meta

    if source == "playlist" and is_esp32_pull:
        items = [it for it in _read_json(GALLERY_INDEX, []) if it.get("in_playlist")]
        if items:
            idx = cfg["playlist_cursor"] % len(items)
            chosen = items[idx]
            bin_path = GALLERY_DIR / f"{chosen['id']}.bin"
            png_path = GALLERY_DIR / f"{chosen['id']}.png"
            if bin_path.is_file() and png_path.is_file():
                payload = bin_path.read_bytes()
                with Image.open(png_path) as pimg:
                    meta = _save_active_frame(
                        payload,
                        pimg.copy(),
                        mode=chosen.get("mode", "qual"),
                        orientation=chosen.get("orientation", "landscape"),
                        sleep_sec=sleep_sec,
                        label=chosen.get("title", "Playlist Frame"),
                    )
                cfg["playlist_cursor"] = (idx + 1) % len(items)
                _write_json(STUDIO_CFG, cfg)
                return meta

    meta = _read_json(FRAME_META, {})
    if meta:
        meta["sleep_sec"] = sleep_sec
    return meta


def _try_direct_push(host: str, payload: bytes, mode: str) -> tuple[bool, dict]:
    """Check quickly if ESP32 is awake on HTTP; if so, push immediately."""
    if not host:
        return False, {}
    base = _base_url(host)
    try:
        ping = requests.get(f"{base}/status", timeout=1.2)
        if ping.status_code != 200:
            return False, {}
    except requests.RequestException:
        return False, {}

    try:
        resp = requests.post(
            f"{base}/display?mode={mode}",
            data=payload,
            headers={"Content-Type": "application/octet-stream"},
            timeout=150,
        )
        resp.raise_for_status()
        return True, resp.json()
    except requests.RequestException as exc:
        return False, {"push_error": str(exc)}


@app.get("/")
def index():
    return send_file(WEB / "index.html", max_age=0)


@app.get("/vendor/lunar.js")
@app.get("/calendar.js")
def calendar_scripts():
    return send_file(WEB / request.path.lstrip("/"), max_age=0)


@app.get("/holidays.json")
def holidays():
    return jsonify(holiday_feed())


@app.get("/manifest.json")
def manifest():
    return send_file(WEB / "manifest.json")


@app.get("/api/studio")
def studio():
    return jsonify(protocol=1, discovery=app.config.get("DISCOVERY", False))


@app.after_request
def pages_access(response):
    # Only the published editor can use the optional loopback bridge.
    if (request.path.startswith("/api/") and request.remote_addr == "127.0.0.1"
            and request.headers.get("Origin") == "https://ywhenry88.github.io"):
        response.headers["Access-Control-Allow-Origin"] = "https://ywhenry88.github.io"
        response.headers["Access-Control-Allow-Methods"] = "GET, POST, DELETE, OPTIONS"
        response.headers["Access-Control-Allow-Headers"] = "Content-Type"
        response.headers["Access-Control-Allow-Private-Network"] = "true"
        response.vary.add("Origin")
    return response


# ---------------------------------------------------------------------------
# ESP32-S3 Wi-Fi Pull Endpoints
# ---------------------------------------------------------------------------

_task_lock = threading.RLock()


def _serialized(func):
    @wraps(func)
    def locked(*args, **kwargs):
        with _task_lock:
            return func(*args, **kwargs)
    return locked


def _task_path(token):
    return FRAME_META.parent / ("tasks-" + token + ".json")


def _store_tasks(record):
    path = _task_path(record["id"])
    tmp = path.with_suffix(".tmp")
    _write_json(tmp, record)
    tmp.replace(path)


def _task_record(raw):
    rows = raw["tasks"]
    if (raw.get("kind") != "todo" or raw.get("orientation") != "portrait"
            or raw.get("mode") != "mono" or not isinstance(rows, list) or not 1 <= len(rows) <= 6):
        raise ValueError("Use one to six tasks in portrait black and white.")
    for row in rows:
        if (not isinstance(row, dict) or not isinstance(row.get("text"), str)
                or not row["text"].strip() or len(row["text"]) > 48 or type(row.get("done")) is not bool):
            raise ValueError("Check the task names and checkboxes.")
    return {"id": uuid.uuid4().hex, "title": str(raw.get("title") or "To-do list")[:40],
            "rows": [{"text": row["text"], "done": row["done"], "id": uuid.uuid4().hex}
                     for row in rows]}


def _publish_tasks(record, image, sleep_sec):
    # Keep the browser-rendered labels intact, including fonts unavailable on this PC.
    rows = record["rows"]
    draw = ImageDraw.Draw(image)
    done = sum(int(row["done"]) << i for i, row in enumerate(rows))
    for i, row in enumerate(rows):
        y = 104 + 82*i
        draw.rectangle((64, y+23, 97, y+56), fill="black")
        if row["done"]:
            draw.line([(70,y+39),(78,y+47),(93,y+32)], fill="white", width=5)
        else:
            draw.rectangle((68, y+27, 93, y+52), fill="white")
    draw.rectangle((314, 0, 479, 91), fill="black")
    draw.text((397,46), f"{sum(r['done'] for r in rows)} of {len(rows)} done",
              font=load_cjk_font(21, bold=True), anchor="mm", fill="white")
    bits = np.rot90(np.asarray(image.convert("L")) < 128, 3)
    payload = np.packbits(bits, axis=1).tobytes()
    meta = _save_active_frame(payload, image, "mono", "portrait", sleep_sec, record["title"])
    meta["version"] = hashlib.sha256(payload + record["id"].encode()).hexdigest()[:16]
    meta["tasks"] = dict(id=record["id"], count=len(rows), done=done, crc=zlib.crc32(payload))
    _write_json(FRAME_META, meta)
    return meta


@app.post("/frame/tasks")
@_serialized
def task_changes():
    data = request.get_json(silent=True)
    if not isinstance(data, dict):
        return "", 400
    token = data.get("id")
    if not isinstance(token, str) or len(token) != 32 or any(c not in "0123456789abcdef" for c in token):
        return "", 400
    record = _read_json(_task_path(token))
    if not record:
        return "", 404
    changed, done = data.get("changed"), data.get("done")
    limit = 1 << len(record["rows"])
    if not (type(changed) is int and type(done) is int and 0 < changed < limit and 0 <= done < limit):
        return "", 400
    for i, row in enumerate(record["rows"]):
        if changed & (1 << i):
            row["done"] = bool(done & (1 << i))
    _store_tasks(record)
    current = _read_json(FRAME_META, {})
    if current.get("tasks", {}).get("id") == token:
        with Image.open(FRAME_PREVIEW) as source:
            image = source.convert("RGB")
        _publish_tasks(record, image, current["sleep_sec"])
    else:
        # Keep late updates accessible without changing the active screen.
        _write_json(FRAME_META.parent / "previous-tasks.json", record)
    return "", 204


@app.get("/frame/meta")
@_serialized
def frame_meta():
    bat_mv = request.args.get("bat_mv", type=int)
    bat_pct = request.args.get("bat_pct", type=int)
    rssi = request.args.get("rssi", type=int)
    is_esp32 = bat_mv is not None or bat_pct is not None or rssi is not None

    meta = _maybe_refresh_dynamic_frame(is_esp32_pull=is_esp32)
    cfg = _get_studio_cfg()
    sleep_sec = cfg["sleep_sec"]

    if is_esp32:
        prev_dev = _read_json(DEVICE_STATE, {})
        # If version matches synced_version, ESP32 skips /frame/latest and already shows it!
        cur_ver = meta.get("version", "") if meta else ""
        telemetry = {
            "bat_mv": bat_mv,
            "bat_pct": bat_pct,
            "rssi": rssi,
            "ip": request.remote_addr,
            "seen_at": int(time.time()),
            "sleep_sec_assigned": sleep_sec,
            "synced_version": prev_dev.get("synced_version", ""),
        }
        _write_json(DEVICE_STATE, telemetry)

    if not meta or not FRAME_BIN.is_file():
        return jsonify({"version": "", "mode": "qual", "size": 0, "sleep_sec": sleep_sec})
    meta["sleep_sec"] = sleep_sec
    # Keep device metadata within the ESP32's 511-byte receive buffer, even for CJK labels.
    if is_esp32:
        reply = {k: meta[k] for k in ("version", "mode", "size", "sleep_sec")}
        if "tasks" in meta and cfg["pull_source"] == "single":
            reply["tasks"] = meta["tasks"]
        if (cfg["pull_source"] == "live_calendar" and cfg["intervals"]["calendar"] == "midnight"
                and meta["mode"] == "6color"):
            params = cfg["calendar_params"]
            try:
                target = dt.date.fromisoformat(params.get("event_date") or "")
                target_day = (target - dt.date(1970, 1, 1)).days
            except (ValueError, TypeError):
                target_day = 0
            title = str(params.get("event_title") or "").strip()
            reply["calendar"] = {
                "epoch": int(hk_now().timestamp()),
                "rotation": {"portrait_180": 1, "landscape": 2, "landscape_180": 3}.get(meta.get("orientation"), 0),
                "accent": {"black": 0, "yellow": 2, "blue": 5, "green": 6}.get(params.get("accent"), 3),
                "title": title[:40] if title.isascii() and title.isprintable() else "",
                "target": target_day,
            }
        return jsonify(reply)
    return jsonify(meta)


@app.get("/frame/latest")
@_serialized
def frame_latest():
    if not FRAME_BIN.is_file():
        return jsonify({"error": "No frame published yet"}), 404
    meta = _read_json(FRAME_META, {})
    if request.args.get("v", meta.get("version")) != meta.get("version"):
        return "", 409
    data = FRAME_BIN.read_bytes()

    # Mark this version as actively downloaded & displayed on the E-Ink!
    dev = _read_json(DEVICE_STATE, {})
    dev["synced_version"] = str(meta.get("version", ""))
    dev["downloaded_at"] = int(time.time())
    if not dev.get("seen_at"):
        dev["seen_at"] = int(time.time())
    _write_json(DEVICE_STATE, dev)

    return Response(
        data,
        mimetype="application/octet-stream",
        headers={
            "X-Frame-Version": str(meta.get("version", "")),
            "X-Frame-Mode": str(meta.get("mode", "qual")),
        },
    )


# ---------------------------------------------------------------------------
# Studio Preview, Smart Send & Schedule Endpoints
# ---------------------------------------------------------------------------

@app.get("/api/pull_status")
@_serialized
def api_pull_status():
    cfg = _get_studio_cfg()
    meta = _read_json(FRAME_META, {})
    dev = _read_json(DEVICE_STATE, {})
    gallery = _read_json(GALLERY_INDEX, [])
    playlist_count = sum(1 for it in gallery if it.get("in_playlist"))
    return jsonify(
        {
            "config": cfg,
            "tasks": _read_json(_task_path(meta["tasks"]["id"])) if "tasks" in meta else None,
            "previous_tasks": _read_json(FRAME_META.parent / "previous-tasks.json") or None,
            "frame": meta,
            "has_active_preview": FRAME_PREVIEW.is_file(),
            "device": dev,
            "playlist_count": playlist_count,
            "server_now": int(time.time()),
        }
    )


@app.get("/api/active_preview.png")
def api_active_preview():
    if not FRAME_PREVIEW.is_file():
        return jsonify({"error": "No active preview"}), 404
    return send_file(FRAME_PREVIEW, mimetype="image/png")


@app.post("/api/schedule")
@_serialized
def api_schedule():
    data = request.get_json(silent=True) or {}
    cfg = _get_studio_cfg()
    if "pull_source" in data:
        if data["pull_source"] not in ("single", "playlist", "live_calendar"):
            return jsonify(error="Unknown source"), 400
        if data["pull_source"] == "live_calendar" and cfg["pull_source"] != "live_calendar":
            cfg["calendar_rendered_date"] = ""
        cfg["pull_source"] = data["pull_source"]
        _schedule(cfg)
    if "sleep_sec" in data:
        kind = data.get("kind", cfg["active_kind"])
        if kind not in DEFAULT_INTERVALS:
            return jsonify(error="Unknown content"), 400
        try:
            cfg["intervals"][kind] = _interval(data["sleep_sec"])
        except (TypeError, ValueError):
            return jsonify(error="Invalid interval"), 400
    _schedule(cfg)
    _write_json(STUDIO_CFG, cfg)

    meta = _read_json(FRAME_META, {})
    if meta:
        meta["sleep_sec"] = cfg["sleep_sec"]
        _write_json(FRAME_META, meta)
    return jsonify({"ok": True, "config": cfg})


@app.post("/api/preview")
def api_preview():
    file = request.files.get("image")
    if not file:
        return jsonify({"error": "No image uploaded"}), 400

    params = _parse_photo_params(request.form)
    try:
        with Image.open(file.stream) as img:
            res = convert_image_full(img, **params)
    except Exception as exc:
        return jsonify({"error": str(exc)}), 400

    return jsonify(
        {
            "ok": True,
            "payload_bytes": len(res["payload"]),
            "orientation": res["orientation"],
            "width": res["width"],
            "height": res["height"],
            "preview_data_url": _img_to_data_url(res["preview"]),
            "original_data_url": _img_to_data_url(res["original"]),
        }
    )


@app.post("/api/template/preview")
def api_template_preview():
    data = request.get_json(silent=True) or {}
    kind = data.get("kind", "badge")
    mode = data.get("mode", "6color")
    dither = data.get("dither", "none")
    try:
        card_img = render_template_card(kind, data)
        orientation = data.get("orientation", "auto")
        if orientation == "auto":
            orientation = "portrait" if card_img.height > card_img.width else "landscape"
        res = convert_image_full(card_img, mode=mode, orientation=orientation, dither=dither)
    except Exception as exc:
        return jsonify({"error": str(exc)}), 400

    return jsonify(
        {
            "ok": True,
            "payload_bytes": len(res["payload"]),
            "orientation": res["orientation"],
            "width": res["width"],
            "height": res["height"],
            "preview_data_url": _img_to_data_url(res["preview"]),
            "original_data_url": _img_to_data_url(res["original"]),
        }
    )


def _decode_editor_frame(data: dict):
    """Reconstruct the gallery preview from the exact bytes sent over BLE or Wi-Fi."""
    mode = data["mode"]
    orientation = data["orientation"]
    rotation = {"landscape": 2, "portrait": 1, "landscape_180": 0, "portrait_180": 3}[orientation]
    payload = base64.b64decode(data["encoded"], validate=True)
    expected = EPD_WIDTH * EPD_HEIGHT // {"qual": 1, "fast": 1, "6color": 2, "mono": 8}[mode]
    if len(payload) != expected:
        raise ValueError("Incorrect frame length")
    codes, rgb = get_palette(mode)
    pixels = np.frombuffer(payload, dtype=np.uint8)
    if mode == "mono":
        pixels = np.unpackbits(pixels)
    elif mode == "6color":
        pixels = np.column_stack((pixels >> 4, pixels & 15)).ravel()
    if not np.isin(pixels, codes).all():
        raise ValueError("Invalid panel color")
    lookup = np.zeros((256, 3), dtype=np.uint8)
    lookup[codes] = rgb
    preview = Image.fromarray(np.rot90(lookup[pixels.reshape(EPD_HEIGHT, EPD_WIDTH)], rotation))
    params = {k: v for k, v in data.items() if k != "encoded"}
    return (dict(payload=payload, preview=preview, orientation=orientation,
                 width=preview.width, height=preview.height),
            str(params.get("label") or "Studio")[:64], params)


def _build_frame_from_request() -> tuple[dict, str, dict]:
    """Accept browser frames and legacy photo or template requests."""
    if request.is_json:
        data = request.get_json(silent=True) or {}
        if "encoded" in data:
            return _decode_editor_frame(data)
        kind = data.get("kind", "badge")
        mode = data.get("mode", "6color")
        dither = data.get("dither", "none")
        card_img = render_template_card(kind, data)
        orientation = data.get("orientation", "auto")
        if orientation == "auto":
            orientation = "portrait" if card_img.height > card_img.width else "landscape"
        res = convert_image_full(card_img, mode=mode, orientation=orientation, dither=dither)
        label = data.get("title") or data.get("event_title") or f"{kind.title()} Card"
        return res, label, data

    file = request.files.get("image")
    if not file:
        raise ValueError("No image uploaded")
    params = _parse_photo_params(request.form)
    with Image.open(file.stream) as img:
        res = convert_image_full(img, **params)
    label = file.filename or "Photo"
    return res, label, dict(request.form)


@app.post("/api/build_raw")
def api_build_raw():
    """Return raw binary framebuffer for Web Bluetooth / direct upload."""
    try:
        res, _label, raw = _build_frame_from_request()
    except Exception as exc:
        return jsonify({"error": str(exc)}), 400
    mode = raw.get("mode", "qual" if not request.is_json else "6color")
    return Response(
        res["payload"],
        mimetype="application/octet-stream",
        headers={"X-Frame-Mode": str(mode)},
    )


@app.post("/api/send")
@_serialized
def api_send():
    """
    Unified Smart Send:
      1. Saves frame as active Pull frame (updates schedule & pull_source).
      2. Probes host briefly (1.2s): if E-Ink is currently awake on HTTP, pushes immediately!
         Otherwise queues cleanly for next Wi-Fi Pull wake / SW1 button tap.
    """
    try:
        res, label, raw = _build_frame_from_request()
    except Exception as exc:
        return jsonify({"error": str(exc)}), 400

    cfg = _get_studio_cfg()
    kind = raw.get("kind", "photo")
    if "sleep_sec" in raw and kind in DEFAULT_INTERVALS:
        try:
            cfg["intervals"][kind] = _interval(raw["sleep_sec"])
        except (ValueError, TypeError):
            return jsonify(error="Invalid interval"), 400
    mode = raw.get("mode", "qual" if not request.is_json else "6color")
    if "tasks" in raw:
        try:
            record = _task_record(raw)
        except ValueError as exc:
            return jsonify(error=str(exc)), 400
        _store_tasks(record)
        _activate(cfg, kind, raw)
        meta = _publish_tasks(record, res["preview"], cfg["sleep_sec"])
        return jsonify(ok=True, delivered="queued_for_pull", **meta)
    _activate(cfg, kind, raw)

    meta = _save_active_frame(
        res["payload"],
        res["preview"],
        mode=mode,
        orientation=res["orientation"],
        sleep_sec=cfg["sleep_sec"],
        label=label,
    )

    host = str(raw.get("host", "")).strip()
    try_live = str(raw.get("try_live_push", "true")).lower() not in ("0", "false", "no")
    pushed, push_info = (_try_direct_push(host, res["payload"], mode) if try_live and host else (False, {}))

    if pushed:
        dev = _read_json(DEVICE_STATE, {})
        dev["synced_version"] = meta["version"]
        dev["seen_at"] = int(time.time())
        dev["ip"] = host
        _write_json(DEVICE_STATE, dev)

    return jsonify(
        {
            "ok": True,
            "delivered": "pushed_live" if pushed else "queued_for_pull",
            "push_info": push_info,
            **meta,
        }
    )


@app.post("/api/queue_clear")
@_serialized
def api_queue_clear():
    """Queue a pure white frame for Wi-Fi Pull (and push live if awake)."""
    data = request.get_json(silent=True) or {}
    host = str(data.get("host", "")).strip()
    white = Image.new("RGB", (EPD_WIDTH, EPD_HEIGHT), (255, 255, 255))
    res = convert_image_full(white, mode="6color", orientation="landscape", dither="none")

    cfg = _get_studio_cfg()
    _activate(cfg, "photo", {})

    meta = _save_active_frame(
        res["payload"],
        res["preview"],
        mode="6color",
        orientation="landscape",
        sleep_sec=cfg["sleep_sec"],
        label="Clear White",
    )
    pushed, push_info = _try_direct_push(host, res["payload"], "6color") if host else (False, {})
    if pushed:
        dev = _read_json(DEVICE_STATE, {})
        dev["synced_version"] = meta["version"]
        dev["seen_at"] = int(time.time())
        _write_json(DEVICE_STATE, dev)

    return jsonify(
        {
            "ok": True,
            "delivered": "pushed_live" if pushed else "queued_for_pull",
            "push_info": push_info,
            **meta,
        }
    )


# ---------------------------------------------------------------------------
# Gallery & Auto-Slideshow Playlist Endpoints
# ---------------------------------------------------------------------------

@app.get("/api/gallery")
def api_gallery_list():
    items = _read_json(GALLERY_INDEX, [])
    return jsonify({"ok": True, "items": items})


@app.get("/api/gallery/<item_id>/preview.png")
def api_gallery_preview(item_id: str):
    safe_id = "".join(c for c in item_id if c.isalnum() or c == "-")
    png_path = GALLERY_DIR / f"{safe_id}.png"
    if not png_path.is_file():
        return jsonify({"error": "Not found"}), 404
    return send_file(png_path, mimetype="image/png")


@app.post("/api/gallery/save")
def api_gallery_save():
    try:
        res, label, raw = _build_frame_from_request()
    except Exception as exc:
        return jsonify({"error": str(exc)}), 400

    mode = raw.get("mode", "qual" if not request.is_json else "6color")
    item_id = uuid.uuid4().hex[:12]
    (GALLERY_DIR / f"{item_id}.bin").write_bytes(res["payload"])
    res["preview"].save(GALLERY_DIR / f"{item_id}.png", format="PNG")

    items = _read_json(GALLERY_INDEX, [])
    entry = {
        "id": item_id,
        "kind": raw.get("kind", "photo"),
        "calendar": {k: raw[k] for k in ("event_title", "event_date", "accent", "auto_daily_calendar", "calendar_date") if k in raw} if raw.get("kind") == "calendar" else {},
        "title": str(raw.get("gallery_title") or label)[:60],
        "mode": mode,
        "orientation": res["orientation"],
        "width": res["width"],
        "height": res["height"],
        "size": len(res["payload"]),
        "in_playlist": True,
        "created_at": int(time.time()),
    }
    items.insert(0, entry)
    _write_json(GALLERY_INDEX, items)
    return jsonify({"ok": True, "item": entry})


@app.post("/api/gallery/<item_id>/activate")
@_serialized
def api_gallery_activate(item_id: str):
    safe_id = "".join(c for c in item_id if c.isalnum() or c == "-")
    items = _read_json(GALLERY_INDEX, [])
    entry = next((it for it in items if it["id"] == safe_id), None)
    bin_path = GALLERY_DIR / f"{safe_id}.bin"
    png_path = GALLERY_DIR / f"{safe_id}.png"
    if not entry or not bin_path.is_file() or not png_path.is_file():
        return jsonify({"error": "Gallery item not found"}), 404

    data = request.get_json(silent=True) or {}
    host = str(data.get("host", "")).strip()
    cfg = _get_studio_cfg()
    _activate(cfg, entry.get("kind", "photo"), {**entry, **entry.get("calendar", {})})

    payload = bin_path.read_bytes()
    with Image.open(png_path) as pimg:
        meta = _save_active_frame(
            payload,
            pimg.copy(),
            mode=entry["mode"],
            orientation=entry.get("orientation", "landscape"),
            sleep_sec=cfg["sleep_sec"],
            label=entry.get("title", "Gallery Frame"),
        )

    pushed, push_info = _try_direct_push(host, payload, entry["mode"]) if host else (False, {})
    if pushed:
        dev = _read_json(DEVICE_STATE, {})
        dev["synced_version"] = meta["version"]
        dev["seen_at"] = int(time.time())
        _write_json(DEVICE_STATE, dev)

    return jsonify(
        {
            "ok": True,
            "delivered": "pushed_live" if pushed else "queued_for_pull",
            "push_info": push_info,
            **meta,
        }
    )


@app.post("/api/gallery/<item_id>/playlist")
def api_gallery_playlist(item_id: str):
    safe_id = "".join(c for c in item_id if c.isalnum() or c == "-")
    items = _read_json(GALLERY_INDEX, [])
    data = request.get_json(silent=True) or {}
    for it in items:
        if it["id"] == safe_id:
            it["in_playlist"] = bool(data.get("in_playlist", not it.get("in_playlist", False)))
            _write_json(GALLERY_INDEX, items)
            return jsonify({"ok": True, "item": it})
    return jsonify({"error": "Not found"}), 404


@app.delete("/api/gallery/<item_id>")
def api_gallery_delete(item_id: str):
    safe_id = "".join(c for c in item_id if c.isalnum() or c == "-")
    items = [it for it in _read_json(GALLERY_INDEX, []) if it["id"] != safe_id]
    _write_json(GALLERY_INDEX, items)
    for ext in ("bin", "png"):
        p = GALLERY_DIR / f"{safe_id}.{ext}"
        if p.is_file():
            p.unlink()
    return jsonify({"ok": True})


# ---------------------------------------------------------------------------
# Legacy & Direct HTTP Device Endpoints (backward compatible)
# ---------------------------------------------------------------------------

@app.post("/api/publish")
def api_publish():
    return api_send()


@app.post("/api/push")
def api_push():
    file = request.files.get("image")
    host = request.form.get("host", "").strip()
    if not file:
        return jsonify({"error": "No image uploaded"}), 400
    if not host:
        return jsonify({"error": "Device IP / hostname is required"}), 400

    params = _parse_photo_params(request.form)
    try:
        with Image.open(file.stream) as img:
            res = convert_image_full(img, **params)
    except Exception as exc:
        return jsonify({"error": f"Image conversion failed: {exc}"}), 400

    url = f"{_base_url(host)}/display?mode={params['mode']}"
    try:
        resp = requests.post(
            url,
            data=res["payload"],
            headers={"Content-Type": "application/octet-stream"},
            timeout=150,
        )
        resp.raise_for_status()
        return jsonify(resp.json())
    except requests.RequestException as exc:
        return jsonify({"error": f"Device is likely in Deep Sleep (HTTP unreachable): {exc}"}), 502


@app.get("/api/status")
def api_status():
    host = request.args.get("host", "").strip()
    if not host:
        return jsonify({"error": "Device IP / hostname is required"}), 400
    try:
        resp = requests.get(f"{_base_url(host)}/status", timeout=2.5)
        resp.raise_for_status()
        d = resp.json()
        d["online"] = True
        return jsonify(d)
    except requests.RequestException:
        return jsonify({"online": False, "sleeping": True}), 200


@app.post("/api/device/<action>")
def api_device_action(action: str):
    if action not in ("clear", "sleep"):
        return jsonify({"error": "Invalid action"}), 400
    data = request.get_json(silent=True) or {}
    host = str(data.get("host", "")).strip()
    if not host:
        return jsonify({"error": "Device IP / hostname is required"}), 400
    try:
        timeout = 120 if action == "clear" else 8
        resp = requests.post(f"{_base_url(host)}/{action}", timeout=timeout)
        resp.raise_for_status()
        return jsonify(resp.json())
    except requests.RequestException as exc:
        return jsonify({"error": f"Device is sleeping — use Queue Clear White instead ({exc})"}), 502


if __name__ == "__main__":
    port = int(os.environ.get("PORT", "5050"))
    ips = _local_lan_ips()
    print("Blu-Eink Studio & Pull Server:")
    print(f"  Local browser : http://127.0.0.1:{port}")
    for ip in ips:
        print(f"  ESP32 Pull URL: http://{ip}:{port}")
    def published():
        if not FRAME_BIN.is_file():
            return 0
        return int(_read_json(FRAME_META).get("updated_at", 0))

    app.config["DISCOVERY"] = start_discovery(port, published)
    app.run(host="0.0.0.0", port=port, debug=False)
