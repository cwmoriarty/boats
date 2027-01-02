#!/usr/bin/env python3
"""Provision a custom boat profile for the SailSight ESP32-P4 display.

Generates a validated microSD card bundle (`config.json`, `race_polar.csv`,
`race_scratch.csv`) matching `firmware/main/config/settings_json.c`, and can
optionally push the profile directly to a running display over HTTP/HTTPS.

Examples:
    # Write a microSD card bundle for a J/105 in Manchester Harbor
    python3 tools/setup_boat.py \\
        --venue manchester --mmsi 368123456 --phrf 90 \\
        --boat-name "Raptor" --sail-no "USA 412" --polar j105 \\
        --ais-proto signalk --ais-host 192.168.4.2 --ais-port 3000 \\
        --out-dir ./my_boat_sd

    # Push the same profile directly to a live display
    python3 tools/setup_boat.py \\
        --venue newport --mmsi 368123456 --phrf 84 \\
        --boat-name "Zephyr" --polar-csv ./zephyr_orc.csv \\
        --push http://sailsight.local --admin-pass <ap-password>
"""

import argparse
import base64
import http.server
import json
import os
import re
import ssl
import sys
import tempfile
import threading
import urllib.error
import urllib.request

VENUES = {
    "manchester": {
        "name": "Manchester Harbor & Salem Sound, MA",
        "center_lat": 42.5535,
        "center_lon": -70.7710,
        "tide_station": "8443970",
        "tz_name": "America/New_York",
        "tz_posix": "EST5EDT,M3.2.0,M11.1.0",
        "wx_zone": "ANZ251",
        "wx_buoy": "44013",
        "wx_obs": "KBVY",
    },
    "newport": {
        "name": "Newport & Narragansett Bay, RI",
        "center_lat": 41.4820,
        "center_lon": -71.3360,
        "tide_station": "8452660",
        "tz_name": "America/New_York",
        "tz_posix": "EST5EDT,M3.2.0,M11.1.0",
        "wx_zone": "ANZ236",
        "wx_buoy": "44097",
        "wx_obs": "KUUU",
    },
    "seattle": {
        "name": "Puget Sound & Elliott Bay, WA",
        "center_lat": 47.6005,
        "center_lon": -122.3550,
        "tide_station": "9447130",
        "tz_name": "America/Los_Angeles",
        "tz_posix": "PST8PDT,M3.2.0,M11.1.0",
        "wx_zone": "PZZ135",
        "wx_buoy": "46088",
        "wx_obs": "KSEA",
    },
}

POLAR_PRESETS = {
    "sabre36": (
        "Sabre 36-2",
        "twa/tws;6;8;10;12;14;16;20\n"
        "42;4.40;5.30;5.90;6.30;6.55;6.70;6.85\n"
        "52;5.00;5.95;6.50;6.85;7.05;7.20;7.35\n"
        "60;5.35;6.25;6.80;7.10;7.30;7.45;7.60\n"
        "75;5.65;6.55;7.05;7.35;7.55;7.70;7.95\n"
        "90;5.70;6.65;7.20;7.50;7.75;7.95;8.30\n"
        "110;5.60;6.55;7.15;7.55;7.85;8.15;8.65\n"
        "120;5.30;6.30;6.95;7.40;7.75;8.10;8.75\n"
        "135;4.80;5.85;6.55;7.10;7.50;7.90;8.65\n"
        "150;4.20;5.25;6.00;6.65;7.15;7.60;8.35\n"
        "180;3.60;4.55;5.30;6.00;6.55;7.05;7.85\n",
    ),
    "j105": (
        "J/105",
        "twa/tws;6;8;10;12;14;16;20\n"
        "40;4.75;5.65;6.25;6.60;6.80;6.95;7.05\n"
        "52;5.40;6.30;6.80;7.10;7.25;7.40;7.55\n"
        "60;5.75;6.60;7.05;7.35;7.55;7.70;7.90\n"
        "75;6.00;6.85;7.30;7.60;7.85;8.05;8.40\n"
        "90;6.05;6.95;7.45;7.80;8.10;8.45;9.10\n"
        "110;5.95;6.90;7.50;7.95;8.40;8.95;10.20\n"
        "120;5.75;6.75;7.40;7.90;8.45;9.10;10.65\n"
        "135;5.25;6.35;7.10;7.70;8.30;9.05;10.80\n"
        "150;4.65;5.75;6.55;7.25;7.90;8.60;10.15\n"
        "180;3.95;4.95;5.75;6.45;7.10;7.75;9.10\n",
    ),
    "tp52": (
        "TP52",
        "twa/tws;6;8;10;12;14;16;20\n"
        "38;6.60;7.60;8.30;8.75;9.00;9.15;9.35\n"
        "52;7.60;8.65;9.35;9.75;10.05;10.25;10.55\n"
        "60;8.05;9.10;9.75;10.20;10.55;10.85;11.30\n"
        "75;8.45;9.55;10.30;10.85;11.35;11.85;12.80\n"
        "90;8.60;9.85;10.75;11.50;12.25;13.10;14.80\n"
        "110;8.55;9.90;11.00;12.00;13.10;14.40;17.10\n"
        "120;8.30;9.70;10.90;12.05;13.30;14.80;18.00\n"
        "135;7.65;9.15;10.45;11.75;13.15;14.70;18.20\n"
        "150;6.75;8.25;9.60;10.95;12.35;13.85;17.20\n"
        "180;5.65;7.05;8.35;9.65;11.00;12.40;15.40\n",
    ),
}

HOST_RE = re.compile(r"^[A-Za-z0-9.-]*$")
ZONE_RE = re.compile(r"^[A-Z]{2}Z[0-9]{3}$")
ALNUM_RE = re.compile(r"^[A-Za-z0-9]*$")


def validate_config(cfg):
    """Validate config dict against firmware/main/config/settings_json.c rules."""
    errors = []
    if not HOST_RE.match(cfg.get("ais_host", "")) or len(cfg.get("ais_host", "")) >= 64:
        errors.append("ais_host must be < 64 chars of [A-Za-z0-9.-]")
    port = cfg.get("ais_port", 0)
    if not isinstance(port, int) or not (0 <= port <= 65535):
        errors.append("ais_port must be 0..65535")
    if cfg.get("net_proto") not in ("tcp", "udp", "signalk"):
        errors.append("net_proto must be tcp, udp, or signalk")
    tide = cfg.get("tide_station", "")
    if not tide.isdigit() or len(tide) >= 16:
        errors.append("tide_station must be digits only (< 16 chars)")
    for key, lo, hi in [
        ("center_lat", -90.0, 90.0),
        ("center_lon", -180.0, 180.0),
        ("brightness", 5, 100),
        ("own_mmsi", 0, 999999999),
        ("own_phrf", -200, 2000),
    ]:
        val = cfg.get(key)
        if not isinstance(val, (int, float)) or not (lo <= val <= hi):
            errors.append(f"{key} out of range [{lo}, {hi}]")
    wx_zone = cfg.get("wx_zone", "")
    if wx_zone and not ZONE_RE.match(wx_zone):
        errors.append("wx_zone must be empty or match [A-Z]{2}Z[0-9]{3}")
    for key in ("wx_buoy", "wx_obs"):
        val = cfg.get(key, "")
        if len(val) >= 8 or not ALNUM_RE.match(val):
            errors.append(f"{key} must be alphanumeric (< 8 chars)")
    if errors:
        raise ValueError("; ".join(errors))


def build_config(args):
    v = VENUES[args.venue]
    cfg = {
        "ais_host": args.ais_host,
        "ais_port": args.ais_port,
        "net_enabled": bool(args.ais_host or args.ais_proto == "udp"),
        "net_proto": args.ais_proto,
        "sdr_enabled": args.sdr,
        "sdr_gain": -2,
        "sdr_ppm": 0.0,
        "sdr_bias_tee": False,
        "tide_station": args.tide_station or v["tide_station"],
        "tz_name": v["tz_name"],
        "tz_posix": v["tz_posix"],
        "center_lat": args.lat if args.lat is not None else v["center_lat"],
        "center_lon": args.lon if args.lon is not None else v["center_lon"],
        "zoom_index": 1,
        "brightness": args.brightness,
        "wx_zone": args.wx_zone if args.wx_zone is not None else v["wx_zone"],
        "wx_buoy": args.wx_buoy if args.wx_buoy is not None else v["wx_buoy"],
        "wx_obs": args.wx_obs if args.wx_obs is not None else v["wx_obs"],
        "own_mmsi": args.mmsi,
        "own_phrf": args.phrf,
    }
    if args.wifi_ssid:
        cfg["wifi_ssid"] = args.wifi_ssid
        cfg["wifi_password"] = args.wifi_pass or ""
    validate_config(cfg)
    return cfg


def build_polar_csv(args):
    if args.polar_csv:
        with open(args.polar_csv, "r", encoding="utf-8") as f:
            txt = f.read().strip()
        if not txt:
            raise ValueError(f"polar file is empty: {args.polar_csv}")
        cls = args.boat_class or os.path.splitext(os.path.basename(args.polar_csv))[0]
        return cls, txt + "\n"
    cls, txt = POLAR_PRESETS[args.polar]
    return args.boat_class or cls, txt


def build_scratch_csv(args, boat_class):
    if args.scratch_csv:
        with open(args.scratch_csv, "r", encoding="utf-8") as f:
            txt = f.read().strip()
        if not txt:
            raise ValueError(f"scratch sheet is empty: {args.scratch_csv}")
        return txt + "\n"
    if args.boat_name or args.sail_no:
        name = (args.boat_name or "Own Boat").replace(",", " ")
        sail = (args.sail_no or "USA 1").replace(",", " ")
        cls = (boat_class or "Sailing").replace(",", " ")
        mmsi_str = str(args.mmsi) if args.mmsi else ""
        return (
            "SailNo,BoatName,Class,PHRF,MMSI\n"
            f"{sail},{name},{cls},{args.phrf},{mmsi_str}\n"
        )
    return None


def http_post(url, body_bytes, content_type, admin_pass=None, insecure=False):
    headers = {"Content-Type": content_type}
    if admin_pass:
        tok = base64.b64encode(f"admin:{admin_pass}".encode("utf-8")).decode("ascii")
        headers["Authorization"] = f"Basic {tok}"
    req = urllib.request.Request(url, data=body_bytes, headers=headers, method="POST")
    ctx = None
    if url.startswith("https://") and insecure:
        ctx = ssl._create_unverified_context()
    with urllib.request.urlopen(req, timeout=10, context=ctx) as resp:
        return resp.status, resp.read().decode("utf-8", errors="replace")


def push_to_display(base_url, cfg, polar_class, polar_csv, scratch_csv, admin_pass, insecure):
    base = base_url.rstrip("/")
    api_cfg = dict(cfg)
    wifi_ssid = api_cfg.pop("wifi_ssid", None)
    wifi_password = api_cfg.pop("wifi_password", None)
    st, txt = http_post(
        f"{base}/api/config",
        json.dumps(api_cfg).encode("utf-8"),
        "application/json",
        admin_pass=admin_pass,
        insecure=insecure,
    )
    print(f"POST /api/config -> HTTP {st}: {txt.strip()[:120]}")

    if wifi_ssid:
        st, txt = http_post(
            f"{base}/api/wifi",
            json.dumps({"ssid": wifi_ssid, "password": wifi_password or ""}).encode("utf-8"),
            "application/json",
            admin_pass=admin_pass,
            insecure=insecure,
        )
        print(f"POST /api/wifi -> HTTP {st}: {txt.strip()[:120]}")

    if polar_csv:
        st, txt = http_post(
            f"{base}/api/polars",
            json.dumps({"boat_class": polar_class, "csv": polar_csv}).encode("utf-8"),
            "application/json",
            admin_pass=admin_pass,
            insecure=insecure,
        )
        print(f"POST /api/polars ({polar_class}) -> HTTP {st}: {txt.strip()[:120]}")

    if scratch_csv:
        st, txt = http_post(
            f"{base}/api/scratch_sheet",
            json.dumps({"csv": scratch_csv, "replace": False}).encode("utf-8"),
            "application/json",
            admin_pass=admin_pass,
            insecure=insecure,
        )
        print(f"POST /api/scratch_sheet -> HTTP {st}: {txt.strip()[:120]}")


def run_self_test():
    with tempfile.TemporaryDirectory() as tmp:
        for venue in VENUES:
            for polar in POLAR_PRESETS:
                ns = argparse.Namespace(
                    venue=venue,
                    mmsi=368123456,
                    phrf=96,
                    boat_name="Test Boat",
                    sail_no="USA 99",
                    boat_class=None,
                    polar=polar,
                    polar_csv=None,
                    scratch_csv=None,
                    ais_proto="signalk",
                    ais_host="192.168.4.2",
                    ais_port=3000,
                    wifi_ssid=None,
                    wifi_pass=None,
                    tide_station=None,
                    lat=None,
                    lon=None,
                    wx_zone=None,
                    wx_buoy=None,
                    wx_obs=None,
                    brightness=100,
                    sdr=True,
                )
                cfg = build_config(ns)
                cls, pcsv = build_polar_csv(ns)
                scsv = build_scratch_csv(ns, cls)
                out_dir = os.path.join(tmp, f"{venue}_{polar}")
                os.makedirs(out_dir, exist_ok=True)
                with open(os.path.join(out_dir, "config.json"), "w", encoding="utf-8") as f:
                    json.dump(cfg, f, indent=2)
                with open(os.path.join(out_dir, "race_polar.csv"), "w", encoding="utf-8") as f:
                    f.write(pcsv)
                if scsv:
                    with open(os.path.join(out_dir, "race_scratch.csv"), "w", encoding="utf-8") as f:
                        f.write(scsv)
                assert os.path.getsize(os.path.join(out_dir, "config.json")) > 100
                assert "twa/tws;" in pcsv
                assert "368123456" in scsv

        wifi_ns = argparse.Namespace(
            venue="manchester",
            mmsi=368123456,
            phrf=96,
            boat_name="Test Boat",
            sail_no="USA 99",
            boat_class=None,
            polar="j105",
            polar_csv=None,
            scratch_csv=None,
            ais_proto="signalk",
            ais_host="192.168.4.2",
            ais_port=3000,
            wifi_ssid="HarborNet",
            wifi_pass="secret123",
            tide_station=None,
            lat=None,
            lon=None,
            wx_zone=None,
            wx_buoy=None,
            wx_obs=None,
            brightness=100,
            sdr=True,
        )
        wifi_cfg = build_config(wifi_ns)
        assert wifi_cfg["wifi_ssid"] == "HarborNet"
        assert wifi_cfg["wifi_password"] == "secret123"
        assert "wifi_pass" not in wifi_cfg
        cls, pcsv = build_polar_csv(wifi_ns)
        scsv = build_scratch_csv(wifi_ns, cls)

        seen = []

        class _MockHandler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(length)
                seen.append((self.path, self.headers.get("Content-Type"), json.loads(body)))
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(b'{"ok":true}')

            def log_message(self, fmt, *args):
                pass

        srv = http.server.HTTPServer(("127.0.0.1", 0), _MockHandler)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            push_to_display(f"http://127.0.0.1:{srv.server_port}", wifi_cfg, cls, pcsv, scsv, None, False)
        finally:
            srv.shutdown()
            srv.server_close()

        assert [r[0] for r in seen] == ["/api/config", "/api/wifi", "/api/polars", "/api/scratch_sheet"]
        assert all(r[1] == "application/json" for r in seen)
        assert "wifi_ssid" not in seen[0][2] and "wifi_password" not in seen[0][2]
        assert seen[1][2] == {"ssid": "HarborNet", "password": "secret123"}
        assert seen[2][2]["boat_class"] == cls and "twa/tws;" in seen[2][2]["csv"]
        assert seen[3][2] == {"csv": scsv, "replace": False}
    print("setup_boat self-test passed (all venues & polar presets validated)")


def main():
    p = argparse.ArgumentParser(description="Generate or push a SailSight boat setup profile.")
    p.add_argument("--venue", choices=sorted(VENUES.keys()), default="manchester", help="Home venue preset")
    p.add_argument("--mmsi", type=int, default=0, help="Own vessel 9-digit MMSI (0 = auto)")
    p.add_argument("--phrf", type=int, default=108, help="Own vessel PHRF rating in sec/nm")
    p.add_argument("--boat-name", type=str, default="", help="Own vessel name (for scratch sheet)")
    p.add_argument("--sail-no", type=str, default="", help="Own vessel sail number")
    p.add_argument("--boat-class", type=str, default="", help="Boat class label for polars")
    p.add_argument("--polar", choices=sorted(POLAR_PRESETS.keys()), default="sabre36", help="Built-in hull polar preset")
    p.add_argument("--polar-csv", type=str, default=None, help="Path to custom ORC ';' or comma CSV polar table")
    p.add_argument("--scratch-csv", type=str, default=None, help="Path to YachtScoring/Clubspot CSV or TSV scratch sheet")
    p.add_argument("--ais-proto", choices=["tcp", "udp", "signalk"], default="tcp", help="Boat instrument feed protocol")
    p.add_argument("--ais-host", type=str, default="", help="AIS/Signal K server IP or hostname")
    p.add_argument("--ais-port", type=int, default=10110, help="AIS/Signal K server port (default 10110; Signal K is usually 3000)")
    p.add_argument("--wifi-ssid", type=str, default=None, help="Optional boat/harbor Wi-Fi SSID (applied once on boot)")
    p.add_argument("--wifi-pass", type=str, default=None, help="Optional Wi-Fi password")
    p.add_argument("--tide-station", type=str, default=None, help="Override NOAA CO-OPS tide station ID")
    p.add_argument("--lat", type=float, default=None, help="Override chart center latitude")
    p.add_argument("--lon", type=float, default=None, help="Override chart center longitude")
    p.add_argument("--wx-zone", type=str, default=None, help="Override NOAA marine forecast zone (e.g. ANZ251)")
    p.add_argument("--wx-buoy", type=str, default=None, help="Override NDBC buoy ID (e.g. 44013)")
    p.add_argument("--wx-obs", type=str, default=None, help="Override NWS observation station (e.g. KBVY)")
    p.add_argument("--brightness", type=int, default=100, help="Display brightness (5..100)")
    p.add_argument("--sdr", action=argparse.BooleanOptionalAction, default=True, help="Enable USB RTL-SDR AIS decoding")
    p.add_argument("--out-dir", type=str, default=None, help="Write microSD card files (config.json, race_polar.csv, race_scratch.csv)")
    p.add_argument("--push", type=str, default=None, help="Push profile to a live display URL (e.g. http://sailsight.local)")
    p.add_argument("--admin-pass", type=str, default=None, help="Display AP password for HTTP Basic Auth when using --push")
    p.add_argument("--insecure", action="store_true", help="Skip TLS verification when pushing to an unpaired https:// display")
    p.add_argument("--self-test", action="store_true", help="Run built-in validation tests and exit")
    args = p.parse_args()

    if args.self_test:
        run_self_test()
        return

    cfg = build_config(args)
    polar_class, polar_csv = build_polar_csv(args)
    scratch_csv = build_scratch_csv(args, polar_class)

    if not args.out_dir and not args.push:
        print(json.dumps(cfg, indent=2))
        print("\nTip: pass --out-dir ./sd_card to write microSD files, or --push http://sailsight.local to upload live.")
        return

    if args.out_dir:
        os.makedirs(args.out_dir, exist_ok=True)
        cfg_path = os.path.join(args.out_dir, "config.json")
        with open(cfg_path, "w", encoding="utf-8") as f:
            json.dump(cfg, f, indent=2)
            f.write("\n")
        polar_path = os.path.join(args.out_dir, "race_polar.csv")
        with open(polar_path, "w", encoding="utf-8") as f:
            f.write(polar_csv)
        written = [cfg_path, polar_path]
        if scratch_csv:
            scratch_path = os.path.join(args.out_dir, "race_scratch.csv")
            with open(scratch_path, "w", encoding="utf-8") as f:
                f.write(scratch_csv)
            written.append(scratch_path)
        print("Wrote microSD card profile files:")
        for w in written:
            print(f"  {w}")

    if args.push:
        try:
            push_to_display(args.push, cfg, polar_class, polar_csv, scratch_csv, args.admin_pass, args.insecure)
        except urllib.error.URLError as e:
            sys.exit(f"Failed to push to {args.push}: {e}")


if __name__ == "__main__":
    main()
