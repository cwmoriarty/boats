#!/usr/bin/env python3
"""Deterministically pack gzipped companion web assets for ESP32 flash embedding."""

import argparse
import gzip
import io
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC_DIR = ROOT / "tools" / "web_preview"
DST_DIR = ROOT / "firmware" / "main" / "web"

ASSETS = [
    ("phone.html", "phone.html.gz"),
    ("shared.js", "shared.js.gz"),
    ("icon.svg", "icon.svg.gz"),
]


def compress_deterministic(raw: bytes) -> bytes:
    buf = io.BytesIO()
    with gzip.GzipFile(filename="", mode="wb", fileobj=buf, compresslevel=9, mtime=0) as gz:
        gz.write(raw)
    return buf.getvalue()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify that firmware/main/web/*.gz match tools/web_preview/* without writing.",
    )
    args = parser.parse_args()

    DST_DIR.mkdir(parents=True, exist_ok=True)
    total_raw = 0
    total_gz = 0
    stale = []

    for src_name, dst_name in ASSETS:
        src_path = SRC_DIR / src_name
        dst_path = DST_DIR / dst_name
        if not src_path.is_file():
            print(f"ERROR: missing source asset {src_path}", file=sys.stderr)
            return 1

        raw = src_path.read_bytes()
        packed = compress_deterministic(raw)
        total_raw += len(raw)
        total_gz += len(packed)

        if args.check:
            if not dst_path.is_file() or dst_path.read_bytes() != packed:
                stale.append(dst_name)
        else:
            dst_path.write_bytes(packed)
            print(f"Packed {dst_name:16s} {len(raw):7d} B -> {len(packed):6d} B")

    if args.check:
        if stale:
            print(
                f"ERROR: stale or missing packed assets ({', '.join(stale)}). "
                "Run: python3 tools/pack_esp_web.py",
                file=sys.stderr,
            )
            return 1
        print(f"OK: packed ESP32 web assets up to date ({total_gz} B gzipped from {total_raw} B)")
    else:
        print(f"Total: {total_raw} B -> {total_gz} B ({total_gz / 1024:.1f} KiB in flash)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
