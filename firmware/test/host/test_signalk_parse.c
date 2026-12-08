#include "signalk_parse.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int msg_count;
    int ping_count;
    char last_msg[1024];
    uint8_t last_ping[32];
    size_t last_ping_len;
} test_rx_t;

static void on_msg(const char *json, size_t len, void *user)
{
    test_rx_t *rx = (test_rx_t *)user;
    rx->msg_count++;
    if (len >= sizeof(rx->last_msg)) len = sizeof(rx->last_msg) - 1;
    memcpy(rx->last_msg, json, len);
    rx->last_msg[len] = '\0';
}

static void on_ctrl(uint8_t opcode, const uint8_t *payload, size_t len, void *user)
{
    test_rx_t *rx = (test_rx_t *)user;
    if (opcode == 0x9u) {
        rx->ping_count++;
        if (len > sizeof(rx->last_ping)) len = sizeof(rx->last_ping);
        if (len > 0) memcpy(rx->last_ping, payload, len);
        rx->last_ping_len = len;
    }
}

int main(void)
{
    printf("running signalk_parse tests...\n");

    signalk_state_t st;
    signalk_state_init(&st);
    signalk_event_t ev;

    // 1. Hello message captures self UUID/MMSI context
    const char *hello = "{\"name\":\"signalk-server\",\"version\":\"2.9.0\","
                        "\"self\":\"vessels.urn:mrn:imo:mmsi:368000001\"}";
    assert(signalk_parse_json(&st, hello, &ev));
    assert(ev.is_hello && ev.is_self);
    assert(ev.mmsi == 368000001u);
    assert(st.self_mmsi == 368000001u);

    // 2. Own-ship delta using the Hello self URN context + SI units
    const char *own_delta =
        "{\"context\":\"vessels.urn:mrn:imo:mmsi:368000001\",\"updates\":[{\"values\":["
        "{\"path\":\"navigation.position\",\"value\":{\"latitude\":42.548,\"longitude\":-70.772}},"
        "{\"path\":\"navigation.speedOverGround\",\"value\":3.50},"
        "{\"path\":\"navigation.speedThroughWater\",\"value\":3.35},"
        "{\"path\":\"navigation.courseOverGroundTrue\",\"value\":0.610865},"
        "{\"path\":\"navigation.headingTrue\",\"value\":0.628318},"
        "{\"path\":\"environment.wind.speedTrue\",\"value\":6.17333},"
        "{\"path\":\"environment.wind.directionTrue\",\"value\":3.752458},"
        "{\"path\":\"environment.wind.speedApparent\",\"value\":7.20222},"
        "{\"path\":\"environment.wind.angleApparent\",\"value\":-0.523599}"
        "]}]}";
    assert(signalk_parse_json(&st, own_delta, &ev));
    assert(ev.is_self && !ev.is_hello);
    assert(ev.mmsi == 368000001u);
    assert(ev.has_pos && fabs(ev.lat - 42.548) < 1e-6 && fabs(ev.lon - (-70.772)) < 1e-6);
    assert(ev.has_sog && fabsf(ev.sog_kn - 6.803f) < 0.02f);
    assert(ev.has_stw && fabsf(ev.stw_kn - 6.512f) < 0.02f);
    assert(ev.has_cog && fabsf(ev.cog_deg - 35.0f) < 0.1f);
    assert(ev.has_heading && ev.heading_deg == 36);
    assert(ev.has_true_wind && fabsf(ev.tws_kn - 12.0f) < 0.05f && fabsf(ev.twd_deg - 215.0f) < 0.1f);
    assert(ev.has_app_wind && fabsf(ev.aws_kn - 14.0f) < 0.05f && fabsf(ev.awa_deg_360 - 330.0f) < 0.2f);

    // 3. AIS target delta via vessels.urn:mrn:imo:mmsi:...
    const char *comp_delta =
        "{\"context\":\"vessels.urn:mrn:imo:mmsi:368000002\",\"updates\":[{\"values\":["
        "{\"path\":\"\",\"value\":{\"name\":\"Valkyrie\",\"communication\":{\"callsignVhf\":\"USA412\"}}},"
        "{\"path\":\"navigation.position\",\"value\":{\"latitude\":42.551,\"longitude\":-70.769}},"
        "{\"path\":\"navigation.speedOverGround\",\"value\":3.80}"
        "]}]}";
    assert(signalk_parse_json(&st, comp_delta, &ev));
    assert(!ev.is_self);
    assert(ev.mmsi == 368000002u);
    assert(strcmp(ev.name, "Valkyrie") == 0);
    assert(strcmp(ev.callsign, "USA412") == 0);
    assert(ev.has_pos && ev.has_sog);

    // 4. WebSocket 101 handshake + 7-bit text frame + Ping + 16-bit extended text frame (byte-by-byte streaming)
    signalk_stream_t ws;
    signalk_stream_init(&ws);
    test_rx_t rx;
    memset(&rx, 0, sizeof(rx));

    const char *http_101 = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
    assert(signalk_stream_feed(&ws, (const uint8_t *)http_101, strlen(http_101), on_msg, on_ctrl, &rx));
    assert(ws.mode == SK_WIRE_WEBSOCKET);

    // Frame 1: 7-bit text frame carrying hello
    size_t hlen = strlen(hello);
    uint8_t f1[256];
    f1[0] = 0x81u;
    f1[1] = (uint8_t)hlen;
    memcpy(f1 + 2, hello, hlen);
    for (size_t i = 0; i < 2 + hlen; i++) {
        assert(signalk_stream_feed(&ws, &f1[i], 1, on_msg, on_ctrl, &rx));
    }
    assert(rx.msg_count == 1 && strcmp(rx.last_msg, hello) == 0);

    // Frame 2: Ping frame (0x89) + verify masked Pong builder
    const uint8_t ping_frame[] = {0x89u, 0x04u, 'p', 'i', 'n', 'g'};
    assert(signalk_stream_feed(&ws, ping_frame, sizeof(ping_frame), on_msg, on_ctrl, &rx));
    assert(rx.ping_count == 1 && rx.last_ping_len == 4 && memcmp(rx.last_ping, "ping", 4) == 0);
    uint8_t pong_buf[32];
    size_t pong_len = signalk_build_masked_pong(rx.last_ping, rx.last_ping_len, pong_buf, sizeof(pong_buf));
    assert(pong_len == 10 && pong_buf[0] == 0x8Au && (pong_buf[1] & 0x80u) != 0);

    // Frame 3: 16-bit extended length (126) text frame carrying own_delta (>125 bytes)
    size_t olen = strlen(own_delta);
    assert(olen > 126);
    uint8_t f3[1024];
    f3[0] = 0x81u;
    f3[1] = 126u;
    f3[2] = (uint8_t)((olen >> 8) & 0xFFu);
    f3[3] = (uint8_t)(olen & 0xFFu);
    memcpy(f3 + 4, own_delta, olen);
    assert(signalk_stream_feed(&ws, f3, 4 + olen, on_msg, on_ctrl, &rx));
    assert(rx.msg_count == 2 && strcmp(rx.last_msg, own_delta) == 0);

    // Frame 4: Malicious 64-bit extended length wraparound (0xFFFFFFFFFFFFFFF6 + hdr=10 == 0) must be rejected
    const uint8_t f_wrap[] = {
        0x81u, 127u,
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xF6u,
    };
    assert(!signalk_stream_feed(&ws, f_wrap, sizeof(f_wrap), on_msg, on_ctrl, &rx));

    // 5. Raw newline-delimited TCP JSON mode (port 8375 style)
    signalk_stream_init(&ws);
    memset(&rx, 0, sizeof(rx));
    char raw_stream[512];
    snprintf(raw_stream, sizeof(raw_stream), "%s\r\n%s\n", hello, comp_delta);
    assert(signalk_stream_feed(&ws, (const uint8_t *)raw_stream, strlen(raw_stream), on_msg, on_ctrl, &rx));
    assert(ws.mode == SK_WIRE_RAW_JSON);
    assert(rx.msg_count == 2 && strcmp(rx.last_msg, comp_delta) == 0);

    printf("signalk_parse: all tests passed!\n");
    return 0;
}
