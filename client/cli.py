#!/usr/bin/env python3
"""
CLI tool for 3.7" Blu-Eink Wi-Fi Push firmware.

Examples:
  python cli.py push photo.jpg --host 192.168.1.50 --mode qual
  python cli.py preview photo.jpg -o preview.png --mode qual
  python cli.py status --host 192.168.1.50
  python cli.py clear --host 192.168.1.50
  python cli.py sleep --host 192.168.1.50
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import requests
from PIL import Image

from dither import convert_image


def _base_url(host: str) -> str:
    host = host.strip().rstrip("/")
    if not host.startswith(("http://", "https://")):
        return f"http://{host}"
    return host


def cmd_push(args: argparse.Namespace) -> int:
    img_path = Path(args.image)
    if not img_path.is_file():
        print(f"Error: file not found: {img_path}", file=sys.stderr)
        return 1

    print(f"Converting {img_path.name} (mode={args.mode}, fit={args.fit}, dither={args.dither})...")
    with Image.open(img_path) as img:
        payload, preview = convert_image(
            img,
            mode=args.mode,
            fit=args.fit,
            rotate=args.rotate,
            dither=args.dither,
            brightness=args.brightness,
            contrast=args.contrast,
            saturation=args.saturation,
        )

    if args.save_preview:
        preview.save(args.save_preview)
        print(f"Saved preview to {args.save_preview}")

    url = f"{_base_url(args.host)}/display?mode={args.mode}"
    print(f"Uploading {len(payload):,} bytes to {url} ...")
    resp = requests.post(
        url,
        data=payload,
        headers={"Content-Type": "application/octet-stream"},
        timeout=150,
    )
    resp.raise_for_status()
    print("Done:", json.dumps(resp.json(), indent=2))
    return 0


def cmd_preview(args: argparse.Namespace) -> int:
    img_path = Path(args.image)
    if not img_path.is_file():
        print(f"Error: file not found: {img_path}", file=sys.stderr)
        return 1

    with Image.open(img_path) as img:
        payload, preview = convert_image(
            img,
            mode=args.mode,
            fit=args.fit,
            rotate=args.rotate,
            dither=args.dither,
            brightness=args.brightness,
            contrast=args.contrast,
            saturation=args.saturation,
        )

    out_path = Path(args.output)
    preview.save(out_path)
    print(f"Saved {args.mode} preview to {out_path} (payload size: {len(payload):,} bytes)")
    return 0


def cmd_status(args: argparse.Namespace) -> int:
    resp = requests.get(f"{_base_url(args.host)}/status", timeout=10)
    resp.raise_for_status()
    print(json.dumps(resp.json(), indent=2))
    return 0


def cmd_clear(args: argparse.Namespace) -> int:
    resp = requests.post(f"{_base_url(args.host)}/clear", timeout=120)
    resp.raise_for_status()
    print(json.dumps(resp.json(), indent=2))
    return 0


def cmd_sleep(args: argparse.Namespace) -> int:
    resp = requests.post(f"{_base_url(args.host)}/sleep", timeout=10)
    resp.raise_for_status()
    print(json.dumps(resp.json(), indent=2))
    return 0


def _add_image_args(p: argparse.ArgumentParser) -> None:
    p.add_argument("image", help="Path to input image (PNG/JPG/WebP/BMP)")
    p.add_argument("--mode", choices=["qual", "fast", "6color", "mono"], default="qual")
    p.add_argument("--fit", choices=["cover", "contain", "stretch"], default="cover")
    p.add_argument("--rotate", choices=["auto", "0", "90", "180", "270"], default="auto")
    p.add_argument("--dither", choices=["floyd", "bayer", "none"], default="floyd")
    p.add_argument("--brightness", type=float, default=1.0)
    p.add_argument("--contrast", type=float, default=1.0)
    p.add_argument("--saturation", type=float, default=1.0)


def main() -> int:
    parser = argparse.ArgumentParser(description="3.7\" Blu-Eink Wi-Fi Push CLI")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_push = sub.add_parser("push", help="Convert and push an image to the E-ink display")
    _add_image_args(p_push)
    p_push.add_argument("--host", required=True, help="ESP32-S3 IP or hostname (e.g. 192.168.1.50)")
    p_push.add_argument("--save-preview", help="Optional path to save the dithered preview PNG")
    p_push.set_defaults(func=cmd_push)

    p_prev = sub.add_parser("preview", help="Generate a local dithered preview PNG")
    _add_image_args(p_prev)
    p_prev.add_argument("-o", "--output", default="preview.png", help="Output PNG path")
    p_prev.set_defaults(func=cmd_preview)

    for name, fn, help_text in [
        ("status", cmd_status, "Query device battery, Wi-Fi RSSI, and settings"),
        ("clear", cmd_clear, "Clear the E-ink display to white"),
        ("sleep", cmd_sleep, "Put the E-ink and ESP32-S3 into deep sleep"),
    ]:
        p = sub.add_parser(name, help=help_text)
        p.add_argument("--host", required=True, help="ESP32-S3 IP or hostname")
        p.set_defaults(func=fn)

    args = parser.parse_args()
    try:
        return args.func(args)
    except requests.RequestException as exc:
        print(f"Network error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
