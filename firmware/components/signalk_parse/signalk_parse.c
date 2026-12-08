#include "signalk_parse.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MPS_TO_KNOTS 1.94384449f
#define RAD_TO_DEG   (180.0 / M_PI)

// Zero-allocation JSON cursor scanner (modeled on adsb_parse.c) so 10-20 Hz
// Signal K streams never touch the heap on the ESP32.
typedef struct {
    const char *p, *end;
} scan_t;

static void ws(scan_t *s)
{
    while (s->p < s->end && isspace((unsigned char)*s->p)) s->p++;
}

static bool peek(scan_t *s, char c)
{
    ws(s);
    return s->p < s->end && *s->p == c;
}

static bool eat(scan_t *s, char c)
{
    if (!peek(s, c)) return false;
    s->p++;
    return true;
}

static bool jstr(scan_t *s, char *buf, size_t cap)
{
    if (!eat(s, '"')) return false;
    size_t n = 0;
    while (s->p < s->end && *s->p != '"') {
        char c = *s->p++;
        if (c == '\\') {
            if (s->p >= s->end) return false;
            c = *s->p++;
            if (c == 'u') {
                if (s->end - s->p < 4) return false;
                s->p += 4;
                c = '?';
            }
        }
        if (buf && n + 1 < cap) buf[n++] = c;
    }
    if (!eat(s, '"')) return false;
    if (buf && cap) buf[n] = '\0';
    return true;
}

static bool jnum(scan_t *s, double *v)
{
    ws(s);
    char tmp[64];
    size_t n = 0;
    while (s->p + n < s->end && s->p[n] && strchr("+-0123456789.eE", s->p[n])) n++;
    if (!n || n >= sizeof(tmp)) return false;
    memcpy(tmp, s->p, n);
    tmp[n] = '\0';
    char *e = NULL;
    double dv = strtod(tmp, &e);
    if (e != tmp + n || !isfinite(dv)) return false;
    *v = dv;
    s->p += n;
    return true;
}

static bool jskip(scan_t *s)
{
    ws(s);
    if (s->p >= s->end) return false;
    if (*s->p == '"') return jstr(s, NULL, 0);
    if (*s->p == '{' || *s->p == '[') {
        int depth = 0;
        while (s->p < s->end) {
            char c = *s->p;
            if (c == '"') {
                if (!jstr(s, NULL, 0)) return false;
                continue;
            }
            s->p++;
            if (c == '{' || c == '[') depth++;
            else if ((c == '}' || c == ']') && --depth == 0) return true;
        }
        return false;
    }
    const char *start = s->p;
    while (s->p < s->end && *s->p && !strchr(",}] \t\r\n", *s->p)) s->p++;
    return s->p > start && s->p <= s->end;
}

static float wrap_360(double deg)
{
    if (!isfinite(deg)) return 0.0f;
    double r = fmod(deg, 360.0);
    if (r < 0.0) r += 360.0;
    if (r >= 360.0) r -= 360.0;
    return (float)r;
}

static uint32_t parse_mmsi_from_str(const char *s)
{
    if (!s || !*s) return 0;
    const char *tag = strstr(s, "mmsi:");
    const char *digits = tag ? (tag + 5) : s;
    while (*digits && isspace((unsigned char)*digits)) digits++;
    uint32_t v = 0;
    int count = 0;
    while (digits[count] && isdigit((unsigned char)digits[count]) && count < 10) {
        v = v * 10u + (uint32_t)(digits[count] - '0');
        count++;
    }
    if (count == 9 && v >= 100000000u && v <= 999999999u) {
        if (!digits[count] || !isdigit((unsigned char)digits[count])) return v;
    }
    return 0;
}

static void copy_clean_str(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0 || !src) return;
    while (*src && isspace((unsigned char)*src)) src++;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) len--;
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

typedef struct {
    signalk_event_t *out;
    bool have_twd, have_tws, have_twa;
    float twa_signed_deg;
    bool have_awa, have_aws;
} sk_acc_t;

static bool parse_comm_obj(scan_t *s, signalk_event_t *out)
{
    if (!eat(s, '{')) return false;
    if (eat(s, '}')) return true;
    for (;;) {
        char k[48];
        if (!jstr(s, k, sizeof(k)) || !eat(s, ':')) return false;
        ws(s);
        if (strcmp(k, "callsignVhf") == 0 && peek(s, '"')) {
            char v[16];
            if (!jstr(s, v, sizeof(v))) return false;
            copy_clean_str(out->callsign, sizeof(out->callsign), v);
        } else {
            if (!jskip(s)) return false;
        }
        if (eat(s, ',')) continue;
        return eat(s, '}');
    }
}

static bool parse_root_meta_obj(scan_t *s, signalk_event_t *out)
{
    if (!eat(s, '{')) return false;
    if (eat(s, '}')) return true;
    for (;;) {
        char k[48];
        if (!jstr(s, k, sizeof(k)) || !eat(s, ':')) return false;
        ws(s);
        if (strcmp(k, "name") == 0 && peek(s, '"')) {
            char v[32];
            if (!jstr(s, v, sizeof(v))) return false;
            copy_clean_str(out->name, sizeof(out->name), v);
        } else if (strcmp(k, "mmsi") == 0 && peek(s, '"')) {
            char v[24];
            if (!jstr(s, v, sizeof(v))) return false;
            uint32_t m = parse_mmsi_from_str(v);
            if (m) out->mmsi = m;
        } else if (strcmp(k, "communication") == 0 && peek(s, '{')) {
            if (!parse_comm_obj(s, out)) return false;
        } else {
            if (!jskip(s)) return false;
        }
        if (eat(s, ',')) continue;
        return eat(s, '}');
    }
}

static bool parse_pos_obj(scan_t *s, signalk_event_t *out)
{
    if (!eat(s, '{')) return false;
    if (eat(s, '}')) return true;
    bool hlat = false, hlon = false;
    double lat = 0.0, lon = 0.0;
    for (;;) {
        char k[32];
        if (!jstr(s, k, sizeof(k)) || !eat(s, ':')) return false;
        double dv = 0.0;
        ws(s);
        if (strcmp(k, "latitude") == 0 && (peek(s, '-') || peek(s, '+') || (s->p < s->end && isdigit((unsigned char)*s->p)))) {
            if (!jnum(s, &lat)) return false;
            hlat = true;
        } else if (strcmp(k, "longitude") == 0 && (peek(s, '-') || peek(s, '+') || (s->p < s->end && isdigit((unsigned char)*s->p)))) {
            if (!jnum(s, &lon)) return false;
            hlon = true;
        } else {
            (void)dv;
            if (!jskip(s)) return false;
        }
        if (eat(s, ',')) continue;
        if (!eat(s, '}')) return false;
        break;
    }
    if (hlat && hlon && lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0) {
        out->lat = lat;
        out->lon = lon;
        out->has_pos = true;
    }
    return true;
}

static void apply_path_value(sk_acc_t *acc, const char *path, scan_t *val_scan)
{
    signalk_event_t *out = acc->out;
    ws(val_scan);
    if (val_scan->p >= val_scan->end) return;

    if (strcmp(path, "") == 0 && peek(val_scan, '{')) {
        parse_root_meta_obj(val_scan, out);
        return;
    }
    if (strcmp(path, "name") == 0 && peek(val_scan, '"')) {
        char v[32];
        if (jstr(val_scan, v, sizeof(v))) copy_clean_str(out->name, sizeof(out->name), v);
        return;
    }
    if (strcmp(path, "communication.callsignVhf") == 0 && peek(val_scan, '"')) {
        char v[16];
        if (jstr(val_scan, v, sizeof(v))) copy_clean_str(out->callsign, sizeof(out->callsign), v);
        return;
    }
    if (strcmp(path, "navigation.position") == 0 && peek(val_scan, '{')) {
        parse_pos_obj(val_scan, out);
        return;
    }

    double dv = 0.0;
    if (!jnum(val_scan, &dv)) return;

    if (strcmp(path, "navigation.speedOverGround") == 0 && dv >= 0.0) {
        out->sog_kn = (float)dv * MPS_TO_KNOTS;
        out->has_sog = true;
    } else if (strcmp(path, "navigation.speedThroughWater") == 0 && dv >= 0.0) {
        out->stw_kn = (float)dv * MPS_TO_KNOTS;
        out->has_stw = true;
    } else if (strcmp(path, "navigation.courseOverGroundTrue") == 0 ||
               (!out->has_cog && strcmp(path, "navigation.courseOverGroundMagnetic") == 0)) {
        out->cog_deg = wrap_360(dv * RAD_TO_DEG);
        out->has_cog = true;
    } else if (strcmp(path, "navigation.headingTrue") == 0 ||
               (!out->has_heading && strcmp(path, "navigation.headingMagnetic") == 0)) {
        float hdg = wrap_360(dv * RAD_TO_DEG);
        out->heading_deg = (uint16_t)((int)lroundf(hdg) % 360);
        out->has_heading = true;
    } else if ((strcmp(path, "environment.wind.speedTrue") == 0 ||
                strcmp(path, "environment.wind.speedOverGround") == 0) && dv >= 0.0) {
        out->tws_kn = (float)dv * MPS_TO_KNOTS;
        acc->have_tws = true;
    } else if (strcmp(path, "environment.wind.directionTrue") == 0 ||
               (!acc->have_twd && strcmp(path, "environment.wind.directionMagnetic") == 0)) {
        out->twd_deg = wrap_360(dv * RAD_TO_DEG);
        acc->have_twd = true;
    } else if (strcmp(path, "environment.wind.angleTrueWater") == 0 ||
               strcmp(path, "environment.wind.angleTrueGround") == 0) {
        acc->twa_signed_deg = (float)(dv * RAD_TO_DEG);
        acc->have_twa = true;
    } else if (strcmp(path, "environment.wind.speedApparent") == 0 && dv >= 0.0) {
        out->aws_kn = (float)dv * MPS_TO_KNOTS;
        acc->have_aws = true;
    } else if (strcmp(path, "environment.wind.angleApparent") == 0) {
        out->awa_deg_360 = wrap_360(dv * RAD_TO_DEG);
        acc->have_awa = true;
    }
}

static bool parse_kv_entry(scan_t *s, sk_acc_t *acc)
{
    if (!eat(s, '{')) return false;
    if (eat(s, '}')) return true;
    char path[96] = {0};
    bool has_path = false;
    const char *val_start = NULL, *val_end = NULL;

    for (;;) {
        char k[32];
        if (!jstr(s, k, sizeof(k)) || !eat(s, ':')) return false;
        ws(s);
        if (strcmp(k, "path") == 0 && peek(s, '"')) {
            if (!jstr(s, path, sizeof(path))) return false;
            has_path = true;
        } else if (strcmp(k, "value") == 0) {
            val_start = s->p;
            if (!jskip(s)) return false;
            val_end = s->p;
        } else {
            if (!jskip(s)) return false;
        }
        if (eat(s, ',')) continue;
        if (!eat(s, '}')) return false;
        break;
    }

    if (has_path && val_start && val_end && val_end > val_start) {
        scan_t vs = {.p = val_start, .end = val_end};
        apply_path_value(acc, path, &vs);
    }
    return true;
}

static bool parse_updates_array(scan_t *s, sk_acc_t *acc)
{
    if (!eat(s, '[')) return false;
    if (eat(s, ']')) return true;
    for (;;) {
        if (!eat(s, '{')) return false;
        if (!eat(s, '}')) {
            for (;;) {
                char k[32];
                if (!jstr(s, k, sizeof(k)) || !eat(s, ':')) return false;
                if (strcmp(k, "values") == 0 && peek(s, '[')) {
                    eat(s, '[');
                    if (!eat(s, ']')) {
                        for (;;) {
                            if (!parse_kv_entry(s, acc)) return false;
                            if (eat(s, ',')) continue;
                            if (!eat(s, ']')) return false;
                            break;
                        }
                    }
                } else {
                    if (!jskip(s)) return false;
                }
                if (eat(s, ',')) continue;
                if (!eat(s, '}')) return false;
                break;
            }
        }
        if (eat(s, ',')) continue;
        return eat(s, ']');
    }
}

void signalk_state_init(signalk_state_t *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

bool signalk_parse_json(signalk_state_t *st, const char *json, signalk_event_t *out)
{
    if (!json || !out) return false;
    memset(out, 0, sizeof(*out));

    scan_t s = {.p = json, .end = json + strlen(json)};
    if (!eat(&s, '{')) return false;
    if (eat(&s, '}')) return false;

    char ctx[128] = "vessels.self";
    char self_val[128] = {0};
    bool has_self_key = false;
    bool has_updates = false;
    sk_acc_t acc = {.out = out};

    for (;;) {
        char k[48];
        if (!jstr(&s, k, sizeof(k)) || !eat(&s, ':')) return false;
        ws(&s);
        if (strcmp(k, "context") == 0 && peek(&s, '"')) {
            if (!jstr(&s, ctx, sizeof(ctx))) return false;
        } else if (strcmp(k, "self") == 0 && peek(&s, '"')) {
            if (!jstr(&s, self_val, sizeof(self_val))) return false;
            has_self_key = true;
        } else if (strcmp(k, "updates") == 0 && peek(&s, '[')) {
            if (!parse_updates_array(&s, &acc)) return false;
            has_updates = true;
        } else {
            if (!jskip(&s)) return false;
        }
        if (eat(&s, ',')) continue;
        if (!eat(&s, '}')) return false;
        break;
    }

    if (has_self_key && !has_updates) {
        out->is_hello = true;
        out->is_self = true;
        out->mmsi = parse_mmsi_from_str(self_val);
        if (st) {
            copy_clean_str(st->self_ctx, sizeof(st->self_ctx), self_val);
            if (out->mmsi) st->self_mmsi = out->mmsi;
        }
        return true;
    }

    if (!has_updates) return false;
    if (strncmp(ctx, "vessels.", 8) != 0 && strcmp(ctx, "self") != 0) return false;

    if (strcmp(ctx, "vessels.self") == 0 || strcmp(ctx, "self") == 0 ||
        (st && st->self_ctx[0] && strcmp(ctx, st->self_ctx) == 0)) {
        out->is_self = true;
    }
    if (out->mmsi == 0) out->mmsi = parse_mmsi_from_str(ctx);
    if (out->is_self && out->mmsi == 0 && st && st->self_mmsi != 0) {
        out->mmsi = st->self_mmsi;
    }

    if (!acc.have_twd && acc.have_twa && (out->has_heading || out->has_cog)) {
        float ref = out->has_heading ? (float)out->heading_deg : out->cog_deg;
        out->twd_deg = wrap_360((double)ref + (double)acc.twa_signed_deg);
        acc.have_twd = true;
    }
    out->has_true_wind = acc.have_twd && acc.have_tws;
    out->has_app_wind = acc.have_awa && acc.have_aws;

    if (out->is_self && out->mmsi != 0 && st && st->self_mmsi == 0) {
        st->self_mmsi = out->mmsi;
    }
    return true;
}

void signalk_stream_init(signalk_stream_t *s)
{
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->mode = SK_WIRE_DETECT;
}

static void consume_bytes(signalk_stream_t *s, size_t n)
{
    if (n >= s->len) {
        s->len = 0;
    } else {
        memmove(s->buf, s->buf + n, s->len - n);
        s->len -= n;
    }
}

static bool process_raw_lines(signalk_stream_t *s, signalk_msg_cb_t on_msg, void *user)
{
    for (;;) {
        uint8_t *nl = NULL;
        for (size_t i = 0; i < s->len; i++) {
            if (s->buf[i] == '\n' || s->buf[i] == '\r') {
                nl = &s->buf[i];
                break;
            }
        }
        if (!nl) {
            if (s->len >= SIGNALK_RX_BUF_MAX - 1) {
                s->len = 0;
                s->line_overflow = true;
            }
            return true;
        }
        size_t line_len = (size_t)(nl - s->buf);
        size_t drop = line_len + 1;
        while (drop < s->len && (s->buf[drop] == '\r' || s->buf[drop] == '\n')) drop++;

        if (!s->line_overflow && line_len > 0) {
            s->buf[line_len] = '\0';
            if (on_msg) on_msg((const char *)s->buf, line_len, user);
        }
        s->line_overflow = false;
        consume_bytes(s, drop);
    }
}

static bool process_ws_frames(signalk_stream_t *s, signalk_msg_cb_t on_msg, signalk_ctrl_cb_t on_ctrl, void *user)
{
    while (s->len >= 2) {
        uint8_t b0 = s->buf[0];
        uint8_t b1 = s->buf[1];
        uint8_t opcode = b0 & 0x0Fu;
        bool masked = (b1 & 0x80u) != 0;
        uint64_t plen = (uint64_t)(b1 & 0x7Fu);
        size_t hdr = 2;

        if (plen == 126) {
            if (s->len < 4) return true;
            plen = ((uint64_t)s->buf[2] << 8) | (uint64_t)s->buf[3];
            hdr = 4;
        } else if (plen == 127) {
            if (s->len < 10) return true;
            plen = 0;
            for (int i = 2; i < 10; i++) plen = (plen << 8) | (uint64_t)s->buf[i];
            hdr = 10;
        }
        if (masked) hdr += 4;

        if (plen > 0x7FFFFFFFFFFFFFFFULL || plen >= SIGNALK_RX_BUF_MAX ||
            hdr >= SIGNALK_RX_BUF_MAX || plen > (uint64_t)(SIGNALK_RX_BUF_MAX - 1 - hdr)) {
            return false;
        }
        if (s->len < hdr + (size_t)plen) {
            return true;
        }

        uint8_t *payload = s->buf + hdr;
        if (masked) {
            const uint8_t *mask = s->buf + hdr - 4;
            for (size_t i = 0; i < (size_t)plen; i++) {
                payload[i] ^= mask[i & 3u];
            }
        }

        if (opcode == 0x8u) {
            if (on_ctrl) on_ctrl(opcode, payload, (size_t)plen, user);
            consume_bytes(s, hdr + (size_t)plen);
            return false;
        }
        if (opcode == 0x9u) {
            if (on_ctrl) on_ctrl(opcode, payload, (size_t)plen, user);
            consume_bytes(s, hdr + (size_t)plen);
            continue;
        }
        if (opcode == 0x1u || opcode == 0x0u) {
            uint8_t saved = payload[plen];
            payload[plen] = '\0';
            if (on_msg && plen > 0) on_msg((const char *)payload, (size_t)plen, user);
            payload[plen] = saved;
        }
        consume_bytes(s, hdr + (size_t)plen);
    }
    return true;
}

bool signalk_stream_feed(signalk_stream_t *s, const uint8_t *data, size_t data_len,
                         signalk_msg_cb_t on_msg, signalk_ctrl_cb_t on_ctrl, void *user)
{
    if (!s || (!data && data_len > 0)) return false;

    size_t offset = 0;
    while (offset < data_len) {
        size_t avail = (SIGNALK_RX_BUF_MAX - 1) - s->len;
        if (avail == 0) {
            if (s->mode == SK_WIRE_RAW_JSON) {
                s->len = 0;
                s->line_overflow = true;
                avail = SIGNALK_RX_BUF_MAX - 1;
            } else {
                return false;
            }
        }
        size_t chunk = data_len - offset;
        if (chunk > avail) chunk = avail;
        memcpy(s->buf + s->len, data + offset, chunk);
        s->len += chunk;
        s->buf[s->len] = '\0';
        offset += chunk;

        if (s->mode == SK_WIRE_DETECT) {
            size_t i = 0;
            while (i < s->len && (s->buf[i] == '\r' || s->buf[i] == '\n' || s->buf[i] == ' ')) i++;
            if (i >= s->len) continue;
            if (s->buf[i] == '{') {
                if (i > 0) consume_bytes(s, i);
                s->mode = SK_WIRE_RAW_JSON;
            } else if (s->len - i >= 5 && strncmp((const char *)(s->buf + i), "HTTP/", 5) == 0) {
                const char *hdr_end = strstr((const char *)(s->buf + i), "\r\n\r\n");
                if (!hdr_end) {
                    if (s->len >= 2048) return false;
                    continue;
                }
                if (strstr((const char *)(s->buf + i), " 101 ") == NULL) {
                    return false;
                }
                size_t hdr_bytes = (size_t)((const uint8_t *)hdr_end - s->buf) + 4;
                consume_bytes(s, hdr_bytes);
                s->mode = SK_WIRE_WEBSOCKET;
            } else if (s->len - i >= 5) {
                return false;
            } else {
                continue;
            }
        }

        if (s->mode == SK_WIRE_RAW_JSON) {
            if (!process_raw_lines(s, on_msg, user)) return false;
        } else if (s->mode == SK_WIRE_WEBSOCKET) {
            if (!process_ws_frames(s, on_msg, on_ctrl, user)) return false;
        }
    }
    return true;
}

size_t signalk_build_masked_pong(const uint8_t *payload, size_t payload_len,
                                 uint8_t *out_frame, size_t cap)
{
    if (!out_frame || payload_len > 125 || cap < 6 + payload_len) return 0;
    const uint8_t mask[4] = {0x37u, 0xFAu, 0x21u, 0x3Du};
    out_frame[0] = 0x8Au;
    out_frame[1] = 0x80u | (uint8_t)payload_len;
    memcpy(out_frame + 2, mask, 4);
    for (size_t i = 0; i < payload_len; i++) {
        out_frame[6 + i] = (payload ? payload[i] : 0u) ^ mask[i & 3u];
    }
    return 6 + payload_len;
}
