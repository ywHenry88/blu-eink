"""Run with python -m unittest discover -s client."""
import base64
import datetime as dt
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from PIL import Image

import discovery
import hk_calendar
import web_app as studio
from dither import convert_image_full


class StudioTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        files = {name: root / getattr(studio, name).name for name in (
            "FRAME_META", "FRAME_BIN", "FRAME_PREVIEW", "DEVICE_STATE",
            "STUDIO_CFG", "GALLERY_INDEX", "GALLERY_DIR")}
        files["GALLERY_DIR"].mkdir()
        paths = patch.multiple(studio, **files)
        paths.start()
        self.addCleanup(paths.stop)
        self.client = studio.app.test_client()

    def test_discovery(self):
        query = b"BEK1test"
        self.assertEqual(discovery.offer(query, 5050, 7), query + bytes.fromhex("13ba00000007"))
        for bad in [query[:-1], query + b"x", b"BEK2test"]:
            self.assertIsNone(discovery.offer(bad, 5050, 7))

    def test_content_intervals(self):
        data = dict(mode="mono", orientation="portrait", encoded=base64.b64encode(bytes(43200)).decode())
        for kind, seconds in [("photo", 3600), ("badge", 0), ("todo", 7200), ("memo", 14400)]:
            self.assertEqual(self.client.post("/api/send", json={**data, "kind":kind}).status_code, 200)
            self.assertEqual(self.client.get("/frame/meta?bat_mv=3800").json["sleep_sec"], seconds)
        self.client.post("/api/schedule", json={"kind":"todo", "sleep_sec":900})
        self.assertEqual(self.client.get("/frame/meta").json["sleep_sec"], 14400)
        self.client.post("/api/schedule", json={"pull_source":"playlist"})
        self.assertEqual(self.client.get("/frame/meta").json["sleep_sec"], 1800)
        item = self.client.post("/api/gallery/save", json={**data, "kind":"todo"}).json["item"]
        self.client.post(f"/api/gallery/{item['id']}/activate", json={})
        self.assertEqual(self.client.get("/frame/meta").json["sleep_sec"], 900)

    @patch.object(hk_calendar, "_refresh_at", float("inf"))
    def test_hk_midnight(self):
        before = dt.datetime(2026, 2, 16, 23, 58, tzinfo=hk_calendar.HK)
        with patch.object(studio, "hk_now", return_value=before), patch.object(hk_calendar, "hk_now", return_value=before):
            self.client.post("/api/schedule", json={"pull_source":"live_calendar"})
            first = self.client.get("/frame/meta?bat_mv=3800").json
            self.assertEqual(first["sleep_sec"], 120)
            self.assertEqual(first["calendar"]["epoch"], int(before.timestamp()))
        after = before + dt.timedelta(minutes=2)
        with patch.object(studio, "hk_now", return_value=after), patch.object(hk_calendar, "hk_now", return_value=after):
            second = self.client.get("/frame/meta?bat_mv=3800").json
            self.assertEqual(second["sleep_sec"], 86400)
            self.assertNotEqual(first["version"], second["version"])
            plan = hk_calendar.plan(after.date(), (480,720), "red", "", "")
            self.assertEqual(plan["days"][16]["full"], "正月初一")
            self.assertEqual(plan["days"][16]["name"], "農曆年初一")

    @patch.object(hk_calendar, "_refresh_at", float("inf"))
    def test_calendar_metadata(self):
        data = dict(mode="6color", orientation="landscape", kind="calendar",
                    event_title="香港", accent="blue",
                    encoded=base64.b64encode(bytes(172800)).decode())
        self.assertEqual(self.client.post("/api/send", json=data).status_code, 200)
        response = self.client.get("/frame/meta?bat_mv=3800")
        self.assertLess(len(response.data), 512)
        self.assertEqual(response.json["calendar"]["rotation"], 2)
        self.assertEqual(response.json["calendar"]["accent"], 5)
        self.client.post("/api/schedule", json={"kind":"calendar", "sleep_sec":3600})
        self.assertNotIn("calendar", self.client.get("/frame/meta?bat_mv=3800").json)
        self.client.post("/api/schedule", json={"kind":"calendar", "sleep_sec":"midnight"})
        for extra in ({"auto_daily_calendar":False}, {"kind":"photo"}):
            self.client.post("/api/send", json={**data, **extra})
            self.assertNotIn("calendar", self.client.get("/frame/meta?bat_mv=3800").json)

    def test_pages_and_local_share_editor(self):
        with self.client.get("/") as response:
            self.assertEqual(response.data, (studio.WEB / "index.html").read_bytes())
        for origin in ["https://ywhenry88.github.io", "https://other.invalid"]:
            r = self.client.options("/api/send", headers={"Origin": origin})
            self.assertEqual("Access-Control-Allow-Origin" in r.headers, origin.endswith("github.io"))

    def test_frame_roundtrip(self):
        for mode in ["qual", "fast", "6color", "mono"]:
            for orient in ["portrait", "portrait_180", "landscape", "landscape_180"]:
                with self.subTest(mode=mode, orientation=orient):
                    image = Image.new("RGB", (480, 720), "white")
                    image.paste("black", (0, 0, 156, 207))
                    frame = convert_image_full(image, mode=mode, orientation=orient, fit="stretch", dither="none")
                    body = dict(mode=mode, orientation=orient, label="Test",
                                encoded=base64.b64encode(frame["payload"]).decode())
                    result = self.client.post("/api/send", json=body)
                    self.assertEqual(result.status_code, 200, result.data[:100])
                    self.assertEqual(self.client.get("/frame/latest").data, frame["payload"])
                    with Image.open(studio.FRAME_PREVIEW) as saved:
                        self.assertEqual(saved.tobytes(), frame["preview"].tobytes())
        result = self.client.post("/api/gallery/save", json=body)
        self.assertEqual(result.status_code, 200, result.json)
        self.assertTrue(result.json["ok"])
        self.assertEqual(self.client.get("/api/gallery").json["items"][0]["title"], "Test")

    def test_task_sync(self):
        import zlib
        data = dict(kind="todo", mode="mono", orientation="portrait",
                    encoded=base64.b64encode(bytes(43200)).decode(),
                    tasks=[dict(text="Review", done=True), dict(text="會議", done=False)])
        for rows in [[], data["tasks"]*4, [{"text":"", "done":True}]]:
            self.assertEqual(self.client.post("/api/send", json={**data, "tasks":rows}).status_code, 400)
        result = self.client.post("/api/send", json=data)
        self.assertEqual(result.status_code, 200, result.data[:240])
        first = self.client.get("/frame/meta?bat_mv=3900")
        self.assertLess(len(first.data), 512)
        self.assertEqual(first.json["tasks"]["done"], 1)
        self.assertEqual(first.json["sleep_sec"], 7200)
        msg = dict(id=first.json["tasks"]["id"], changed=2, done=2)
        for _ in range(2):
            self.assertEqual(self.client.post("/frame/tasks", json=msg).status_code, 204)
        current = self.client.get("/frame/meta?bat_mv=3900").json
        self.assertEqual(current["tasks"]["done"], 3)
        self.assertEqual(current["tasks"]["crc"], zlib.crc32(self.client.get("/frame/latest").data))
        self.assertEqual(self.client.get("/frame/latest?v="+first.json["version"]).status_code, 409)
        self.assertEqual(self.client.post("/frame/tasks", json={**msg, "changed":8}).status_code, 400)
        self.client.post("/api/send", json=data)
        self.assertEqual(self.client.post("/frame/tasks", json=msg).status_code, 204)
        status = self.client.get("/api/pull_status").json
        self.assertFalse(status["tasks"]["rows"][1]["done"])
        self.assertTrue(status["previous_tasks"]["rows"][1]["done"])

    def test_invalid_frame_does_not_publish(self):
        for invalid in [b"short", bytes([255]) * 172800]:
            data = {"mode": "6color", "orientation": "portrait",
                    "encoded": base64.b64encode(invalid).decode()}
            self.assertEqual(self.client.post("/api/send", json=data).status_code, 400)
        self.assertFalse(studio.FRAME_BIN.exists())
