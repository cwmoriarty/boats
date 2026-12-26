#include "nmea_client.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "ais.h"
#include "race_mgr.h"
#include "rx_stats.h"
#include "sdr_probe.h"
#include "settings.h"
#include "signalk_parse.h"
#include "vessel_db.h"
#include "wifi_mgr.h"

static const char *TAG = "nmea";

#define NMEA_LINE_MAX       256
#define STALE_TIMEOUT_US    (120LL * 1000000)   // reconnect TCP/SignalK if the feed goes quiet
#define CONNECT_TIMEOUT_MS  5000
#define BACKOFF_MAX_MS      30000

static nmea_status_t s_status;
static SemaphoreHandle_t s_lock;
static EventGroupHandle_t s_events;
static ais_parser_t s_parser;

static void set_state(nmea_state_t st, const char *err)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = st;
    if (err) strlcpy(s_status.last_error, err, sizeof(s_status.last_error));
    xSemaphoreGive(s_lock);
}

// Wait up to ms, waking early if the AIS settings change. Returns true on change.
static bool wait_or_settings_change(uint32_t ms)
{
    EventBits_t bits = xEventGroupWaitBits(s_events, SETTINGS_EV_AIS, pdTRUE, pdFALSE, pdMS_TO_TICKS(ms));
    return bits & SETTINGS_EV_AIS;
}

static int connect_to(const char *host, uint16_t port)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    struct addrinfo *res = NULL;
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", port);
    int err = getaddrinfo(host, port_str, &hints, &res);
    if (err != 0 || !res) {
        set_state(NMEA_STATE_DISCONNECTED, "DNS lookup failed");
        return -1;
    }

    int sock = socket(res->ai_family, res->ai_socktype, 0);
    if (sock < 0) {
        freeaddrinfo(res);
        set_state(NMEA_STATE_DISCONNECTED, "socket() failed");
        return -1;
    }
    fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);
    int r = connect(sock, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (r < 0 && errno != EINPROGRESS) {
        close(sock);
        set_state(NMEA_STATE_DISCONNECTED, "connect failed");
        return -1;
    }

    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(sock, &wfds);
    struct timeval tv = {.tv_sec = CONNECT_TIMEOUT_MS / 1000};
    if (select(sock + 1, NULL, &wfds, NULL, &tv) <= 0) {
        close(sock);
        set_state(NMEA_STATE_DISCONNECTED, "connect timed out");
        return -1;
    }
    int so_err = 0;
    socklen_t len = sizeof(so_err);
    getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &len);
    if (so_err) {
        close(sock);
        set_state(NMEA_STATE_DISCONNECTED, so_err == ECONNREFUSED ? "connection refused" : "connect failed");
        return -1;
    }

    int keepalive = 1;
    setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
    return sock;
}

static int bind_udp(uint16_t port)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        set_state(NMEA_STATE_DISCONNECTED, "UDP socket() failed");
        return -1;
    }
    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        set_state(NMEA_STATE_DISCONNECTED, "UDP bind failed");
        return -1;
    }
    return sock;
}

static void handle_line(const char *line)
{
    ais_report_t report;
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    ais_result_t res = ais_parse_line(&s_parser, line, now_ms, &report);
    if (res != AIS_RESULT_IGNORED) sdr_capture_log('N', line);
    if (res == AIS_RESULT_REPORT || res == AIS_RESULT_UNSUPPORTED) rx_stats_count(RX_NET, rx_sentence_channel(line));
    if (res == AIS_RESULT_REPORT) {
        if (report.is_own_ship) race_mgr_on_ais(&report);
        vessel_db_update(&report, RX_NET);
        return;
    }
    if (res != AIS_RESULT_IGNORED) return;

    float a = 0.0f, b = 0.0f;
    bool flag1 = false, flag2 = false;
    if (nmea_parse_rmc(line, &report)) {
        sdr_capture_log('N', line);
        race_mgr_on_ais(&report);
    } else if (nmea_parse_mwd(line, &a, &b)) {
        sdr_capture_log('N', line);
        race_mgr_set_wind_source(a, b, RACE_WIND_NMEA);
    } else if (nmea_parse_mwv(line, &a, &b, &flag1)) {
        sdr_capture_log('N', line);
        race_mgr_on_mwv(a, b, flag1);
    } else if (nmea_parse_vhw(line, &a, &flag1, &b, &flag2)) {
        sdr_capture_log('N', line);
        race_mgr_update_own_water(a, flag1, b, flag2);
    }
}

// Read TCP NMEA 0183 lines until the connection drops or the settings change.
static void read_loop(int sock)
{
    static char line[NMEA_LINE_MAX];
    size_t len = 0;
    bool overflow = false;
    char buf[512];
    int64_t last_rx = esp_timer_get_time();
    int64_t last_expire = 0;

    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {.tv_sec = 1};
        int r = select(sock + 1, &rfds, NULL, NULL, &tv);

        int64_t now = esp_timer_get_time();
        if (now - last_expire > 1000000) {
            vessel_db_expire();
            last_expire = now;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.stats = s_parser.stats;
            xSemaphoreGive(s_lock);
        }
        if (xEventGroupGetBits(s_events) & SETTINGS_EV_AIS) {
            ESP_LOGI(TAG, "AIS server changed, reconnecting");
            return;
        }
        if (r < 0) {
            set_state(NMEA_STATE_DISCONNECTED, "socket error");
            return;
        }
        if (r == 0) {
            if (now - last_rx > STALE_TIMEOUT_US) {
                set_state(NMEA_STATE_DISCONNECTED, "no data for 2 minutes");
                return;
            }
            continue;
        }

        int n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            set_state(NMEA_STATE_DISCONNECTED, n == 0 ? "server closed connection" : "receive error");
            return;
        }
        last_rx = now;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.last_rx_us = now;
        xSemaphoreGive(s_lock);

        for (int i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n' || c == '\r') {
                if (len > 0 && !overflow) {
                    line[len] = '\0';
                    handle_line(line);
                }
                len = 0;
                overflow = false;
            } else if (len < NMEA_LINE_MAX - 1) {
                line[len++] = c;
            } else {
                overflow = true; // drop over-long lines entirely
            }
        }
    }
}

// Listen for UDP NMEA 0183 datagrams (unicast or broadcast) on cfg.ais_port.
static void udp_loop(int sock, const char *filter_host)
{
    uint32_t filter_ip = 0;
    if (filter_host && filter_host[0] && strcmp(filter_host, "0.0.0.0") != 0 &&
        strcmp(filter_host, "255.255.255.255") != 0) {
        struct in_addr ia;
        if (inet_aton(filter_host, &ia)) {
            filter_ip = ia.s_addr;
        } else {
            struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
            struct addrinfo *res = NULL;
            if (getaddrinfo(filter_host, NULL, &hints, &res) == 0 && res) {
                filter_ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
                freeaddrinfo(res);
            }
        }
    }

    char buf[768];
    char line[NMEA_LINE_MAX];
    int64_t last_expire = 0;

    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {.tv_sec = 1};
        int r = select(sock + 1, &rfds, NULL, NULL, &tv);

        int64_t now = esp_timer_get_time();
        if (now - last_expire > 1000000) {
            vessel_db_expire();
            last_expire = now;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.stats = s_parser.stats;
            xSemaphoreGive(s_lock);
        }
        if (xEventGroupGetBits(s_events) & SETTINGS_EV_AIS) {
            ESP_LOGI(TAG, "UDP settings changed, rebinding");
            return;
        }
        if (r < 0) {
            set_state(NMEA_STATE_DISCONNECTED, "UDP socket error");
            return;
        }
        if (r == 0) continue;

        for (;;) {
            struct sockaddr_in src = {0};
            socklen_t slen = sizeof(src);
            int n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&src, &slen);
            if (n <= 0) break;
            if (filter_ip != 0 && src.sin_addr.s_addr != filter_ip) continue;

            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.last_rx_us = now;
            xSemaphoreGive(s_lock);

            size_t len = 0;
            bool overflow = false;
            for (int i = 0; i < n; i++) {
                char c = buf[i];
                if (c == '\n' || c == '\r') {
                    if (len > 0 && !overflow) {
                        line[len] = '\0';
                        handle_line(line);
                    }
                    len = 0;
                    overflow = false;
                } else if (len < NMEA_LINE_MAX - 1) {
                    line[len++] = c;
                } else {
                    overflow = true;
                }
            }
            if (len > 0 && !overflow) {
                line[len] = '\0';
                handle_line(line);
            }
        }
    }
}

typedef struct {
    int sock;
    signalk_state_t state;
} sk_run_ctx_t;

static void on_sk_ctrl(uint8_t opcode, const uint8_t *payload, size_t len, void *user)
{
    sk_run_ctx_t *ctx = (sk_run_ctx_t *)user;
    if (opcode == 0x9u && ctx && ctx->sock >= 0) {
        uint8_t pong[136];
        size_t plen = signalk_build_masked_pong(payload, len, pong, sizeof(pong));
        if (plen > 0) send(ctx->sock, pong, plen, 0);
    }
}

static void on_sk_msg(const char *json, size_t len, void *user)
{
    (void)len;
    sk_run_ctx_t *ctx = (sk_run_ctx_t *)user;
    signalk_event_t ev;
    if (!signalk_parse_json(&ctx->state, json, &ev)) return;

    s_parser.stats.reports++;
    rx_stats_count(RX_NET, 'A');
    if (ev.is_hello) return;

    if (ev.is_self) {
        if (ev.mmsi != 0) race_mgr_set_own_mmsi(ev.mmsi);
        if (ev.has_pos) {
            race_mgr_update_own_gps(ev.lat, ev.lon, ev.sog_kn, ev.has_sog, ev.cog_deg, ev.has_cog,
                                    ev.has_heading ? (int)ev.heading_deg : -1);
            if (ev.mmsi != 0) {
                ais_report_t rep = {
                    .mmsi = ev.mmsi,
                    .cls = AIS_CLASS_B,
                    .is_own_ship = true,
                    .fields = AIS_F_POS,
                    .lat = ev.lat,
                    .lon = ev.lon,
                };
                if (ev.has_sog) { rep.fields |= AIS_F_SOG; rep.sog_kn = ev.sog_kn; }
                if (ev.has_cog) { rep.fields |= AIS_F_COG; rep.cog_deg = ev.cog_deg; }
                if (ev.has_heading) { rep.fields |= AIS_F_HEADING; rep.heading = ev.heading_deg; }
                if (ev.name[0]) { rep.fields |= AIS_F_NAME; strlcpy(rep.name, ev.name, sizeof(rep.name)); }
                if (ev.callsign[0]) { rep.fields |= AIS_F_CALLSIGN; strlcpy(rep.callsign, ev.callsign, sizeof(rep.callsign)); }
                vessel_db_update(&rep, RX_NET);
            }
        } else if (ev.has_sog || ev.has_cog) {
            race_mgr_update_own_motion(ev.sog_kn, ev.has_sog, ev.cog_deg, ev.has_cog,
                                       ev.has_heading ? (int)ev.heading_deg : -1);
        }
        if (ev.has_stw || (!ev.has_pos && ev.has_heading)) {
            race_mgr_update_own_water((float)ev.heading_deg, ev.has_heading, ev.stw_kn, ev.has_stw);
        }
        if (ev.has_true_wind) {
            race_mgr_set_wind_source(ev.twd_deg, ev.tws_kn, RACE_WIND_SIGNALK);
        } else if (ev.has_app_wind) {
            race_mgr_on_mwv(ev.awa_deg_360, ev.aws_kn, false);
        }
        return;
    }

    if (ev.mmsi != 0) {
        ais_report_t rep = {
            .mmsi = ev.mmsi,
            .cls = AIS_CLASS_B,
        };
        if (ev.has_pos) { rep.fields |= AIS_F_POS; rep.lat = ev.lat; rep.lon = ev.lon; }
        if (ev.has_sog) { rep.fields |= AIS_F_SOG; rep.sog_kn = ev.sog_kn; }
        if (ev.has_cog) { rep.fields |= AIS_F_COG; rep.cog_deg = ev.cog_deg; }
        if (ev.has_heading) { rep.fields |= AIS_F_HEADING; rep.heading = ev.heading_deg; }
        if (ev.name[0]) { rep.fields |= AIS_F_NAME; strlcpy(rep.name, ev.name, sizeof(rep.name)); }
        if (ev.callsign[0]) { rep.fields |= AIS_F_CALLSIGN; strlcpy(rep.callsign, ev.callsign, sizeof(rep.callsign)); }
        if (rep.fields != 0) {
            vessel_db_update(&rep, RX_NET);
        }
    }
}

static void signalk_loop(int sock, const char *host, uint16_t port)
{
    signalk_stream_t *stream = heap_caps_malloc(sizeof(signalk_stream_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!stream) stream = malloc(sizeof(signalk_stream_t));
    if (!stream) {
        set_state(NMEA_STATE_DISCONNECTED, "out of memory");
        return;
    }
    signalk_stream_init(stream);

    sk_run_ctx_t ctx;
    ctx.sock = sock;
    signalk_state_init(&ctx.state);

    char req[280];
    int req_len = snprintf(req, sizeof(req),
        "GET /signalk/v1/stream?subscribe=all HTTP/1.1\r\n"
        "Host: %s:%u\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n",
        host, port);
    if (req_len > 0 && req_len < (int)sizeof(req)) {
        send(sock, req, (size_t)req_len, 0);
    }

    uint8_t buf[512];
    int64_t last_rx = esp_timer_get_time();
    int64_t last_expire = 0;

    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {.tv_sec = 1};
        int r = select(sock + 1, &rfds, NULL, NULL, &tv);

        int64_t now = esp_timer_get_time();
        if (now - last_expire > 1000000) {
            vessel_db_expire();
            last_expire = now;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.stats = s_parser.stats;
            xSemaphoreGive(s_lock);
        }
        if (xEventGroupGetBits(s_events) & SETTINGS_EV_AIS) {
            ESP_LOGI(TAG, "Signal K server changed, reconnecting");
            break;
        }
        if (r < 0) {
            set_state(NMEA_STATE_DISCONNECTED, "socket error");
            break;
        }
        if (r == 0) {
            if (now - last_rx > STALE_TIMEOUT_US) {
                set_state(NMEA_STATE_DISCONNECTED, "no data for 2 minutes");
                break;
            }
            continue;
        }

        int n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            set_state(NMEA_STATE_DISCONNECTED, n == 0 ? "server closed connection" : "receive error");
            break;
        }
        last_rx = now;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.last_rx_us = now;
        xSemaphoreGive(s_lock);

        if (!signalk_stream_feed(stream, buf, (size_t)n, on_sk_msg, on_sk_ctrl, &ctx)) {
            set_state(NMEA_STATE_DISCONNECTED, "Signal K stream closed");
            break;
        }
    }

    free(stream);
}

static void nmea_task(void *arg)
{
    uint32_t backoff_ms = 1000;
    for (;;) {
        settings_t cfg;
        settings_get(&cfg);
        xEventGroupClearBits(s_events, SETTINGS_EV_AIS);

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.proto = cfg.net_proto;
        strlcpy(s_status.host, cfg.ais_host, sizeof(s_status.host));
        s_status.port = cfg.ais_port;
        xSemaphoreGive(s_lock);

        if (!cfg.net_enabled) {
            set_state(NMEA_STATE_OFF, "");
            vessel_db_expire();
            wait_or_settings_change(1000);
            continue;
        }
        bool need_host = (cfg.net_proto != NMEA_PROTO_UDP);
        if (!cfg.ais_port || (need_host && !cfg.ais_host[0])) {
            set_state(NMEA_STATE_NOT_CONFIGURED, "");
            vessel_db_expire();
            wait_or_settings_change(1000);
            continue;
        }
        wifi_mgr_status_t ws;
        wifi_mgr_get_status(&ws);
        bool net_ready = wifi_mgr_has_ip() || (cfg.net_proto == NMEA_PROTO_UDP && ws.ap_active);
        if (!net_ready) {
            set_state(NMEA_STATE_WAITING_NETWORK, "");
            vessel_db_expire();
            wait_or_settings_change(1000);
            continue;
        }

        if (cfg.net_proto == NMEA_PROTO_UDP) {
            set_state(NMEA_STATE_CONNECTING, "");
            ESP_LOGI(TAG, "binding UDP NMEA listener on port %u", cfg.ais_port);
            int sock = bind_udp(cfg.ais_port);
            if (sock >= 0) {
                set_state(NMEA_STATE_CONNECTED, "");
                backoff_ms = 1000;
                udp_loop(sock, cfg.ais_host);
                close(sock);
                if (s_status.state == NMEA_STATE_CONNECTED) set_state(NMEA_STATE_DISCONNECTED, "");
            }
        } else {
            set_state(NMEA_STATE_CONNECTING, "");
            ESP_LOGI(TAG, "connecting (%s) to %s:%u",
                     cfg.net_proto == NMEA_PROTO_SIGNALK ? "Signal K" : "TCP",
                     cfg.ais_host, cfg.ais_port);
            int sock = connect_to(cfg.ais_host, cfg.ais_port);
            if (sock >= 0) {
                ESP_LOGI(TAG, "connected");
                set_state(NMEA_STATE_CONNECTED, "");
                backoff_ms = 1000;
                if (cfg.net_proto == NMEA_PROTO_SIGNALK) {
                    signalk_loop(sock, cfg.ais_host, cfg.ais_port);
                } else {
                    read_loop(sock);
                }
                close(sock);
                if (s_status.state == NMEA_STATE_CONNECTED) set_state(NMEA_STATE_DISCONNECTED, "");
            }
        }

        ESP_LOGW(TAG, "disconnected: %s; retry in %lu ms", s_status.last_error, (unsigned long)backoff_ms);
        if (wait_or_settings_change(backoff_ms)) {
            backoff_ms = 1000;
        } else {
            backoff_ms = backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : backoff_ms * 2;
        }
        vessel_db_expire();
    }
}

void nmea_client_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_events = settings_subscribe();
    ais_parser_init(&s_parser);
    // The stack in PSRAM: it waits on the network, and internal RAM is short.
    xTaskCreatePinnedToCoreWithCaps(nmea_task, "nmea", 7168, NULL, 5, NULL, 1, MALLOC_CAP_SPIRAM);
}

void nmea_client_get_status(nmea_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}

const char *nmea_state_str(nmea_state_t s)
{
    switch (s) {
    case NMEA_STATE_OFF: return "off";
    case NMEA_STATE_NOT_CONFIGURED: return "not configured";
    case NMEA_STATE_WAITING_NETWORK: return "waiting for network";
    case NMEA_STATE_CONNECTING: return "connecting";
    case NMEA_STATE_CONNECTED: return "connected";
    case NMEA_STATE_DISCONNECTED: return "disconnected";
    }
    return "?";
}
