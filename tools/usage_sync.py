#!/usr/bin/env python3
"""HkEink Carefree AI Usage Sync Daemon.

Listens on http://127.0.0.1:18787 for live Gemini & AGY usage updates from the
browser extension, converts relative reset strings into absolute HKT time/date
+ Unix timestamps, updates docs/usage.json, and silently commits & pushes ONLY
docs/usage.json to GitHub Pages so the E-Ink stays current even when PC is off.
"""

from __future__ import annotations

import datetime as dt
import json
import logging
import os
import re
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

REPO_DIR = Path(__file__).resolve().parent.parent
USAGE_FILE = REPO_DIR / "docs" / "usage.json"
LOG_FILE = Path(__file__).resolve().parent / "usage_sync.log"
UIA_SCRIPT = Path(__file__).resolve().parent / "uia_watch.ps1"
HOST = "127.0.0.1"
PORT = 18787
HKT = dt.timezone(dt.timedelta(hours=8))
MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"]
MON_MAP = {m.lower(): i + 1 for i, m in enumerate(MONTHS)}

DEBOUNCE_SEC = 15
MIN_PUSH_INTERVAL_SEC = 180

logging.basicConfig(
    filename=str(LOG_FILE),
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(message)s",
)

_lock = threading.Lock()
_push_timer: threading.Timer | None = None
_last_push_ts: float = 0.0
_dirty: bool = False


def load_usage() -> dict:
    if USAGE_FILE.exists():
        try:
            return json.loads(USAGE_FILE.read_text(encoding="utf-8"))
        except Exception:
            pass
    return {
        "updated_ts": int(time.time()),
        "gem_cur": 0,
        "gem_cur_rst": "",
        "gem_wk": 0,
        "gem_wk_rst": "",
        "agy_5h": 100,
        "agy_5h_rst": "",
        "agy_wk": 100,
        "agy_wk_rst": "",
    }


def parse_reset_to_abs(raw: str, is_weekly: bool, now_hk: dt.datetime) -> tuple[str, int | None]:
    """Convert relative ('17 minutes', '6 days, 19 hours') or Gemini strings
    ('3:02', '30 Dec at 0:02') into (display_str, unix_ts)."""
    s = (raw or "").strip()
    if not s:
        return "", None

    # 1. Relative duration: "6 days, 19 hours", "17 minutes", "6d 19h", "2h 15m"
    rel_d = re.search(r"(\d+)\s*(?:days?|d)\b", s, re.I)
    rel_h = re.search(r"(\d+)\s*(?:hours?|hrs?|h)\b", s, re.I)
    rel_m = re.search(r"(\d+)\s*(?:minutes?|mins?|m)\b", s, re.I)
    if rel_d or rel_h or rel_m:
        delta = dt.timedelta(
            days=int(rel_d.group(1)) if rel_d else 0,
            hours=int(rel_h.group(1)) if rel_h else 0,
            minutes=int(rel_m.group(1)) if rel_m else 0,
        )
        target = now_hk + delta
        ts = int(target.timestamp())
        disp = f"{target.day} {MONTHS[target.month - 1]}" if is_weekly else f"{target.hour}:{target.minute:02d}"
        return disp, ts

    # 2. Gemini date + optional time: "30 Dec at 0:02" or "30 Dec"
    m_date = re.search(r"(\d{1,2})\s+([A-Za-z]{3})(?:\s+at\s+(\d{1,2}):(\d{2}))?", s, re.I)
    if m_date and m_date.group(2).lower() in MON_MAP:
        day = int(m_date.group(1))
        mon = MON_MAP[m_date.group(2).lower()]
        hh = int(m_date.group(3)) if m_date.group(3) else 0
        mm = int(m_date.group(4)) if m_date.group(4) else 0
        year = now_hk.year
        try:
            target = dt.datetime(year, mon, day, hh, mm, tzinfo=HKT)
            if target < now_hk - dt.timedelta(days=2):
                target = dt.datetime(year + 1, mon, day, hh, mm, tzinfo=HKT)
            return f"{day} {MONTHS[mon - 1]}", int(target.timestamp())
        except ValueError:
            return f"{day} {MONTHS[mon - 1]}", None

    # 3. Clock time: "3:02" or "22:39"
    m_time = re.search(r"(\d{1,2}):(\d{2})", s)
    if m_time:
        hh, mm = int(m_time.group(1)), int(m_time.group(2))
        if 0 <= hh <= 23 and 0 <= mm <= 59:
            target = now_hk.replace(hour=hh, minute=mm, second=0, microsecond=0)
            if target <= now_hk:
                target += dt.timedelta(days=1)
            return f"{hh}:{mm:02d}", int(target.timestamp())

    return s[:14], None


def _run_git_push() -> None:
    global _last_push_ts, _dirty, _push_timer
    with _lock:
        _push_timer = None
        if not _dirty:
            return
        wait = MIN_PUSH_INTERVAL_SEC - (time.time() - _last_push_ts)
        if wait > 1:
            _push_timer = threading.Timer(wait, _run_git_push)
            _push_timer.daemon = True
            _push_timer.start()
            return
        _dirty = False

    creationflags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    try:
        # Stage and commit ONLY docs/usage.json so unrelated local edits are never touched.
        subprocess.run(
            ["git", "add", "--", "docs/usage.json"],
            cwd=str(REPO_DIR),
            check=True,
            capture_output=True,
            creationflags=creationflags,
        )
        diff = subprocess.run(
            ["git", "diff", "--cached", "--quiet", "--", "docs/usage.json"],
            cwd=str(REPO_DIR),
            creationflags=creationflags,
        )
        if diff.returncode == 0:
            logging.info("No git diff in docs/usage.json; skipping push.")
            return
        subprocess.run(
            ["git", "commit", "-m", "chore: auto-update AI usage", "--only", "--", "docs/usage.json"],
            cwd=str(REPO_DIR),
            check=True,
            capture_output=True,
            creationflags=creationflags,
        )
        subprocess.run(
            ["git", "push", "origin", "main"],
            cwd=str(REPO_DIR),
            check=True,
            capture_output=True,
            creationflags=creationflags,
            timeout=30,
        )
        _last_push_ts = time.time()
        logging.info("Pushed docs/usage.json to origin/main.")
    except Exception as exc:
        logging.warning("Git push failed (will retry on next update): %s", exc)


def schedule_push() -> None:
    global _push_timer, _dirty
    _dirty = True
    if _push_timer is not None:
        _push_timer.cancel()
    _push_timer = threading.Timer(DEBOUNCE_SEC, _run_git_push)
    _push_timer.daemon = True
    _push_timer.start()


def merge_update(payload: dict) -> tuple[dict, bool]:
    now_hk = dt.datetime.now(HKT)
    cur = load_usage()
    before_sig = (
        cur.get("gem_cur"), cur.get("gem_cur_rst"),
        cur.get("gem_wk"), cur.get("gem_wk_rst"),
        cur.get("agy_5h"), cur.get("agy_5h_rst"),
        cur.get("agy_wk"), cur.get("agy_wk_rst"),
    )

    def set_pct(key: str) -> None:
        if key in payload and payload[key] is not None:
            v = max(0, min(100, int(round(float(payload[key])))))
            cur[key] = v

    def set_rst(rst_key: str, ts_key: str, is_weekly: bool) -> None:
        if rst_key in payload and payload[rst_key]:
            disp, ts = parse_reset_to_abs(str(payload[rst_key]), is_weekly, now_hk)
            if disp:
                cur[rst_key] = disp
            if ts:
                cur[ts_key] = ts

    set_pct("gem_cur")
    set_pct("gem_wk")
    set_pct("agy_5h")
    set_pct("agy_wk")
    set_rst("gem_cur_rst", "gem_cur_ts", False)
    set_rst("gem_wk_rst", "gem_wk_ts", True)
    set_rst("agy_5h_rst", "agy_5h_ts", False)
    set_rst("agy_wk_rst", "agy_wk_ts", True)

    after_sig = (
        cur.get("gem_cur"), cur.get("gem_cur_rst"),
        cur.get("gem_wk"), cur.get("gem_wk_rst"),
        cur.get("agy_5h"), cur.get("agy_5h_rst"),
        cur.get("agy_wk"), cur.get("agy_wk_rst"),
    )
    changed = after_sig != before_sig
    if changed:
        cur["updated_ts"] = int(time.time())
        USAGE_FILE.write_text(json.dumps(cur, indent=2) + "\n", encoding="utf-8")
        logging.info("Updated docs/usage.json: %s", after_sig)
        schedule_push()
    return cur, changed


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt: str, *args) -> None:
        return

    def _cors(self) -> None:
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")

    def _send_json(self, code: int, obj: dict) -> None:
        raw = json.dumps(obj).encode("utf-8")
        self.send_response(code)
        self._cors()
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def do_OPTIONS(self) -> None:
        self.send_response(204)
        self._cors()
        self.end_headers()

    def do_GET(self) -> None:
        if self.path.startswith("/health"):
            self._send_json(200, {"ok": True, "service": "hkeink-usage-sync"})
        elif self.path.startswith("/usage.json"):
            self._send_json(200, load_usage())
        else:
            self._send_json(404, {"ok": False})

    def do_POST(self) -> None:
        if not self.path.startswith("/update"):
            self._send_json(404, {"ok": False})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(min(length, 8192))
            payload = json.loads(raw.decode("utf-8"))
            if not isinstance(payload, dict):
                raise ValueError("Expected JSON object")
            with _lock:
                data, changed = merge_update(payload)
            self._send_json(200, {"ok": True, "changed": changed, "usage": data})
        except Exception as exc:
            self._send_json(400, {"ok": False, "error": str(exc)})


def extract_usage_from_text(text: str) -> dict:
    """Parse Gemini & AGY usage cards from UI Automation or scraped text."""
    payload: dict = {}
    if not text:
        return payload

    if re.search(r"Current usage|Weekly limit", text, re.I):
        cur_m = (
            re.search(r"Current usage[\s\S]{0,350}?(\d{1,3})%\s*used[\s\S]{0,200}?Resets\s+(?:at|in)\s+([^\n]{2,32})", text, re.I)
            or re.search(r"Current usage[\s\S]{0,200}?Resets\s+(?:at|in)\s+([^\n]{2,32})[\s\S]{0,200}?(\d{1,3})%\s*used", text, re.I)
        )
        if cur_m:
            if cur_m.group(1).isdigit():
                payload["gem_cur"] = int(cur_m.group(1))
                payload["gem_cur_rst"] = cur_m.group(2).strip()
            else:
                payload["gem_cur_rst"] = cur_m.group(1).strip()
                payload["gem_cur"] = int(cur_m.group(2))

        wk_m = (
            re.search(r"Weekly limit[\s\S]{0,250}?Resets\s+(?:on|in)\s+([^\n]{2,40})[\s\S]{0,200}?(\d{1,3})%\s*used", text, re.I)
            or re.search(r"Weekly limit[\s\S]{0,250}?(\d{1,3})%\s*used[\s\S]{0,200}?Resets\s+(?:on|in)\s+([^\n]{2,40})", text, re.I)
        )
        if wk_m:
            if wk_m.group(1).isdigit():
                payload["gem_wk"] = int(wk_m.group(1))
                payload["gem_wk_rst"] = wk_m.group(2).strip()
            else:
                payload["gem_wk_rst"] = wk_m.group(1).strip()
                payload["gem_wk"] = int(wk_m.group(2))

    if re.search(r"Weekly Limit Remaining|Five Hour Limit Remaining", text, re.I):
        aw_m = (
            re.search(r"Weekly Limit Remaining[\s\S]{0,300}?refresh in\s+([^.\n]+)[\s\S]{0,120}?(\d{1,3})%", text, re.I)
            or re.search(r"Weekly Limit Remaining[\s\S]{0,120}?(\d{1,3})%[\s\S]{0,300}?refresh in\s+([^.\n]+)", text, re.I)
        )
        if aw_m:
            if aw_m.group(1).isdigit():
                payload["agy_wk"] = int(aw_m.group(1))
                payload["agy_wk_rst"] = aw_m.group(2).strip()
            else:
                payload["agy_wk_rst"] = aw_m.group(1).strip()
                payload["agy_wk"] = int(aw_m.group(2))

        a5_m = (
            re.search(r"Five Hour Limit Remaining[\s\S]{0,300}?refresh in\s+([^.\n]+)[\s\S]{0,120}?(\d{1,3})%", text, re.I)
            or re.search(r"Five Hour Limit Remaining[\s\S]{0,120}?(\d{1,3})%[\s\S]{0,300}?refresh in\s+([^.\n]+)", text, re.I)
        )
        if a5_m:
            if a5_m.group(1).isdigit():
                payload["agy_5h"] = int(a5_m.group(1))
                payload["agy_5h_rst"] = a5_m.group(2).strip()
            else:
                payload["agy_5h_rst"] = a5_m.group(1).strip()
                payload["agy_5h"] = int(a5_m.group(2))

    return payload


def _uia_watcher_loop() -> None:
    if not UIA_SCRIPT.exists():
        return
    creationflags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    while True:
        try:
            logging.info("Starting desktop UIA watcher (%s)", UIA_SCRIPT.name)
            proc = subprocess.Popen(
                ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(UIA_SCRIPT)],
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                encoding="utf-8",
                errors="replace",
                creationflags=creationflags,
            )
            assert proc.stdout is not None
            for line in proc.stdout:
                line = line.strip()
                if not line:
                    continue
                try:
                    msg = json.loads(line)
                    payload = extract_usage_from_text(str(msg.get("text", "")))
                    if payload:
                        with _lock:
                            _, changed = merge_update(payload)
                        if changed:
                            logging.info("UIA synced from %s: %s", msg.get("app", "?"), payload)
                except Exception as exc:
                    logging.warning("UIA parse error: %s", exc)
            proc.wait()
        except Exception as exc:
            logging.warning("UIA watcher error: %s", exc)
        time.sleep(10)


def main() -> None:
    logging.info("Starting HkEink Usage Sync Daemon on http://%s:%d", HOST, PORT)
    t = threading.Thread(target=_uia_watcher_loop, daemon=True)
    t.start()
    server = ThreadingHTTPServer((HOST, PORT), Handler)
    server.serve_forever()


if __name__ == "__main__":
    main()
