#include "web_server.h"

#include <ctype.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>

#include "cJSON.h"
#include "esp_core_dump.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_partition.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"

#include "adsb.h"
#include "ais_fwd.h"
#include "cp_update.h"
#include "fw_update.h"
#include "log_buf.h"
#include "log_save.h"
#include "map_store.h"
#include "nmea_client.h"
#include "race_mgr.h"
#include "rx_stats.h"
#include "sdr_probe.h"
#include "settings.h"
#include "settings_json.h"
#include "tide.h"
#include "tls_cert.h"
#include "vessel_db.h"
#include "weather.h"
#include "weatherlink.h"
#include "wifi_mgr.h"

static const char *TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");
extern const char phone_html_gz_start[] asm("_binary_phone_html_gz_start");
extern const char phone_html_gz_end[] asm("_binary_phone_html_gz_end");
extern const char shared_js_gz_start[] asm("_binary_shared_js_gz_start");
extern const char shared_js_gz_end[] asm("_binary_shared_js_gz_end");
extern const char icon_svg_gz_start[] asm("_binary_icon_svg_gz_start");
extern const char icon_svg_gz_end[] asm("_binary_icon_svg_gz_end");

static void add_cors_headers(httpd_req_t *req);
static SemaphoreHandle_t s_upload_lock;

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    add_cors_headers(req);
    char *s = root ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (!s) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_sendstr(req, s);
    free(s);
    return r;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", msg);
    httpd_resp_set_status(req, status);
    return send_json(req, o);
}

// Read a small JSON request body (bounds consecutive timeouts so a stalled client cannot wedge HTTPD).
static cJSON *read_json(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 2048) return NULL;
    char buf[2049];
    size_t got = 0;
    int timeouts = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) return NULL;
            continue;
        }
        if (n <= 0) return NULL;
        timeouts = 0;
        got += (size_t)n;
    }
    buf[got] = '\0';
    return cJSON_Parse(buf);
}

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t send_gzip_asset(httpd_req_t *req, const char *start, const char *end, const char *type)
{
    add_cors_headers(req);
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, start, end - start);
}

static esp_err_t phone_get(httpd_req_t *req)
{
    return send_gzip_asset(req, phone_html_gz_start, phone_html_gz_end, "text/html; charset=utf-8");
}

static esp_err_t shared_js_get(httpd_req_t *req)
{
    return send_gzip_asset(req, shared_js_gz_start, shared_js_gz_end, "application/javascript; charset=utf-8");
}

static esp_err_t icon_svg_get(httpd_req_t *req)
{
    return send_gzip_asset(req, icon_svg_gz_start, icon_svg_gz_end, "image/svg+xml");
}

static cJSON *read_json_large(httpd_req_t *req, size_t max_bytes)
{
    if (req->content_len <= 0 || req->content_len > max_bytes) return NULL;
    char *buf = heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(req->content_len + 1);
    if (!buf) return NULL;
    size_t got = 0;
    int timeouts = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) { free(buf); return NULL; }
            continue;
        }
        if (n <= 0) { free(buf); return NULL; }
        timeouts = 0;
        got += (size_t)n;
    }
    buf[got] = '\0';
    cJSON *parsed = cJSON_Parse(buf);
    free(buf);
    return parsed;
}

static esp_err_t config_get(httpd_req_t *req)
{
    settings_t cfg;
    settings_get(&cfg);
    char ssid[33], pass[65], secret[48];
    settings_get_wifi(ssid, pass);
    settings_get_wl_secret(secret);

    cJSON *o = settings_to_json(&cfg);
    cJSON_AddStringToObject(o, "wifi_ssid", ssid);
    cJSON_AddBoolToObject(o, "wl_secret_set", secret[0] != '\0'); // the secret itself is never sent
    if (map_store_card_ok()) cJSON_AddNumberToObject(o, "flag_count", map_store_flag_count());
    return send_json(req, o);
}

static esp_err_t config_post(httpd_req_t *req)
{
    cJSON *root = read_json(req);
    if (!root) return send_error(req, "400 Bad Request", "invalid JSON");

    settings_t cfg;
    settings_get(&cfg);
    char msg[80];
    bool ok = settings_from_json(root, &cfg, msg, sizeof(msg));
    // A new secret, if one was typed; empty keeps the saved one.
    const char *bad = NULL;
    char secret[48] = "";
    settings_json_str(root, "wl_secret", secret, sizeof(secret), &bad);
    if (ok && (bad || !settings_alnum(secret, sizeof(secret)))) {
        ok = false;
        strcpy(msg, "invalid value for wl_secret");
    }
    cJSON_Delete(root);

    if (!ok) return send_error(req, "400 Bad Request", msg);
    if (secret[0]) settings_set_wl_secret(secret);
    settings_set(&cfg);
    return config_get(req);
}

// Lists the WeatherLink stations a key can see, and the outdoor sensor suites
// each hears, for the config page to choose from. The secret is the one typed
// on the page, or the saved one if that's empty. Takes a few seconds.
static esp_err_t weatherlink_stations_post(httpd_req_t *req)
{
    cJSON *root = read_json(req);
    if (!root) return send_error(req, "400 Bad Request", "invalid JSON");
    char key[48] = "", secret[48] = "";
    const char *bad = NULL;
    settings_json_str(root, "api_key", key, sizeof(key), &bad);
    settings_json_str(root, "api_secret", secret, sizeof(secret), &bad);
    cJSON_Delete(root);
    if (!secret[0]) settings_get_wl_secret(secret);
    if (bad || !key[0] || !secret[0] || !settings_alnum(key, sizeof(key)) || !settings_alnum(secret, sizeof(secret))) {
        return send_error(req, "400 Bad Request", "enter the WeatherLink API key and secret");
    }

    wl_station_info_t *st = malloc(WL_MAX_STATIONS * sizeof(*st));
    if (!st) return send_error(req, "500 Internal Server Error", "out of memory");
    char err[64];
    int n = weatherlink_list(key, secret, st, WL_MAX_STATIONS, err, sizeof(err));
    if (n < 0) {
        free(st);
        return send_error(req, "502 Bad Gateway", err);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(o, "stations");
    for (int i = 0; i < n; i++) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "id", st[i].station.id);
        cJSON_AddStringToObject(s, "name", st[i].station.name);
        cJSON_AddStringToObject(s, "product", st[i].station.product);
        cJSON *txs = cJSON_AddArrayToObject(s, "transmitters");
        for (int k = 0; k < st[i].ntx; k++) {
            const wl_tx_t *t = &st[i].tx[k];
            cJSON *tj = cJSON_CreateObject();
            cJSON_AddNumberToObject(tj, "tx", t->tx_id);
            if (t->has_temp) cJSON_AddNumberToObject(tj, "temp_f", t->temp_f);
            if (t->has_wind) {
                cJSON_AddNumberToObject(tj, "wind_mph", t->wind_mph);
                cJSON_AddNumberToObject(tj, "wind_dir", t->wind_dir);
            }
            cJSON_AddItemToArray(txs, tj);
        }
        cJSON_AddItemToArray(list, s);
    }
    free(st);
    return send_json(req, o);
}

static esp_err_t wifi_post(httpd_req_t *req)
{
    cJSON *root = read_json(req);
    cJSON *ssid = cJSON_GetObjectItem(root, "ssid"), *pass = cJSON_GetObjectItem(root, "password");
    if (!cJSON_IsString(ssid) || !ssid->valuestring[0] || strlen(ssid->valuestring) > 32 ||
        (pass && (!cJSON_IsString(pass) || strlen(pass->valuestring) > 64 ||
                  (pass->valuestring[0] && strlen(pass->valuestring) < 8)))) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "SSID must be 1-32 characters and password empty or 8-64 characters");
    }
    wifi_mgr_set_credentials(ssid->valuestring, pass ? pass->valuestring : "");
    cJSON_Delete(root);
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_sendstr(req, "{}");
}

static const char *test_str(wifi_test_result_t t)
{
    switch (t) {
    case WIFI_TEST_RUNNING: return "testing";
    case WIFI_TEST_OK: return "ok";
    case WIFI_TEST_FAILED_REVERTED: return "failed_reverted";
    case WIFI_TEST_FAILED: return "failed";
    default: return "none";
    }
}

static cJSON *add_source(cJSON *parent, const char *name, const wx_source_t *s)
{
    cJSON *o = cJSON_AddObjectToObject(parent, name);
    cJSON_AddStringToObject(o, "state", wx_state_str(s->state));
    cJSON_AddStringToObject(o, "error", s->error);
    cJSON_AddNumberToObject(o, "fetched", (double)s->fetched);
    return o;
}

// The weather sources' state and a summary of each, for the status table.
static void add_weather(cJSON *root)
{
    weather_data_t *w = heap_caps_malloc(sizeof(*w), MALLOC_CAP_SPIRAM);
    if (!w) return;
    weather_get(w);
    cJSON *wj = cJSON_AddObjectToObject(root, "weather");

    cJSON *f = add_source(wj, "forecast", &w->forecast_src);
    if (w->have_forecast) {
        cJSON_AddStringToObject(f, "zone", w->forecast.zone);
        cJSON_AddStringToObject(f, "zone_name", w->forecast.zone_name);
        cJSON_AddStringToObject(f, "issued", w->forecast.issued);
        cJSON *h = cJSON_AddArrayToObject(f, "headlines");
        for (int i = 0; i < w->forecast.nheadlines; i++) cJSON_AddItemToArray(h, cJSON_CreateString(w->forecast.headline[i]));
    }

    cJSON *a = add_source(wj, "alerts", &w->alerts_src);
    cJSON_AddBoolToObject(a, "flag", w->alert_flag);
    cJSON *list = cJSON_AddArrayToObject(a, "list");
    for (int i = 0; i < w->nalerts; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "event", w->alerts[i].event);
        cJSON_AddNumberToObject(e, "ends", (double)w->alerts[i].ends);
        cJSON_AddItemToArray(list, e);
    }

    cJSON *b = add_source(wj, "buoy", &w->buoy_src);
    if (w->have_buoy) {
        const buoy_t *bu = &w->buoy;
        cJSON_AddStringToObject(b, "id", w->buoy_id);
        cJSON_AddNumberToObject(b, "latest", (double)bu->latest);
        if (bu->wave_ft.ok) cJSON_AddNumberToObject(b, "wave_ft", bu->wave_ft.v);
        if (bu->dom_period_s.ok) cJSON_AddNumberToObject(b, "period_s", bu->dom_period_s.v);
        if (bu->dom_period_s.ok) cJSON_AddNumberToObject(b, "period_when", (double)bu->dom_period_s.when);
        if (bu->wave_dir.ok) cJSON_AddNumberToObject(b, "wave_dir", bu->wave_dir.v);
        if (bu->wave_dir.ok) cJSON_AddNumberToObject(b, "dir_when", (double)bu->wave_dir.when);
        if (bu->wave_ft.ok) cJSON_AddNumberToObject(b, "wave_when", (double)bu->wave_ft.when);
        if (bu->water_f.ok) cJSON_AddNumberToObject(b, "water_f", bu->water_f.v);
    }

    cJSON *s = add_source(wj, "station", &w->station_src);
    if (w->have_station) {
        const wl_current_t *c = &w->station;
        cJSON_AddStringToObject(s, "name", w->station_name);
        cJSON_AddNumberToObject(s, "when", (double)c->when);
        if (c->has_temp) cJSON_AddNumberToObject(s, "temp_f", c->temp_f);
        if (c->has_wind) {
            cJSON_AddNumberToObject(s, "wind_mph", c->wind_avg10_mph);
            cJSON_AddNumberToObject(s, "wind_dir", c->wind_dir_avg10);
            cJSON_AddNumberToObject(s, "gust_mph", c->gust10_mph);
        }
        if (c->has_bar) {
            cJSON_AddNumberToObject(s, "bar_inhg", c->bar_inhg);
            cJSON_AddStringToObject(s, "bar_trend", wx_trend_name(wx_pressure_trend(c->bar_trend_inhg)));
        }
    }

    cJSON *o = add_source(wj, "obs", &w->obs_src);
    if (w->have_obs) {
        cJSON_AddStringToObject(o, "station", w->obs_station);
        cJSON_AddBoolToObject(o, "auto", w->obs_auto);
        cJSON_AddNumberToObject(o, "when", (double)w->obs.when);
        cJSON_AddStringToObject(o, "text", w->obs.text);
    }
    free(w);
}

static esp_err_t status_get(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    int64_t now_us = esp_timer_get_time();

    wifi_mgr_status_t w;
    wifi_mgr_get_status(&w);
    cJSON *wj = cJSON_AddObjectToObject(o, "wifi");
    cJSON_AddStringToObject(wj, "state", wifi_mgr_state_str(w.state));
    cJSON_AddStringToObject(wj, "ssid", w.sta_ssid);
    cJSON_AddStringToObject(wj, "ip", w.sta_ip);
    cJSON_AddNumberToObject(wj, "rssi", w.rssi);
    cJSON_AddStringToObject(wj, "netmask", w.sta_netmask);
    cJSON_AddStringToObject(wj, "gateway", w.sta_gw);
    cJSON_AddStringToObject(wj, "mac", w.sta_mac);
    cJSON_AddStringToObject(wj, "internet", wifi_mgr_net_str(w.net));
    cJSON_AddBoolToObject(wj, "ap_active", w.ap_active);
    cJSON_AddNumberToObject(wj, "ap_left_s", w.ap_left_s);
    cJSON_AddStringToObject(wj, "ap_ssid", w.ap_ssid);
    cJSON_AddStringToObject(wj, "test", test_str(w.test));
    cJSON_AddStringToObject(wj, "test_ssid", w.test_ssid);
    char cpv[24];
    cp_update_version(cpv, sizeof(cpv));
    cJSON_AddStringToObject(wj, "coprocessor", cpv);

    nmea_status_t n;
    nmea_client_get_status(&n);
    cJSON *aj = cJSON_AddObjectToObject(o, "ais");
    cJSON_AddStringToObject(aj, "state", nmea_state_str(n.state));
    cJSON_AddStringToObject(aj, "proto",
                            n.proto == NMEA_PROTO_UDP     ? "udp"
                            : n.proto == NMEA_PROTO_SIGNALK ? "signalk" : "tcp");
    cJSON_AddStringToObject(aj, "error", n.last_error);
    cJSON_AddNumberToObject(aj, "lines", n.stats.lines);
    cJSON_AddNumberToObject(aj, "reports", n.stats.reports);
    cJSON_AddNumberToObject(aj, "ignored", n.stats.ignored);
    cJSON_AddNumberToObject(aj, "bad_checksum", n.stats.bad_checksum);
    cJSON_AddNumberToObject(aj, "unsupported", n.stats.unsupported);
    cJSON_AddNumberToObject(aj, "last_rx_s", n.last_rx_us ? (now_us - n.last_rx_us) / 1000000 : -1);
    // Every message type heard since start-up, by source.
    sdr_status_t sdr;
    sdr_get_status(&sdr);
    cJSON *types = cJSON_AddArrayToObject(aj, "msg_types");
    for (int t = 0; t < 28; t++) {
        uint32_t net = n.stats.by_type[t], radio = sdr.parser.by_type[t];
        if (!net && !radio) continue;
        cJSON *tj = cJSON_CreateObject();
        cJSON_AddNumberToObject(tj, "type", t);
        cJSON_AddStringToObject(tj, "name", ais_msg_type_str(t));
        cJSON_AddBoolToObject(tj, "used", ais_msg_type_used(t));
        cJSON_AddNumberToObject(tj, "network", net);
        cJSON_AddNumberToObject(tj, "sdr", radio);
        cJSON_AddItemToArray(types, tj);
    }
    cJSON_AddNumberToObject(o, "vessels", vessel_db_count());
    adsb_status_t as;
    adsb_get_status(&as);
    cJSON *bj = cJSON_AddObjectToObject(o, "adsb");
    cJSON_AddStringToObject(bj, "state", adsb_state_str(as.state));
    cJSON_AddStringToObject(bj, "error", as.error);
    cJSON_AddNumberToObject(bj, "heard", as.heard);
    cJSON_AddNumberToObject(bj, "shown", as.shown);
    cJSON_AddNumberToObject(bj, "last_ok_s", as.last_ok_us ? (now_us - as.last_ok_us) / 1000000 : -1);

    // Safety broadcasts (AIS type 14), newest first.
    cJSON *safety = cJSON_AddArrayToObject(o, "safety");
    safety_msg_t *msgs = malloc(SAFETY_MSG_MAX * sizeof(*msgs));
    int nmsgs = msgs ? vessel_db_safety_msgs(msgs, SAFETY_MSG_MAX) : 0;
    for (int i = 0; i < nmsgs; i++) {
        const safety_msg_t *m = &msgs[i];
        cJSON *mj = cJSON_CreateObject();
        vessel_t v;
        cJSON_AddNumberToObject(mj, "mmsi", m->mmsi);
        cJSON_AddStringToObject(mj, "name", vessel_db_get(m->mmsi, &v) ? v.name : "");
        cJSON_AddStringToObject(mj, "kind", m->kind == AIS_SAFETY_DISTRESS ? "distress"
                                            : m->kind == AIS_SAFETY_TEST    ? "test" : "notice");
        cJSON_AddStringToObject(mj, "text", m->text);
        ais_beacon_id_t id;
        if (ais_beacon_id_parse(m->text, &id)) { // a guess, shown under the raw text
            vessel_t sv;
            char guess[256];
            ais_beacon_id_describe(&id, id.mmsi && vessel_db_get(id.mmsi, &sv) ? sv.name : NULL, guess, sizeof(guess));
            cJSON_AddStringToObject(mj, "guess", guess);
        }
        cJSON_AddNumberToObject(mj, "count", m->count);
        cJSON_AddNumberToObject(mj, "age_s", (now_us - m->last_us) / 1000000);
        cJSON_AddItemToArray(safety, mj);
    }
    free(msgs);

    vc_stats_t vc;
    cJSON *cachej = cJSON_AddObjectToObject(o, "vessel_cache");
    if (!vessel_db_cache_stats(&vc)) {
        cJSON_AddStringToObject(cachej, "state", "loading");
    } else {
        cJSON_AddStringToObject(cachej, "state", vc.ram_only ? "no card" : vc.last_error[0] ? "error" : "ok");
        cJSON_AddNumberToObject(cachej, "vessels", vc.count);
        cJSON_AddNumberToObject(cachej, "capacity", vc.capacity);
        cJSON_AddNumberToObject(cachej, "file_bytes", vc.file_records * VC_RECORD_SIZE);
        cJSON_AddNumberToObject(cachej, "writes", vc.records_written);
        cJSON_AddNumberToObject(cachej, "compactions", vc.compactions);
        cJSON_AddStringToObject(cachej, "error", vc.last_error);
    }

    tide_status_t t;
    tide_get_status(&t);
    static const char *tide_states[] = {"no station", "waiting", "ok", "error"};
    cJSON *tj = cJSON_AddObjectToObject(o, "tide");
    cJSON_AddStringToObject(tj, "state", tide_states[t.state]);
    cJSON_AddStringToObject(tj, "station", t.station);
    cJSON_AddStringToObject(tj, "name", t.station_name);
    cJSON_AddStringToObject(tj, "error", t.error);
    tide_event_t next;
    if (tide_next(time(NULL), &next)) {
        cJSON *nj = cJSON_AddObjectToObject(tj, "next");
        cJSON_AddNumberToObject(nj, "time", (double)next.t);
        cJSON_AddBoolToObject(nj, "high", next.high);
        cJSON_AddNumberToObject(nj, "height_ft", next.height_ft);
    }

    map_manifest_t m;
    cJSON *mj = cJSON_AddObjectToObject(o, "map");
    if (map_store_get_manifest(&m)) {
        cJSON_AddNumberToObject(mj, "center_lat", m.center_lat);
        cJSON_AddNumberToObject(mj, "center_lon", m.center_lon);
        cJSON *levels = cJSON_AddArrayToObject(mj, "radii_nm");
        for (int i = 0; i < m.nlevels; i++) cJSON_AddItemToArray(levels, cJSON_CreateNumber(m.levels[i].radius_nm));
    }
    uint64_t total, free_bytes;
    map_store_usage(&total, &free_bytes);
    cJSON_AddBoolToObject(mj, "card", map_store_card_ok());
    cJSON_AddNumberToObject(mj, "storage_free", (double)free_bytes);
    cJSON_AddNumberToObject(mj, "storage_total", (double)total);

    // Reuse the single sdr snapshot already fetched above for consistency
    const sdr_status_t *rp = &sdr;
    cJSON *rj = cJSON_AddObjectToObject(o, "sdr");
    cJSON_AddStringToObject(rj, "state", sdr_state_str(rp->state));
    cJSON_AddStringToObject(rj, "tuner", rp->tuner);
    cJSON_AddNumberToObject(rj, "center_hz", rp->center_hz);
    cJSON_AddNumberToObject(rj, "rate", rp->rate);
    cJSON *cj = cJSON_AddObjectToObject(rj, "capture");
    cJSON_AddNumberToObject(cj, "seconds", rp->cap_seconds);
    cJSON_AddNumberToObject(cj, "bytes", (double)rp->cap_bytes);
    cJSON_AddNumberToObject(cj, "total", (double)rp->cap_total);
    cJSON_AddNumberToObject(cj, "dropped", (double)rp->cap_dropped);
    cJSON_AddNumberToObject(cj, "file_bytes", (double)rp->cap_file_bytes);
    cJSON_AddStringToObject(cj, "error", rp->cap_error);
    cJSON_AddNumberToObject(cj, "log_lines", rp->cap_log_lines);
    cJSON_AddNumberToObject(rj, "cpu_pct", rp->cpu_pct);
    cJSON_AddNumberToObject(rj, "dropped_bytes", (double)rp->dropped_bytes);
    cJSON_AddNumberToObject(rj, "bad_crc", rp->demod.bad_crc);
    cJSON_AddNumberToObject(rj, "noise_dbfs", (rp->demod.noise_dbfs[0] + rp->demod.noise_dbfs[1]) / 2);
    cJSON_AddNumberToObject(rj, "ppm", rp->demod.ppm);
    cJSON *gj = cJSON_AddObjectToObject(rj, "gain");
    cJSON_AddNumberToObject(gj, "now", rp->gain);
    cJSON_AddBoolToObject(gj, "best", rp->gain_best);
    cJSON_AddNumberToObject(gj, "steps_down", rp->gain_steps_down);
    cJSON_AddNumberToObject(gj, "sweep_step", rp->sweep_step);
    cJSON_AddNumberToObject(gj, "sweep_steps", rp->sweep_steps);

    // Packets per source and channel, and which source each vessel came from.
    rx_stats_t rx;
    rx_stats_get(&rx);
    cJSON *xj = cJSON_AddObjectToObject(o, "receivers");
    static const char *const src_names[RX_NSRC] = {"network", "sdr"};
    for (int i = 0; i < RX_NSRC; i++) {
        cJSON *sj2 = cJSON_AddObjectToObject(xj, src_names[i]);
        cJSON_AddNumberToObject(sj2, "a", rx.total[i][0]);
        cJSON_AddNumberToObject(sj2, "b", rx.total[i][1]);
        cJSON_AddNumberToObject(sj2, "a_min", rx.last_min[i][0]);
        cJSON_AddNumberToObject(sj2, "b_min", rx.last_min[i][1]);
    }
    int net_only, sdr_only, both;
    vessel_db_source_counts(&net_only, &sdr_only, &both);
    cJSON *vj = cJSON_AddObjectToObject(xj, "vessels");
    cJSON_AddNumberToObject(vj, "network_only", net_only);
    cJSON_AddNumberToObject(vj, "sdr_only", sdr_only);
    cJSON_AddNumberToObject(vj, "both", both);

    add_weather(o);

    cJSON *rtj = cJSON_AddArrayToObject(o, "retransmit");
    for (int i = 0; i < FWD_DEST_MAX; i++) {
        fwd_status_t fs;
        ais_fwd_get_status(i, &fs);
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "state", ais_fwd_state_str(fs.state));
        cJSON_AddNumberToObject(d, "sent", fs.sent);
        cJSON_AddNumberToObject(d, "sent_per_min", fs.sent_last_min);
        cJSON_AddNumberToObject(d, "dropped", fs.dropped);
        cJSON_AddNumberToObject(d, "connected_s", fs.connected_us ? (now_us - fs.connected_us) / 1000000 : -1);
        cJSON_AddStringToObject(d, "error", fs.error);
        cJSON_AddItemToArray(rtj, d);
    }

    fw_info_t fw;
    fw_update_info(&fw);
    cJSON *fj = cJSON_AddObjectToObject(o, "firmware");
    cJSON_AddStringToObject(fj, "version", fw.version);
    cJSON_AddStringToObject(fj, "built", fw.build_date);
    cJSON_AddStringToObject(fj, "slot", fw.running);
    cJSON_AddBoolToObject(fj, "on_trial", fw.pending_verify);
    cJSON_AddBoolToObject(fj, "rolled_back", fw.rolled_back);
    cJSON_AddBoolToObject(fj, "can_update", fw.can_update);

    cJSON *sj = cJSON_AddObjectToObject(o, "system");
    cJSON_AddNumberToObject(sj, "uptime_s", now_us / 1000000);
    cJSON_AddNumberToObject(sj, "time", clock_is_set() ? (double)time(NULL) : 0);
    cJSON_AddNumberToObject(sj, "heap_internal", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(sj, "heap_psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return send_json(req, o);
}

static esp_err_t vessels_get(httpd_req_t *req)
{
    vessel_t *list = heap_caps_malloc(VESSEL_MAX * sizeof(vessel_t), MALLOC_CAP_SPIRAM);
    if (!list) return send_error(req, "500 Internal Server Error", "out of memory");
    int n = vessel_db_snapshot(list, VESSEL_MAX);
    int64_t now = esp_timer_get_time();
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        vessel_t *v = &list[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "mmsi", v->mmsi);
        cJSON_AddStringToObject(o, "name", v->name);
        cJSON_AddStringToObject(o, "class", ais_class_str(v->cls));
        if (v->fields & AIS_F_POS) {
            cJSON_AddNumberToObject(o, "lat", v->lat);
            cJSON_AddNumberToObject(o, "lon", v->lon);
        }
        if (v->fields & AIS_F_SOG) cJSON_AddNumberToObject(o, "sog", v->sog_kn);
        if (v->fields & AIS_F_COG) cJSON_AddNumberToObject(o, "cog", v->cog_deg);
        if (v->fields & AIS_F_HEADING) cJSON_AddNumberToObject(o, "heading", v->heading);
        if (v->cls == AIS_CLASS_ATON) {
            cJSON_AddStringToObject(o, "type", ais_aton_type_str(v->aton_type));
            cJSON_AddBoolToObject(o, "virtual", v->aton_flags & AIS_ATON_VIRTUAL);
            cJSON_AddBoolToObject(o, "off_position", v->aton_flags & AIS_ATON_OFF_POS);
        } else {
            cJSON_AddStringToObject(o, "type", v->cls == AIS_CLASS_SAR ? "SAR aircraft"
                                               : vessel_is_aircraft(v) ? "Aircraft" : ais_ship_type_str(v->ship_type));
        }
        if (v->fields & AIS_F_ALT) cJSON_AddNumberToObject(o, "alt_m", v->alt_m);
        cJSON_AddNumberToObject(o, "age_s", (now - v->last_heard_us) / 1000000);
        cJSON_AddNumberToObject(o, "msgs_network", v->msgs[RX_NET]);
        cJSON_AddNumberToObject(o, "msgs_sdr", v->msgs[RX_SDR]);
        cJSON_AddItemToArray(arr, o);
    }
    free(list);
    return send_json(req, arr);
}

#define UPLOAD_CHUNK (16 * 1024)
// Files are sent in pieces this big, read into internal DMA-capable RAM (the
// card and flash read straight into it). Small, so it's there even when
// internal RAM is fragmented; Wi-Fi, not this, sets the speed.
#define DOWNLOAD_CHUNK (4 * 1024)

// A map_set.zip or flags.zip, unpacked onto the card as it arrives.
static esp_err_t zip_post(httpd_req_t *req, map_upload_kind_t kind)
{
    const char *zip = kind == MAP_UPLOAD_FLAGS ? "flags" : "map";
    if (!map_store_card_ok()) {
        return send_error(req, "400 Bad Request", "no microSD card in the display (insert one and restart it)");
    }
    uint64_t total, free_bytes;
    map_store_usage(&total, &free_bytes);
    if (req->content_len == 0) {
        return send_error(req, "400 Bad Request", kind == MAP_UPLOAD_FLAGS ? "upload flags.zip" : "upload map_set.zip");
    }
    if ((uint64_t)req->content_len + (1ULL << 20) > free_bytes) {
        return send_error(req, "400 Bad Request", "not enough free space on the microSD card");
    }
    char msg[200] = "";
    map_upload_t *u = map_upload_begin(kind, msg, sizeof(msg));
    if (!u) return send_error(req, "500 Internal Server Error", msg);

    char *buf = malloc(UPLOAD_CHUNK);
    if (!buf) {
        map_upload_abort(u);
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    size_t remaining = req->content_len;
    esp_err_t err = ESP_OK;
    int timeouts = 0;
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, MIN(remaining, (size_t)UPLOAD_CHUNK));
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) { err = ESP_FAIL; break; }
            continue;
        }
        if (n <= 0) {
            err = ESP_FAIL;
            break;
        }
        timeouts = 0;
        remaining -= (size_t)n;
        if (map_upload_feed(u, (uint8_t *)buf, n) != ESP_OK) {
            // Keep draining briefly so the browser sees our error rather than a reset.
            int drain_to = 0;
            while (remaining > 0) {
                n = httpd_req_recv(req, buf, MIN(remaining, (size_t)UPLOAD_CHUNK));
                if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                    if (++drain_to >= 2) break;
                    continue;
                }
                if (n <= 0) break;
                drain_to = 0;
                remaining -= (size_t)n;
            }
            break;
        }
    }
    free(buf);
    if (err != ESP_OK) {
        map_upload_abort(u);
        return ESP_FAIL; // connection is gone
    }

    if (map_upload_finish(u, msg, sizeof(msg)) != ESP_OK) {
        ESP_LOGW(TAG, "%s upload rejected: %s", zip, msg);
        return send_error(req, "400 Bad Request", msg);
    }
    return config_get(req);
}

static esp_err_t map_post(httpd_req_t *req)
{
    if (s_upload_lock && xSemaphoreTake(s_upload_lock, 0) != pdTRUE) {
        return send_error(req, "409 Conflict", "another upload is already in progress");
    }
    esp_err_t err = zip_post(req, MAP_UPLOAD_CHART);
    if (s_upload_lock) xSemaphoreGive(s_upload_lock);
    return err;
}

static esp_err_t flags_post(httpd_req_t *req)
{
    if (s_upload_lock && xSemaphoreTake(s_upload_lock, 0) != pdTRUE) {
        return send_error(req, "409 Conflict", "another upload is already in progress");
    }
    esp_err_t err = zip_post(req, MAP_UPLOAD_FLAGS);
    if (s_upload_lock) xSemaphoreGive(s_upload_lock);
    return err;
}

// Display firmware update: the body is firmware/build/ais_display.bin.
static esp_err_t firmware_post_impl(httpd_req_t *req)
{
    char msg[128] = "";
    if (req->content_len <= 0) return send_error(req, "400 Bad Request", "upload firmware/build/ais_display.bin");
    fw_update_t *u = fw_update_begin(req->content_len, msg, sizeof(msg));
    if (!u) return send_error(req, "400 Bad Request", msg);
    char *buf = malloc(4096);
    if (!buf) {
        fw_update_finish(u, msg, sizeof(msg));
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    size_t remaining = req->content_len;
    bool ok = true;
    int timeouts = 0;
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, MIN(remaining, (size_t)4096));
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) break;
            continue;
        }
        if (n <= 0) break;
        timeouts = 0;
        remaining -= (size_t)n;
        if (ok && !fw_update_feed(u, (uint8_t *)buf, n)) ok = false;  // keep draining so the browser sees the error
    }
    free(buf);
    if (remaining > 0) {
        fw_update_finish(u, msg, sizeof(msg));  // abandons the half-written slot
        return ESP_FAIL;                         // connection lost
    }
    if (!fw_update_finish(u, msg, sizeof(msg))) return send_error(req, "400 Bad Request", msg);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t firmware_post(httpd_req_t *req)
{
    if (s_upload_lock && xSemaphoreTake(s_upload_lock, 0) != pdTRUE) {
        return send_error(req, "409 Conflict", "another upload is already in progress");
    }
    esp_err_t err = firmware_post_impl(req);
    if (s_upload_lock) xSemaphoreGive(s_upload_lock);
    return err;
}

// Wi-Fi co-processor firmware update: the body is an ESP32-C6 .bin image.
static esp_err_t coprocessor_post_impl(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 4 * 1024 * 1024) {
        return send_error(req, "400 Bad Request", "upload the ESP32-C6 firmware .bin (up to 4 MB)");
    }
    cp_update_t *u = cp_update_begin(req->content_len);
    char *buf = malloc(4096);
    if (!u || !buf) {
        free(buf);
        free(u);
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    size_t remaining = req->content_len;
    bool ok = true;
    int timeouts = 0;
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, MIN(remaining, (size_t)4096));
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) { ok = false; break; }
            continue;
        }
        if (n <= 0) {
            ok = false;
            break;
        }
        timeouts = 0;
        remaining -= (size_t)n;
        if (ok && !cp_update_feed(u, (uint8_t *)buf, n)) ok = false; // keep draining so the browser sees the error
    }
    free(buf);
    char msg[128] = "";
    if (remaining > 0) {
        cp_update_finish(u, msg, sizeof(msg));
        return ESP_FAIL; // connection lost
    }
    if (!cp_update_finish(u, msg, sizeof(msg))) return send_error(req, "400 Bad Request", msg);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"message\":\"Wi-Fi chip updated; the display is restarting\"}");
}

static esp_err_t coprocessor_post(httpd_req_t *req)
{
    if (s_upload_lock && xSemaphoreTake(s_upload_lock, 0) != pdTRUE) {
        return send_error(req, "409 Conflict", "another upload is already in progress");
    }
    esp_err_t err = coprocessor_post_impl(req);
    if (s_upload_lock) xSemaphoreGive(s_upload_lock);
    return err;
}

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));  // let the HTTP response go out
    vessel_db_save();
    esp_restart();
}

static esp_err_t restart_post(httpd_req_t *req)
{
    ESP_LOGI(TAG, "restart requested from the web page");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    if (xTaskCreate(restart_task, "web_restart", 4096, NULL, 5, NULL) != pdPASS) {
        vessel_db_save();
        esp_restart();
    }
    return ESP_OK;
}

static esp_err_t vessels_forget_post(httpd_req_t *req)
{
    vessel_db_forget_all();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t sdr_capture_post(httpd_req_t *req)
{
    cJSON *root = read_json(req);
    cJSON *v = cJSON_GetObjectItem(root, "seconds");
    int seconds = cJSON_IsNumber(v) ? v->valueint : 0;
    cJSON_Delete(root);
    char err[96];
    if (!sdr_capture_start(seconds, err, sizeof(err))) return send_error(req, "400 Bad Request", err);
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_sendstr(req, "{}");
}

// Download the last I/Q capture (raw unsigned 8-bit I/Q, as rtl_sdr writes).
static esp_err_t sdr_capture_get(httpd_req_t *req)
{
    sdr_status_t r;
    sdr_get_status(&r);
    if (r.state == SDR_CAPTURING) return send_error(req, "409 Conflict", "a capture is still being recorded");
    FILE *f = fopen(SDR_CAPTURE_PATH, "rb");
    if (!f) return send_error(req, "404 Not Found", "no capture recorded yet");

    char disp[96];
    snprintf(disp, sizeof(disp), "attachment; filename=\"ais_%lu_%lusps.cu8\"", (unsigned long)r.center_hz,
             (unsigned long)r.rate);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    char *buf = heap_caps_malloc(DOWNLOAD_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!buf) {
        fclose(f);
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    esp_err_t err = ESP_OK;
    size_t n;
    while ((n = fread(buf, 1, DOWNLOAD_CHUNK, f)) > 0) {
        if ((err = httpd_resp_send_chunk(req, buf, n)) != ESP_OK) break;
    }
    fclose(f);
    free(buf);
    if (err != ESP_OK) return err; // browser went away
    return httpd_resp_send_chunk(req, NULL, 0);
}

// Download the sentences logged during the last capture.
static esp_err_t sdr_capture_nmea_get(httpd_req_t *req)
{
    sdr_status_t r;
    sdr_get_status(&r);
    if (r.state == SDR_CAPTURING) return send_error(req, "409 Conflict", "a capture is still being recorded");
    FILE *f = fopen(SDR_CAPTURE_NMEA_PATH, "r");
    if (!f) return send_error(req, "404 Not Found", "no NMEA log recorded yet");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"ais_capture.nmea\"");
    char *buf = malloc(4096);
    esp_err_t err = buf ? ESP_OK : ESP_ERR_NO_MEM;
    size_t n;
    while (buf && (n = fread(buf, 1, 4096, f)) > 0) {
        if ((err = httpd_resp_send_chunk(req, buf, n)) != ESP_OK) break;
    }
    fclose(f);
    free(buf);
    if (err != ESP_OK) return err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

// The last crash's core dump, raw from flash: decode it with
// esp-coredump info_corefile -t raw -c coredump.bin build/ais_display.elf
static esp_err_t coredump_get(httpd_req_t *req)
{
    size_t addr, size;
    const esp_partition_t *p =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    if (!p || esp_core_dump_image_get(&addr, &size) != ESP_OK) return send_error(req, "404 Not Found", "no core dump saved");
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"coredump.bin\"");
    char *buf = heap_caps_malloc(DOWNLOAD_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!buf) return send_error(req, "500 Internal Server Error", "out of memory");
    esp_err_t err = ESP_OK;
    for (size_t off = 0; off < size && err == ESP_OK; off += DOWNLOAD_CHUNK) {
        size_t n = MIN(DOWNLOAD_CHUNK, size - off);
        err = esp_partition_read(p, addr - p->address + off, buf, n);
        if (err == ESP_OK) err = httpd_resp_send_chunk(req, buf, n);
    }
    free(buf);
    if (err != ESP_OK) return err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

// Where the memory is: each heap (free, largest free block, the least free
// since start-up) and each task's stack (how much was never used, and whether
// it's in PSRAM). Needs CONFIG_FREERTOS_USE_TRACE_FACILITY.
static esp_err_t memory_get(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    static const struct {
        const char *name;
        uint32_t caps;
    } heaps[] = {
        {"internal", MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT},
        {"internal_dma", MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA},
        {"psram", MALLOC_CAP_SPIRAM},
    };
    cJSON *hj = cJSON_AddArrayToObject(o, "heaps");
    for (size_t i = 0; i < sizeof(heaps) / sizeof(heaps[0]); i++) {
        multi_heap_info_t info;
        heap_caps_get_info(&info, heaps[i].caps);
        cJSON *h = cJSON_CreateObject();
        cJSON_AddStringToObject(h, "name", heaps[i].name);
        cJSON_AddNumberToObject(h, "total", heap_caps_get_total_size(heaps[i].caps));
        cJSON_AddNumberToObject(h, "free", info.total_free_bytes);
        cJSON_AddNumberToObject(h, "largest", info.largest_free_block);
        cJSON_AddNumberToObject(h, "min_free", info.minimum_free_bytes);
        cJSON_AddNumberToObject(h, "blocks", info.allocated_blocks);
        cJSON_AddItemToArray(hj, h);
    }
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    UBaseType_t cap = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *ts = heap_caps_malloc(cap * sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM);
    if (ts) {
        UBaseType_t n = uxTaskGetSystemState(ts, cap, NULL);
        cJSON *tj = cJSON_AddArrayToObject(o, "tasks");
        for (UBaseType_t i = 0; i < n; i++) {
            cJSON *t = cJSON_CreateObject();
            cJSON_AddStringToObject(t, "name", ts[i].pcTaskName);
            cJSON_AddNumberToObject(t, "priority", ts[i].uxCurrentPriority);
            BaseType_t core = xTaskGetCoreID(ts[i].xHandle);
            cJSON_AddNumberToObject(t, "core", core == tskNO_AFFINITY ? -1 : core);
            cJSON_AddNumberToObject(t, "stack_unused", ts[i].usStackHighWaterMark); // bytes, on ESP-IDF
            cJSON_AddBoolToObject(t, "stack_psram", esp_ptr_external_ram(ts[i].pxStackBase));
            cJSON_AddItemToArray(tj, t);
        }
        free(ts);
    }
#endif
    return send_json(req, o);
}

// The logs saved to the microSD card (log_save), newest first.
static esp_err_t logs_get(httpd_req_t *req)
{
    log_file_t *files = heap_caps_malloc(LOG_SAVE_KEEP * 2 * sizeof(log_file_t), MALLOC_CAP_SPIRAM);
    if (!files) return send_error(req, "500 Internal Server Error", "out of memory");
    int n = log_save_list(files, LOG_SAVE_KEEP * 2);
    cJSON *o = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(o, "logs");
    for (int i = 0; i < n; i++) {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "name", files[i].name);
        cJSON_AddNumberToObject(f, "size", files[i].size);
        cJSON_AddNumberToObject(f, "time", (double)files[i].mtime);
        cJSON_AddNumberToObject(f, "dump_size", files[i].dump_size);
        cJSON_AddItemToArray(list, f);
    }
    free(files);
    return send_json(req, o);
}

// One saved log or core dump: /api/logs/file?name=log_....txt
static esp_err_t logs_file_get(httpd_req_t *req)
{
    char q[96], name[48], path[96];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "name", name, sizeof(name)) != ESP_OK || !log_save_valid_name(name)) {
        return send_error(req, "400 Bad Request", "no such log");
    }
    snprintf(path, sizeof(path), LOG_SAVE_DIR "/%s", name);
    FILE *f = fopen(path, "rb");
    if (!f) return send_error(req, "404 Not Found", "no such log");

    char disp[80];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", name);
    bool text = strcmp(name + strlen(name) - 4, ".txt") == 0;
    httpd_resp_set_type(req, text ? "text/plain; charset=utf-8" : "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    char *buf = heap_caps_malloc(DOWNLOAD_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!buf) {
        fclose(f);
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    esp_err_t err = ESP_OK;
    size_t n;
    while ((n = fread(buf, 1, DOWNLOAD_CHUNK, f)) > 0) {
        if ((err = httpd_resp_send_chunk(req, buf, n)) != ESP_OK) break;
    }
    fclose(f);
    free(buf);
    if (err != ESP_OK) return err; // browser went away
    return httpd_resp_send_chunk(req, NULL, 0);
}

// The recent log, as plain text.
static esp_err_t log_get(httpd_req_t *req)
{
    size_t len;
    char *buf = log_buf_copy(&len);
    if (!buf) return send_error(req, "500 Internal Server Error", "out of memory");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, buf, len);
    free(buf);
    return err;
}

// True if the request came in by the access point (to its address).
static bool via_ap(httpd_req_t *req, const wifi_mgr_status_t *w)
{
    struct sockaddr_storage local;
    socklen_t len = sizeof(local);
    if (!w->ap_active || getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&local, &len) != 0) return false;
    uint32_t addr;
    if (local.ss_family == AF_INET) addr = ((struct sockaddr_in *)&local)->sin_addr.s_addr;
    else if (local.ss_family == AF_INET6) memcpy(&addr, &((struct sockaddr_in6 *)&local)->sin6_addr.s6_addr[12], 4); // IPv4-mapped
    else return false;
    return addr == inet_addr(w->ap_ip);
}

// By the access point, send every unknown URL to the config page (captive
// portal). Not by the station: the AP's address can't be reached from there.
static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t code)
{
    wifi_mgr_status_t w;
    wifi_mgr_get_status(&w);
    if (via_ap(req, &w) && strncmp(req->uri, "/api/", 5) != 0) {
        char loc[40];
        snprintf(loc, sizeof(loc), "http://%s/", w.ap_ip);
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", loc);
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
    return ESP_FAIL;
}

// The whole page is behind HTTP Basic sign-in with the access point's password
// (shown on the display's Network screen); any user name. It's plain HTTP, so
// this keeps out casual visitors on a shared network, not eavesdroppers.
static bool authorized(httpd_req_t *req)
{
    char hdr[160];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK ||
        strncasecmp(hdr, "Basic ", 6) != 0) {
        return false;
    }
    unsigned char dec[120];
    size_t n = 0;
    if (mbedtls_base64_decode(dec, sizeof(dec) - 1, &n, (const unsigned char *)hdr + 6, strlen(hdr + 6)) != 0) {
        return false;
    }
    dec[n] = '\0';
    const char *pass = memchr(dec, ':', n);
    if (!pass) return false;
    pass++;

    wifi_mgr_status_t w;
    wifi_mgr_get_status(&w);
    size_t len = strlen(w.ap_pass), got = n - (pass - (const char *)dec);
    unsigned char diff = len != got || len == 0;
    for (size_t i = 0; i < got && i < len; i++) diff |= pass[i] ^ w.ap_pass[i]; // constant time
    return !diff;
}

static uint32_t s_auth_fails;
static int64_t s_auth_lock_until_us;

// Every handler runs through this; user_ctx is its entry in uris[].
static esp_err_t guarded(httpd_req_t *req)
{
    int64_t now = esp_timer_get_time();
    if (s_auth_lock_until_us > now) {
        add_cors_headers(req);
        httpd_resp_set_status(req, "429 Too Many Requests");
        httpd_resp_set_hdr(req, "Retry-After", "5");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "Too many failed sign-in attempts. Wait a few seconds and retry.");
    }
    if (!authorized(req)) {
        if (++s_auth_fails >= 5) {
            uint32_t shift = s_auth_fails - 5;
            if (shift > 4) shift = 4;
            int64_t backoff_s = 1LL << shift; // 1s, 2s, 4s, 8s, 16s cap
            s_auth_lock_until_us = now + backoff_s * 1000000LL;
        }
        add_cors_headers(req);
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"AIS display\", charset=\"UTF-8\"");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "Sign in with the access point's password (on the display's Network screen).");
    }
    s_auth_fails = 0;
    s_auth_lock_until_us = 0;
    return ((const httpd_uri_t *)req->user_ctx)->handler(req);
}

static bool valid_host_end(const char *end)
{
    if (*end == '\0') return true;
    if (*end != ':') return false;
    const char *p = end + 1;
    if (!*p) return false;
    unsigned long port = 0;
    for (int i = 0; p[i]; i++) {
        if (i >= 5 || !isdigit((unsigned char)p[i])) return false;
        port = port * 10 + (unsigned long)(p[i] - '0');
    }
    return port >= 1 && port <= 65535;
}

static bool host_matches_exact(const char *host, const char *name)
{
    size_t n = strlen(name);
    return strncasecmp(host, name, n) == 0 && valid_host_end(host + n);
}

static bool host_is_private_ipv4(const char *host)
{
    unsigned int oct[4] = {0, 0, 0, 0};
    const char *p = host;
    for (int i = 0; i < 4; i++) {
        if (!isdigit((unsigned char)*p)) return false;
        const char *start = p;
        int digits = 0;
        unsigned int val = 0;
        while (isdigit((unsigned char)*p)) {
            if (++digits > 3) return false;
            val = val * 10 + (unsigned int)(*p - '0');
            p++;
        }
        if ((digits > 1 && start[0] == '0') || val > 255) return false;
        oct[i] = val;
        if (i < 3) {
            if (*p != '.') return false;
            p++;
        }
    }
    if (!valid_host_end(p)) return false;
    if (oct[0] == 127 && oct[1] == 0 && oct[2] == 0 && oct[3] == 1) return true;
    if (oct[0] == 10) return true;
    if (oct[0] == 172 && oct[1] >= 16 && oct[1] <= 31) return true;
    if (oct[0] == 192 && oct[1] == 168) return true;
    return false;
}

static bool cors_origin_allowed(const char *origin)
{
    if (!origin || !origin[0]) return false;
    if (strcmp(origin, "https://boatrace.cwmoriarty.com") == 0) return true;
    const char *host = NULL;
    if (strncmp(origin, "https://", 8) == 0) host = origin + 8;
    else if (strncmp(origin, "http://", 7) == 0) host = origin + 7;
    else return false;
    return host_matches_exact(host, "sailsight.local") ||
           host_matches_exact(host, "ais-display.local") ||
           host_matches_exact(host, "localhost") ||
           host_is_private_ipv4(host);
}

static void add_cors_headers(httpd_req_t *req)
{
    // Thread-local buffer keeps the Origin pointer valid until httpd_resp_send() finishes.
    static _Thread_local char s_origin_buf[96];
    if (httpd_req_get_hdr_value_str(req, "Origin", s_origin_buf, sizeof(s_origin_buf)) != ESP_OK) {
        return;
    }
    if (!cors_origin_allowed(s_origin_buf)) return;
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", s_origin_buf);
    httpd_resp_set_hdr(req, "Vary", "Origin");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type, Authorization");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
}

static esp_err_t ca_crt_get(httpd_req_t *req)
{
    const char *pem = tls_cert_get_ca_pem();
    if (!pem || !pem[0]) return send_error(req, "503 Service Unavailable", "TLS certificate not initialized");
    add_cors_headers(req);
    httpd_resp_set_type(req, "application/x-x509-ca-cert");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"sailsight-ca.crt\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, pem, strlen(pem));
}

static esp_err_t mobileconfig_get(httpd_req_t *req)
{
    char *xml = heap_caps_malloc(3072, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!xml) xml = malloc(3072);
    if (!xml) return send_error(req, "500 Internal Server Error", "out of memory");

    wifi_mgr_status_t w;
    wifi_mgr_get_status(&w);
    size_t len = tls_cert_build_mobileconfig(xml, 3072, w.ap_ssid);
    if (len == 0) {
        free(xml);
        return send_error(req, "503 Service Unavailable", "TLS certificate not initialized");
    }
    add_cors_headers(req);
    httpd_resp_set_type(req, "application/x-apple-aspen-config; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"sailsight.mobileconfig\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, xml, len);
    free(xml);
    return err;
}

static esp_err_t pair_info_get(httpd_req_t *req)
{
    wifi_mgr_status_t w;
    wifi_mgr_get_status(&w);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddStringToObject(o, "hostname", "sailsight.local");
    cJSON_AddStringToObject(o, "pwa_url", "https://boatrace.cwmoriarty.com");
    cJSON_AddStringToObject(o, "ap_ssid", w.ap_ssid);
    cJSON_AddStringToObject(o, "sta_ip", w.sta_ip);
    cJSON_AddStringToObject(o, "ap_ip", w.ap_ip);
    return send_json(req, o);
}

static esp_err_t cors_options(httpd_req_t *req)
{
    add_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t race_get(httpd_req_t *req)
{
    char *s = race_mgr_dup_json_cached();
    if (!s) return httpd_resp_send_500(req);
    add_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, s);
    free(s);
    return err;
}

static esp_err_t ping_line_post(httpd_req_t *req)
{
    cJSON *root = (req->content_len > 0) ? read_json(req) : cJSON_CreateObject();
    if (!root) return send_error(req, "400 Bad Request", "invalid JSON body");
    const cJSON *jend = cJSON_GetObjectItem(root, "end");
    const cJSON *jlat = cJSON_GetObjectItem(root, "lat");
    const cJSON *jlon = cJSON_GetObjectItem(root, "lon");
    const char *end = cJSON_IsString(jend) ? jend->valuestring : "pin";
    bool has_coords = cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon);
    double lat = has_coords ? jlat->valuedouble : 0.0;
    double lon = has_coords ? jlon->valuedouble : 0.0;
    if (has_coords && (!isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "invalid lat/lon coordinates");
    }
    bool ok = race_mgr_ping_line(end, lat, lon, !has_coords);
    cJSON_Delete(root);
    if (!ok) {
        return send_error(req, "400 Bad Request", "no valid coordinates or own-ship fix to ping line");
    }
    return race_get(req);
}

static esp_err_t countdown_post(httpd_req_t *req)
{
    cJSON *root = (req->content_len > 0) ? read_json(req) : cJSON_CreateObject();
    if (!root) return send_error(req, "400 Bad Request", "invalid JSON body");
    const cJSON *jact = cJSON_GetObjectItem(root, "action");
    const cJSON *jsec = cJSON_GetObjectItem(root, "seconds");
    const char *action = cJSON_IsString(jact) ? jact->valuestring : "sync";
    if (strcmp(action, "reset") == 0) {
        int sec = cJSON_IsNumber(jsec) ? jsec->valueint : 300;
        if (sec < 0) sec = 0;
        if (sec > 3600) sec = 3600;
        race_mgr_start_countdown(sec);
    } else if (strcmp(action, "sync") == 0) {
        race_mgr_sync_countdown(1);
    } else if (strcmp(action, "toggle") == 0) {
        race_mgr_toggle_countdown();
    } else {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "unknown countdown action");
    }
    cJSON_Delete(root);
    return race_get(req);
}

static esp_err_t gps_post(httpd_req_t *req)
{
    cJSON *root = read_json(req);
    if (!root) return send_error(req, "400 Bad Request", "invalid JSON body");
    const cJSON *jlat = cJSON_GetObjectItem(root, "lat");
    const cJSON *jlon = cJSON_GetObjectItem(root, "lon");
    const cJSON *jsog = cJSON_GetObjectItem(root, "sog");
    const cJSON *jcog = cJSON_GetObjectItem(root, "cog");
    const cJSON *jhdg = cJSON_GetObjectItem(root, "heading");
    if (!cJSON_IsNumber(jlat) || !cJSON_IsNumber(jlon)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "missing lat/lon coordinates");
    }
    double lat = jlat->valuedouble;
    double lon = jlon->valuedouble;
    bool has_sog = cJSON_IsNumber(jsog);
    bool has_cog = cJSON_IsNumber(jcog);
    double sog = has_sog ? jsog->valuedouble : 0.0;
    double cog = has_cog ? jcog->valuedouble : 0.0;
    int hdg = cJSON_IsNumber(jhdg) ? jhdg->valueint : 511;
    cJSON_Delete(root);
    if (!isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0 ||
        !isfinite(sog) || !isfinite(cog)) {
        return send_error(req, "400 Bad Request", "invalid GPS telemetry");
    }
    if (sog < 0.0) sog = 0.0;
    if (sog > 102.2) sog = 102.2;
    cog = fmod(cog, 360.0);
    if (cog < 0.0) cog += 360.0;
    race_mgr_update_own_gps(lat, lon, (float)sog, has_sog, (float)cog, has_cog, hdg);
    return race_get(req);
}

static esp_err_t course_post(httpd_req_t *req)
{
    cJSON *root = read_json_large(req, 16384);
    if (!root) return send_error(req, "400 Bad Request", "invalid JSON body");

    const cJSON *jwps = cJSON_GetObjectItem(root, "waypoints");
    const cJSON *jact = cJSON_GetObjectItem(root, "active_mark_idx");
    const cJSON *jstep = cJSON_GetObjectItem(root, "step");
    const cJSON *jleg = cJSON_GetObjectItem(root, "leg");

    if (cJSON_IsArray(jwps)) {
        race_mark_t marks[RACE_MAX_MARKS];
        memset(marks, 0, sizeof(marks));
        int count = 0;
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, jwps) {
            if (count >= RACE_MAX_MARKS) break;
            const cJSON *mlat = cJSON_GetObjectItem(item, "lat");
            const cJSON *mlon = cJSON_GetObjectItem(item, "lon");
            const cJSON *mname = cJSON_GetObjectItem(item, "name");
            if (!cJSON_IsNumber(mlat) || !cJSON_IsNumber(mlon)) continue;
            double lat = mlat->valuedouble, lon = mlon->valuedouble;
            if (!isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) continue;
            marks[count].lat = lat;
            marks[count].lon = lon;
            if (cJSON_IsString(mname) && mname->valuestring) {
                strlcpy(marks[count].name, mname->valuestring, sizeof(marks[count].name));
            } else {
                snprintf(marks[count].name, sizeof(marks[count].name), "Mark %d", count + 1);
            }
            count++;
        }
        int active_idx = cJSON_IsNumber(jact) ? jact->valueint : 0;
        cJSON_Delete(root);
        if (count <= 0 || !race_mgr_set_waypoints(marks, count, active_idx)) {
            return send_error(req, "400 Bad Request", "course needs at least one valid waypoint");
        }
        return race_get(req);
    }

    if (cJSON_IsNumber(jstep)) {
        int delta = jstep->valueint;
        cJSON_Delete(root);
        race_mgr_step_mark(delta);
        return race_get(req);
    }

    if (cJSON_IsString(jleg) && jleg->valuestring) {
        bool want_leeward = (strcmp(jleg->valuestring, "leeward") == 0);
        cJSON_Delete(root);
        race_session_t *snap = heap_caps_malloc(sizeof(race_session_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!snap) snap = malloc(sizeof(race_session_t));
        if (snap) {
            if (race_mgr_get_snapshot(snap) && snap->course.mark_count >= 2) {
                int idx = want_leeward ? (snap->course.mark_count - 1) : 0;
                race_mgr_set_waypoints(snap->course.marks, snap->course.mark_count, idx);
            }
            free(snap);
        }
        return race_get(req);
    }

    cJSON_Delete(root);
    return send_error(req, "400 Bad Request", "provide waypoints, step, or leg");
}

static esp_err_t polars_post(httpd_req_t *req)
{
    cJSON *root = read_json_large(req, 32768);
    if (!root) return send_error(req, "400 Bad Request", "invalid JSON body");

    const cJSON *jpreset = cJSON_GetObjectItem(root, "preset");
    if (cJSON_IsString(jpreset) && jpreset->valuestring &&
        (strcmp(jpreset->valuestring, "reset") == 0 || strcmp(jpreset->valuestring, "sabre36") == 0)) {
        cJSON_Delete(root);
        race_mgr_reset_polar();
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", true);
        cJSON_AddStringToObject(o, "boat_class", "Sabre 36-2");
        return send_json(req, o);
    }

    const cJSON *jcsv = cJSON_GetObjectItem(root, "csv");
    const cJSON *jcls = cJSON_GetObjectItem(root, "boat_class");
    if (!cJSON_IsString(jcsv) || !jcsv->valuestring || !jcsv->valuestring[0]) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "missing polar csv text");
    }
    char cls_buf[32];
    strlcpy(cls_buf, (cJSON_IsString(jcls) && jcls->valuestring && jcls->valuestring[0]) ? jcls->valuestring : "Custom Polar", sizeof(cls_buf));
    bool ok = race_mgr_set_polar_csv(jcsv->valuestring, cls_buf);
    cJSON_Delete(root);
    if (!ok) return send_error(req, "400 Bad Request", "invalid ORC or CSV polar table");

    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddStringToObject(o, "boat_class", cls_buf);
    return send_json(req, o);
}

static esp_err_t scratch_sheet_post(httpd_req_t *req)
{
    cJSON *root = read_json_large(req, 32768);
    if (!root) return send_error(req, "400 Bad Request", "invalid JSON body");

    const cJSON *jcsv = cJSON_GetObjectItem(root, "csv");
    const cJSON *jrep = cJSON_GetObjectItem(root, "replace");
    if (!cJSON_IsString(jcsv) || !jcsv->valuestring || !jcsv->valuestring[0]) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "missing scratch-sheet csv text");
    }
    bool replace = cJSON_IsTrue(jrep);
    int imported = race_mgr_import_scratch(jcsv->valuestring, replace);
    cJSON_Delete(root);
    if (imported <= 0) {
        return send_error(req, "400 Bad Request", "no valid boat and PHRF rows found in CSV");
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddNumberToObject(o, "imported", imported);
    return send_json(req, o);
}

static esp_err_t debrief_get(httpd_req_t *req)
{
    cJSON *o = race_mgr_debrief_to_json();
    if (!o) return httpd_resp_send_500(req);
    return send_json(req, o);
}

static esp_err_t debrief_post(httpd_req_t *req)
{
    cJSON *root = (req->content_len > 0) ? read_json(req) : cJSON_CreateObject();
    if (!root) return send_error(req, "400 Bad Request", "invalid JSON body");
    const cJSON *jact = cJSON_GetObjectItem(root, "action");
    if (cJSON_IsString(jact) && jact->valuestring && strcmp(jact->valuestring, "reset") == 0) {
        race_mgr_reset_track();
    }
    cJSON_Delete(root);
    return debrief_get(req);
}

static void xml_escape_copy(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 7 < cap; i++) {
        char c = src[i];
        const char *rep = NULL;
        if (c == '&') rep = "&amp;";
        else if (c == '<') rep = "&lt;";
        else if (c == '>') rep = "&gt;";
        else if (c == '"') rep = "&quot;";
        if (rep) {
            size_t rl = strlen(rep);
            memcpy(dst + j, rep, rl);
            j += rl;
        } else if ((unsigned char)c >= 0x20) {
            dst[j++] = c;
        }
    }
    dst[j] = '\0';
}

static esp_err_t export_gpx_get(httpd_req_t *req)
{
    race_track_pt_t *pts = heap_caps_malloc(RACE_TRACK_MAX * sizeof(race_track_pt_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    race_session_t *snap = heap_caps_malloc(sizeof(race_session_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *chunk = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pts || !snap || !chunk) {
        free(pts);
        free(snap);
        free(chunk);
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    add_cors_headers(req);

    int npts = race_mgr_copy_track(pts, RACE_TRACK_MAX);
    race_mgr_get_snapshot(snap);
    const race_boat_t *own = race_get_own_boat(snap);
    char own_esc[64];
    xml_escape_copy(own_esc, sizeof(own_esc), (own && own->name[0]) ? own->name : "SailSight");

    httpd_resp_set_type(req, "application/gpx+xml; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"sailsight-track.gpx\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    int len = snprintf(chunk, 2048,
                       "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                       "<gpx version=\"1.1\" creator=\"SailSight ESP32\" xmlns=\"http://www.topografix.com/GPX/1/1\">\n"
                       "  <metadata><name>%s Race Track</name></metadata>\n",
                       own_esc);
    if (snap->course.has_start_line) {
        len += snprintf(chunk + len, 2048 - len,
                        "  <wpt lat=\"%.6f\" lon=\"%.6f\"><name>Start Pin</name></wpt>\n"
                        "  <wpt lat=\"%.6f\" lon=\"%.6f\"><name>RC Boat</name></wpt>\n",
                        snap->course.start_pin.lat, snap->course.start_pin.lon,
                        snap->course.start_boat.lat, snap->course.start_boat.lon);
    }
    for (int i = 0; i < snap->course.mark_count && len < 1700; i++) {
        char m_esc[64];
        xml_escape_copy(m_esc, sizeof(m_esc), snap->course.marks[i].name[0] ? snap->course.marks[i].name : "Mark");
        len += snprintf(chunk + len, 2048 - len,
                        "  <wpt lat=\"%.6f\" lon=\"%.6f\"><name>M%d %s</name></wpt>\n",
                        snap->course.marks[i].lat, snap->course.marks[i].lon, i + 1, m_esc);
    }
    len += snprintf(chunk + len, 2048 - len, "  <trk><name>%s Track</name><trkseg>\n", own_esc);
    esp_err_t err = httpd_resp_send_chunk(req, chunk, len);

    len = 0;
    for (int i = 0; i < npts && err == ESP_OK; i++) {
        time_t ts = (time_t)pts[i].epoch_s;
        struct tm tm_utc;
        gmtime_r(&ts, &tm_utc);
        char iso[32];
        if (pts[i].epoch_s > 1000000000u) {
            strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
        } else {
            snprintf(iso, sizeof(iso), "1970-01-01T%02u:%02u:%02uZ",
                     (unsigned)((pts[i].epoch_s / 3600u) % 24u),
                     (unsigned)((pts[i].epoch_s / 60u) % 60u),
                     (unsigned)(pts[i].epoch_s % 60u));
        }
        len += snprintf(chunk + len, 2048 - len,
                        "    <trkpt lat=\"%.6f\" lon=\"%.6f\"><time>%s</time><speed>%.2f</speed><course>%u</course></trkpt>\n",
                        (double)pts[i].lat, (double)pts[i].lon, iso,
                        (double)(pts[i].sog_kn * 0.514444f), (unsigned)pts[i].cog_deg);
        if (len > 1750) {
            err = httpd_resp_send_chunk(req, chunk, len);
            len = 0;
        }
    }
    if (err == ESP_OK) {
        len += snprintf(chunk + len, 2048 - len, "  </trkseg></trk>\n</gpx>\n");
        err = httpd_resp_send_chunk(req, chunk, len);
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }

    free(pts);
    free(snap);
    free(chunk);
    return err;
}

static httpd_handle_t s_http_server;
static httpd_handle_t s_https_server;
static SemaphoreHandle_t s_ssl_lock;
static char s_ssl_bound_ip[16];

static bool is_public_uri(const char *uri, httpd_method_t method)
{
    if (method == HTTP_OPTIONS) return true;
    if (method != HTTP_GET || !uri) return false;
    return strcmp(uri, "/ca.crt") == 0 ||
           strcmp(uri, "/sailsight.mobileconfig") == 0 ||
           strcmp(uri, "/api/pair_info") == 0;
}

static const httpd_uri_t k_uris[] = {
    {.uri = "/", .method = HTTP_GET, .handler = index_get},
    {.uri = "/phone", .method = HTTP_GET, .handler = phone_get},
    {.uri = "/phone.html", .method = HTTP_GET, .handler = phone_get},
    {.uri = "/shared.js", .method = HTTP_GET, .handler = shared_js_get},
    {.uri = "/icon.svg", .method = HTTP_GET, .handler = icon_svg_get},
    {.uri = "/ca.crt", .method = HTTP_GET, .handler = ca_crt_get},
    {.uri = "/sailsight.mobileconfig", .method = HTTP_GET, .handler = mobileconfig_get},
    {.uri = "/api/pair_info", .method = HTTP_GET, .handler = pair_info_get},
    {.uri = "/api/pair_info", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/config", .method = HTTP_GET, .handler = config_get},
    {.uri = "/api/config", .method = HTTP_POST, .handler = config_post},
    {.uri = "/api/config", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/wifi", .method = HTTP_POST, .handler = wifi_post},
    {.uri = "/api/weatherlink/stations", .method = HTTP_POST, .handler = weatherlink_stations_post},
    {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
    {.uri = "/api/vessels", .method = HTTP_GET, .handler = vessels_get},
    {.uri = "/api/vessels/forget", .method = HTTP_POST, .handler = vessels_forget_post},
    {.uri = "/api/race", .method = HTTP_GET, .handler = race_get},
    {.uri = "/api/race", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/ping_line", .method = HTTP_POST, .handler = ping_line_post},
    {.uri = "/api/ping_line", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/countdown", .method = HTTP_POST, .handler = countdown_post},
    {.uri = "/api/countdown", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/gps", .method = HTTP_POST, .handler = gps_post},
    {.uri = "/api/gps", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/course", .method = HTTP_POST, .handler = course_post},
    {.uri = "/api/course", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/polars", .method = HTTP_POST, .handler = polars_post},
    {.uri = "/api/polars", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/scratch_sheet", .method = HTTP_POST, .handler = scratch_sheet_post},
    {.uri = "/api/scratch_sheet", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/debrief", .method = HTTP_GET, .handler = debrief_get},
    {.uri = "/api/debrief", .method = HTTP_POST, .handler = debrief_post},
    {.uri = "/api/debrief", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/export.gpx", .method = HTTP_GET, .handler = export_gpx_get},
    {.uri = "/api/export.gpx", .method = HTTP_OPTIONS, .handler = cors_options},
    {.uri = "/api/map", .method = HTTP_POST, .handler = map_post},
    {.uri = "/api/flags", .method = HTTP_POST, .handler = flags_post},
    {.uri = "/api/coprocessor", .method = HTTP_POST, .handler = coprocessor_post},
    {.uri = "/api/firmware", .method = HTTP_POST, .handler = firmware_post},
    {.uri = "/api/restart", .method = HTTP_POST, .handler = restart_post},
    {.uri = "/api/sdr/capture", .method = HTTP_POST, .handler = sdr_capture_post},
    {.uri = "/api/sdr/capture", .method = HTTP_GET, .handler = sdr_capture_get},
    {.uri = "/api/sdr/capture.nmea", .method = HTTP_GET, .handler = sdr_capture_nmea_get},
    {.uri = "/log", .method = HTTP_GET, .handler = log_get},
    {.uri = "/api/coredump", .method = HTTP_GET, .handler = coredump_get},
    {.uri = "/api/logs", .method = HTTP_GET, .handler = logs_get},
    {.uri = "/api/memory", .method = HTTP_GET, .handler = memory_get},
    {.uri = "/api/logs/file", .method = HTTP_GET, .handler = logs_file_get},
};

static void register_all_uris(httpd_handle_t srv)
{
    for (size_t i = 0; i < sizeof(k_uris) / sizeof(k_uris[0]); i++) {
        httpd_uri_t u = k_uris[i];
        if (!is_public_uri(u.uri, u.method)) {
            u.handler = guarded;
            u.user_ctx = (void *)&k_uris[i];
        }
        httpd_register_uri_handler(srv, &u);
    }
    httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, not_found);
}

static void start_https_locked(const char *sta_ip)
{
    // Stop first: the running server's TLS sessions read the cert/key buffers
    // that tls_cert_update_leaf() rewrites.
    if (s_https_server) {
        httpd_ssl_stop(s_https_server);
        s_https_server = NULL;
    }
    if (!tls_cert_update_leaf(sta_ip)) return;

    const char *cert_pem = tls_cert_get_server_cert_pem();
    const char *key_pem = tls_cert_get_server_key_pem();
    if (!cert_pem[0] || !key_pem[0]) return;

    httpd_ssl_config_t scfg = HTTPD_SSL_CONFIG_DEFAULT();
    scfg.httpd.stack_size = 10240;
    scfg.httpd.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT + 1;
    scfg.httpd.max_uri_handlers = 68;
    scfg.httpd.max_open_sockets = 4;
    scfg.httpd.lru_purge_enable = true;
    scfg.httpd.recv_wait_timeout = 10;
    scfg.httpd.send_wait_timeout = 15;
    scfg.servercert = (const uint8_t *)cert_pem;
    scfg.servercert_len = strlen(cert_pem) + 1;
    scfg.prvtkey_pem = (const uint8_t *)key_pem;
    scfg.prvtkey_len = strlen(key_pem) + 1;

    if (httpd_ssl_start(&s_https_server, &scfg) == ESP_OK) {
        register_all_uris(s_https_server);
        strlcpy(s_ssl_bound_ip, sta_ip ? sta_ip : "", sizeof(s_ssl_bound_ip));
        ESP_LOGI(TAG, "HTTPS server started on :443 (sailsight.local)");
    } else {
        ESP_LOGW(TAG, "HTTPS server failed to start on :443");
    }
}

void web_server_on_sta_ip(const char *sta_ip)
{
    if (!s_ssl_lock || !sta_ip || !sta_ip[0]) return;
    xSemaphoreTake(s_ssl_lock, portMAX_DELAY);
    if (strcmp(s_ssl_bound_ip, sta_ip) != 0) {
        start_https_locked(sta_ip);
    }
    xSemaphoreGive(s_ssl_lock);
}

void web_server_start(void)
{
    if (!s_ssl_lock) s_ssl_lock = xSemaphoreCreateMutex();
    if (!s_upload_lock) s_upload_lock = xSemaphoreCreateMutex();

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.max_uri_handlers = 68;
    cfg.max_open_sockets = 5;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 15;

    if (httpd_start(&s_http_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "failed to start HTTP server");
        return;
    }
    register_all_uris(s_http_server);
    ESP_LOGI(TAG, "HTTP server started on :80");

    wifi_mgr_status_t w;
    wifi_mgr_get_status(&w);
    xSemaphoreTake(s_ssl_lock, portMAX_DELAY);
    if (tls_cert_init(w.sta_ip)) {
        start_https_locked(w.sta_ip);
    }
    xSemaphoreGive(s_ssl_lock);
}
