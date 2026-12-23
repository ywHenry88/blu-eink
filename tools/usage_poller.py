#!/usr/bin/env python3
"""HkEink Carefree Background AI Usage Poller.

1. Polls Antigravity (AGY) directly via `agy -p /usage --output-format json`
   every 10 minutes (0 tokens consumed, 0 UI, works even with AGY closed).
2. Listens on http://127.0.0.1:18787/update for background Gemini quota
   updates from the zero-tab Chrome service worker (CheckGeminiQuota qpEbW).
3. Converts all reset times to absolute HKT strings + Unix `*_ts` timestamps,
   writes docs/usage.json only when values change, and silently commits &
   pushes ONLY docs/usage.json to GitHub Pages.
"""

from __future__ import annotations

import datetime as dt
import json
import logging
import os
import shutil
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

REPO_DIR = Path(__file__).resolve().parent.parent
USAGE_FILE = REPO_DIR / "docs" / "usage.json"
LOG_FILE = Path(__file__).resolve().parent / "usage_poller.log"
HOST = "127.0.0.1"
PORT = 18787
HKT = dt.timezone(dt.timedelta(hours=8))
MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"]

AGY_POLL_INTERVAL_SEC = 600  # 10 minutes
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


def find_agy_exe() -> str | None:
    found = shutil.which("agy")
    if found:
        return found
    local_app = os.environ.get("LOCALAPPDATA", "")
    if local_app:
        cand = Path(local_app) / "agy" / "bin" / "agy.exe"
        if cand.exists():
            return str(cand)
    return None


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


def fmt_ts_hkt(ts: int, is_weekly: bool) -> str:
    if not ts or ts <= 0:
        return ""
    t = dt.datetime.fromtimestamp(ts, tz=HKT)
    if is_weekly:
        return f"{t.day} {MONTHS[t.month - 1]}"
    return f"{t.hour}:{t.minute:02d}"


def parse_iso_to_ts(iso_str: str) -> int | None:
    if not iso_str:
        return None
    s = iso_str.strip()
    if s.endswith("Z"):
        s = s[:-1] + "+00:00"
    try:
        ts = int(dt.datetime.fromisoformat(s).timestamp())
        return ts if ts > 1_000_000_000 else None
    except Exception:
        return None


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


def _usage_sig(u: dict) -> tuple:
    # When AGY 5h is 100%, its rolling reset time ticks forward every poll; ignore drift until <100%.
    agy_5h_rst = "" if u.get("agy_5h") == 100 else u.get("agy_5h_rst")
    agy_wk_rst = "" if u.get("agy_wk") == 100 else u.get("agy_wk_rst")
    return (
        u.get("gem_cur"), u.get("gem_cur_rst"),
        u.get("gem_wk"), u.get("gem_wk_rst"),
        u.get("agy_5h"), agy_5h_rst,
        u.get("agy_wk"), agy_wk_rst,
    )


def merge_update(payload: dict) -> tuple[dict, bool]:
    cur = load_usage()
    before_sig = _usage_sig(cur)

    for k in ("gem_cur", "gem_wk", "agy_5h", "agy_wk"):
        if k in payload and payload[k] is not None:
            cur[k] = max(0, min(100, int(round(float(payload[k])))))

    for rst_key, ts_key, is_wk in (
        ("gem_cur_rst", "gem_cur_ts", False),
        ("gem_wk_rst", "gem_wk_ts", True),
        ("agy_5h_rst", "agy_5h_ts", False),
        ("agy_wk_rst", "agy_wk_ts", True),
    ):
        ts_val = payload.get(ts_key)
        if ts_val is not None:
            try:
                ts_int = int(ts_val)
                if ts_int > 1_000_000_000:
                    cur[ts_key] = ts_int
                    cur[rst_key] = fmt_ts_hkt(ts_int, is_wk)
            except Exception:
                pass
        elif rst_key in payload and payload[rst_key]:
            cur[rst_key] = str(payload[rst_key]).strip()[:14]

    after_sig = _usage_sig(cur)
    changed = after_sig != before_sig
    if changed:
        cur["updated_ts"] = int(time.time())
        USAGE_FILE.write_text(json.dumps(cur, indent=2) + "\n", encoding="utf-8")
        logging.info("Updated docs/usage.json: %s", cur)
        schedule_push()
    return cur, changed


def poll_agy_once() -> bool:
    exe = find_agy_exe()
    if not exe:
        logging.warning("agy.exe not found on PATH or LOCALAPPDATA")
        return False
    creationflags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    try:
        res = subprocess.run(
            [exe, "-p", "/usage", "--output-format", "json"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=25,
            creationflags=creationflags,
        )
        if res.returncode != 0 or not res.stdout.strip():
            logging.warning("agy /usage failed (rc=%s)", res.returncode)
            return False
        raw = json.loads(res.stdout.strip())
        groups = ((raw.get("command") or {}).get("data") or {}).get("groups") or []
        payload: dict = {}
        for g in groups:
            if "gemini" in str(g.get("name", "")).lower():
                for b in g.get("buckets") or []:
                    win = str(b.get("window", "")).lower()
                    frac = b.get("remaining_fraction")
                    ts = parse_iso_to_ts(str(b.get("reset_time", "")))
                    if win == "5h" and frac is not None:
                        payload["agy_5h"] = round(float(frac) * 100)
                        if ts:
                            payload["agy_5h_ts"] = ts
                    elif win == "weekly" and frac is not None:
                        payload["agy_wk"] = round(float(frac) * 100)
                        if ts:
                            payload["agy_wk_ts"] = ts
        if payload:
            with _lock:
                _, changed = merge_update(payload)
            if changed:
                logging.info("AGY polled: %s", payload)
            return True
    except Exception as exc:
        logging.warning("AGY poll error: %s", exc)
    return False


def _agy_poll_loop() -> None:
    while True:
        poll_agy_once()
        time.sleep(AGY_POLL_INTERVAL_SEC)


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
            self._send_json(200, {"ok": True, "service": "hkeink-usage-poller"})
        elif self.path.startswith("/usage.json"):
            self._send_json(200, load_usage())
        else:
            self._send_json(404, {"ok": False})

    def do_POST(self) -> None:
        if self.path.startswith("/debug"):
            try:
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(min(length, 4096)).decode("utf-8", errors="replace")
                logging.info("EXT_DEBUG: %s", raw[:600])
                self._send_json(200, {"ok": True})
            except Exception:
                self._send_json(400, {"ok": False})
            return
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


def main() -> None:
    logging.info("Starting HkEink Background Usage Poller on http://%s:%d", HOST, PORT)
    t = threading.Thread(target=_agy_poll_loop, daemon=True)
    t.start()
    server = ThreadingHTTPServer((HOST, PORT), Handler)
    server.serve_forever()


if __name__ == "__main__":
    main()
