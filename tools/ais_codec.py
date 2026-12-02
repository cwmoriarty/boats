"""Shared AIS 6-bit NMEA 0183 encoder, checksum, and validation helpers."""

import datetime
import math
import threading


class Bits:
    def __init__(self):
        self.bits = []

    def u(self, value, width):
        value = int(value) & ((1 << width) - 1)
        self.bits.extend((value >> (width - 1 - i)) & 1 for i in range(width))
        return self

    def s(self, value, width):
        return self.u(int(value) & ((1 << width) - 1), width)

    def text(self, value, chars):
        cleaned = (
            str(value)
            .replace("\u2019", "'")
            .replace("\u2018", "'")
            .replace("\u201c", '"')
            .replace("\u201d", '"')
            .upper()
        )
        sanitized = []
        for ch in cleaned[:chars]:
            c = ord(ch)
            sanitized.append(ch if 32 <= c <= 95 else " ")
        padded = "".join(sanitized).ljust(chars, "@")
        for ch in padded:
            c = ord(ch)
            self.u(c - 64 if c >= 64 else c, 6)
        return self

    def armour(self):
        fill = (6 - len(self.bits) % 6) % 6
        bits = self.bits + [0] * fill
        out = []
        for i in range(0, len(bits), 6):
            v = 0
            for b in bits[i:i + 6]:
                v = (v << 1) | b
            out.append(chr(v + 48 if v < 40 else v + 56))
        return "".join(out), fill


def checksum(body):
    c = 0
    for ch in body:
        c ^= ord(ch)
    return f"{c:02X}"


def verify_checksum(line):
    """Validate NMEA *XX checksum if present; reject malformed sentences."""
    s = line.strip()
    if s.startswith("\\"):
        end_tag = s.find("\\", 1)
        if end_tag < 0:
            return False
        s = s[end_tag + 1:].lstrip()
    bang = s.find("!")
    dollar = s.find("$")
    if bang < 0:
        start = dollar
    elif dollar < 0:
        start = bang
    else:
        start = min(bang, dollar)
    if start < 0:
        return False
    s = s[start:]
    comma = s.find(",")
    if comma < 4 or comma > 8:
        return False
    header = s[1:comma]
    if not all(("A" <= c <= "Z") or ("0" <= c <= "9") for c in header):
        return False
    star = s.find("*")
    if star < 0:
        return True  # Sentences without *XX checksum are allowed on internal links
    if star + 3 > len(s):
        return False
    ck_hex = s[star + 1:star + 3]
    if any(c not in "0123456789ABCDEFabcdef" for c in ck_hex):
        return False
    body = s[1:star]
    return ck_hex.upper() == checksum(body)


_seq = 0
_seq_lock = threading.Lock()


def nmea_sentences(payload, fill, talker="AIVDM", channel="A"):
    """Split an armoured payload into NMEA sentences (!AIVDM or !AIVDO)."""
    global _seq
    parts = [payload[i:i + 60] for i in range(0, len(payload), 60)] or [""]
    seq = ""
    if len(parts) > 1:
        with _seq_lock:
            _seq = (_seq + 1) % 10
            seq = str(_seq)
    out = []
    for i, part in enumerate(parts):
        f = fill if i == len(parts) - 1 else 0
        body = f"{talker},{len(parts)},{i + 1},{seq},{channel},{part},{f}"
        out.append(f"!{body}*{checksum(body)}")
    return out


def sentences(payload, fill, channel="A"):
    return nmea_sentences(payload, fill, talker="AIVDM", channel=channel)


def _format_nmea_coord(deg_val, is_lon):
    val = abs(float(deg_val))
    deg = int(val)
    minutes = round((val - deg) * 60.0, 4)
    if minutes >= 60.0:
        minutes -= 60.0
        deg += 1
    deg_width = 3 if is_lon else 2
    return f"{deg:0{deg_width}d}{minutes:07.4f}"


def make_rmc_sentence(lat, lon, sog_kn, cog_deg):
    """Generate a standard $GPRMC sentence."""
    lat_f = float(lat) if math.isfinite(lat) else 0.0
    lon_f = float(lon) if math.isfinite(lon) else 0.0
    lat_f = max(-90.0, min(90.0, lat_f))
    lon_f = ((lon_f + 180.0) % 360.0) - 180.0 if abs(lon_f) > 180.0 else lon_f

    now = datetime.datetime.now(datetime.timezone.utc)
    time_str = now.strftime("%H%M%S.00")
    date_str = now.strftime("%d%m%y")

    lat_hemi = "N" if lat_f >= 0 else "S"
    lat_str = _format_nmea_coord(lat_f, is_lon=False)

    lon_hemi = "E" if lon_f >= 0 else "W"
    lon_str = _format_nmea_coord(lon_f, is_lon=True)

    sog_val = min(999.9, max(0.0, float(sog_kn))) if math.isfinite(sog_kn) else 0.0
    cog_val = (float(cog_deg) % 360.0) if math.isfinite(cog_deg) else 0.0

    body = f"GPRMC,{time_str},A,{lat_str},{lat_hemi},{lon_str},{lon_hemi},{sog_val:05.1f},{cog_val:05.1f},{date_str},,"
    return f"${body}*{checksum(body)}"
