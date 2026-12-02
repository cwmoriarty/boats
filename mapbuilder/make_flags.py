#!/usr/bin/env python3
"""Download the country flags the AIS display shows beside ships.

The display works out a ship's country from its MMSI and shows the flag in the
vessel list and on the vessel's detail screen, if the flag image is on the
microSD card. This writes them, one 32x24 PNG per country, to

    <out>/flags/lr.png, us.png, ...
    <out>/flags.zip             the same files, ready to upload on the
                                display's web page (Map section)

Upload flags.zip, or copy the flags folder to the root of the display's
microSD card (next to ais_map). Without it the display shows the 2-letter
country code instead.

The flags come from flagcdn.com (public domain, from Wikimedia Commons). The
country list is read from the firmware (components/ais/ais.c), so it stays in
step with what the display looks for. Needs Pillow (pip install -r requirements.txt).

Example:
    python3 make_flags.py -o seattle/
"""

import argparse
import io
import os
import re
import sys
import time
import urllib.request
import zipfile

try:
    from PIL import Image
except ImportError:
    sys.exit("make_flags.py needs Pillow: pip install -r requirements.txt")

HERE = os.path.dirname(os.path.abspath(__file__))
AIS_C = os.path.join(HERE, "..", "firmware", "components", "ais", "ais.c")
URL = "https://flagcdn.com/32x24/{}.png"
BG = (0x0D, 0x1B, 0x2A)  # UI_COLOR_BG on the ESP32 LVGL vessel list


def parse_bg(text):
    s = text.strip().lstrip("#")
    if len(s) != 6 or any(c not in "0123456789abcdefABCDEF" for c in s):
        raise argparse.ArgumentTypeError("--bg must be a 6-digit hex RGB colour (e.g. 0d1b2a)")
    return (int(s[0:2], 16), int(s[2:4], 16), int(s[4:6], 16))


def iso_codes(path):
    with open(path, encoding="utf-8") as f:
        src = f.read()
    return sorted(set(re.findall(r'\{\d+, \d+, "([a-z]{2})", "[^"]+"\}', src)))


def fetch_flag_rgba(iso, retries=3):
    last_err = None
    for attempt in range(1, retries + 1):
        try:
            req = urllib.request.Request(URL.format(iso), headers={"User-Agent": "ais-display-flags"})
            with urllib.request.urlopen(req, timeout=30) as r:
                return Image.open(io.BytesIO(r.read())).convert("RGBA")
        except Exception as e:  # noqa: BLE001
            last_err = e
            if attempt < retries:
                time.sleep(1.5 * attempt)
    raise last_err


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-o", "--out", required=True, help="output directory (gets a flags/ folder)")
    ap.add_argument("--bg", type=parse_bg, default=BG, help="matte RGB hex colour for transparent pixels (default 0d1b2a)")
    args = ap.parse_args()

    codes = iso_codes(AIS_C)
    if not codes:
        sys.exit(f"no country codes found in {AIS_C}")
    out = os.path.join(args.out, "flags")
    os.makedirs(out, exist_ok=True)
    failed = []
    written = []
    for i, iso in enumerate(codes, 1):
        print(f"\r{i}/{len(codes)} {iso}", end="", flush=True)
        try:
            img = fetch_flag_rgba(iso)
        except Exception as e:  # noqa: BLE001 - report and carry on with the rest
            failed.append(f"{iso} ({e})")
            continue
        flat = Image.new("RGB", img.size, args.bg)
        flat.paste(img, mask=img.split()[3])
        name = iso + ".png"
        flat.save(os.path.join(out, name), optimize=True)
        written.append(name)
    if not written:
        print()
        sys.exit("failed to download any flags; not writing an empty flags.zip")
    # Uncompressed: the display unpacks the upload as it arrives (PNGs don't shrink anyway).
    zip_path = os.path.join(args.out, "flags.zip")
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_STORED, allowZip64=False) as z:
        for name in sorted(written):
            z.write(os.path.join(out, name), name)
    print(f"\r{len(written)} flags written to {out} and {zip_path}")
    if failed:
        print("failed: " + ", ".join(failed))


if __name__ == "__main__":
    main()
