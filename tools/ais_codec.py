"""Shared AIS 6-bit NMEA 0183 encoder, checksum, and validation helpers."""

import datetime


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
        value = value.upper()[:chars].ljust(chars, "@")
        for ch in value:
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
    """Validate NMEA *XX checksum if present; reject malformed checksums."""
    s = line.strip()
    start = s.find("!")
    if start < 0 or (s.find("$") >= 0 and s.find("$") < start):
        start = s.find("$")
    if start < 0:
        return False
    star = s.find("*", start)
    if star < 0:
        return True  # Sentences without *XX checksum are allowed on internal links
    if star + 3 > len(s):
        return False
    body = s[start + 1:star]
    expected = checksum(body)
    return s[star + 1:star + 3].upper() == expected


_seq = 0


def nmea_sentences(payload, fill, talker="AIVDM", channel="A"):
    """Split an armoured payload into NMEA sentences (!AIVDM or !AIVDO)."""
    global _seq
    parts = [payload[i:i + 60] for i in range(0, len(payload), 60)] or [""]
    seq = ""
    if len(parts) > 1:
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


def make_rmc_sentence(lat, lon, sog_kn, cog_deg):
    """Generate a standard $GPRMC sentence."""
    now = datetime.datetime.now(datetime.timezone.utc)
    time_str = now.strftime("%H%M%S.00")
    date_str = now.strftime("%d%m%y")

    lat_abs = abs(lat)
    lat_deg = int(lat_abs)
    lat_min = (lat_abs - lat_deg) * 60.0
    lat_hemi = "N" if lat >= 0 else "S"
    lat_str = f"{lat_deg:02d}{lat_min:07.4f}"

    lon_abs = abs(lon)
    lon_deg = int(lon_abs)
    lon_min = (lon_abs - lon_deg) * 60.0
    lon_hemi = "E" if lon >= 0 else "W"
    lon_str = f"{lon_deg:03d}{lon_min:07.4f}"

    body = f"GPRMC,{time_str},A,{lat_str},{lat_hemi},{lon_str},{lon_hemi},{sog_kn:05.1f},{cog_deg:05.1f},{date_str},015.0,W"
    return f"${body}*{checksum(body)}"
