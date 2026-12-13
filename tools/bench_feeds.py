#!/usr/bin/env python3
"""NMEA 0183 & Signal K end-to-end bench test harness for SailSight.

Modes:
  1. Default (`python3 tools/bench_feeds.py`):
     Runs an automated end-to-end bench test:
     - Starts a local Signal K v1 WebSocket server streaming own-ship GPS,
       wind oscillations/tacks, and a competitor AIS target.
     - Launches `tools/race_sim.py --signalk-in` and verifies `/api/race`
       ingests the live Signal K wind and vessel positions.
     - Feeds a mixed NMEA 0183 (!AIVDM/!AIVDO) + Signal K JSON stream into
       `firmware/test/host/build/bench_race_feed --stdin` (when compiled)
       to verify the C firmware parser and race handicap engine end-to-end.

  2. Interactive bench server (`--serve-signalk 3000` or `--serve-nmea 10110`):
     Streams continuous synthetic boat instruments over TCP/WebSocket so you
     can point a real Waveshare ESP32-P4 display at your laptop on the bench.
"""

import argparse
import base64
import hashlib
import json
import math
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.request

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def ws_encode_text(text):
    data = text.encode("utf-8")
    n = len(data)
    if n < 126:
        hdr = bytes([0x81, n])
    elif n < 65536:
        hdr = struct.pack("!BBH", 0x81, 126, n)
    else:
        hdr = struct.pack("!BBQ", 0x81, 127, n)
    return hdr + data


def make_signalk_hello(own_mmsi=368000001):
    return json.dumps({
        "name": "sailsight-bench-sk",
        "version": "1.7.0",
        "self": f"vessels.urn:mrn:imo:mmsi:{own_mmsi}",
    })


def make_signalk_tick(step, own_mmsi=368000001, comp_mmsi=368000002):
    twd_deg = (185.0 + 6.0 * math.sin(step * 0.35)) % 360.0
    tws_kn = 13.5 + 1.5 * math.cos(step * 0.25)
    own_lat = 42.5535 + step * 0.00025
    own_lon = -70.7710 + step * 0.00010
    own_sog_kn = 6.4
    own_cog_deg = 42.0 if (step % 20) < 10 else 318.0

    comp_lat = 42.5528 + step * 0.00027
    comp_lon = -70.7718 + step * 0.00008
    comp_sog_kn = 6.9
    comp_cog_deg = 40.0

    own_delta = json.dumps({
        "context": f"vessels.urn:mrn:imo:mmsi:{own_mmsi}",
        "updates": [{
            "values": [
                {"path": "navigation.position", "value": {"latitude": own_lat, "longitude": own_lon}},
                {"path": "navigation.speedOverGround", "value": round(own_sog_kn * 0.514444, 3)},
                {"path": "navigation.courseOverGroundTrue", "value": round(math.radians(own_cog_deg), 4)},
                {"path": "navigation.headingTrue", "value": round(math.radians(own_cog_deg), 4)},
                {"path": "environment.wind.directionTrue", "value": round(math.radians(twd_deg), 4)},
                {"path": "environment.wind.speedTrue", "value": round(tws_kn * 0.514444, 3)},
            ]
        }],
    })
    comp_delta = json.dumps({
        "context": f"vessels.urn:mrn:imo:mmsi:{comp_mmsi}",
        "updates": [{
            "values": [
                {"path": "navigation.position", "value": {"latitude": comp_lat, "longitude": comp_lon}},
                {"path": "navigation.speedOverGround", "value": round(comp_sog_kn * 0.514444, 3)},
                {"path": "navigation.courseOverGroundTrue", "value": round(math.radians(comp_cog_deg), 4)},
            ]
        }],
    })
    return [own_delta, comp_delta]


class SignalKBenchServer:
    def __init__(self, host="127.0.0.1", port=0):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind((host, port))
        self.sock.listen(4)
        self.sock.settimeout(0.5)
        self.port = self.sock.getsockname()[1]
        self.stop_ev = threading.Event()
        self.clients_served = 0
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)

    def start(self):
        self.thread.start()

    def stop(self):
        self.stop_ev.set()
        try:
            self.sock.close()
        except OSError:
            pass
        self.thread.join(timeout=2.0)

    def _accept_loop(self):
        while not self.stop_ev.is_set():
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            self.clients_served += 1
            threading.Thread(target=self._handle_client, args=(conn,), daemon=True).start()

    def _handle_client(self, conn):
        try:
            conn.settimeout(2.0)
            req = conn.recv(2048).decode("utf-8", errors="replace")
            ws_mode = "Upgrade: websocket" in req or "upgrade: websocket" in req.lower()
            if ws_mode:
                key = ""
                for line in req.splitlines():
                    if line.lower().startswith("sec-websocket-key:"):
                        key = line.split(":", 1)[1].strip()
                        break
                accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode("ascii")).digest()).decode("ascii")
                resp = (
                    "HTTP/1.1 101 Switching Protocols\r\n"
                    "Upgrade: websocket\r\n"
                    "Connection: Upgrade\r\n"
                    f"Sec-WebSocket-Accept: {accept}\r\n\r\n"
                )
                conn.sendall(resp.encode("ascii"))
                conn.sendall(ws_encode_text(make_signalk_hello()))
            else:
                conn.sendall((make_signalk_hello() + "\n").encode("utf-8"))

            step = 0
            while not self.stop_ev.is_set():
                for msg in make_signalk_tick(step):
                    payload = ws_encode_text(msg) if ws_mode else (msg + "\n").encode("utf-8")
                    conn.sendall(payload)
                step += 1
                time.sleep(0.25)
        except OSError:
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass


def pick_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_automated_bench():
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    sk_srv = SignalKBenchServer("127.0.0.1", 0)
    sk_srv.start()

    web_port = pick_free_port()
    nmea_port = pick_free_port()
    proc = subprocess.Popen(
        [
            sys.executable,
            os.path.join(repo_root, "tools", "race_sim.py"),
            "--web", str(web_port),
            "--port", str(nmea_port),
            "--udp", str(nmea_port),
            "--signalk-in", f"127.0.0.1:{sk_srv.port}",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        cwd=repo_root,
    )
    try:
        state = None
        deadline = time.time() + 10.0
        while time.time() < deadline:
            if proc.poll() is not None:
                err = proc.stderr.read().decode("utf-8", errors="replace")
                raise RuntimeError(f"race_sim.py exited early ({proc.returncode}): {err}")
            try:
                with urllib.request.urlopen(f"http://127.0.0.1:{web_port}/api/race", timeout=1.5) as r:
                    data = json.loads(r.read().decode("utf-8"))
                    if sk_srv.clients_served > 0 and data.get("fleet") and data.get("tws", 0) >= 11.5:
                        state = data
                        break
            except Exception:
                pass
            time.sleep(0.25)

        if state is None:
            raise RuntimeError("Timed out waiting for race_sim.py to ingest Signal K feed")
        assert 170.0 <= state["twd"] <= 200.0, f"Unexpected TWD: {state['twd']}"
        assert 11.5 <= state["tws"] <= 16.0, f"Unexpected TWS: {state['tws']}"
        print(
            f"OK: race_sim.py ingested live Signal K WebSocket "
            f"(TWD={state['twd']:.1f} deg, TWS={state['tws']:.1f} kn, fleet={len(state['fleet'])})"
        )
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.kill()
        sk_srv.stop()

    # Pipe a mixed Signal K + AIS stream into the C firmware host bench binary if built.
    c_bench = os.path.join(repo_root, "firmware", "test", "host", "build", "bench_race_feed")
    if os.path.isfile(c_bench) and os.access(c_bench, os.X_OK):
        stream_lines = [make_signalk_hello()]
        for step in range(8):
            stream_lines.extend(make_signalk_tick(step))
        # Add a real !AIVDM Class A position report sentence
        stream_lines.append("!AIVDM,1,1,,A,15RTgt0PAso;90TKcjM8h6g208CQ,0*4A")
        res = subprocess.run(
            [c_bench, "--stdin"],
            input="\n".join(stream_lines) + "\n",
            text=True,
            capture_output=True,
            check=True,
        )
        summary = json.loads(res.stdout.strip())
        assert summary["sk_msgs"] >= 15, f"Expected >= 15 Signal K msgs, got {summary}"
        assert summary["ais_msgs"] >= 1, f"Expected >= 1 AIS msg, got {summary}"
        assert summary["fleet"] >= 3, f"Expected >= 3 fleet boats, got {summary}"
        print(f"OK: C bench_race_feed processed mixed Signal K + AIS stream: {summary}")
    else:
        print("Note: build/bench_race_feed not built yet; run firmware/test/host/run_tests.sh to include C stream check.")


def main():
    p = argparse.ArgumentParser(description="SailSight NMEA 0183 & Signal K bench test harness")
    p.add_argument("--serve-signalk", type=int, default=None, help="Run continuous Signal K bench server on PORT for ESP32 testing")
    args = p.parse_args()

    if args.serve_signalk is not None:
        srv = SignalKBenchServer("0.0.0.0", args.serve_signalk)
        srv.start()
        print(f"Serving Signal K WebSocket bench feed on 0.0.0.0:{srv.port} (Ctrl+C to stop)...")
        try:
            while True:
                time.sleep(1.0)
        except KeyboardInterrupt:
            srv.stop()
        return

    run_automated_bench()


if __name__ == "__main__":
    main()
