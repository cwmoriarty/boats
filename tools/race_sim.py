#!/usr/bin/env python3
"""Sailing Race & Handicap Simulator for krbaker/boats.

Simulates a local sailing race with a starting line, windward/leeward marks,
and a fleet of competing boats with different PHRF handicap ratings.

Broadcasts:
- NMEA 0183 over TCP port 10110 (and/or UDP port 10110)
- Own-ship sentences (!AIVDO and $GPRMC)
- Competitor sentences (!AIVDM Class A/B)
- Mark / Aid to Navigation sentences (!AIVDM Type 21 AtoN)
- Live HTTP polling visualizer dashboard on port 8088

Usage:
    python3 tools/race_sim.py --lat 47.6005 --lon -122.3550 --port 10110 --web 8088
"""

import argparse
from collections import OrderedDict, deque
import csv
import datetime
import html
import http.server
import io
import ipaddress
import json
import math
import os
import random
import socket
import struct
import sys
import threading
import time
import urllib.parse
import urllib.request

from ais_codec import Bits, checksum, make_rmc_sentence, nmea_sentences, verify_checksum


# ---------------------------------------------------------------------------
# Geo & Sailing Maths
# ---------------------------------------------------------------------------

EARTH_RADIUS_NM = 3440.065
METERS_PER_NM = 1852.0


def geo_distance_nm(lat1, lon1, lat2, lon2):
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dlat = math.radians(lat2 - lat1)
    dlon = math.radians(((lon2 - lon1 + 540.0) % 360.0) - 180.0)
    a = math.sin(dlat / 2.0) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dlon / 2.0) ** 2
    a = max(0.0, min(1.0, a))
    return 2.0 * EARTH_RADIUS_NM * math.atan2(math.sqrt(a), math.sqrt(1.0 - a))


def geo_bearing_deg(lat1, lon1, lat2, lon2):
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dlon = math.radians(((lon2 - lon1 + 540.0) % 360.0) - 180.0)
    y = math.sin(dlon) * math.cos(p2)
    x = math.cos(p1) * math.sin(p2) - math.sin(p1) * math.cos(p2) * math.cos(dlon)
    b = math.degrees(math.atan2(y, x))
    return (b + 360.0) % 360.0


def geo_project(lat, lon, brg_deg, dist_nm):
    p1 = math.radians(lat)
    l1 = math.radians(lon)
    brg = math.radians(brg_deg)
    d = dist_nm / EARTH_RADIUS_NM
    sin_p2 = max(-1.0, min(1.0, math.sin(p1) * math.cos(d) + math.cos(p1) * math.sin(d) * math.cos(brg)))
    p2 = math.asin(sin_p2)
    l2 = l1 + math.atan2(math.sin(brg) * math.sin(d) * math.cos(p1),
                         math.cos(d) - math.sin(p1) * math.sin(p2))
    lon_deg = ((math.degrees(l2) + 180.0) % 360.0) - 180.0
    return math.degrees(p2), lon_deg


# ---------------------------------------------------------------------------
# Polar Performance, Laylines, Current, & CPA Collision Engines
# ---------------------------------------------------------------------------

POLAR_PRESETS = {
    "sabre36": {
        "boat_class": "Sabre 36-2",
        "tws": [6.0, 8.0, 10.0, 12.0, 14.0, 16.0, 20.0],
        "twa": [35.0, 40.0, 45.0, 52.0, 60.0, 75.0, 90.0, 110.0, 120.0, 135.0, 150.0, 165.0],
        "speed": [
            [4.1, 4.8, 5.2, 5.5, 5.8, 6.0, 6.0, 5.9, 5.6, 5.0, 4.3, 3.6],
            [5.1, 5.8, 6.2, 6.5, 6.8, 7.0, 7.0, 6.9, 6.6, 6.1, 5.4, 4.6],
            [5.7, 6.4, 6.8, 7.1, 7.4, 7.6, 7.7, 7.6, 7.4, 6.9, 6.3, 5.5],
            [6.0, 6.7, 7.1, 7.4, 7.7, 7.9, 8.1, 8.1, 8.0, 7.6, 7.0, 6.3],
            [6.2, 6.9, 7.3, 7.6, 7.9, 8.2, 8.4, 8.5, 8.4, 8.1, 7.6, 6.9],
            [6.3, 7.0, 7.4, 7.7, 8.0, 8.4, 8.7, 8.9, 8.8, 8.5, 8.1, 7.5],
            [6.4, 7.1, 7.5, 7.8, 8.2, 8.6, 9.1, 9.4, 9.5, 9.3, 8.9, 8.3],
        ],
    },
    "j105": {
        "boat_class": "J/105",
        "tws": [6.0, 8.0, 10.0, 12.0, 14.0, 16.0, 20.0],
        "twa": [38.0, 42.0, 46.0, 52.0, 60.0, 75.0, 90.0, 110.0, 125.0, 140.0, 152.0, 168.0],
        "speed": [
            [4.5, 5.1, 5.4, 5.8, 6.1, 6.3, 6.2, 6.0, 5.6, 5.0, 4.3, 3.5],
            [5.4, 6.0, 6.3, 6.7, 7.0, 7.2, 7.3, 7.2, 6.9, 6.4, 5.7, 4.7],
            [5.9, 6.5, 6.8, 7.2, 7.5, 7.8, 8.0, 8.1, 7.9, 7.5, 6.9, 5.8],
            [6.2, 6.7, 7.0, 7.4, 7.8, 8.2, 8.5, 8.8, 8.7, 8.5, 7.9, 6.8],
            [6.4, 6.9, 7.2, 7.6, 8.0, 8.5, 9.0, 9.5, 9.6, 9.4, 8.9, 7.7],
            [6.5, 7.0, 7.3, 7.7, 8.2, 8.8, 9.5, 10.3, 10.7, 10.6, 10.0, 8.6],
            [6.6, 7.1, 7.5, 7.9, 8.5, 9.3, 10.4, 11.8, 12.6, 12.8, 12.1, 10.4],
        ],
    },
    "tp52": {
        "boat_class": "TP52",
        "tws": [6.0, 8.0, 10.0, 12.0, 14.0, 16.0, 20.0],
        "twa": [34.0, 38.0, 42.0, 50.0, 60.0, 75.0, 90.0, 110.0, 125.0, 140.0, 152.0, 166.0],
        "speed": [
            [6.4, 7.1, 7.5, 8.1, 8.6, 9.1, 9.3, 9.4, 9.1, 8.4, 7.3, 6.0],
            [7.5, 8.2, 8.6, 9.2, 9.8, 10.4, 10.9, 11.3, 11.2, 10.6, 9.5, 7.9],
            [8.1, 8.8, 9.2, 9.8, 10.5, 11.4, 12.2, 13.0, 13.3, 12.8, 11.7, 9.8],
            [8.4, 9.1, 9.5, 10.2, 11.0, 12.2, 13.4, 14.6, 15.3, 15.0, 13.9, 11.8],
            [8.6, 9.3, 9.8, 10.5, 11.5, 13.0, 14.5, 16.2, 17.2, 17.1, 16.0, 13.7],
            [8.8, 9.5, 10.0, 10.8, 12.0, 13.8, 15.6, 17.8, 19.1, 19.2, 18.1, 15.6],
            [9.0, 9.7, 10.3, 11.3, 12.8, 15.0, 17.4, 20.4, 22.2, 22.6, 21.5, 18.8],
        ],
    },
}


def eval_polar_speed(polar_tbl, tws_kn, twa_deg):
    tbl = polar_tbl or POLAR_PRESETS["sabre36"]
    tws_grid = tbl["tws"]
    twa_grid = tbl["twa"]
    spd_grid = tbl["speed"]
    raw_tws = float(tws_kn) if math.isfinite(tws_kn) else tws_grid[0]
    light_scale = max(0.0, raw_tws / tws_grid[0]) if (raw_tws < tws_grid[0] and tws_grid[0] > 0.1) else 1.0
    tws = max(tws_grid[0], min(tws_grid[-1], raw_tws))

    abs_twa = abs(float(twa_deg)) if math.isfinite(twa_deg) else twa_grid[0]
    pinch_scale = 1.0
    if abs_twa < twa_grid[0] and twa_grid[0] > 0.1:
        r = max(0.0, abs_twa / twa_grid[0])
        pinch_scale = r * r
    twa = max(twa_grid[0], min(twa_grid[-1], abs_twa))

    si = 0
    while si < len(tws_grid) - 2 and tws_grid[si + 1] <= tws:
        si += 1
    ai = 0
    while ai < len(twa_grid) - 2 and twa_grid[ai + 1] <= twa:
        ai += 1

    dw = tws_grid[si + 1] - tws_grid[si]
    da = twa_grid[ai + 1] - twa_grid[ai]
    u = (tws - tws_grid[si]) / dw if dw > 1e-4 else 0.0
    v = (twa - twa_grid[ai]) / da if da > 1e-4 else 0.0
    p00 = spd_grid[si][ai]
    p01 = spd_grid[si][ai + 1]
    p10 = spd_grid[si + 1][ai]
    p11 = spd_grid[si + 1][ai + 1]
    base = (1.0 - u) * ((1.0 - v) * p00 + v * p01) + u * ((1.0 - v) * p10 + v * p11)
    return base * light_scale * pinch_scale


def solve_polar_vmg_angles(polar_tbl, tws_kn):
    best_up_vmg, best_up_twa = -1.0, 42.0
    for deg in range(30, 73):
        spd = eval_polar_speed(polar_tbl, tws_kn, deg)
        vmg = spd * math.cos(math.radians(deg))
        if vmg > best_up_vmg:
            best_up_vmg = vmg
            best_up_twa = float(deg)
    best_dn_vmg, best_dn_twa = -1.0, 146.0
    for deg in range(115, 179):
        spd = eval_polar_speed(polar_tbl, tws_kn, deg)
        vmg = -spd * math.cos(math.radians(deg))
        if vmg > best_dn_vmg:
            best_dn_vmg = vmg
            best_dn_twa = float(deg)
    return best_up_twa, best_dn_twa


def parse_polar_csv_text(csv_text, boat_class="Custom Polar"):
    if not csv_text or not isinstance(csv_text, str):
        raise ValueError("empty polar CSV")
    tws_cols = []
    rows_by_twa = {}
    for raw_line in csv_text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith("!"):
            continue
        delim = "\t" if "\t" in line else (";" if line.count(";") > line.count(",") else ",")
        parts = [p.strip().strip('"').strip("'") for p in line.split(delim)]
        if len(parts) < 3:
            continue
        if not tws_cols:
            cand = []
            for cell in parts[1:]:
                try:
                    w = float(cell)
                    if 0.0 < w <= 60.0 and (not cand or w > cand[-1]):
                        cand.append(w)
                    else:
                        break
                except ValueError:
                    break
            if len(cand) >= 2:
                tws_cols = cand[:16]
            continue
        try:
            twa = float(parts[0])
        except ValueError:
            continue
        if not (0.0 < twa <= 180.0):
            continue
        spds = []
        for idx in range(len(tws_cols)):
            val = 0.0
            if idx + 1 < len(parts):
                try:
                    dv = float(parts[idx + 1])
                    if 0.0 <= dv <= 50.0 and math.isfinite(dv):
                        val = dv
                except ValueError:
                    pass
            spds.append(val)
        rows_by_twa[round(twa, 2)] = spds

    if len(tws_cols) < 2 or len(rows_by_twa) < 3:
        raise ValueError("polar table needs at least 2 TWS columns and 3 TWA rows")
    sorted_twas = sorted(rows_by_twa.keys())[:24]
    speed_grid = []
    for s_idx in range(len(tws_cols)):
        speed_grid.append([rows_by_twa[a][s_idx] for a in sorted_twas])
    return {
        "boat_class": (boat_class or "Custom Polar").strip()[:28] or "Custom Polar",
        "tws": tws_cols,
        "twa": [float(a) for a in sorted_twas],
        "speed": speed_grid,
        "custom": True,
    }


SCRATCH_SYNTH_BASE = 369900000
SCRATCH_SYNTH_SPAN = 89999


def _scratch_hash_mmsi(name, sail_no):
    h = 2166136261
    for part in (name or "", sail_no or ""):
        for ch in part:
            if not ch.isspace():
                h ^= ord(ch.upper())
                h = (h * 16777619) & 0xFFFFFFFF
        h ^= ord("|")
        h = (h * 16777619) & 0xFFFFFFFF
    return SCRATCH_SYNTH_BASE + (h % SCRATCH_SYNTH_SPAN) + 1


def _norm_ident(s):
    return "".join(ch.lower() for ch in str(s or "") if ch.isalnum())


def parse_scratch_sheet_csv(csv_text):
    if not csv_text or not isinstance(csv_text, str):
        return []
    col_name = col_sail = col_model = col_phrf = col_mmsi = -1
    header_checked = False
    entries = []
    for raw_line in csv_text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        delim = "\t" if "\t" in line else (";" if line.count(";") > line.count(",") else ",")
        row = next(csv.reader([line], delimiter=delim))
        fields = [c.strip() for c in row]
        if len(fields) < 2:
            continue
        if not header_checked:
            header_checked = True
            low = [f.lower() for f in fields]
            if any(("phrf" in f or "rating" in f or "handicap" in f or f == "tod" or "mmsi" in f or "boat" in f or "yacht" in f) for f in low):
                for idx, f in enumerate(low):
                    if col_mmsi < 0 and "mmsi" in f:
                        col_mmsi = idx
                    elif col_phrf < 0 and ("phrf" in f or "rating" in f or "handicap" in f or f == "tod"):
                        col_phrf = idx
                    elif col_sail < 0 and "sail" in f:
                        col_sail = idx
                    elif col_model < 0 and ("type" in f or "model" in f or "design" in f or "make" in f or f == "class"):
                        col_model = idx
                    elif col_name < 0 and ("boat" in f or "yacht" in f or "name" in f):
                        col_name = idx
                continue

        name, sail_no, model, phrf_val, mmsi = "", "", "", None, 0
        if col_name >= 0 or col_phrf >= 0:
            if 0 <= col_name < len(fields):
                name = fields[col_name]
            if 0 <= col_sail < len(fields):
                sail_no = fields[col_sail]
            if 0 <= col_model < len(fields):
                model = fields[col_model]
            if 0 <= col_phrf < len(fields):
                try:
                    phrf_val = int(round(float(fields[col_phrf])))
                except ValueError:
                    phrf_val = None
            if 0 <= col_mmsi < len(fields):
                try:
                    mv = int(round(float(fields[col_mmsi])))
                    if 100000000 <= mv <= 999999999:
                        mmsi = mv
                except ValueError:
                    pass
        else:
            name = fields[0]
            try:
                if len(fields) == 2:
                    phrf_val = int(round(float(fields[1])))
                elif len(fields) == 3:
                    sail_no = fields[1]
                    phrf_val = int(round(float(fields[2])))
                else:
                    sail_no = fields[1]
                    model = fields[2]
                    phrf_val = int(round(float(fields[3])))
                    if len(fields) >= 5:
                        mv = int(round(float(fields[4])))
                        if 100000000 <= mv <= 999999999:
                            mmsi = mv
            except ValueError:
                phrf_val = None

        if not name or phrf_val is None or not (-250 <= phrf_val <= 2000):
            continue
        if mmsi == 0:
            mmsi = _scratch_hash_mmsi(name, sail_no)
        entries.append({
            "mmsi": mmsi,
            "name": name[:24],
            "sail_no": sail_no[:14],
            "model": (model or "Scratch Entry")[:24],
            "phrf": phrf_val,
        })
    return entries


def calc_target_speed(tws_kn, twa_deg):
    return eval_polar_speed(POLAR_PRESETS["sabre36"], tws_kn, twa_deg)


def calc_laylines(mark_lat, mark_lon, twd_deg, opt_twa_deg=42.0):
    stbd_brg = (twd_deg + 180.0 - opt_twa_deg + 720.0) % 360.0
    port_brg = (twd_deg + 180.0 + opt_twa_deg + 720.0) % 360.0
    return port_brg, stbd_brg


def calc_current(sog_kn, cog_deg, stw_kn, hdg_deg):
    cog_rad = math.radians(cog_deg)
    hdg_rad = math.radians(hdg_deg)
    gx = sog_kn * math.sin(cog_rad)
    gy = sog_kn * math.cos(cog_rad)
    wx = stw_kn * math.sin(hdg_rad)
    wy = stw_kn * math.cos(hdg_rad)
    cx = gx - wx
    cy = gy - wy
    drift = math.sqrt(cx * cx + cy * cy)
    set_deg = (math.degrees(math.atan2(cx, cy)) + 360.0) % 360.0
    return set_deg, drift


def calc_cpa(own_lat, own_lon, own_sog, own_cog, tgt_lat, tgt_lon, tgt_sog, tgt_cog):
    mid_lat = (own_lat + tgt_lat) * 0.5
    cos_lat = math.cos(math.radians(mid_lat))
    dlon = ((tgt_lon - own_lon + 540.0) % 360.0) - 180.0
    dx = dlon * 60.0 * cos_lat
    dy = (tgt_lat - own_lat) * 60.0
    dist = math.sqrt(dx * dx + dy * dy)

    vx_own = own_sog * math.sin(math.radians(own_cog))
    vy_own = own_sog * math.cos(math.radians(own_cog))
    vx_tgt = tgt_sog * math.sin(math.radians(tgt_cog))
    vy_tgt = tgt_sog * math.cos(math.radians(tgt_cog))

    vx_rel = vx_tgt - vx_own
    vy_rel = vy_tgt - vy_own
    v_rel_sq = vx_rel * vx_rel + vy_rel * vy_rel

    if v_rel_sq < 0.0001:
        return dist, 0.0

    t_hours = -(dx * vx_rel + dy * vy_rel) / v_rel_sq
    if t_hours < 0.0:
        return dist, -1.0
    cpa_x = dx + vx_rel * t_hours
    cpa_y = dy + vy_rel * t_hours
    return math.sqrt(cpa_x * cpa_x + cpa_y * cpa_y), t_hours * 3600.0


# ---------------------------------------------------------------------------
# Boat Model & Simulation Entity
# ---------------------------------------------------------------------------


class SimulatedBoat:
    def __init__(self, mmsi, sail_no, name, model, phrf, upwind_polar, downwind_polar,
                 lat, lon, is_own_ship=False):
        self.mmsi = mmsi
        self.sail_no = sail_no
        self.name = name
        self.model = model
        self.phrf = phrf
        self.upwind_polar = upwind_polar      # (target_twa, target_speed)
        self.downwind_polar = downwind_polar  # (target_twa, target_speed)
        self.lat = lat
        self.lon = lon
        self.sog = 0.0
        self.cog = 0.0
        self.heading = 0.0
        self.is_own_ship = is_own_ship
        self.starboard_tack = True
        self.leg = "upwind"  # "upwind" or "downwind"
        self.leg_idx = 0
        self.stw = 0.0
        self.dtm = 0.0
        self.vmc = 0.0
        self.dist_delta_m = 0.0
        self.corrected_delta_s = 0.0
        self.status = "TIE"
        self.rank = 1
        self.is_live = False
        self.last_heard = time.time()

    def step(self, dt, target_lat, target_lon, twd, tws, upwind=True, set_deg=0.0, drift_kn=0.0):
        self.dtm = geo_distance_nm(self.lat, self.lon, target_lat, target_lon)
        brg_to_mark = geo_bearing_deg(self.lat, self.lon, target_lat, target_lon)

        if getattr(self, "is_live", False):
            diff_rad = math.radians(self.cog - brg_to_mark)
            self.vmc = self.sog * math.cos(diff_rad)
            self.starboard_tack = ((self.cog - twd + 360.0) % 360.0 >= 180.0)
            # Advance dead reckoning briefly between live packets (cap at 60s so stale targets stop drifting)
            age = time.time() - getattr(self, "last_heard", time.time())
            if 1.0 < age < 60.0 and self.sog > 0.1:
                dist_step_nm = self.sog * (dt / 3600.0)
                self.lat, self.lon = geo_project(self.lat, self.lon, self.cog, dist_step_nm)
                self.dtm = geo_distance_nm(self.lat, self.lon, target_lat, target_lon)
            return

        self.leg = "upwind" if upwind else "downwind"
        upwind_twa, upwind_spd = self.upwind_polar
        downwind_twa, downwind_spd = self.downwind_polar

        if upwind:
            target_twa = upwind_twa
            target_spd = upwind_spd * (0.85 + min(tws, 20.0) / 40.0)
            if self.starboard_tack:
                self.heading = (twd - target_twa + 360.0) % 360.0
            else:
                self.heading = (twd + target_twa + 360.0) % 360.0

            cross_bearing = (brg_to_mark - twd + 540.0) % 360.0 - 180.0
            if (self.starboard_tack and cross_bearing > 30.0) or (not self.starboard_tack and cross_bearing < -30.0):
                self.starboard_tack = not self.starboard_tack
        else:
            target_twa = downwind_twa
            target_spd = downwind_spd * (0.85 + min(tws, 20.0) / 35.0)
            if self.starboard_tack:
                self.heading = (twd - target_twa + 360.0) % 360.0
            else:
                self.heading = (twd + target_twa + 360.0) % 360.0

            # Measure mark bearing relative to downwind axis (twd + 180)
            downwind_axis = (twd + 180.0) % 360.0
            cross_bearing = (brg_to_mark - downwind_axis + 540.0) % 360.0 - 180.0
            if (self.starboard_tack and cross_bearing < -35.0) or (not self.starboard_tack and cross_bearing > 35.0):
                self.starboard_tack = not self.starboard_tack

        # Leeway pushes the boat to leeward; combine water velocity with tidal current vector
        leeway = -3.0 if self.starboard_tack else 3.0
        water_track_rad = math.radians((self.heading + leeway + 360.0) % 360.0)
        self.stw = target_spd * random.uniform(0.97, 1.03)
        wx = self.stw * math.sin(water_track_rad)
        wy = self.stw * math.cos(water_track_rad)
        set_rad = math.radians(set_deg)
        gx = wx + drift_kn * math.sin(set_rad)
        gy = wy + drift_kn * math.cos(set_rad)
        self.sog = math.hypot(gx, gy)
        self.cog = (math.degrees(math.atan2(gx, gy)) + 360.0) % 360.0 if self.sog > 0.01 else self.heading

        # Move boat
        dist_step_nm = self.sog * (dt / 3600.0)
        self.lat, self.lon = geo_project(self.lat, self.lon, self.cog, dist_step_nm)
        self.dtm = geo_distance_nm(self.lat, self.lon, target_lat, target_lon)
        brg_to_mark = geo_bearing_deg(self.lat, self.lon, target_lat, target_lon)

        # Update VMC
        diff_rad = math.radians(self.cog - brg_to_mark)
        self.vmc = self.sog * math.cos(diff_rad)

    def encode_ais_position(self):
        """Generate Type 18 (Class B, 168-bit) position report."""
        talker = "AIVDO" if self.is_own_ship else "AIVDM"
        b = Bits().u(18, 6).u(0, 2).u(self.mmsi, 30).u(0, 8)
        b.u(min(1022, max(0, round(self.sog * 10))), 10).u(1, 1)
        b.s(round(self.lon * 600000), 28).s(round(self.lat * 600000), 27)
        b.u(round(self.cog * 10) % 3600, 12).u(round(self.heading) % 360, 9)
        b.u(int(time.time()) % 60, 6).u(0, 2).u(1, 1).u(0, 1).u(0, 1).u(0, 1).u(0, 1).u(0, 22)
        payload, fill = b.armour()
        return nmea_sentences(payload, fill, talker=talker)

    def encode_ais_static(self):
        """Generate Type 24 (Class B static data report, ITU-R M.1371-5 compliant 168-bit Part B)."""
        talker = "AIVDO" if self.is_own_ship else "AIVDM"
        # Part A: Name (168 bits)
        b_a = Bits().u(24, 6).u(0, 2).u(self.mmsi, 30).u(0, 2)
        b_a.text(self.name, 20).u(0, 8)
        payload_a, fill_a = b_a.armour()
        out = nmea_sentences(payload_a, fill_a, talker=talker)

        # Part B: Vessel type, 7-char Vendor ID, 7-char Callsign, dimensions (168 bits)
        b_b = Bits().u(24, 6).u(0, 2).u(self.mmsi, 30).u(1, 2)
        b_b.u(36, 8)  # Sailing vessel
        b_b.text("SAILSIM", 7).text(self.sail_no, 7)
        b_b.u(8, 9).u(2, 9).u(2, 6).u(2, 6).u(0, 6)
        payload_b, fill_b = b_b.armour()
        out.extend(nmea_sentences(payload_b, fill_b, talker=talker))
        return out


# ---------------------------------------------------------------------------
# Regatta Simulation Engine & Venues
# ---------------------------------------------------------------------------

VENUES = {
    "manchester": {
        "id": "manchester",
        "name": "Manchester YC Patton Bowl",
        "subtitle": "Sabre 36-2 • PHRF 108 • Manchester, MA",
        "region": "Massachusetts Bay",
        "center_lat": 42.5535,
        "center_lon": -70.7710,
        "twd": 10.0,
        "tws": 14.0,
        "tide": (132.0, 0.8),
        "mark_names": {
            "pin": "Pin Gales",
            "rc": "RC Gales",
            "windward": "House Island",
            "leeward": "Gales Ledge Gate",
        },
        "marks": {
            "pin": [42.5535, -70.7745],
            "rc": [42.5535, -70.7685],
            "windward": [42.5695, -70.7720],
            "leeward": [42.5450, -70.7720],
        },
        "boats": [
            {"mmsi": 368000001, "sail_no": "USA 228",   "name": "Kahala",    "model": "Sabre 36-2",  "phrf": 108, "polar_up": (43, 6.5), "polar_dn": (142, 7.5), "offset": (180.0, 0.05), "own": True},
            {"mmsi": 368000002, "sail_no": "USA 32767", "name": "Osprey",    "model": "C&C 44",      "phrf": 69,  "polar_up": (41, 7.2), "polar_dn": (138, 8.4), "offset": (270.0, 0.04), "own": False},
            {"mmsi": 368000003, "sail_no": "USA 73335", "name": "Mischief",  "model": "Frers 38",    "phrf": 81,  "polar_up": (42, 6.9), "polar_dn": (140, 8.1), "offset": (310.0, 0.06), "own": False},
            {"mmsi": 368000004, "sail_no": "USA 30493", "name": "Incentive", "model": "Peterson 34", "phrf": 120, "polar_up": (43, 6.2), "polar_dn": (144, 7.2), "offset": (90.0, 0.05),  "own": False},
            {"mmsi": 368000005, "sail_no": "USA 227",   "name": "Puffin",    "model": "Pearson 10M", "phrf": 150, "polar_up": (45, 5.5), "polar_dn": (148, 6.6), "offset": (120.0, 0.07), "own": False},
        ]
    },
    "newport": {
        "id": "newport",
        "name": "Newport Grand Prix",
        "subtitle": "Botin 44 • PHRF -18 • Newport, RI",
        "region": "Narragansett Bay (75 mi from Boston)",
        "center_lat": 41.4720,
        "center_lon": -71.3550,
        "twd": 20.0,
        "tws": 16.0,
        "tide": (205.0, 1.1),
        "mark_names": {
            "pin": "Pin Brenton",
            "rc": "RC Brenton",
            "windward": "Rose Island",
            "leeward": "Brenton Cove",
        },
        "marks": {
            "pin": [41.4680, -71.3650],
            "rc": [41.4680, -71.3580],
            "windward": [41.4920, -71.3520],
            "leeward": [41.4580, -71.3550],
        },
        "boats": [
            {"mmsi": 368154000, "sail_no": "USA 4401",  "name": "Interlodge IV", "model": "Botin 44 IRC", "phrf": -18, "polar_up": (41, 7.8), "polar_dn": (140, 9.6),  "offset": (180.0, 0.05), "own": True},
            {"mmsi": 368214000, "sail_no": "USA 52001", "name": "Vesper",        "model": "TP52",         "phrf": -66, "polar_up": (39, 8.4), "polar_dn": (138, 11.2), "offset": (270.0, 0.05), "own": False},
            {"mmsi": 367741230, "sail_no": "USA 4210",  "name": "Spackler",      "model": "Swan 42 Club", "phrf": 30,  "polar_up": (42, 7.4), "polar_dn": (142, 8.8),  "offset": (310.0, 0.06), "own": False},
            {"mmsi": 367469000, "sail_no": "USA 7201",  "name": "Bella Mente",   "model": "Maxi 72",      "phrf": -90, "polar_up": (38, 9.2), "polar_dn": (136, 13.5), "offset": (90.0, 0.07),  "own": False},
            {"mmsi": 368001200, "sail_no": "US 26",      "name": "Courageous",    "model": "12-Metre",     "phrf": 12,  "polar_up": (41, 7.6), "polar_dn": (144, 8.5),  "offset": (120.0, 0.08), "own": False},
        ]
    }
}


GOVERNMENT_BUOYS = {
    "manchester": [
        {"id": "G1", "name": 'G "1" House Island', "lat": 42.5620, "lon": -70.7700},
        {"id": "R2", "name": 'R "2" Gales Ledge Bell', "lat": 42.5500, "lon": -70.7640},
        {"id": "C3", "name": 'C "3" West Beach', "lat": 42.5670, "lon": -70.7745},
        {"id": "N4", "name": 'N "4" Channel', "lat": 42.5520, "lon": -70.7705},
        {"id": "MISERY", "name": 'G "5" Great Misery', "lat": 42.5495, "lon": -70.7935},
        {"id": "BAKERS", "name": 'RG "BI" Bakers Island', "lat": 42.5360, "lon": -70.7860},
    ],
    "newport": [
        {"id": "R2", "name": 'R "2" Brenton Reef Bell', "lat": 41.4520, "lon": -71.3640},
        {"id": "G3", "name": 'G "3" Castle Hill', "lat": 41.4620, "lon": -71.3620},
        {"id": "G5", "name": 'G "5" Fort Adams Gong', "lat": 41.4760, "lon": -71.3450},
        {"id": "R6", "name": 'R "6" Goat Island', "lat": 41.4860, "lon": -71.3350},
        {"id": "ROSE", "name": 'GR "RI" Rose Island', "lat": 41.4960, "lon": -71.3430},
        {"id": "DUMPLINGS", "name": 'G "7" Dumplings', "lat": 41.4780, "lon": -71.3680},
    ],
}

COURSE_PRESETS = {
    "manchester": {
        "windward_leeward": {
            "label": "Windward-Leeward (2 marks)",
            "waypoints": [
                {"name": "House Island", "lat": 42.5695, "lon": -70.7720},
                {"name": "Gales Ledge Gate", "lat": 42.5450, "lon": -70.7720},
            ],
        },
        "gov_triangle": {
            "label": "Government Triangle (3 buoys)",
            "waypoints": [
                {"name": 'C "3" West Beach', "lat": 42.5670, "lon": -70.7745},
                {"name": 'G "5" Great Misery', "lat": 42.5495, "lon": -70.7935},
                {"name": 'R "2" Gales Ledge Bell', "lat": 42.5500, "lon": -70.7640},
            ],
        },
        "around_islands": {
            "label": "Around the Islands (4 buoys)",
            "waypoints": [
                {"name": 'G "1" House Island', "lat": 42.5620, "lon": -70.7700},
                {"name": 'G "5" Great Misery', "lat": 42.5495, "lon": -70.7935},
                {"name": 'RG "BI" Bakers Island', "lat": 42.5360, "lon": -70.7860},
                {"name": 'N "4" Channel', "lat": 42.5520, "lon": -70.7705},
            ],
        },
    },
    "newport": {
        "windward_leeward": {
            "label": "Windward-Leeward (2 marks)",
            "waypoints": [
                {"name": "Rose Island", "lat": 41.4920, "lon": -71.3520},
                {"name": "Brenton Cove", "lat": 41.4580, "lon": -71.3550},
            ],
        },
        "gov_triangle": {
            "label": "Government Triangle (3 buoys)",
            "waypoints": [
                {"name": 'GR "RI" Rose Island', "lat": 41.4960, "lon": -71.3430},
                {"name": 'G "7" Dumplings', "lat": 41.4780, "lon": -71.3680},
                {"name": 'G "3" Castle Hill', "lat": 41.4620, "lon": -71.3620},
            ],
        },
        "around_islands": {
            "label": "Around the Islands (4 buoys)",
            "waypoints": [
                {"name": 'GR "RI" Rose Island', "lat": 41.4960, "lon": -71.3430},
                {"name": 'R "6" Goat Island', "lat": 41.4860, "lon": -71.3350},
                {"name": 'R "2" Brenton Reef Bell', "lat": 41.4520, "lon": -71.3640},
                {"name": 'G "5" Fort Adams Gong', "lat": 41.4760, "lon": -71.3450},
            ],
        },
    },
}


TRACK_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "race_track.nmea")
MAX_LIVE_FLEET = 48
LIVE_STALE_SEC = 300.0


class RaceSim:
    def __init__(self, venue="manchester", center_lat=None, center_lon=None):
        self.clients = []
        self.lock = threading.RLock()
        self.wind_shift_t = 0.0
        self.wind_history = deque(maxlen=180)
        self.twd_median = None
        self.twd_shift = 0.0
        self.last_wind_history_t = 0.0
        self.current_leg = "windward"
        self.course_preset = "windward_leeward"
        self.waypoints = []
        self.active_mark_idx = 0
        self.polar_table = dict(POLAR_PRESETS["sabre36"], custom=False)
        self.target_sog = 7.0
        self.opt_upwind_twa = 42.0
        self.opt_downwind_twa = 145.0
        self.polar_perf_pct = 100.0
        self.set_deg = 0.0
        self.drift_kn = 0.0
        self.port_layline_brg = 0.0
        self.stbd_layline_brg = 0.0
        self.countdown_rem = 300
        self.countdown_acc = 0.0
        self.countdown_active = True
        self.recording = False
        self.track_fh = None
        self.replaying = False
        self.replay_speed = 1
        self.replay_frames = []
        self.replay_idx = 0
        self.venue_mmsis = set()
        self.signalk_self_ctx = ""
        self.track_points = deque(maxlen=1800)
        self.debrief_tacks = 0
        self.debrief_gybes = 0
        self._last_maneuver_ts = 0.0
        self._last_tack_stbd = None
        self.set_venue(venue, center_lat, center_lon)

    def set_venue(self, venue_id, center_lat=None, center_lon=None):
        with self.lock:
            if venue_id not in VENUES:
                venue_id = "manchester"
            self.replaying = False
            self.wind_history.clear()
            self.venue_id = venue_id
            v = VENUES[venue_id]
            custom_center = (
                center_lat is not None and center_lon is not None
                and geo_distance_nm(center_lat, center_lon, v["center_lat"], v["center_lon"]) > 10.0
            )
            self.center_lat = center_lat if center_lat is not None else v["center_lat"]
            self.center_lon = center_lon if center_lon is not None else v["center_lon"]
            self.base_twd = v["twd"]
            self.twd = v["twd"]
            self.twd_median = v["twd"]
            self.twd_shift = 0.0
            self.tws = v["tws"]
            self.set_deg, self.drift_kn = v.get("tide", (135.0, 0.8))
            self.current_leg = "windward"
            if custom_center:
                self.pin_lat, self.pin_lon = geo_project(self.center_lat, self.center_lon, 270.0, 0.12)
                self.rc_lat, self.rc_lon = geo_project(self.center_lat, self.center_lon, 90.0, 0.12)
                self.windward_lat, self.windward_lon = geo_project(self.center_lat, self.center_lon, self.twd, 1.2)
                self.leeward_lat, self.leeward_lon = geo_project(self.center_lat, self.center_lon, (self.twd + 180.0) % 360.0, 0.8)
                self.waypoints = [
                    {"name": "Windward Mark", "lat": self.windward_lat, "lon": self.windward_lon},
                    {"name": "Leeward Gate", "lat": self.leeward_lat, "lon": self.leeward_lon},
                ]
            else:
                self.pin_lat, self.pin_lon = v["marks"]["pin"]
                self.rc_lat, self.rc_lon = v["marks"]["rc"]
                self.windward_lat, self.windward_lon = v["marks"]["windward"]
                self.leeward_lat, self.leeward_lon = v["marks"]["leeward"]
                mnames = v.get("mark_names", {})
                self.waypoints = [
                    {"name": mnames.get("windward", "Windward"), "lat": self.windward_lat, "lon": self.windward_lon},
                    {"name": mnames.get("leeward", "Leeward"), "lat": self.leeward_lat, "lon": self.leeward_lon},
                ]
            self.course_preset = "windward_leeward"
            self.active_mark_idx = 0
            self.target_lat = self.waypoints[0]["lat"]
            self.target_lon = self.waypoints[0]["lon"]
            self.reset_debrief()

            p0_lat, p0_lon = geo_project(self.center_lat, self.center_lon, 180.0, 0.05)
            self.fleet = []
            self.venue_mmsis = set()
            for b in v["boats"]:
                b_lat, b_lon = geo_project(p0_lat, p0_lon, b["offset"][0], b["offset"][1])
                boat = SimulatedBoat(
                    b["mmsi"], b["sail_no"], b["name"], b["model"], b["phrf"],
                    b["polar_up"], b["polar_dn"], b_lat, b_lon, is_own_ship=b["own"]
                )
                self.fleet.append(boat)
                self.venue_mmsis.add(b["mmsi"])
            with CONFIG_LOCK:
                cf_copy = dict(SERVER_CONFIG.get("custom_fleet") or {})
            if cf_copy:
                self.apply_custom_fleet(cf_copy)

    def apply_custom_fleet(self, custom_fleet):
        """Apply user-customized boat ratings, names, additions, and removals onto the active fleet."""
        if not isinstance(custom_fleet, dict):
            return
        with self.lock:
            own = self.fleet[0] if self.fleet else None
            base_lat = own.lat if own else self.center_lat
            base_lon = own.lon if own else self.center_lon
            for raw_key, entry in custom_fleet.items():
                if not isinstance(entry, dict):
                    continue
                try:
                    mmsi = int(entry.get("mmsi") or raw_key)
                except (TypeError, ValueError):
                    continue
                if mmsi <= 0:
                    continue
                existing = next((b for b in self.fleet if b.mmsi == mmsi), None)
                if entry.get("deleted"):
                    if existing and not existing.is_own_ship:
                        self.fleet.remove(existing)
                        self.venue_mmsis.discard(mmsi)
                    continue
                try:
                    phrf = max(-150, min(400, int(round(float(entry.get("phrf", existing.phrf if existing else 108))))))
                except (TypeError, ValueError):
                    phrf = existing.phrf if existing else 108
                name = str(entry.get("name") or (existing.name if existing else f"Boat {mmsi % 1000}")).strip()[:24]
                sail_no = str(entry.get("sail_no") or (existing.sail_no if existing else f"USA {mmsi % 1000}")).strip()[:14]
                model = str(entry.get("model") or (existing.model if existing else "Custom PHRF")).strip()[:24]
                up_spd = max(4.2, min(10.5, 6.5 - (phrf - 108) * 0.012))
                dn_spd = max(5.0, min(13.5, 7.5 - (phrf - 108) * 0.015))
                up_twa = max(38.0, min(47.0, 42.5 + (phrf - 90) * 0.02))
                dn_twa = max(136.0, min(154.0, 142.0 + (phrf - 90) * 0.03))
                if existing:
                    existing.name = name
                    existing.sail_no = sail_no
                    existing.model = model
                    existing.phrf = phrf
                    existing.upwind_polar = (up_twa, up_spd)
                    existing.downwind_polar = (dn_twa, dn_spd)
                elif len(self.fleet) < MAX_LIVE_FLEET:
                    idx = len(self.fleet)
                    b_lat, b_lon = geo_project(base_lat, base_lon, (idx * 67.0) % 360.0, 0.05 + (idx % 4) * 0.02)
                    nb = SimulatedBoat(
                        mmsi, sail_no, name, model, phrf,
                        (up_twa, up_spd), (dn_twa, dn_spd), b_lat, b_lon, is_own_ship=False
                    )
                    if own:
                        nb.leg_idx = own.leg_idx
                    self.fleet.append(nb)
                    self.venue_mmsis.add(mmsi)

    def reset_debrief(self):
        with self.lock:
            self.track_points.clear()
            self.debrief_tacks = 0
            self.debrief_gybes = 0
            self._last_maneuver_ts = 0.0
            self._last_tack_stbd = None

    def set_course_waypoints(self, waypoints, active_idx=0, preset_name="custom"):
        with self.lock:
            clean = []
            for idx, wp in enumerate(waypoints or []):
                if not isinstance(wp, dict):
                    continue
                try:
                    lat = float(wp["lat"])
                    lon = float(wp["lon"])
                except (KeyError, TypeError, ValueError):
                    continue
                if not (math.isfinite(lat) and math.isfinite(lon) and -90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0):
                    continue
                name = str(wp.get("name") or f"M{idx + 1}").strip()[:28] or f"M{idx + 1}"
                clean.append({"name": name, "lat": lat, "lon": lon})
                if len(clean) >= 8:
                    break
            if not clean:
                raise ValueError("at least 1 valid waypoint is required")
            self.waypoints = clean
            self.course_preset = str(preset_name or "custom")
            self.active_mark_idx = max(0, min(len(clean) - 1, int(active_idx or 0)))
            self.windward_lat, self.windward_lon = clean[0]["lat"], clean[0]["lon"]
            if len(clean) >= 2:
                self.leeward_lat, self.leeward_lon = clean[-1]["lat"], clean[-1]["lon"]
            self.target_lat = clean[self.active_mark_idx]["lat"]
            self.target_lon = clean[self.active_mark_idx]["lon"]
            self.current_leg = "windward" if self.active_mark_idx % 2 == 0 else "leeward"
            for b in self.fleet:
                b.leg_idx = self.active_mark_idx
            return self.waypoints

    def step_course_mark(self, delta):
        with self.lock:
            if not self.waypoints:
                return 0
            nxt = max(0, min(len(self.waypoints) - 1, self.active_mark_idx + int(delta)))
            self.active_mark_idx = nxt
            self.target_lat = self.waypoints[nxt]["lat"]
            self.target_lon = self.waypoints[nxt]["lon"]
            self.current_leg = "windward" if nxt % 2 == 0 else "leeward"
            if self.fleet:
                self.fleet[0].leg_idx = nxt
            return self.active_mark_idx

    def set_polar_config(self, preset=None, csv_text=None, boat_class=None):
        with self.lock:
            if csv_text:
                self.polar_table = parse_polar_csv_text(csv_text, boat_class=boat_class or "Custom Polar")
            elif preset in ("reset", "sabre36", None):
                self.polar_table = dict(POLAR_PRESETS["sabre36"], custom=False)
            elif preset in POLAR_PRESETS:
                self.polar_table = dict(POLAR_PRESETS[preset], custom=True)
            else:
                raise ValueError(f"unknown polar preset: {preset}")
            return self.polar_table

    def import_scratch_sheet(self, csv_text, replace=False):
        entries = parse_scratch_sheet_csv(csv_text)
        if not entries:
            raise ValueError("no valid boat rows found in scratch sheet")
        cf_map = {}
        for e in entries:
            cf_map[str(e["mmsi"])] = e
        with CONFIG_LOCK:
            if replace:
                SERVER_CONFIG["custom_fleet"] = dict(cf_map)
            else:
                SERVER_CONFIG["custom_fleet"].update(cf_map)
            save_server_config()
        with self.lock:
            if replace and self.fleet:
                self.fleet = [b for b in self.fleet if b.is_own_ship]
                self.venue_mmsis = {b.mmsi for b in self.fleet}
            self.apply_custom_fleet(cf_map)
        return len(entries)

    def set_active_leg(self, leg):
        with self.lock:
            if leg == "toggle":
                if len(self.waypoints) > 2:
                    nxt = (self.active_mark_idx + 1) % len(self.waypoints)
                    return self.step_course_mark(nxt - self.active_mark_idx)
                leg = "leeward" if self.current_leg == "windward" else "windward"
            if leg not in ("windward", "leeward"):
                return self.current_leg
            self.current_leg = leg
            if leg == "windward":
                self.active_mark_idx = 0
                self.target_lat, self.target_lon = self.windward_lat, self.windward_lon
            else:
                self.active_mark_idx = min(1, max(0, len(self.waypoints) - 1))
                self.target_lat, self.target_lon = self.leeward_lat, self.leeward_lon
            for b in self.fleet:
                b.leg_idx = self.active_mark_idx
            return self.current_leg

    def set_user_gps(self, lat, lon, sog=None, cog=None, heading=None):
        with self.lock:
            own = self.fleet[0]
            dist_to_center = geo_distance_nm(lat, lon, self.center_lat, self.center_lon)
            if dist_to_center > 10.0:
                # Recenter course AND non-live fleet around user location
                self.center_lat = lat
                self.center_lon = lon
                self.pin_lat, self.pin_lon = geo_project(lat, lon, 270.0, 0.12)
                self.rc_lat, self.rc_lon = geo_project(lat, lon, 90.0, 0.12)
                self.windward_lat, self.windward_lon = geo_project(lat, lon, self.twd, 1.2)
                self.leeward_lat, self.leeward_lon = geo_project(lat, lon, (self.twd + 180.0) % 360.0, 0.8)
                self.waypoints = [
                    {"name": "Windward Mark", "lat": self.windward_lat, "lon": self.windward_lon},
                    {"name": "Leeward Mark", "lat": self.leeward_lat, "lon": self.leeward_lon},
                ]
                self.active_mark_idx = 0
                self.target_lat = self.windward_lat
                self.target_lon = self.windward_lon
                v_boats = VENUES.get(self.venue_id, VENUES["manchester"])["boats"]
                for i, b in enumerate(self.fleet[1:], 1):
                    if not getattr(b, "is_live", False):
                        off = v_boats[i]["offset"] if i < len(v_boats) else (i * 75.0, 0.08)
                        b.lat, b.lon = geo_project(lat, lon, off[0], off[1])

            own.lat = lat
            own.lon = lon
            if sog is not None:
                own.sog = max(0.0, sog)
            if cog is not None:
                own.cog = cog % 360.0
            if heading is not None:
                own.heading = heading % 360.0
            own.is_live = True
            own.last_heard = time.time()

    def ping_line(self, end, lat=None, lon=None):
        with self.lock:
            own = self.fleet[0]
            p_lat = lat if lat is not None else own.lat
            p_lon = lon if lon is not None else own.lon
            if end == "pin":
                self.pin_lat = p_lat
                self.pin_lon = p_lon
            elif end in ("windward", "mark"):
                self.windward_lat = p_lat
                self.windward_lon = p_lon
                if self.waypoints:
                    self.waypoints[0]["lat"] = p_lat
                    self.waypoints[0]["lon"] = p_lon
                if self.current_leg == "windward":
                    self.target_lat, self.target_lon = p_lat, p_lon
            elif end == "leeward":
                self.leeward_lat = p_lat
                self.leeward_lon = p_lon
                if len(self.waypoints) >= 2:
                    self.waypoints[-1]["lat"] = p_lat
                    self.waypoints[-1]["lon"] = p_lon
                if self.current_leg == "leeward":
                    self.target_lat, self.target_lon = p_lat, p_lon
            else:
                self.rc_lat = p_lat
                self.rc_lon = p_lon
            return {
                "pin": {"name": "Pin End", "lat": self.pin_lat, "lon": self.pin_lon},
                "rc": {"name": "RC Boat", "lat": self.rc_lat, "lon": self.rc_lon},
                "windward": {"name": "Windward Mark", "lat": self.windward_lat, "lon": self.windward_lon},
                "leeward": {"name": "Leeward Mark", "lat": self.leeward_lat, "lon": self.leeward_lon},
            }

    def ingest_live_target(self, mmsi, name=None, lat=None, lon=None, sog=None, cog=None, heading=None, callsign=None):
        with self.lock:
            target = None
            for b in self.fleet:
                if b.mmsi == mmsi:
                    target = b
                    break

            # Adopt synthetic scratch-sheet entry when a real MMSI matches by boat name or sail number
            if target is None and not (SCRATCH_SYNTH_BASE <= mmsi <= SCRATCH_SYNTH_BASE + SCRATCH_SYNTH_SPAN + 1):
                n_key = _norm_ident(name)
                c_key = _norm_ident(callsign)
                if n_key or c_key:
                    for b in self.fleet:
                        if SCRATCH_SYNTH_BASE <= b.mmsi <= SCRATCH_SYNTH_BASE + SCRATCH_SYNTH_SPAN + 1:
                            if (n_key and _norm_ident(b.name) == n_key) or (c_key and _norm_ident(b.sail_no) == c_key):
                                self.venue_mmsis.discard(b.mmsi)
                                b.mmsi = mmsi
                                self.venue_mmsis.add(mmsi)
                                target = b
                                break

            now = time.time()
            if target:
                if name:
                    target.name = name
                if lat is not None and lon is not None:
                    target.lat = lat
                    target.lon = lon
                if sog is not None:
                    target.sog = sog
                if cog is not None:
                    target.cog = cog
                if heading is not None:
                    target.heading = heading
                target.last_heard = now
                target.is_live = True
            else:
                if lat is not None and lon is not None:
                    if len(self.fleet) >= MAX_LIVE_FLEET:
                        # Evict oldest non-venue live target
                        evict_idx = None
                        oldest_t = float("inf")
                        for idx, b in enumerate(self.fleet):
                            if not b.is_own_ship and b.mmsi not in self.venue_mmsis and b.last_heard < oldest_t:
                                oldest_t = b.last_heard
                                evict_idx = idx
                        if evict_idx is not None:
                            self.fleet.pop(evict_idx)
                        else:
                            return
                    boat_name = name or f"AIS-{mmsi % 10000}"
                    sail_no = f"MMSI {mmsi}"
                    new_boat = SimulatedBoat(
                        mmsi=mmsi,
                        sail_no=sail_no,
                        name=boat_name,
                        model="Live AIS Target",
                        phrf=100,
                        upwind_polar=(42, 6.5),
                        downwind_polar=(145, 7.5),
                        lat=lat,
                        lon=lon,
                        is_own_ship=False
                    )
                    new_boat.sog = sog if sog is not None else 0.0
                    new_boat.cog = cog if cog is not None else 0.0
                    new_boat.heading = heading if heading is not None else new_boat.cog
                    new_boat.is_live = True
                    new_boat.last_heard = now
                    self.fleet.append(new_boat)

    def ingest_signalk_delta(self, obj):
        if not isinstance(obj, dict):
            return False
        with self.lock:
            if "self" in obj and "updates" not in obj:
                self.signalk_self_ctx = str(obj.get("self") or "")
                return True
            updates = obj.get("updates")
            if not isinstance(updates, list):
                return False
            ctx = str(obj.get("context") or "vessels.self")
            if not (ctx.startswith("vessels.") or ctx == "self"):
                return False
            is_self = (ctx in ("vessels.self", "self") or (self.signalk_self_ctx and ctx == self.signalk_self_ctx))
            mmsi = 0
            if "mmsi:" in ctx:
                tail = ctx.split("mmsi:", 1)[1][:9]
                if tail.isdigit() and len(tail) == 9:
                    mmsi = int(tail)

            lat = lon = sog = stw = cog = hdg = twd = tws = None
            name = callsign = None
            for upd in updates:
                for kv in (upd.get("values") or []):
                    if not isinstance(kv, dict):
                        continue
                    path = kv.get("path")
                    val = kv.get("value")
                    if path == "" and isinstance(val, dict):
                        name = val.get("name") or name
                        if isinstance(val.get("communication"), dict):
                            callsign = val["communication"].get("callsignVhf") or callsign
                        raw_m = str(val.get("mmsi") or "")
                        if raw_m.isdigit() and len(raw_m) == 9:
                            mmsi = int(raw_m)
                    elif path == "name" and isinstance(val, str):
                        name = val
                    elif path == "communication.callsignVhf" and isinstance(val, str):
                        callsign = val
                    elif path == "navigation.position" and isinstance(val, dict):
                        if "latitude" in val and "longitude" in val:
                            lat = float(val["latitude"])
                            lon = float(val["longitude"])
                    elif path == "navigation.speedOverGround" and isinstance(val, (int, float)):
                        sog = float(val) * 1.94384449
                    elif path == "navigation.speedThroughWater" and isinstance(val, (int, float)):
                        stw = float(val) * 1.94384449
                    elif path in ("navigation.courseOverGroundTrue", "navigation.courseOverGroundMagnetic") and isinstance(val, (int, float)):
                        if cog is None or path.endswith("True"):
                            cog = (math.degrees(float(val)) + 360.0) % 360.0
                    elif path in ("navigation.headingTrue", "navigation.headingMagnetic") and isinstance(val, (int, float)):
                        if hdg is None or path.endswith("True"):
                            hdg = (math.degrees(float(val)) + 360.0) % 360.0
                    elif path in ("environment.wind.speedTrue", "environment.wind.speedOverGround") and isinstance(val, (int, float)):
                        tws = max(0.0, float(val) * 1.94384449)
                    elif path in ("environment.wind.directionTrue", "environment.wind.directionMagnetic") and isinstance(val, (int, float)):
                        if twd is None or path.endswith("True"):
                            twd = (math.degrees(float(val)) + 360.0) % 360.0

            if is_self:
                if twd is not None:
                    self.base_twd = twd
                    self.twd = twd
                if tws is not None:
                    self.tws = tws
                if stw is not None and self.fleet:
                    self.fleet[0].stw = stw
                if lat is not None and lon is not None:
                    self.set_user_gps(lat, lon, sog=sog, cog=cog, heading=hdg)
                return True
            if mmsi > 0:
                self.ingest_live_target(mmsi=mmsi, name=name, lat=lat, lon=lon, sog=sog, cog=cog, heading=hdg, callsign=callsign)
                return True
            return False

    def get_own_identity(self):
        with self.lock:
            if self.fleet:
                return self.fleet[0].mmsi, self.fleet[0].name
            return 368000001, "Own Ship"

    def step(self, dt=1.0, decoder=None):
        with self.lock:
            if self.replaying and self.replay_frames and decoder:
                for _ in range(max(1, int(self.replay_speed))):
                    frame = self.replay_frames[self.replay_idx]
                    self.replay_idx = (self.replay_idx + 1) % len(self.replay_frames)
                    for line in frame:
                        decoder.parse_nmea(line)

            # Prune stale non-venue live AIS targets
            now = time.time()
            self.fleet = [
                b for b in self.fleet
                if b.is_own_ship or b.mmsi in self.venue_mmsis or (now - b.last_heard) < LIVE_STALE_SEC
            ]

            # Oscillate wind by +/- 8 degrees over 90s cycles
            self.wind_shift_t += dt
            base = getattr(self, "base_twd", 0.0)
            self.twd = (base + 8.0 * math.sin(self.wind_shift_t / 15.0) + 360.0) % 360.0

            # Wind shift relative to running median (None sentinel preserves 000° North)
            if self.twd_median is None:
                self.twd_median = self.twd
            else:
                diff = (self.twd - self.twd_median + 540.0) % 360.0 - 180.0
                self.twd_median = (self.twd_median + diff * 0.02 + 360.0) % 360.0
            self.twd_shift = (self.twd - self.twd_median + 540.0) % 360.0 - 180.0

            if now - self.last_wind_history_t >= 5.0:
                self.last_wind_history_t = now
                self.wind_history.append({"t": int(now), "twd": round(self.twd, 1), "shift": round(self.twd_shift, 1)})

            v_tide = VENUES.get(self.venue_id, VENUES["manchester"]).get("tide", (135.0, 0.8))
            base_set, base_drift = v_tide
            self.set_deg = (base_set + 6.0 * math.sin(self.wind_shift_t / 60.0)) % 360.0
            self.drift_kn = max(0.1, base_drift + 0.15 * math.cos(self.wind_shift_t / 45.0))

            # Multi-waypoint leg progression (loops cleanly across ordered waypoints)
            wps = self.waypoints or [
                {"name": "Windward", "lat": self.windward_lat, "lon": self.windward_lon},
                {"name": "Leeward", "lat": self.leeward_lat, "lon": self.leeward_lon},
            ]
            n_wp = len(wps)
            for b in self.fleet:
                wp = wps[b.leg_idx % n_wp]
                brg_wp = geo_bearing_deg(b.lat, b.lon, wp["lat"], wp["lon"])
                b_upwind = abs((brg_wp - self.twd + 540.0) % 360.0 - 180.0) <= 95.0
                b.step(dt, wp["lat"], wp["lon"], self.twd, self.tws, upwind=b_upwind,
                       set_deg=self.set_deg, drift_kn=self.drift_kn)
                if b.dtm < 0.025 and not getattr(b, "is_live", False):
                    b.leg_idx += 1
                    wp = wps[b.leg_idx % n_wp]
                    b.dtm = geo_distance_nm(b.lat, b.lon, wp["lat"], wp["lon"])

            own = self.fleet[0]
            if getattr(own, "is_live", False) and own.dtm < 0.025:
                own.leg_idx += 1
            self.active_mark_idx = own.leg_idx % n_wp
            active_wp = wps[self.active_mark_idx]
            self.target_lat, self.target_lon = active_wp["lat"], active_wp["lon"]
            own_brg = geo_bearing_deg(own.lat, own.lon, self.target_lat, self.target_lon)
            is_upwind_leg = abs((own_brg - self.twd + 540.0) % 360.0 - 180.0) <= 95.0
            self.current_leg = "windward" if is_upwind_leg else "leeward"

            if self.countdown_active and self.countdown_rem > 0:
                self.countdown_acc += max(0.0, float(dt))
                whole = int(self.countdown_acc)
                if whole > 0:
                    self.countdown_acc -= whole
                    self.countdown_rem = max(0, self.countdown_rem - whole)

            # Polars & Laylines (honoring custom or preset polar table)
            twa = abs((own.cog - self.twd + 540.0) % 360.0 - 180.0)
            self.target_sog = eval_polar_speed(self.polar_table, self.tws, twa)
            self.opt_upwind_twa, self.opt_downwind_twa = solve_polar_vmg_angles(self.polar_table, self.tws)
            self.polar_perf_pct = (own.sog / max(self.target_sog, 0.5)) * 100.0

            lay_twa = self.opt_upwind_twa if is_upwind_leg else self.opt_downwind_twa
            port_lay, stbd_lay = calc_laylines(self.target_lat, self.target_lon, self.twd, lay_twa)
            self.port_layline_brg = port_lay
            self.stbd_layline_brg = stbd_lay

            # Track own-ship breadcrumb & tack/gybe debrief stats
            if self._last_tack_stbd is not None and own.starboard_tack != self._last_tack_stbd:
                if own.sog >= 2.0 and (now - self._last_maneuver_ts) >= 15.0:
                    if twa <= 95.0:
                        self.debrief_tacks += 1
                    else:
                        self.debrief_gybes += 1
                    self._last_maneuver_ts = now
            self._last_tack_stbd = own.starboard_tack
            if not self.track_points or (now - self.track_points[-1]["ts"]) >= 2.0:
                self.track_points.append({
                    "ts": now,
                    "lat": own.lat,
                    "lon": own.lon,
                    "sog": round(own.sog, 2),
                    "cog": round(own.cog, 1),
                    "vmc": round(own.vmc, 2),
                    "polar_pct": round(self.polar_perf_pct, 1),
                })

            # Multi-leg segment distances for PHRF Time-on-Distance scoring
            seg_lens = []
            for i in range(n_wp):
                nxt_wp = wps[(i + 1) % n_wp]
                seg_lens.append(max(0.15, geo_distance_nm(wps[i]["lat"], wps[i]["lon"], nxt_wp["lat"], nxt_wp["lon"])))
            start_mid_lat = (self.pin_lat + self.rc_lat) * 0.5
            start_mid_lon = (self.pin_lon + self.rc_lon) * 0.5
            first_leg_nm = max(0.15, geo_distance_nm(start_mid_lat, start_mid_lon, wps[0]["lat"], wps[0]["lon"]))
            top_leg = max(max(x.leg_idx for x in self.fleet), n_wp - 1)
            total_course_nm = first_leg_nm + sum(seg_lens[(j - 1) % n_wp] for j in range(1, top_leg + 1))

            def rem_to_top(boat):
                rem = boat.dtm
                for j in range(boat.leg_idx, top_leg):
                    rem += seg_lens[j % n_wp]
                return rem

            own_rem_nm = rem_to_top(own)

            # Calculate handicap standings & CPA relative to own boat
            for b in self.fleet:
                if b == own:
                    b.dist_delta_m = 0.0
                    b.corrected_delta_s = 0.0
                    b.status = "TIE"
                    b.cpa_nm = 0.0
                    b.tcpa_s = 0.0
                    b.is_collision_hazard = False
                    continue

                comp_rem_nm = rem_to_top(b)
                # Distance ahead (+) or behind (-) along course progression
                b.dist_delta_m = (comp_rem_nm - own_rem_nm) * METERS_PER_NM

                # Full-course PHRF Time-on-Distance allowance (+ = own beating comp, - = comp beating own)
                allowance_dist_nm = max(total_course_nm, own_rem_nm, comp_rem_nm)
                time_allowance_s = (b.phrf - own.phrf) * allowance_dist_nm

                own_time_s = (own_rem_nm / max(own.sog, 0.2)) * 3600.0
                comp_time_s = (comp_rem_nm / max(b.sog, 0.2)) * 3600.0
                water_lead_s = comp_time_s - own_time_s

                b.corrected_delta_s = water_lead_s - time_allowance_s

                if b.corrected_delta_s > 15.0:
                    b.status = "SAVING TIME"
                elif b.corrected_delta_s < -15.0:
                    b.status = "LOSING TIME"
                else:
                    b.status = "TIE"

                # CPA & TCPA collision detection (include tcpa == 0 when already within hazard radius)
                cpa_dist, tcpa_sec = calc_cpa(own.lat, own.lon, own.sog, own.cog, b.lat, b.lon, b.sog, b.cog)
                b.cpa_nm = round(cpa_dist, 2)
                b.tcpa_s = round(tcpa_sec, 0)
                b.is_collision_hazard = bool(cpa_dist < 0.25 and 0 <= tcpa_sec < 900)

            # Fleet ranking: ascending corrected_delta_s (lowest/negative = leading)
            ranked = sorted(self.fleet, key=lambda x: x.corrected_delta_s)
            for i, b in enumerate(ranked, 1):
                b.rank = i

    def start_recording(self):
        with self.lock:
            self.stop_recording()
            self.track_fh = open(TRACK_FILE, "w", encoding="ascii")
            self.track_fh.write(f"#NMEA_TRACK_V1 {int(time.time())}\n")
            self.track_fh.write(f"#META venue={self.venue_id} twd={self.base_twd:.1f} tws={self.tws:.1f}\n")
            self.track_fh.flush()
            self.recording = True

    def stop_recording(self):
        with self.lock:
            self.recording = False
            if self.track_fh is not None:
                try:
                    self.track_fh.close()
                except Exception:
                    pass
                self.track_fh = None

    def record_frame(self, sentences):
        with self.lock:
            if not self.recording or not sentences or self.track_fh is None:
                return
            try:
                if self.track_fh.tell() >= 10 * 1024 * 1024:
                    self.stop_recording()
                    return
                self.track_fh.write(f"#TICK {int(time.time())}\n")
                for s in sentences:
                    self.track_fh.write(s + "\n")
                self.track_fh.flush()
            except Exception:
                self.stop_recording()

    def start_replay(self, speed=1):
        with self.lock:
            self.stop_recording()
        if not os.path.exists(TRACK_FILE):
            return False, "no track recorded yet"
        frames = []
        cur = []
        meta_twd = None
        meta_tws = None
        with open(TRACK_FILE, "r", encoding="ascii", errors="ignore") as f:
            for raw in f:
                line = raw.strip()
                if not line:
                    continue
                if line.startswith("#META "):
                    for kv in line[6:].split():
                        if kv.startswith("twd="):
                            try:
                                meta_twd = float(kv[4:])
                            except ValueError:
                                pass
                        elif kv.startswith("tws="):
                            try:
                                meta_tws = float(kv[4:])
                            except ValueError:
                                pass
                    continue
                if line.startswith("#TICK"):
                    if cur:
                        frames.append(cur)
                        cur = []
                    continue
                if not line.startswith("#"):
                    cur.append(line)
        if cur:
            frames.append(cur)
        if not frames:
            return False, "recorded track is empty"
        with self.lock:
            if meta_twd is not None and math.isfinite(meta_twd):
                self.base_twd = meta_twd % 360.0
                self.twd = self.base_twd
                self.twd_median = self.base_twd
            if meta_tws is not None and math.isfinite(meta_tws):
                self.tws = max(0.0, meta_tws)
            self.replay_frames = frames
            self.replay_idx = 0
            self.replay_speed = max(1, min(10, int(speed)))
            self.replaying = True
            return True, f"loaded {len(frames)} frames"

    def stop_replay(self):
        with self.lock:
            self.replaying = False
            for b in self.fleet:
                if b.mmsi in self.venue_mmsis:
                    b.is_live = False

    def set_replay_speed(self, speed):
        with self.lock:
            self.replay_speed = max(1, min(10, int(speed)))

    def get_replay_status(self):
        with self.lock:
            return {
                "recording": self.recording,
                "replaying": self.replaying,
                "speed": self.replay_speed,
                "frame": self.replay_idx,
                "total_frames": len(self.replay_frames),
                "has_track": os.path.exists(TRACK_FILE),
            }

    def encode_aton_mark(self):
        """Broadcast Windward mark as an AIS Aid-to-Navigation (Type 21, 272-bit compliant)."""
        b = Bits().u(21, 6).u(0, 2).u(993680001, 30).u(20, 5)  # Cardinal buoy
        b.text("WINDWARD MARK", 20).u(1, 1)
        b.s(round(self.windward_lon * 600000), 28).s(round(self.windward_lat * 600000), 27)
        b.u(2, 9).u(2, 9).u(2, 6).u(2, 6).u(1, 4)  # Dim A,B,C,D + 4-bit EPFD (GPS=1)
        b.u(int(time.time()) % 60, 6).u(0, 1).u(0, 8).u(0, 1).u(0, 1).u(0, 1).u(0, 1)  # 272 bits
        payload, fill = b.armour()
        return nmea_sentences(payload, fill, talker="AIVDM")

    def build_tick_sentences(self, step_count):
        with self.lock:
            sentences = []
            if step_count % 10 == 1:
                sentences.extend(self.encode_aton_mark())
            for b in self.fleet:
                sentences.extend(b.encode_ais_position())
                if step_count % 30 == 1:
                    sentences.extend(b.encode_ais_static())
                if b.is_own_ship:
                    sentences.append(make_rmc_sentence(b.lat, b.lon, b.sog, b.cog))
            return sentences

    def print_leaderboard(self):
        with self.lock:
            twd, tws = self.twd, self.tws
            fleet_snap = sorted(self.fleet, key=lambda x: x.rank)
        sys.stdout.write("\x1b[2J\x1b[H")
        print("=" * 80)
        print(f"  SAILING RACE HANDICAP MONITOR & TRACKER  |  Wind: {twd:03.0f}° @ {tws:.1f} kn")
        print("=" * 80)
        print(f" {'Rank':<5} {'Sail #':<10} {'Name':<15} {'Type':<12} {'PHRF':<6} {'SOG':<7} {'DTM':<9} {'Lead':<10} {'Handicap Delta':<14}")
        print("-" * 80)
        for b in fleet_snap:
            marker = " *" if b.is_own_ship else "  "
            dtm_str = f"{b.dtm:.2f} nm"
            lead_str = f"{b.dist_delta_m:+6.0f} m" if not b.is_own_ship else "---"

            if b.is_own_ship:
                delta_str = "OWN SHIP"
            else:
                mins = int(abs(b.corrected_delta_s) // 60)
                secs = int(abs(b.corrected_delta_s) % 60)
                sign = "+" if b.corrected_delta_s >= 0 else "-"
                delta_str = f"{sign}{mins}:{secs:02d} ({b.status[:4]})"

            print(f" {b.rank:<5}{marker}{b.sail_no:<8} {b.name:<15} {b.model:<12} {b.phrf:<6} {b.sog:4.1f} kn {dtm_str:<9} {lead_str:<10} {delta_str}")
        print("=" * 80)
        print(" [Serving NMEA over TCP/UDP port 10110] | [Web Dashboard on http://localhost:8088]")
        print(" Press Ctrl+C to stop.")

    def get_debrief(self):
        with self.lock:
            pts = list(self.track_points)
            dist_nm = 0.0
            for i in range(1, len(pts)):
                d = geo_distance_nm(pts[i - 1]["lat"], pts[i - 1]["lon"], pts[i]["lat"], pts[i]["lon"])
                if d < 1.0:
                    dist_nm += d
            dur_s = max(0, int(pts[-1]["ts"] - pts[0]["ts"])) if len(pts) >= 2 else 0
            avg_sog = sum(p["sog"] for p in pts) / len(pts) if pts else 0.0
            max_sog = max((p["sog"] for p in pts), default=0.0)
            avg_vmc = sum(p["vmc"] for p in pts) / len(pts) if pts else 0.0
            avg_pol = sum(p["polar_pct"] for p in pts) / len(pts) if pts else 0.0
            return {
                "samples": len(pts),
                "duration_s": dur_s,
                "distance_nm": round(dist_nm, 2),
                "tacks": self.debrief_tacks,
                "gybes": self.debrief_gybes,
                "avg_sog": round(avg_sog, 2),
                "max_sog": round(max_sog, 2),
                "avg_vmc": round(avg_vmc, 2),
                "avg_polar_pct": round(avg_pol, 1),
            }

    def export_gpx_xml(self):
        with self.lock:
            pts = list(self.track_points)
            wps = list(self.waypoints)
            pin = (self.pin_lat, self.pin_lon)
            rc = (self.rc_lat, self.rc_lon)
            own_name = self.fleet[0].name if self.fleet else "SailSight"
            venue_name = VENUES.get(self.venue_id, {}).get("name", "SailSight Regatta")

        def _xml_text(s):
            cleaned = "".join(ch for ch in str(s) if ord(ch) >= 0x20 or ch in "\t\n\r")
            return html.escape(cleaned)

        buf = io.StringIO()
        buf.write('<?xml version="1.0" encoding="UTF-8"?>\n')
        buf.write('<gpx version="1.1" creator="SailSight" xmlns="http://www.topografix.com/GPX/1/1">\n')
        buf.write(f'  <metadata><name>{_xml_text(venue_name)} - {_xml_text(own_name)}</name></metadata>\n')
        buf.write(f'  <wpt lat="{pin[0]:.6f}" lon="{pin[1]:.6f}"><name>Start Pin</name></wpt>\n')
        buf.write(f'  <wpt lat="{rc[0]:.6f}" lon="{rc[1]:.6f}"><name>RC Boat</name></wpt>\n')
        for idx, wp in enumerate(wps):
            buf.write(f'  <wpt lat="{wp["lat"]:.6f}" lon="{wp["lon"]:.6f}"><name>{_xml_text("M" + str(idx + 1) + " " + wp["name"])}</name></wpt>\n')
        buf.write(f'  <trk><name>{_xml_text(own_name)} Track</name><trkseg>\n')
        for p in pts:
            iso_t = datetime.datetime.fromtimestamp(p["ts"], tz=datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
            buf.write(
                f'    <trkpt lat="{p["lat"]:.6f}" lon="{p["lon"]:.6f}">'
                f'<time>{iso_t}</time>'
                f'<extensions><speed>{p["sog"] * 0.514444:.2f}</speed><course>{p["cog"]:.1f}</course></extensions>'
                f'</trkpt>\n'
            )
        buf.write("  </trkseg></trk>\n</gpx>\n")
        return buf.getvalue()

    def get_state_json(self):
        with self.lock:
            v = VENUES.get(self.venue_id, VENUES["manchester"])
            mnames = v.get("mark_names", {})
            wps = list(self.waypoints) or [
                {"name": mnames.get("windward", "Windward"), "lat": self.windward_lat, "lon": self.windward_lon},
                {"name": mnames.get("leeward", "Leeward"), "lat": self.leeward_lat, "lon": self.leeward_lon},
            ]
            act_idx = max(0, min(len(wps) - 1, self.active_mark_idx))
            act_wp = wps[act_idx]
            ww_wp = wps[0]
            lw_wp = wps[-1] if len(wps) > 1 else {"name": mnames.get("leeward", "Leeward"), "lat": self.leeward_lat, "lon": self.leeward_lon}
            mid_lat = (self.pin_lat + self.rc_lat) * 0.5
            mid_lon = (self.pin_lon + self.rc_lon) * 0.5
            course_nm = geo_distance_nm(mid_lat, mid_lon, wps[0]["lat"], wps[0]["lon"])
            for i in range(1, len(wps)):
                course_nm += geo_distance_nm(wps[i - 1]["lat"], wps[i - 1]["lon"], wps[i]["lat"], wps[i]["lon"])

            return {
                "venue": self.venue_id,
                "venue_name": v["name"],
                "venue_subtitle": v["subtitle"],
                "center": [self.center_lat, self.center_lon],
                "twd": round(self.twd, 1),
                "tws": round(self.tws, 1),
                "twd_median": round(self.twd_median if self.twd_median is not None else self.twd, 1),
                "twd_shift": round(self.twd_shift, 1),
                "countdown": self.countdown_rem,
                "wind_history": list(self.wind_history),
                "replay": {
                    "recording": self.recording,
                    "replaying": self.replaying,
                    "speed": self.replay_speed,
                    "frame": self.replay_idx,
                    "total_frames": len(self.replay_frames),
                    "has_track": os.path.exists(TRACK_FILE),
                },
                "current": {
                    "set": round(self.set_deg, 1),
                    "drift": round(self.drift_kn, 2),
                },
                "polars": {
                    "boat_class": self.polar_table.get("boat_class", "Sabre 36-2"),
                    "custom": bool(self.polar_table.get("custom")),
                    "target_sog": round(self.target_sog, 1),
                    "opt_upwind_twa": round(self.opt_upwind_twa, 1),
                    "opt_downwind_twa": round(self.opt_downwind_twa, 1),
                    "polar_perf_pct": round(self.polar_perf_pct, 0),
                },
                "laylines": {
                    "port": round(self.port_layline_brg, 1),
                    "starboard": round(self.stbd_layline_brg, 1),
                },
                "course": {
                    "preset": self.course_preset,
                    "pin": {"name": mnames.get("pin", "Pin End"), "lat": self.pin_lat, "lon": self.pin_lon},
                    "rc": {"name": mnames.get("rc", "RC Boat"), "lat": self.rc_lat, "lon": self.rc_lon},
                    "windward": {"name": ww_wp["name"], "lat": ww_wp["lat"], "lon": ww_wp["lon"]},
                    "leeward": {"name": lw_wp["name"], "lat": lw_wp["lat"], "lon": lw_wp["lon"]},
                    "waypoints": wps,
                    "active_mark_idx": act_idx,
                    "active_target": {"name": act_wp["name"], "lat": act_wp["lat"], "lon": act_wp["lon"]},
                    "total_nm": round(course_nm, 2),
                    "leg": self.current_leg,
                },
                "debrief": self.get_debrief(),
                "fleet": [
                    {
                        "mmsi": b.mmsi,
                        "sail_no": b.sail_no,
                        "name": b.name,
                        "model": b.model,
                        "phrf": b.phrf,
                        "lat": b.lat,
                        "lon": b.lon,
                        "sog": round(b.sog, 1),
                        "cog": round(b.cog, 1),
                        "heading": round(b.heading, 1),
                        "is_own_ship": b.is_own_ship,
                        "is_live": getattr(b, "is_live", False),
                        "starboard_tack": b.starboard_tack,
                        "leg": "windward" if b.leg_idx % 2 == 0 else "leeward",
                        "leg_idx": b.leg_idx,
                        "dtm": round(b.dtm, 2),
                        "vmc": round(b.vmc, 1),
                        "dist_delta_m": round(b.dist_delta_m, 0),
                        "corrected_delta_s": round(b.corrected_delta_s, 0),
                        "status": b.status,
                        "rank": b.rank,
                        "cpa_nm": getattr(b, "cpa_nm", 0.0),
                        "tcpa_s": getattr(b, "tcpa_s", 0.0),
                        "is_collision_hazard": getattr(b, "is_collision_hazard", False),
                    }
                    for b in self.fleet
                ]
            }


# ---------------------------------------------------------------------------
# Network Servers (TCP, UDP, Web Visualizer) & Live AIS Ingestion
# ---------------------------------------------------------------------------

sim_instance = None
sim_decoder = None
CHART_CACHE = OrderedDict()
CHART_NEG_CACHE = OrderedDict()
CHART_INFLIGHT = {}
CHART_CACHE_LOCK = threading.Lock()
CHART_CACHE_MAX = 128
CHART_NEG_MAX = 256
CHART_NEG_TTL_S = 15.0
CHART_MAX_BYTES = 2 * 1024 * 1024


def _is_valid_png(res, width, height):
    if not res or len(res) < 67 or len(res) > CHART_MAX_BYTES:
        return False
    if not res.startswith(b"\x89PNG\r\n\x1a\n") or res[12:16] != b"IHDR":
        return False
    w, h = struct.unpack(">II", res[16:24])
    return w == width and h == height


def _normalize_bbox(raw_bbox):
    parts = [p.strip() for p in str(raw_bbox).split(",")]
    if len(parts) != 4:
        return None
    try:
        vals = [float(p) for p in parts]
    except ValueError:
        return None
    if any(not math.isfinite(v) or abs(v) > 25000000.0 for v in vals):
        return None
    if vals[0] >= vals[2] or vals[1] >= vals[3]:
        return None
    return ",".join(str(int(round(v))) for v in vals)


def _chart_cache_get(key):
    with CHART_CACHE_LOCK:
        val = CHART_CACHE.get(key)
        if val is not None:
            CHART_CACHE.move_to_end(key)
            return True, val
        neg_ts = CHART_NEG_CACHE.get(key)
        if neg_ts is not None:
            if time.monotonic() - neg_ts < CHART_NEG_TTL_S:
                return True, None
            del CHART_NEG_CACHE[key]
        return False, None


def _chart_cache_put(key, val):
    with CHART_CACHE_LOCK:
        if val is None:
            now = time.monotonic()
            CHART_NEG_CACHE[key] = now
            CHART_NEG_CACHE.move_to_end(key)
            if len(CHART_NEG_CACHE) > CHART_NEG_MAX:
                expired = [k for k, ts in CHART_NEG_CACHE.items() if now - ts >= CHART_NEG_TTL_S]
                for k in expired:
                    del CHART_NEG_CACHE[k]
                while len(CHART_NEG_CACHE) > CHART_NEG_MAX:
                    CHART_NEG_CACHE.popitem(last=False)
            return
        CHART_NEG_CACHE.pop(key, None)
        CHART_CACHE[key] = val
        CHART_CACHE.move_to_end(key)
        while len(CHART_CACHE) > CHART_CACHE_MAX:
            CHART_CACHE.popitem(last=False)


def _fetch_wms_upstream(bbox, width, height):
    qs_export = urllib.parse.urlencode({
        "bbox": bbox,
        "bboxSR": "3857",
        "imageSR": "3857",
        "size": f"{width},{height}",
        "format": "png",
        "f": "image",
    })
    # Tier 1: NOAA MaritimeChartService ENC WMS (US waters; >1600B filters blank non-US tiles)
    try:
        params = {
            "SERVICE": "WMS",
            "VERSION": "1.3.0",
            "REQUEST": "GetMap",
            "LAYERS": "1,2,3,4,5,6,7",
            "CRS": "EPSG:3857",
            "BBOX": bbox,
            "WIDTH": str(width),
            "HEIGHT": str(height),
            "FORMAT": "image/png",
            "TRANSPARENT": "FALSE"
        }
        wms_url = "https://gis.charttools.noaa.gov/arcgis/rest/services/MCS/NOAAChartDisplay/MapServer/exts/MaritimeChartService/WMSServer?" + urllib.parse.urlencode(params)
        req = urllib.request.Request(wms_url, headers={"User-Agent": "Mozilla/5.0 SailSight/2.0"})
        with urllib.request.urlopen(req, timeout=4) as resp:
            res = resp.read(CHART_MAX_BYTES + 1)
            if _is_valid_png(res, width, height) and len(res) > 1600:
                return res
    except Exception:
        pass

    # Tier 2: NOAA ENC ArcGIS MapServer Export
    try:
        url2 = "https://gis.charttools.noaa.gov/arcgis/rest/services/MCS/NOAAChartDisplay/MapServer/export?" + qs_export
        req = urllib.request.Request(url2, headers={"User-Agent": "Mozilla/5.0 SailSight/2.0"})
        with urllib.request.urlopen(req, timeout=4) as resp:
            res = resp.read(CHART_MAX_BYTES + 1)
            if _is_valid_png(res, width, height) and len(res) > 1600:
                return res
    except Exception:
        pass

    return None


def fetch_nautical_chart(bbox, width=512, height=512):
    norm_bbox = _normalize_bbox(bbox)
    if norm_bbox is None:
        return None
    cache_key = f"{norm_bbox}_{width}_{height}"
    hit, png_data = _chart_cache_get(cache_key)
    if hit:
        return png_data

    # Single-flight deduplication so concurrent requests for the same tile don't stampede NOAA
    owner = False
    with CHART_CACHE_LOCK:
        ev = CHART_INFLIGHT.get(cache_key)
        if ev is None:
            ev = threading.Event()
            CHART_INFLIGHT[cache_key] = ev
            owner = True
    if not owner:
        ev.wait(timeout=14.0)
        _, png_data = _chart_cache_get(cache_key)
        return png_data

    try:
        res = _fetch_wms_upstream(norm_bbox, width, height)
        _chart_cache_put(cache_key, res)
        return res
    finally:
        with CHART_CACHE_LOCK:
            CHART_INFLIGHT.pop(cache_key, None)
            ev.set()


class AisDecoder:
    """Thread-safe NMEA-0183 & AIS Stream Decoder (AIVDM, AIVDO, GPRMC)."""
    def __init__(self, callback, own_resolver=None, mark_callback=None):
        self.callback = callback
        self.own_resolver = own_resolver
        self.mark_callback = mark_callback
        self.fragments = OrderedDict()
        self.names = OrderedDict()
        self._lock = threading.Lock()

    def _put_name(self, mmsi, name):
        with self._lock:
            self.names[mmsi] = name
            self.names.move_to_end(mmsi)
            while len(self.names) > 512:
                self.names.popitem(last=False)

    def _get_name(self, mmsi):
        with self._lock:
            val = self.names.get(mmsi)
            if val is not None:
                self.names.move_to_end(mmsi)
            return val

    def parse_nmea(self, line):
        s = line.strip()
        if not s:
            return
        if s.startswith("\\"):
            end_tag = s.find("\\", 1)
            if end_tag < 0:
                return
            s = s[end_tag + 1:].lstrip()
        start = s.find("!")
        dollar = s.find("$")
        if start < 0 or (dollar >= 0 and dollar < start):
            start = dollar
        if start < 0:
            return
        s = s[start:]
        if not verify_checksum(s):
            return

        body = s[1:].split("*")[0]
        fields = body.split(",")
        cmd = fields[0]

        # 1. Standard GPS RMC: $GPRMC, $GNRMC, $IIRMC
        if len(cmd) == 5 and cmd.endswith("RMC") and len(fields) >= 10:
            if fields[2] == "A":  # Active
                try:
                    lat = self._parse_coord(fields[3], fields[4])
                    lon = self._parse_coord(fields[5], fields[6])
                    if lat is None or lon is None:
                        return
                    sog = float(fields[7]) if fields[7] else None
                    cog = float(fields[8]) if fields[8] else None
                    if (sog is not None and not math.isfinite(sog)) or (cog is not None and not math.isfinite(cog)):
                        return
                    own_mmsi, own_name = self.own_resolver() if self.own_resolver else (368000001, "Own Ship")
                    self.callback(mmsi=own_mmsi, name=own_name, lat=lat, lon=lon, sog=sog, cog=cog, heading=None)
                except Exception:
                    pass
            return

        # 2. AIS Sentences: !AIVDM, !AIVDO, !BSVDM, etc.
        if len(cmd) == 5 and cmd[2:] in ("VDM", "VDO") and len(fields) >= 7:
            is_vdo = cmd.endswith("VDO")
            try:
                total_parts = int(fields[1])
                part_num = int(fields[2])
                seq_id = fields[3]
                channel = fields[4] or "A"
                payload = fields[5]
                fill_bits = int(fields[6]) if fields[6] else 0
                if (total_parts < 1 or total_parts > 9 or part_num < 1 or part_num > total_parts
                        or not (0 <= fill_bits <= 5) or len(payload) > 80):
                    return

                if total_parts == 1:
                    self._decode_payload(payload, fill_bits, is_vdo=is_vdo)
                else:
                    full_payload = None
                    final_fill = 0
                    now = time.monotonic()
                    key = (channel, seq_id, total_parts, is_vdo)
                    with self._lock:
                        if len(self.fragments) >= 64:
                            stale = [k for k, v in self.fragments.items() if now - v[0] > 30.0]
                            for k in stale:
                                del self.fragments[k]
                            while len(self.fragments) >= 64:
                                self.fragments.popitem(last=False)
                        entry = self.fragments.get(key)
                        if entry is None:
                            entry = [now, {}, 0]
                            self.fragments[key] = entry
                        entry[0] = now
                        self.fragments.move_to_end(key)
                        entry[1][part_num] = payload
                        if part_num == total_parts:
                            entry[2] = fill_bits
                        if len(entry[1]) == total_parts:
                            if all(i in entry[1] for i in range(1, total_parts + 1)):
                                full_payload = "".join(entry[1][i] for i in range(1, total_parts + 1))
                                final_fill = entry[2]
                            del self.fragments[key]
                    if full_payload is not None:
                        self._decode_payload(full_payload, final_fill, is_vdo=is_vdo)
            except Exception:
                pass

    def _parse_coord(self, raw, hemi):
        if "." not in raw or hemi not in ("N", "S", "E", "W"):
            return None
        deg_digits = 2 if hemi in ("N", "S") else 3
        dot = raw.find(".")
        if dot < deg_digits + 2:
            return None
        try:
            deg = int(raw[:deg_digits])
            minutes = float(raw[deg_digits:])
        except ValueError:
            return None
        max_deg = 90 if hemi in ("N", "S") else 180
        if not (math.isfinite(minutes) and 0 <= deg <= max_deg and 0.0 <= minutes < 60.0):
            return None
        dec = deg + (minutes / 60.0)
        if dec > max_deg:
            return None
        return -dec if hemi in ("S", "W") else dec

    def _unarmour(self, armoured, fill_bits=0):
        bits = []
        for ch in armoured:
            v = ord(ch) - 48
            if v > 40:
                v -= 8
            if v < 0 or v > 63:
                return []
            for i in range(5, -1, -1):
                bits.append((v >> i) & 1)
        if fill_bits and len(bits) >= fill_bits:
            del bits[-fill_bits:]
        return bits

    def _get_u(self, bits, start, length):
        if start + length > len(bits):
            return 0
        val = 0
        for b in bits[start:start + length]:
            val = (val << 1) | b
        return val

    def _get_s(self, bits, start, length):
        val = self._get_u(bits, start, length)
        if val & (1 << (length - 1)):
            val -= (1 << length)
        return val

    def _get_ascii(self, bits, start, chars):
        out = []
        for i in range(chars):
            c = self._get_u(bits, start + i * 6, 6)
            if c == 0:
                break
            out.append(chr(c + 64 if c < 32 else c))
        return "".join(out).strip("@").strip()

    def _decode_payload(self, payload, fill_bits=0, is_vdo=False):
        bits = self._unarmour(payload, fill_bits)
        if len(bits) < 38:
            return

        msg_type = self._get_u(bits, 0, 6)
        mmsi = self._get_u(bits, 8, 30)
        if is_vdo and self.own_resolver:
            own_mmsi, own_name = self.own_resolver()
            mmsi = own_mmsi
        else:
            own_name = None

        # Type 1, 2, 3: Class A Position Report
        if msg_type in (1, 2, 3) and len(bits) >= 137:
            raw_sog = self._get_u(bits, 50, 10)
            sog = (raw_sog / 10.0) if raw_sog < 1023 else None
            lon = self._get_s(bits, 61, 28) / 600000.0
            lat = self._get_s(bits, 89, 27) / 600000.0
            raw_cog = self._get_u(bits, 116, 12)
            cog = (raw_cog / 10.0) if raw_cog < 3600 else None
            hdg = self._get_u(bits, 128, 9)
            hdg = hdg if hdg < 360 else cog
            name = own_name or self._get_name(mmsi)
            if -90 <= lat <= 90 and -180 <= lon <= 180 and not (lat == 0.0 and lon == 0.0):
                self.callback(mmsi=mmsi, name=name, lat=lat, lon=lon, sog=sog, cog=cog, heading=hdg)

        # Type 18: Class B Position Report
        elif msg_type == 18 and len(bits) >= 133:
            raw_sog = self._get_u(bits, 46, 10)
            sog = (raw_sog / 10.0) if raw_sog < 1023 else None
            lon = self._get_s(bits, 57, 28) / 600000.0
            lat = self._get_s(bits, 85, 27) / 600000.0
            raw_cog = self._get_u(bits, 112, 12)
            cog = (raw_cog / 10.0) if raw_cog < 3600 else None
            hdg = self._get_u(bits, 124, 9)
            hdg = hdg if hdg < 360 else cog
            name = own_name or self._get_name(mmsi)
            if -90 <= lat <= 90 and -180 <= lon <= 180 and not (lat == 0.0 and lon == 0.0):
                self.callback(mmsi=mmsi, name=name, lat=lat, lon=lon, sog=sog, cog=cog, heading=hdg)

        # Type 5: Class A Static Data (Vessel Name)
        elif msg_type == 5 and len(bits) >= 232:
            vessel_name = self._get_ascii(bits, 112, 20)
            if vessel_name:
                self._put_name(mmsi, vessel_name)
                self.callback(mmsi=mmsi, name=vessel_name, lat=None, lon=None, sog=None, cog=None, heading=None)

        # Type 21: Aid-to-Navigation Report (e.g. Windward Mark buoy)
        elif msg_type == 21 and len(bits) >= 219:
            aton_name = self._get_ascii(bits, 43, 20)
            lon = self._get_s(bits, 164, 28) / 600000.0
            lat = self._get_s(bits, 192, 27) / 600000.0
            if -90 <= lat <= 90 and -180 <= lon <= 180 and not (lat == 0.0 and lon == 0.0):
                if self.mark_callback and (mmsi == 993680001 or "WINDWARD" in aton_name.upper()):
                    self.mark_callback("windward", lat, lon)

        # Type 24A: Class B Static Name
        elif msg_type == 24 and len(bits) >= 160:
            part = self._get_u(bits, 38, 2)
            if part == 0:
                vessel_name = self._get_ascii(bits, 40, 20)
                if vessel_name:
                    self._put_name(mmsi, vessel_name)
                    self.callback(mmsi=mmsi, name=vessel_name, lat=None, lon=None, sog=None, cog=None, heading=None)


CONFIG_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "race_config.json")
CONFIG_LOCK = threading.Lock()

SERVER_CONFIG = {
    "flags": {
        "laylines": False,
        "tidal_current": False,
        "cpa_warnings": False,
        "wind_shift": False,
        "polars": False,
        "voice_coach": False,
        "start_pinger": False,
        "calculator": False,
    },
    "theme": "dark",
    "ribbon_format": 1,
    "wake_lock": True,
    "source": "demo",
    "venue": "manchester",
    "custom_fleet": {},
}


def load_server_config():
    with CONFIG_LOCK:
        if os.path.exists(CONFIG_FILE):
            try:
                with open(CONFIG_FILE, "r", encoding="utf-8") as f:
                    data = json.load(f)
                if isinstance(data, dict):
                    if isinstance(data.get("flags"), dict):
                        SERVER_CONFIG["flags"].update(data["flags"])
                    for k in ("theme", "ribbon_format", "wake_lock", "source", "venue", "custom_fleet"):
                        if k in data:
                            SERVER_CONFIG[k] = data[k]
            except Exception:
                pass


def save_server_config():
    try:
        tmp = CONFIG_FILE + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(SERVER_CONFIG, f, indent=2)
        os.replace(tmp, CONFIG_FILE)
    except Exception:
        pass


_PRIVATE_V4_NETS = (
    ipaddress.ip_network("10.0.0.0/8"),
    ipaddress.ip_network("172.16.0.0/12"),
    ipaddress.ip_network("192.168.0.0/16"),
)


def _allowed_cors_origin(origin):
    if not origin:
        return None
    if origin == "https://boatrace.cwmoriarty.com":
        return origin
    try:
        u = urllib.parse.urlparse(origin)
        host = (u.hostname or "").lower()
        if u.scheme not in ("http", "https") or not host:
            return None
        if u.username or u.password or u.path or u.params or u.query or u.fragment:
            return None
        port = u.port
        if port is not None and not (1 <= port <= 65535):
            return None
        if host in ("localhost", "sailsight.local", "ais-display.local"):
            return origin
        try:
            ip = ipaddress.ip_address(host)
        except ValueError:
            return None
        if isinstance(ip, ipaddress.IPv4Address) and (
            ip == ipaddress.IPv4Address("127.0.0.1")
            or any(ip in net for net in _PRIVATE_V4_NETS)
        ):
            return origin
    except Exception:
        pass
    return None


class WebHandler(http.server.BaseHTTPRequestHandler):
    timeout = 10

    def _send_cors_headers(self):
        origin = _allowed_cors_origin(self.headers.get("Origin"))
        if origin:
            self.send_header("Access-Control-Allow-Origin", origin)
            self.send_header("Vary", "Origin")
            self.send_header("Access-Control-Allow-Private-Network", "true")

    def _send_bytes(self, status, ctype, data, head_only=False, extra_headers=None):
        try:
            self.send_response(status)
            self.send_header("Content-Type", ctype)
            self._send_cors_headers()
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.end_headers()
            if not head_only and data is not None:
                self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _send_json(self, status, obj, head_only=False):
        data = json.dumps(obj).encode("utf-8")
        self._send_bytes(status, "application/json", data, head_only=head_only,
                         extra_headers={"Cache-Control": "no-store"})

    def do_OPTIONS(self):
        try:
            self.send_response(204)
            self._send_cors_headers()
            self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
            self.send_header("Access-Control-Allow-Headers", "Content-Type, Authorization")
            self.end_headers()
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_GET(self, head_only=False):
        parsed = urllib.parse.urlparse(self.path)
        clean_path = parsed.path
        qs = urllib.parse.parse_qs(parsed.query)

        if clean_path == "/api/pair_info":
            self._send_json(200, {
                "ok": True,
                "hostname": "sailsight.local",
                "pwa_url": "https://boatrace.cwmoriarty.com",
                "simulator": True,
            }, head_only=head_only)
            return

        if clean_path == "/api/config":
            with CONFIG_LOCK:
                data = json.dumps(SERVER_CONFIG).encode("utf-8")
            self._send_bytes(200, "application/json", data, head_only=head_only,
                             extra_headers={"Cache-Control": "no-store"})
            return

        if clean_path == "/api/race":
            if not head_only and "venue" in qs and sim_instance:
                sim_instance.set_venue(qs["venue"][0])
            self._send_json(200, sim_instance.get_state_json(), head_only=head_only)
            return

        if clean_path in ("/api/venue", "/api/venues"):
            if not head_only and "set" in qs and sim_instance:
                sim_instance.set_venue(qs["set"][0])
            with sim_instance.lock:
                cur_venue = sim_instance.venue_id
            venues_list = [
                {
                    "id": k,
                    "name": v["name"],
                    "subtitle": v["subtitle"],
                    "twd": v["twd"],
                    "tws": v["tws"],
                    "center": [v["center_lat"], v["center_lon"]],
                    "marks": v["marks"],
                    "boats": v["boats"],
                }
                for k, v in VENUES.items()
            ]
            self._send_json(200, {"current": cur_venue, "venues": venues_list}, head_only=head_only)
            return

        if clean_path == "/api/replay":
            self._send_json(200, sim_instance.get_replay_status(), head_only=head_only)
            return

        if clean_path == "/api/buoys":
            with sim_instance.lock:
                vid = sim_instance.venue_id
            self._send_json(200, {
                "venue": vid,
                "buoys": GOVERNMENT_BUOYS.get(vid, []),
                "presets": COURSE_PRESETS.get(vid, {}),
            }, head_only=head_only)
            return

        if clean_path == "/api/debrief":
            self._send_json(200, sim_instance.get_debrief() if sim_instance else {}, head_only=head_only)
            return

        if clean_path in ("/api/export.gpx", "/api/track.gpx"):
            xml_str = sim_instance.export_gpx_xml() if sim_instance else ""
            self._send_bytes(
                200,
                "application/gpx+xml; charset=utf-8",
                xml_str.encode("utf-8"),
                head_only=head_only,
                extra_headers={
                    "Content-Disposition": 'attachment; filename="sailsight-track.gpx"',
                    "Cache-Control": "no-store",
                },
            )
            return

        if clean_path == "/api/chart_wms":
            raw_bbox = qs.get("bbox", ["-7880136,5242310,-7876247,5246199"])[0]
            norm_bbox = _normalize_bbox(raw_bbox)
            if norm_bbox is None:
                self._send_json(400, {"error": "invalid bbox"}, head_only=head_only)
                return
            try:
                width = max(64, min(1024, int(qs.get("width", ["512"])[0])))
                height = max(64, min(1024, int(qs.get("height", ["512"])[0])))
            except ValueError:
                self._send_json(400, {"error": "invalid image dimensions"}, head_only=head_only)
                return
            if head_only:
                self._send_bytes(200, "image/png", b"", head_only=True,
                                 extra_headers={"Cache-Control": "public, max-age=86400"})
                return
            png_data = fetch_nautical_chart(norm_bbox, width, height)
            if png_data is None:
                self._send_json(404, {"error": "chart unavailable"}, head_only=head_only)
            else:
                self._send_bytes(200, "image/png", png_data, head_only=head_only,
                                 extra_headers={"Cache-Control": "public, max-age=86400"})
            return

        if clean_path == "/api/gps":
            try:
                if "lat" not in qs or "lon" not in qs:
                    raise ValueError("lat and lon query params required")
                lat = float(qs["lat"][0])
                lon = float(qs["lon"][0])
                if not (math.isfinite(lat) and math.isfinite(lon) and -90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0):
                    raise ValueError("lat/lon out of bounds")
                sog = float(qs["sog"][0]) if "sog" in qs else None
                cog = float(qs["cog"][0]) if "cog" in qs else None
                hdg = float(qs["heading"][0]) if "heading" in qs else None
                for v in (sog, cog, hdg):
                    if v is not None and not math.isfinite(v):
                        raise ValueError("non-finite telemetry value")
            except ValueError as e:
                self._send_json(400, {"error": str(e)}, head_only=head_only)
                return
            if not head_only and sim_instance:
                sim_instance.set_user_gps(lat, lon, sog, cog, hdg)
            self._send_json(200, {"status": "ok", "lat": lat, "lon": lon}, head_only=head_only)
            return

        if clean_path == "/api/ping_line":
            try:
                end = qs.get("end", ["pin"])[0]
                lat = float(qs["lat"][0]) if "lat" in qs else None
                lon = float(qs["lon"][0]) if "lon" in qs else None
                if (lat is None) != (lon is None):
                    raise ValueError("both lat and lon are required when specifying coordinates")
                if lat is not None and not (math.isfinite(lat) and math.isfinite(lon) and -90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0):
                    raise ValueError("lat/lon out of bounds")
            except ValueError as e:
                self._send_json(400, {"error": str(e)}, head_only=head_only)
                return
            if head_only:
                self._send_json(200, {"status": "ok", "end": end}, head_only=True)
                return
            res = sim_instance.ping_line(end, lat, lon) if sim_instance else {}
            self._send_json(200, {"status": "ok", "end": end, "course": res}, head_only=head_only)
            return

        # Serve PWA Offline Assets and Shared Frontend Module
        static_map = {
            "/sw.js": ("web_preview/sw.js", "application/javascript",
                       {"Service-Worker-Allowed": "/", "Cache-Control": "no-cache, no-store, must-revalidate"}),
            "/service-worker.js": ("web_preview/sw.js", "application/javascript",
                                   {"Service-Worker-Allowed": "/", "Cache-Control": "no-cache, no-store, must-revalidate"}),
            "/shared.js": ("web_preview/shared.js", "application/javascript", None),
            "/manifest.json": ("web_preview/manifest.json", "application/manifest+json", None),
            "/legal.html": ("web_preview/legal.html", "text/html; charset=utf-8", None),
            "/round.html": ("web_preview/index.html", "text/html; charset=utf-8", None),
            "/icon.svg": ("web_preview/icon.svg", "image/svg+xml", None),
            "/favicon.ico": ("web_preview/icon.svg", "image/svg+xml", None),
            "/phone": ("web_preview/phone.html", "text/html; charset=utf-8", None),
            "/phone.html": ("web_preview/phone.html", "text/html; charset=utf-8", None),
            "/mobile": ("web_preview/phone.html", "text/html; charset=utf-8", None),
            "/": ("web_preview/index.html", "text/html; charset=utf-8", None),
            "/index.html": ("web_preview/index.html", "text/html; charset=utf-8", None),
        }
        if clean_path in static_map:
            rel_path, ctype, extra = static_map[clean_path]
            full_path = os.path.join(os.path.dirname(__file__), rel_path)
            if os.path.exists(full_path):
                with open(full_path, "rb") as f:
                    content = f.read()
                self._send_bytes(200, ctype, content, head_only=head_only, extra_headers=extra)
                return

        self.send_response(404)
        self.end_headers()

    def do_HEAD(self):
        try:
            self.do_GET(head_only=True)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_POST(self):
        parsed = urllib.parse.urlparse(self.path)
        clean_path = parsed.path
        try:
            length = max(0, min(1048576, int(self.headers.get("Content-Length", 0))))
        except ValueError:
            self._send_json(400, {"error": "invalid Content-Length"})
            return
        body = self.rfile.read(length).decode("utf-8", errors="replace") if length > 0 else ""

        if clean_path == "/api/config":
            try:
                updates = json.loads(body) if body else {}
                if not isinstance(updates, dict):
                    raise ValueError("config payload must be an object")
                venue_to_apply = None
                with CONFIG_LOCK:
                    if isinstance(updates.get("flags"), dict):
                        for fk, fv in updates["flags"].items():
                            if fk in SERVER_CONFIG["flags"]:
                                SERVER_CONFIG["flags"][fk] = bool(fv)
                    # Accept both canonical flat keys and nested keys
                    merged = {}
                    if isinstance(updates.get("display"), dict):
                        for k in ("theme", "ribbon_format", "wake_lock"):
                            if k in updates["display"]:
                                merged[k] = updates["display"][k]
                    if isinstance(updates.get("telemetry"), dict):
                        for k in ("source", "venue"):
                            if k in updates["telemetry"]:
                                merged[k] = updates["telemetry"][k]
                    for k in ("theme", "ribbon_format", "wake_lock", "source", "venue"):
                        if k in updates:
                            merged[k] = updates[k]
                    if "theme" in merged and merged["theme"] in ("dark", "sunlight", "nvis"):
                        SERVER_CONFIG["theme"] = merged["theme"]
                    if "ribbon_format" in merged and merged["ribbon_format"] in (1, 2, 3):
                        SERVER_CONFIG["ribbon_format"] = int(merged["ribbon_format"])
                    if "wake_lock" in merged:
                        SERVER_CONFIG["wake_lock"] = bool(merged["wake_lock"])
                    if "source" in merged and merged["source"] in ("demo", "live", "gps", "http"):
                        SERVER_CONFIG["source"] = merged["source"]
                    if "venue" in merged and merged["venue"] in VENUES:
                        SERVER_CONFIG["venue"] = merged["venue"]
                        venue_to_apply = merged["venue"]
                    fleet_reset = bool(updates.get("custom_fleet_reset"))
                    fleet_updated = False
                    if fleet_reset:
                        SERVER_CONFIG["custom_fleet"] = {}
                        fleet_updated = True
                    if isinstance(updates.get("custom_fleet"), dict):
                        if updates.get("custom_fleet_replace"):
                            SERVER_CONFIG["custom_fleet"] = dict(updates["custom_fleet"])
                        else:
                            SERVER_CONFIG["custom_fleet"].update(updates["custom_fleet"])
                        fleet_updated = True
                    cf_snapshot = dict(SERVER_CONFIG["custom_fleet"])
                    save_server_config()
                    resp_bytes = json.dumps({"status": "ok", "config": SERVER_CONFIG}).encode("utf-8")
                if sim_instance:
                    with sim_instance.lock:
                        if venue_to_apply and sim_instance.venue_id != venue_to_apply:
                            sim_instance.set_venue(venue_to_apply)
                        elif fleet_reset:
                            sim_instance.set_venue(sim_instance.venue_id)
                        elif fleet_updated:
                            sim_instance.apply_custom_fleet(cf_snapshot)
                self._send_bytes(200, "application/json", resp_bytes,
                                 extra_headers={"Cache-Control": "no-store"})
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        if clean_path == "/api/replay":
            try:
                data = json.loads(body) if body else {}
                action = data.get("action", "status")
                if action == "record_start":
                    sim_instance.start_recording()
                elif action == "record_stop":
                    sim_instance.stop_recording()
                elif action == "play_start":
                    ok, msg = sim_instance.start_replay(data.get("speed", 1))
                    if not ok:
                        self._send_json(400, {"error": msg})
                        return
                elif action == "play_stop":
                    sim_instance.stop_replay()
                elif action == "speed":
                    sim_instance.set_replay_speed(data.get("speed", 1))
                st = sim_instance.get_replay_status()
                st["status"] = "ok"
                self._send_json(200, st)
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        if clean_path == "/api/countdown":
            try:
                data = json.loads(body) if body else {}
                action = data.get("action", "sync")
                with sim_instance.lock:
                    if action == "reset":
                        sim_instance.countdown_rem = max(0, int(data.get("seconds", 300)))
                    elif action == "sync":
                        rem = sim_instance.countdown_rem
                        sim_instance.countdown_rem = max(60, round(rem / 60.0) * 60)
                    elif action == "toggle":
                        sim_instance.countdown_active = not sim_instance.countdown_active
                    rem_out = sim_instance.countdown_rem
                self._send_json(200, {"status": "ok", "countdown": rem_out})
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        if clean_path == "/api/ingest_nmea":
            count = 0
            if sim_decoder:
                for line in body.splitlines():
                    line = line.strip()
                    if line:
                        sim_decoder.parse_nmea(line)
                        count += 1
            self._send_json(200, {"status": "ok", "ingested": count})
            return

        if clean_path == "/api/gps":
            try:
                data = json.loads(body)
                lat = float(data["lat"])
                lon = float(data["lon"])
                if not (math.isfinite(lat) and math.isfinite(lon) and -90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0):
                    raise ValueError("lat/lon out of bounds")
                sog = float(data["sog"]) if data.get("sog") is not None else None
                cog = float(data["cog"]) if data.get("cog") is not None else None
                hdg = float(data["heading"]) if data.get("heading") is not None else cog
                for v in (sog, cog, hdg):
                    if v is not None and not math.isfinite(v):
                        raise ValueError("non-finite telemetry value")
                if sim_instance:
                    sim_instance.set_user_gps(lat, lon, sog, cog, hdg)
                self._send_json(200, {"status": "ok", "lat": lat, "lon": lon})
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        if clean_path == "/api/ping_line":
            try:
                data = json.loads(body) if body else {}
                end = data.get("end", "pin")
                lat = float(data["lat"]) if data.get("lat") is not None else None
                lon = float(data["lon"]) if data.get("lon") is not None else None
                if (lat is None) != (lon is None):
                    raise ValueError("both lat and lon are required")
                if lat is not None and not (math.isfinite(lat) and math.isfinite(lon) and -90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0):
                    raise ValueError("lat/lon out of bounds")
                res = sim_instance.ping_line(end, lat, lon) if sim_instance else {}
                self._send_json(200, {"status": "ok", "end": end, "course": res})
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        if clean_path == "/api/course":
            try:
                data = json.loads(body) if body else {}
                if "waypoints" in data and isinstance(data["waypoints"], list):
                    wps = sim_instance.set_course_waypoints(
                        data["waypoints"],
                        active_idx=data.get("active_mark_idx", 0),
                        preset_name=data.get("preset", "custom"),
                    )
                    cobj = sim_instance.get_state_json().get("course", {}) if sim_instance else {}
                    self._send_json(200, {"ok": True, "status": "ok", "waypoints": wps, "active_mark_idx": sim_instance.active_mark_idx, "course": cobj})
                    return
                if "preset" in data and sim_instance:
                    vid = sim_instance.venue_id
                    preset_id = str(data["preset"])
                    preset_obj = COURSE_PRESETS.get(vid, {}).get(preset_id)
                    if not preset_obj:
                        raise ValueError(f"unknown course preset: {preset_id}")
                    wps = sim_instance.set_course_waypoints(preset_obj["waypoints"], active_idx=0, preset_name=preset_id)
                    cobj = sim_instance.get_state_json().get("course", {})
                    self._send_json(200, {"ok": True, "status": "ok", "preset": preset_id, "waypoints": wps, "active_mark_idx": 0, "course": cobj})
                    return
                if "step" in data and sim_instance:
                    idx = sim_instance.step_course_mark(int(data["step"]))
                    cobj = sim_instance.get_state_json().get("course", {})
                    self._send_json(200, {"ok": True, "status": "ok", "active_mark_idx": idx, "course": cobj})
                    return
                leg = str(data.get("leg", "toggle"))
                active_leg = sim_instance.set_active_leg(leg) if sim_instance else "windward"
                cobj = sim_instance.get_state_json().get("course", {}) if sim_instance else {}
                self._send_json(200, {"ok": True, "status": "ok", "leg": active_leg, "active_mark_idx": sim_instance.active_mark_idx if sim_instance else 0, "course": cobj})
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        if clean_path == "/api/polars":
            try:
                data = json.loads(body) if body else {}
                tbl = sim_instance.set_polar_config(
                    preset=data.get("preset"),
                    csv_text=data.get("csv"),
                    boat_class=data.get("boat_class"),
                )
                pobj = sim_instance.get_state_json().get("polars", {}) if sim_instance else {}
                self._send_json(200, {"ok": True, "status": "ok", "boat_class": tbl["boat_class"], "custom": bool(tbl.get("custom")), "polars": pobj})
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        if clean_path == "/api/scratch_sheet":
            try:
                data = json.loads(body) if body else {}
                csv_text = data.get("csv") or ""
                replace = bool(data.get("replace", False))
                imported = sim_instance.import_scratch_sheet(csv_text, replace=replace)
                self._send_json(200, {"ok": True, "status": "ok", "imported": imported})
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        if clean_path == "/api/ingest_signalk":
            try:
                count = 0
                stripped = body.strip()
                if stripped:
                    try:
                        parsed = json.loads(stripped)
                        items = parsed if isinstance(parsed, list) else [parsed]
                        for item in items:
                            if sim_instance and sim_instance.ingest_signalk_delta(item):
                                count += 1
                    except json.JSONDecodeError:
                        for raw in stripped.splitlines():
                            raw = raw.strip()
                            if raw and sim_instance and sim_instance.ingest_signalk_delta(json.loads(raw)):
                                count += 1
                self._send_json(200, {"ok": True, "status": "ok", "ingested": count})
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        if clean_path == "/api/debrief":
            try:
                data = json.loads(body) if body else {}
                if data.get("action") == "reset" and sim_instance:
                    sim_instance.reset_debrief()
                deb = sim_instance.get_debrief() if sim_instance else {}
                out = dict(deb)
                out["ok"] = True
                out["status"] = "ok"
                out["debrief"] = deb
                self._send_json(200, out)
                return
            except Exception as e:
                self._send_json(400, {"error": str(e)})
                return

        self.send_response(404)
        self.end_headers()

    def log_message(self, format, *args):
        pass  # Suppress HTTP log spam


class ReusableThreadingHTTPServer(http.server.ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True


def run_udp_listener(decoder, port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("", port))
        print(f" [AIS Live Ingestion] Listening on UDP port {port}")
    except Exception as e:
        print(f"UDP listener bind on port {port} failed: {e}")
        sock.close()
        return

    try:
        while True:
            try:
                data, _ = sock.recvfrom(4096)
            except OSError:
                if sock.fileno() < 0:
                    break
                time.sleep(0.1)
                continue
            for line in data.decode("ascii", errors="ignore").splitlines():
                decoder.parse_nmea(line)
    finally:
        sock.close()


def run_tcp_client(decoder, host, port):
    print(f" [AIS Live Ingestion] Connecting to TCP NMEA feed {host}:{port}...")
    while True:
        s = None
        f = None
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.settimeout(10.0)
            s.connect((host, port))
            s.settimeout(30.0)
            print(f" [AIS Live Ingestion] Connected to {host}:{port}")
            f = s.makefile("r", encoding="ascii", errors="ignore")
            for line in f:
                decoder.parse_nmea(line)
        except Exception:
            pass
        finally:
            if f is not None:
                try:
                    f.close()
                except Exception:
                    pass
            if s is not None:
                try:
                    s.close()
                except Exception:
                    pass
        time.sleep(3.0)


def run_signalk_client(sim, host, port):
    print(f" [Signal K Ingestion] Connecting to {host}:{port}...")
    while True:
        s = None
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.settimeout(10.0)
            s.connect((host, port))
            req = (
                f"GET /signalk/v1/stream?subscribe=all HTTP/1.1\r\n"
                f"Host: {host}:{port}\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                "Sec-WebSocket-Version: 13\r\n\r\n"
            ).encode("ascii")
            s.sendall(req)
            s.settimeout(30.0)
            buf = bytearray()
            ws_mode = None
            while True:
                chunk = s.recv(4096)
                if not chunk:
                    break
                buf.extend(chunk)
                if ws_mode is None:
                    stripped = bytes(buf).lstrip()
                    if stripped.startswith(b"{"):
                        ws_mode = False
                    elif b"\r\n\r\n" in buf:
                        idx = buf.find(b"\r\n\r\n") + 4
                        del buf[:idx]
                        ws_mode = True
                    else:
                        continue
                if not ws_mode:
                    while b"\n" in buf:
                        ln, _, rest = buf.partition(b"\n")
                        buf = bytearray(rest)
                        txt = ln.decode("utf-8", errors="ignore").strip()
                        if txt.startswith("{"):
                            try:
                                sim.ingest_signalk_delta(json.loads(txt))
                            except Exception:
                                pass
                else:
                    while len(buf) >= 2:
                        opcode = buf[0] & 0x0F
                        plen = buf[1] & 0x7F
                        hdr = 2
                        if plen == 126:
                            if len(buf) < 4:
                                break
                            plen = (buf[2] << 8) | buf[3]
                            hdr = 4
                        elif plen == 127:
                            if len(buf) < 10:
                                break
                            plen = int.from_bytes(buf[2:10], "big")
                            hdr = 10
                        if len(buf) < hdr + plen:
                            break
                        payload = bytes(buf[hdr:hdr + plen])
                        del buf[:hdr + plen]
                        if opcode == 0x8:
                            raise ConnectionError("closed")
                        if opcode == 0x9:
                            mask = b"\x37\xfa\x21\x3d"
                            masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload[:125]))
                            s.sendall(bytes([0x8A, 0x80 | len(masked)]) + mask + masked)
                        elif opcode in (0x0, 0x1) and payload:
                            try:
                                sim.ingest_signalk_delta(json.loads(payload.decode("utf-8", errors="ignore")))
                            except Exception:
                                pass
        except Exception:
            pass
        finally:
            if s is not None:
                try:
                    s.close()
                except Exception:
                    pass
        time.sleep(3.0)


def run_tcp_server(sim, port):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        srv.bind(("", port))
        srv.listen(5)
    except Exception as e:
        print(f"TCP server bind failed: {e}")
        srv.close()
        return

    try:
        while True:
            try:
                client, _ = srv.accept()
            except OSError:
                if srv.fileno() < 0:
                    break
                time.sleep(0.1)
                continue
            client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            client.settimeout(1.5)
            with sim.lock:
                sim.clients.append(client)
    finally:
        srv.close()


def main():
    global sim_instance, sim_decoder
    load_server_config()
    parser = argparse.ArgumentParser(description="Sailing Race & Handicap Simulator")
    parser.add_argument("--venue", default=None, choices=["manchester", "newport"], help="Venue / regatta mode")
    parser.add_argument("--lat", type=float, default=None, help="Centre latitude")
    parser.add_argument("--lon", type=float, default=None, help="Centre longitude")
    parser.add_argument("--port", type=int, default=10110, help="TCP NMEA port (default 10110)")
    parser.add_argument("--udp", type=int, default=10110, help="UDP broadcast port (default 10110)")
    parser.add_argument("--host", default="127.0.0.1", help="HTTP bind address (default 127.0.0.1; use 0.0.0.0 for LAN)")
    parser.add_argument("--web", type=int, default=8088, help="Web dashboard port (default 8088)")
    parser.add_argument("--ais-in-tcp", type=str, default=None, help="Connect to external AIS NMEA TCP feed (HOST:PORT)")
    parser.add_argument("--ais-in-udp", type=int, default=None, help="Listen for incoming AIS NMEA UDP datagrams on PORT")
    parser.add_argument("--signalk-in", type=str, default=None, help="Connect to Signal K WebSocket/TCP stream (HOST:PORT)")
    args = parser.parse_args()

    initial_venue = args.venue or SERVER_CONFIG.get("venue", "manchester")
    sim_instance = RaceSim(venue=initial_venue, center_lat=args.lat, center_lon=args.lon)
    sim_decoder = AisDecoder(lambda **kw: sim_instance.ingest_live_target(**kw),
                             own_resolver=lambda: sim_instance.get_own_identity(),
                             mark_callback=lambda end, lat, lon: sim_instance.ping_line(end, lat, lon))

    # Optional Live AIS Ingestion threads
    if args.ais_in_udp:
        t_udp_in = threading.Thread(target=run_udp_listener, args=(sim_decoder, args.ais_in_udp), daemon=True)
        t_udp_in.start()

    if args.ais_in_tcp:
        try:
            h, p = args.ais_in_tcp.split(":")
            t_tcp_in = threading.Thread(target=run_tcp_client, args=(sim_decoder, h, int(p)), daemon=True)
            t_tcp_in.start()
        except Exception as e:
            print(f"Invalid --ais-in-tcp format (expected HOST:PORT): {e}")

    if args.signalk_in:
        try:
            h, p = args.signalk_in.split(":")
            t_sk_in = threading.Thread(target=run_signalk_client, args=(sim_instance, h, int(p)), daemon=True)
            t_sk_in.start()
        except Exception as e:
            print(f"Invalid --signalk-in format (expected HOST:PORT): {e}")

    # Start TCP server
    t_tcp = threading.Thread(target=run_tcp_server, args=(sim_instance, args.port), daemon=True)
    t_tcp.start()

    # Start Web visualizer server
    httpd = ReusableThreadingHTTPServer((args.host, args.web), WebHandler)
    t_web = threading.Thread(target=httpd.serve_forever, daemon=True)
    t_web.start()

    # UDP socket
    udp_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp_sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)

    step_count = 0
    next_tick = time.monotonic()
    try:
        while True:
            sim_instance.step(dt=1.0, decoder=sim_decoder)
            step_count += 1

            sentences = sim_instance.build_tick_sentences(step_count)
            sim_instance.record_frame(sentences)

            # Send to TCP clients outside the simulation lock so a slow peer cannot stall HTTP/sim
            data_str = "\r\n".join(sentences) + "\r\n"
            data_bytes = data_str.encode("ascii")

            with sim_instance.lock:
                clients_snap = list(sim_instance.clients)
            dead = []
            for c in clients_snap:
                try:
                    c.sendall(data_bytes)
                except Exception:
                    dead.append(c)
            if dead:
                with sim_instance.lock:
                    for d in dead:
                        if d in sim_instance.clients:
                            sim_instance.clients.remove(d)
                        try:
                            d.close()
                        except Exception:
                            pass

            # Send via UDP broadcast (keep datagrams under safe MTU/UDP payload size)
            if len(data_bytes) <= 60000:
                try:
                    udp_sock.sendto(data_bytes, ("<broadcast>", args.udp))
                except Exception:
                    pass

            if step_count % 2 == 0 and sys.stdout.isatty():
                sim_instance.print_leaderboard()

            next_tick += 1.0
            sleep_for = next_tick - time.monotonic()
            if sleep_for > 0:
                time.sleep(sleep_for)
            else:
                next_tick = time.monotonic()
    except KeyboardInterrupt:
        print("\nSimulator stopped.")
    finally:
        sim_instance.stop_recording()
        with sim_instance.lock:
            for c in sim_instance.clients:
                try:
                    c.close()
                except Exception:
                    pass
            sim_instance.clients.clear()
        udp_sock.close()
        httpd.shutdown()
        httpd.server_close()


if __name__ == "__main__":
    main()
