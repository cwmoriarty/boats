// Signal K v1 delta JSON parser and lightweight WebSocket/TCP stream deframer.
// Converts SI Signal K paths (m/s, radians) into marine knots and degrees.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char self_ctx[96];
    uint32_t self_mmsi;
} signalk_state_t;

typedef struct {
    bool is_hello;
    bool is_self;
    uint32_t mmsi;          // 9-digit MMSI when present in context or payload
    bool has_pos;
    double lat;
    double lon;
    bool has_sog;
    float sog_kn;
    bool has_stw;
    float stw_kn;
    bool has_cog;
    float cog_deg;
    bool has_heading;
    uint16_t heading_deg;
    bool has_true_wind;
    float twd_deg;
    float tws_kn;
    bool has_app_wind;
    float awa_deg_360;      // [0, 360) relative bow angle (starboard 0..180, port 180..360)
    float aws_kn;
    char name[21];
    char callsign[8];
} signalk_event_t;

typedef enum {
    SK_WIRE_DETECT = 0,
    SK_WIRE_WEBSOCKET = 1,
    SK_WIRE_RAW_JSON = 2,
} signalk_wire_mode_t;

#define SIGNALK_RX_BUF_MAX 8192

typedef void (*signalk_msg_cb_t)(const char *json, size_t len, void *user);
typedef void (*signalk_ctrl_cb_t)(uint8_t opcode, const uint8_t *payload, size_t len, void *user);

typedef struct {
    signalk_wire_mode_t mode;
    uint8_t buf[SIGNALK_RX_BUF_MAX];
    size_t len;
    bool line_overflow;
} signalk_stream_t;

void signalk_state_init(signalk_state_t *st);

// Parse a single Signal K Hello or Delta JSON object. Returns true if valid Signal K JSON.
bool signalk_parse_json(signalk_state_t *st, const char *json, signalk_event_t *out);

void signalk_stream_init(signalk_stream_t *s);

// Feed received TCP bytes (either HTTP 101 WebSocket stream or raw newline-delimited JSON).
// Invokes on_msg for each complete text message and on_ctrl for WebSocket Ping (0x9) or Close (0x8).
// Returns false on protocol error or WebSocket Close frame.
bool signalk_stream_feed(signalk_stream_t *s, const uint8_t *data, size_t data_len,
                         signalk_msg_cb_t on_msg, signalk_ctrl_cb_t on_ctrl, void *user);

// Build a masked client-to-server WebSocket Pong frame (opcode 0xA) in out_frame (cap >= 131).
// Returns total frame length to send, or 0 if cap is insufficient.
size_t signalk_build_masked_pong(const uint8_t *payload, size_t payload_len,
                                 uint8_t *out_frame, size_t cap);
