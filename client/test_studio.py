"""Run with python -m unittest discover -s client."""
import base64
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from PIL import Image

import discovery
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

    def test_invalid_frame_does_not_publish(self):
        for invalid in [b"short", bytes([255]) * 172800]:
            data = {"mode": "6color", "orientation": "portrait",
                    "encoded": base64.b64encode(invalid).decode()}
            self.assertEqual(self.client.post("/api/send", json=data).status_code, 400)
        self.assertFalse(studio.FRAME_BIN.exists())
