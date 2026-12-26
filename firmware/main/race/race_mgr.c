#include "race_mgr.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "map_store.h"
#include "settings.h"

static const char *TAG = "race_mgr";

#define SYNTHETIC_OWN_MMSI  368000001u
#define WIND_FRESH_US       (300LL * 1000000LL)
#define CARD_POLAR_PATH     MAP_ROOT "/race_polar.csv"
#define CARD_SCRATCH_PATH   MAP_ROOT "/race_scratch.csv"

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_json_lock;
static EventGroupHandle_t s_events;
static esp_timer_handle_t s_tick_timer;
static race_session_t *s_race;
static race_wind_src_t s_wind_src;
static int64_t s_wind_us;
static volatile uint32_t s_gen;
static uint32_t s_cfg_own_mmsi;
static int16_t s_cfg_own_phrf = 108;
static char *s_json_cache;
static uint32_t s_json_cache_gen = UINT32_MAX;

static float norm_deg_f(float d)
{
    float r = fmodf(d, 360.0f);
    return r < 0.0f ? r + 360.0f : r;
}

uint32_t race_mgr_generation(void)
{
    return s_gen;
}

// Track ring buffer & debrief counters in PSRAM
static race_track_pt_t *s_track;
static int s_track_head;
static int s_track_count;
static uint32_t s_total_samples;
static int64_t s_last_track_us;
static int64_t s_first_track_us;
static int64_t s_last_tack_us;
static bool s_has_prev_tack;
static bool s_prev_stbd_tack;
static uint16_t s_tacks;
static uint16_t s_gybes;
static double s_dist_nm;
static double s_sum_sog;
static double s_sum_vmc;
static double s_sum_polar;
static float s_max_sog;

static double step_dist_nm(double lat1, double lon1, double lat2, double lon2)
{
    const double r_nm = 3440.065;
    double dlat = (lat2 - lat1) * (M_PI / 180.0);
    double dlon = (fmod(lon2 - lon1 + 540.0, 360.0) - 180.0) * (M_PI / 180.0);
    double a = sin(dlat * 0.5) * sin(dlat * 0.5) +
               cos(lat1 * (M_PI / 180.0)) * cos(lat2 * (M_PI / 180.0)) * sin(dlon * 0.5) * sin(dlon * 0.5);
    if (a < 0.0) a = 0.0;
    if (a > 1.0) a = 1.0;
    return 2.0 * r_nm * atan2(sqrt(a), sqrt(1.0 - a));
}

static void save_card_text(const char *path, const char *txt)
{
    if (!map_store_card_ok() || !path) return;
    if (!txt || !txt[0]) {
        remove(path);
        return;
    }
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(txt, f);
    fclose(f);
}

static char *load_card_text(const char *path, size_t max_bytes)
{
    if (!map_store_card_ok() || !path) return NULL;
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char *buf = heap_caps_malloc(max_bytes + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, max_bytes, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static bool is_non_racing_mmsi(uint32_t mmsi, ais_class_t cls)
{
    if (cls == AIS_CLASS_SAR || cls == AIS_CLASS_BASE) return true;
    uint32_t prefix = mmsi / 1000000u;
    return prefix == 111u || prefix == 970u || prefix == 972u || prefix == 974u;
}

static void apply_settings_locked(const settings_t *cfg)
{
    if (!s_race || !cfg) return;
    s_cfg_own_mmsi = cfg->own_mmsi;
    s_cfg_own_phrf = cfg->own_phrf;
    if (cfg->own_mmsi != 0 && cfg->own_mmsi != s_race->own_mmsi) {
        if (s_race->own_mmsi == SYNTHETIC_OWN_MMSI) {
            for (int i = 0; i < s_race->fleet_count; i++) {
                if (s_race->fleet[i].mmsi == SYNTHETIC_OWN_MMSI) {
                    s_race->fleet[i] = s_race->fleet[--s_race->fleet_count];
                    break;
                }
            }
        }
        race_set_own_mmsi(s_race, cfg->own_mmsi);
        race_add_boat(s_race, cfg->own_mmsi, "", "Own Ship", "", cfg->own_phrf);
    }
    uint32_t own_id = s_race->own_mmsi;
    if (own_id != 0) {
        race_boat_t *own = race_find_boat(s_race, own_id);
        if (own && own->phrf != cfg->own_phrf) {
            race_add_boat(s_race, own_id, "", "", "", cfg->own_phrf);
        }
    }
}

static void record_track_locked(int64_t now_us)
{
    if (!s_track || !s_race) return;
    if (s_race->state != RACE_STATE_PRESTART && s_race->state != RACE_STATE_RACING) return;
    if (s_last_track_us > 0 && (now_us - s_last_track_us) < 2000000LL) return;

    const race_boat_t *own = race_get_own_boat(s_race);
    if (!own || !own->has_pos) return;

    if (s_track_count > 0) {
        int prev_slot = (s_track_head + RACE_TRACK_MAX - 1) % RACE_TRACK_MAX;
        double d = step_dist_nm(s_track[prev_slot].lat, s_track[prev_slot].lon, own->lat, own->lon);
        if (isfinite(d) && d > 0.0 && d < 0.25) {
            s_dist_nm += d;
        }
    } else {
        s_first_track_us = now_us;
    }

    if (own->sog_kn >= 1.5f) {
        if (s_has_prev_tack && own->starboard_tack != s_prev_stbd_tack &&
            (now_us - s_last_tack_us) > 6000000LL) {
            float twa = fabsf(fmodf(own->cog_deg - s_race->twd_deg + 540.0f, 360.0f) - 180.0f);
            if (twa < 95.0f) s_tacks++;
            else s_gybes++;
            s_last_tack_us = now_us;
            s_prev_stbd_tack = own->starboard_tack;
        } else if (!s_has_prev_tack) {
            s_has_prev_tack = true;
            s_prev_stbd_tack = own->starboard_tack;
            s_last_tack_us = now_us;
        }
    }

    time_t epoch = time(NULL);
    uint32_t ts = (epoch > 1700000000) ? (uint32_t)epoch : (uint32_t)(now_us / 1000000LL);
    s_track[s_track_head] = (race_track_pt_t){
        .epoch_s = ts,
        .lat = (float)own->lat,
        .lon = (float)own->lon,
        .sog_kn = own->sog_kn,
        .vmc_kn = own->vmc_kn,
        .cog_deg = (uint16_t)((int)lroundf(own->cog_deg) % 360),
        .twd_deg = (uint16_t)((int)lroundf(s_race->twd_deg) % 360),
        .starboard_tack = own->starboard_tack ? 1 : 0,
        .mark_idx = (uint8_t)(s_race->course.active_mark_idx >= 0 ? s_race->course.active_mark_idx : 0),
    };
    s_track_head = (s_track_head + 1) % RACE_TRACK_MAX;
    if (s_track_count < RACE_TRACK_MAX) s_track_count++;
    s_total_samples++;

    s_sum_sog += own->sog_kn;
    s_sum_vmc += own->vmc_kn;
    s_sum_polar += s_race->polar_perf_pct;
    if (own->sog_kn > s_max_sog) s_max_sog = own->sog_kn;
    s_last_track_us = now_us;
}

static void tick_cb(void *arg)
{
    (void)arg;
    if (!s_lock || !s_race) return;

    bool cfg_changed = false;
    settings_t cfg;
    if (s_events && (xEventGroupClearBits(s_events, SETTINGS_EV_RACE) & SETTINGS_EV_RACE)) {
        settings_get(&cfg);
        cfg_changed = true;
    }

    int64_t now_us = esp_timer_get_time();
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) != pdTRUE) return;
    if (cfg_changed) apply_settings_locked(&cfg);
    race_expire_stale(s_race, now_us, (int64_t)VESSEL_EXPIRY_S * 1000000LL);
    race_recompute(s_race, now_us);
    record_track_locked(now_us);
    s_gen++;
    xSemaphoreGive(s_lock);
}

void race_mgr_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_json_lock) s_json_lock = xSemaphoreCreateMutex();
    if (!s_race) s_race = heap_caps_calloc(1, sizeof(*s_race), MALLOC_CAP_SPIRAM);
    if (!s_track) s_track = heap_caps_calloc(RACE_TRACK_MAX, sizeof(*s_track), MALLOC_CAP_SPIRAM);
    if (!s_lock || !s_race) {
        ESP_LOGE(TAG, "failed to allocate race session");
        return;
    }
    if (!s_events) s_events = settings_subscribe();

    char *saved_polar = load_card_text(CARD_POLAR_PATH, 8192);
    char *saved_scratch = load_card_text(CARD_SCRATCH_PATH, 16384);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_init(s_race);
    settings_t cfg;
    settings_get(&cfg);
    s_cfg_own_mmsi = cfg.own_mmsi;
    s_cfg_own_phrf = cfg.own_phrf;
    if (cfg.own_mmsi != 0) {
        race_set_own_mmsi(s_race, cfg.own_mmsi);
        race_add_boat(s_race, cfg.own_mmsi, "OWN", "Own Ship", "", cfg.own_phrf);
    }
    if (cfg.center_lat != 0.0 || cfg.center_lon != 0.0) {
        race_add_mark(s_race, "Mark 1", cfg.center_lat + 0.015, cfg.center_lon, RACE_ROUNDING_PORT, 0);
    }
    if (saved_polar) {
        race_polar_table_t *pt = heap_caps_malloc(sizeof(*pt), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!pt) pt = malloc(sizeof(*pt));
        if (pt) {
            if (race_parse_polar_csv(pt, saved_polar, "Saved Polar")) {
                race_set_polar_table(s_race, pt);
            }
            free(pt);
        }
    }
    if (saved_scratch) {
        race_import_scratch_csv(s_race, saved_scratch, false);
    }
    xSemaphoreGive(s_lock);

    free(saved_polar);
    free(saved_scratch);

    if (!s_tick_timer) {
        const esp_timer_create_args_t targs = {.callback = tick_cb, .name = "race_tick"};
        if (esp_timer_create(&targs, &s_tick_timer) == ESP_OK) {
            esp_timer_start_periodic(s_tick_timer, 1000000ULL);
        }
    }
    ESP_LOGI(TAG, "race engine initialized (own MMSI %lu, PHRF %d)", (unsigned long)cfg.own_mmsi, (int)cfg.own_phrf);
}

void race_mgr_on_ais(const ais_report_t *r)
{
    if (!r || !s_lock || !s_race) return;
    if (is_non_racing_mmsi(r->mmsi, r->cls)) return;
    int64_t now_us = esp_timer_get_time();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (r->cls == AIS_CLASS_ATON) {
        if (r->fields & AIS_F_POS) {
            race_update_mark_from_aton(s_race, r->mmsi, r->lat, r->lon);
            s_gen++;
        }
        xSemaphoreGive(s_lock);
        return;
    }

    uint32_t mmsi = r->mmsi;
    bool is_own = r->is_own_ship || (s_cfg_own_mmsi != 0 && mmsi == s_cfg_own_mmsi) ||
                  (s_race->own_mmsi != 0 && mmsi == s_race->own_mmsi);
    int16_t target_phrf = is_own ? s_cfg_own_phrf : 100;

    if (is_own) {
        if (mmsi == 0) {
            mmsi = s_race->own_mmsi ? s_race->own_mmsi : (s_cfg_own_mmsi ? s_cfg_own_mmsi : SYNTHETIC_OWN_MMSI);
        }
        if (mmsi != s_race->own_mmsi) {
            if (s_race->own_mmsi == SYNTHETIC_OWN_MMSI) {
                for (int i = 0; i < s_race->fleet_count; i++) {
                    if (s_race->fleet[i].mmsi == SYNTHETIC_OWN_MMSI) {
                        s_race->fleet[i] = s_race->fleet[--s_race->fleet_count];
                        break;
                    }
                }
            }
            race_set_own_mmsi(s_race, mmsi);
        }
    }
    if (mmsi == 0) {
        xSemaphoreGive(s_lock);
        return;
    }

    // Bind imported scratch-sheet boat (by name or sail/callsign) onto real AIS MMSI
    if (!is_own && ((r->fields & AIS_F_NAME) || (r->fields & AIS_F_CALLSIGN))) {
        race_adopt_scratch_identity(s_race, mmsi,
                                    (r->fields & AIS_F_NAME) ? r->name : "",
                                    (r->fields & AIS_F_CALLSIGN) ? r->callsign : "");
    }

    race_boat_t *existing = race_find_boat(s_race, mmsi);
    if (!existing && (r->fields & (AIS_F_POS | AIS_F_NAME))) {
        race_add_boat(s_race, mmsi, r->callsign, r->name[0] ? r->name : (is_own ? "Own Ship" : ""), "", target_phrf);
        existing = race_find_boat(s_race, mmsi);
    } else if (existing && is_own && existing->phrf != target_phrf) {
        race_add_boat(s_race, mmsi, r->callsign, r->name, "", target_phrf);
    }
    if (r->fields & AIS_F_POS) {
        float sog = (r->fields & AIS_F_SOG) ? r->sog_kn : (existing ? existing->sog_kn : 0.0f);
        float cog = (r->fields & AIS_F_COG) ? r->cog_deg : (existing ? existing->cog_deg : 0.0f);
        uint16_t hdg = (r->fields & AIS_F_HEADING)
                           ? r->heading
                           : ((existing && existing->has_heading) ? existing->heading : 511);
        race_update_boat_telemetry(s_race, mmsi, r->lat, r->lon, sog, cog, hdg, now_us);
        existing = race_find_boat(s_race, mmsi);
    }
    if (existing) {
        if ((r->fields & AIS_F_NAME) && r->name[0]) {
            snprintf(existing->name, sizeof(existing->name), "%s", r->name);
            if (!is_own) {
                race_adopt_scratch_identity(s_race, mmsi, existing->name, existing->sail_no);
                existing = race_find_boat(s_race, mmsi);
            }
        }
        if (existing && (r->fields & AIS_F_CALLSIGN) && r->callsign[0] && !existing->sail_no[0]) {
            snprintf(existing->sail_no, sizeof(existing->sail_no), "%s", r->callsign);
        }
    }
    s_gen++;
    xSemaphoreGive(s_lock);
}

void race_mgr_on_vessel(const vessel_t *v)
{
    if (!v || !s_lock || !s_race || v->mmsi == 0) return;
    if (is_non_racing_mmsi(v->mmsi, v->cls)) return;

    if (v->cls == AIS_CLASS_ATON) {
        if (v->fields & AIS_F_POS) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            race_update_mark_from_aton(s_race, v->mmsi, v->lat, v->lon);
            s_gen++;
            xSemaphoreGive(s_lock);
        }
        return;
    }

    ais_report_t rep = {
        .mmsi = v->mmsi,
        .cls = v->cls,
        .fields = v->fields,
        .lat = v->lat,
        .lon = v->lon,
        .sog_kn = v->sog_kn,
        .cog_deg = v->cog_deg,
        .heading = (v->fields & AIS_F_HEADING) ? v->heading : 511,
        .ship_type = v->ship_type,
        .is_own_ship = false,
    };
    snprintf(rep.name, sizeof(rep.name), "%s", v->name);
    snprintf(rep.callsign, sizeof(rep.callsign), "%s", v->callsign);
    race_mgr_on_ais(&rep);
}

void race_mgr_set_own_mmsi(uint32_t mmsi)
{
    if (!s_lock || !s_race || mmsi == 0) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_race->own_mmsi != mmsi) {
        if (s_race->own_mmsi == SYNTHETIC_OWN_MMSI) {
            for (int i = 0; i < s_race->fleet_count; i++) {
                if (s_race->fleet[i].mmsi == SYNTHETIC_OWN_MMSI) {
                    s_race->fleet[i] = s_race->fleet[--s_race->fleet_count];
                    break;
                }
            }
        }
        race_set_own_mmsi(s_race, mmsi);
        s_gen++;
    }
    xSemaphoreGive(s_lock);
}

void race_mgr_set_wind_source(float twd_deg, float tws_kn, race_wind_src_t src)
{
    if (!s_lock || !s_race || !isfinite(twd_deg) || !isfinite(tws_kn) || tws_kn < 0.0f) return;
    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (src >= s_wind_src || (now_us - s_wind_us) > WIND_FRESH_US) {
        s_wind_src = src;
        s_wind_us = now_us;
        race_set_wind(s_race, twd_deg, tws_kn);
        s_gen++;
    }
    xSemaphoreGive(s_lock);
}

void race_mgr_set_wind(float twd_deg, float tws_kn)
{
    race_mgr_set_wind_source(twd_deg, tws_kn, RACE_WIND_NMEA);
}

void race_mgr_on_mwv(float angle_deg, float speed_kn, bool is_true)
{
    if (!s_lock || !s_race || !isfinite(angle_deg) || !isfinite(speed_kn)) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const race_boat_t *own = race_get_own_boat(s_race);
    if (!own || (!own->has_heading && !own->has_pos)) {
        xSemaphoreGive(s_lock);
        return;
    }
    float hdg = own->has_heading ? (float)own->heading : own->cog_deg;
    float bsp = own->has_stw ? own->stw_kn : own->sog_kn;
    float twd = 0.0f, tws = speed_kn;
    if (is_true) {
        twd = norm_deg_f(hdg + angle_deg);
    } else {
        float rad = angle_deg * ((float)M_PI / 180.0f);
        float wx = speed_kn * sinf(rad);
        float wy = speed_kn * cosf(rad) - bsp;
        tws = hypotf(wx, wy);
        float twa_bow = atan2f(wx, wy) * (180.0f / (float)M_PI);
        twd = norm_deg_f(hdg + twa_bow);
    }
    s_wind_src = RACE_WIND_NMEA;
    s_wind_us = esp_timer_get_time();
    race_set_wind(s_race, twd, tws);
    s_gen++;
    xSemaphoreGive(s_lock);
}

void race_mgr_update_own_water(float hdg_deg, bool has_hdg, float stw_kn, bool has_stw)
{
    if (!s_lock || !s_race || (!has_hdg && !has_stw)) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (has_stw) {
        race_update_own_stw(s_race, stw_kn);
    }
    if (has_hdg && isfinite(hdg_deg)) {
        for (int i = 0; i < s_race->fleet_count; i++) {
            if (s_race->fleet[i].is_own_ship) {
                int h = (int)lroundf(norm_deg_f(hdg_deg)) % 360;
                s_race->fleet[i].heading = (uint16_t)h;
                s_race->fleet[i].has_heading = true;
                break;
            }
        }
    }
    s_gen++;
    xSemaphoreGive(s_lock);
}

void race_mgr_update_own_motion(float sog_kn, bool has_sog, float cog_deg, bool has_cog, int heading_deg)
{
    if (!s_lock || !s_race || (!has_sog && !has_cog && (heading_deg < 0 || heading_deg >= 360))) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_race->fleet_count; i++) {
        if (s_race->fleet[i].is_own_ship) {
            if (has_sog && isfinite(sog_kn) && sog_kn >= 0.0f && sog_kn <= 102.2f) {
                s_race->fleet[i].sog_kn = sog_kn;
            }
            if (has_cog && isfinite(cog_deg)) {
                float c = fmodf(cog_deg, 360.0f);
                if (c < 0.0f) c += 360.0f;
                s_race->fleet[i].cog_deg = c;
            }
            if (heading_deg >= 0 && heading_deg < 360) {
                s_race->fleet[i].heading = (uint16_t)heading_deg;
                s_race->fleet[i].has_heading = true;
            }
            s_race->fleet[i].last_heard_us = esp_timer_get_time();
            s_gen++;
            break;
        }
    }
    xSemaphoreGive(s_lock);
}

void race_mgr_update_own_gps(double lat, double lon, float sog_kn, bool has_sog, float cog_deg, bool has_cog, int heading_deg)
{
    ais_report_t r = {
        .cls = AIS_CLASS_B,
        .fields = AIS_F_POS,
        .lat = lat,
        .lon = lon,
        .heading = 511,
        .is_own_ship = true,
    };
    if (has_sog && isfinite(sog_kn) && sog_kn >= 0.0f) {
        r.sog_kn = sog_kn;
        r.fields |= AIS_F_SOG;
    }
    if (has_cog && isfinite(cog_deg)) {
        r.cog_deg = norm_deg_f(cog_deg);
        r.fields |= AIS_F_COG;
    }
    if (heading_deg >= 0 && heading_deg < 360) {
        r.heading = (uint16_t)heading_deg;
        r.fields |= AIS_F_HEADING;
    }
    race_mgr_on_ais(&r);
}

bool race_mgr_ping_line(const char *end, double lat, double lon, bool use_own_pos)
{
    if (!end || !s_lock || !s_race) return false;
    if (!use_own_pos && (!isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0)) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (use_own_pos) {
        const race_boat_t *own = race_get_own_boat(s_race);
        if (!own || !own->has_pos) {
            xSemaphoreGive(s_lock);
            return false;
        }
        lat = own->lat;
        lon = own->lon;
    }
    bool ok = true;
    if (strcmp(end, "pin") == 0) race_ping_start_pin(s_race, lat, lon);
    else if (strcmp(end, "rc") == 0 || strcmp(end, "boat") == 0) race_ping_start_boat(s_race, lat, lon);
    else if (strcmp(end, "windward") == 0 || strcmp(end, "mark") == 0) {
        if (s_race->course.mark_count > 0 && s_race->course.active_mark_idx >= 0 &&
            s_race->course.active_mark_idx < s_race->course.mark_count) {
            s_race->course.marks[s_race->course.active_mark_idx].lat = lat;
            s_race->course.marks[s_race->course.active_mark_idx].lon = lon;
        } else {
            race_add_mark(s_race, "Mark 1", lat, lon, RACE_ROUNDING_PORT, 0);
        }
    } else if (strcmp(end, "leeward") == 0) {
        if (s_race->course.mark_count >= 2) {
            s_race->course.marks[1].lat = lat;
            s_race->course.marks[1].lon = lon;
        } else {
            race_add_mark(s_race, "Leeward", lat, lon, RACE_ROUNDING_PORT, 0);
        }
    } else {
        ok = false;
    }
    if (ok) s_gen++;
    xSemaphoreGive(s_lock);
    return ok;
}

static void reset_track_locked(void)
{
    s_track_head = 0;
    s_track_count = 0;
    s_total_samples = 0;
    s_last_track_us = 0;
    s_first_track_us = 0;
    s_last_tack_us = 0;
    s_has_prev_tack = false;
    s_tacks = 0;
    s_gybes = 0;
    s_dist_nm = 0.0;
    s_sum_sog = 0.0;
    s_sum_vmc = 0.0;
    s_sum_polar = 0.0;
    s_max_sog = 0.0f;
}

void race_mgr_start_countdown(int duration_s)
{
    if (!s_lock || !s_race) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    reset_track_locked();
    race_start_countdown(s_race, duration_s, esp_timer_get_time());
    s_gen++;
    xSemaphoreGive(s_lock);
}

void race_mgr_sync_countdown(int round_to_min)
{
    if (!s_lock || !s_race) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_sync_countdown(s_race, round_to_min, esp_timer_get_time());
    s_gen++;
    xSemaphoreGive(s_lock);
}

void race_mgr_toggle_countdown(void)
{
    if (!s_lock || !s_race) return;
    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_race->state == RACE_STATE_PRESTART) {
        race_cancel_countdown(s_race);
    } else {
        int dur = s_race->countdown_rem_s > 0 ? s_race->countdown_rem_s : 300;
        reset_track_locked();
        race_start_countdown(s_race, dur, now_us);
    }
    s_gen++;
    xSemaphoreGive(s_lock);
}

void race_mgr_stop(void)
{
    if (!s_lock || !s_race) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_cancel_countdown(s_race);
    s_race->state = RACE_STATE_IDLE;
    s_gen++;
    xSemaphoreGive(s_lock);
}

bool race_mgr_get_snapshot(race_session_t *out)
{
    if (!out || !s_lock || !s_race) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(out, s_race, sizeof(*out));
    xSemaphoreGive(s_lock);
    return true;
}

bool race_mgr_set_waypoints(const race_mark_t *marks, int count, int active_idx)
{
    if (!s_lock || !s_race || !marks || count <= 0 || count > RACE_MAX_MARKS) return false;
    for (int i = 0; i < count; i++) {
        if (!isfinite(marks[i].lat) || !isfinite(marks[i].lon) ||
            marks[i].lat < -90.0 || marks[i].lat > 90.0 || marks[i].lon < -180.0 || marks[i].lon > 180.0) {
            return false;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_clear_marks(s_race);
    for (int i = 0; i < count; i++) {
        race_add_mark(s_race, marks[i].name[0] ? marks[i].name : "Mark", marks[i].lat, marks[i].lon,
                      marks[i].rounding, marks[i].aton_mmsi);
    }
    if (active_idx >= 0 && active_idx < count) {
        race_set_active_mark(s_race, active_idx);
    }
    race_recompute(s_race, esp_timer_get_time());
    s_gen++;
    xSemaphoreGive(s_lock);
    return true;
}

int race_mgr_step_mark(int delta)
{
    if (!s_lock || !s_race) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (delta == 0 && s_race->course.mark_count == 2) {
        // Toggle between mark 0 and mark 1 on 2-mark W/L course
        s_race->course.active_mark_idx = (s_race->course.active_mark_idx == 0) ? 1 : 0;
    } else {
        race_step_mark(s_race, delta);
    }
    int cur = s_race->course.active_mark_idx;
    race_recompute(s_race, esp_timer_get_time());
    s_gen++;
    xSemaphoreGive(s_lock);
    return cur;
}

int race_mgr_import_scratch(const char *csv, bool replace_non_own)
{
    if (!s_lock || !s_race || !csv) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = race_import_scratch_csv(s_race, csv, replace_non_own);
    race_recompute(s_race, esp_timer_get_time());
    s_gen++;
    xSemaphoreGive(s_lock);
    if (n > 0) save_card_text(CARD_SCRATCH_PATH, csv);
    return n;
}

bool race_mgr_set_polar_csv(const char *csv, const char *boat_class)
{
    if (!s_lock || !s_race || !csv) return false;
    race_polar_table_t *pt = heap_caps_malloc(sizeof(*pt), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pt) pt = malloc(sizeof(*pt));
    if (!pt) return false;
    if (!race_parse_polar_csv(pt, csv, boat_class)) {
        free(pt);
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_set_polar_table(s_race, pt);
    race_recompute(s_race, esp_timer_get_time());
    s_gen++;
    xSemaphoreGive(s_lock);
    free(pt);
    save_card_text(CARD_POLAR_PATH, csv);
    return true;
}

void race_mgr_reset_polar(void)
{
    if (!s_lock || !s_race) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_reset_polar_table(s_race);
    race_recompute(s_race, esp_timer_get_time());
    s_gen++;
    xSemaphoreGive(s_lock);
    save_card_text(CARD_POLAR_PATH, NULL);
}

void race_mgr_reset_track(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    reset_track_locked();
    xSemaphoreGive(s_lock);
}

void race_mgr_get_debrief(race_debrief_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->samples = s_total_samples;
    if (s_track_count > 0 && s_last_track_us >= s_first_track_us) {
        out->duration_s = (uint32_t)((s_last_track_us - s_first_track_us) / 1000000LL);
    }
    out->tacks = s_tacks;
    out->gybes = s_gybes;
    out->dist_nm = (float)s_dist_nm;
    if (s_total_samples > 0) {
        out->avg_sog_kn = (float)(s_sum_sog / s_total_samples);
        out->avg_vmc_kn = (float)(s_sum_vmc / s_total_samples);
        out->avg_polar_pct = (float)(s_sum_polar / s_total_samples);
    }
    out->max_sog_kn = s_max_sog;
    xSemaphoreGive(s_lock);
}

int race_mgr_copy_track(race_track_pt_t *out, int max_pts)
{
    if (!out || max_pts <= 0 || !s_lock || !s_track) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_track_count < max_pts ? s_track_count : max_pts;
    int start = (s_track_head + RACE_TRACK_MAX - s_track_count) % RACE_TRACK_MAX;
    for (int i = 0; i < n; i++) {
        out[i] = s_track[(start + i) % RACE_TRACK_MAX];
    }
    xSemaphoreGive(s_lock);
    return n;
}

cJSON *race_mgr_debrief_to_json(void)
{
    race_debrief_t d;
    race_mgr_get_debrief(&d);
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddNumberToObject(o, "samples", d.samples);
    cJSON_AddNumberToObject(o, "duration_s", d.duration_s);
    cJSON_AddNumberToObject(o, "tacks", d.tacks);
    cJSON_AddNumberToObject(o, "gybes", d.gybes);
    cJSON_AddNumberToObject(o, "distance_nm", round((double)d.dist_nm * 100.0) / 100.0);
    cJSON_AddNumberToObject(o, "avg_sog", round((double)d.avg_sog_kn * 100.0) / 100.0);
    cJSON_AddNumberToObject(o, "max_sog", round((double)d.max_sog_kn * 100.0) / 100.0);
    cJSON_AddNumberToObject(o, "avg_vmc", round((double)d.avg_vmc_kn * 100.0) / 100.0);
    cJSON_AddNumberToObject(o, "avg_polar_pct", round((double)d.avg_polar_pct * 10.0) / 10.0);
    return o;
}

static void add_mark_obj(cJSON *parent, const char *key, const char *name, double lat, double lon)
{
    cJSON *m = cJSON_AddObjectToObject(parent, key);
    if (!m) return;
    cJSON_AddStringToObject(m, "name", (name && name[0]) ? name : key);
    cJSON_AddNumberToObject(m, "lat", lat);
    cJSON_AddNumberToObject(m, "lon", lon);
}

cJSON *race_mgr_to_json(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root || !s_lock || !s_race) return root;

    race_session_t *snap = heap_caps_malloc(sizeof(*snap), MALLOC_CAP_SPIRAM);
    if (!snap) return root;

    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_race->last_recompute_us <= 0 || (now_us - s_race->last_recompute_us) > 500000LL) {
        race_recompute(s_race, now_us);
    }
    memcpy(snap, s_race, sizeof(*snap));
    xSemaphoreGive(s_lock);

    cJSON_AddNumberToObject(root, "twd", snap->twd_deg);
    cJSON_AddNumberToObject(root, "tws", snap->tws_kn);
    cJSON_AddNumberToObject(root, "twd_median", snap->has_twd_median ? snap->twd_median_deg : snap->twd_deg);
    cJSON_AddNumberToObject(root, "twd_shift", snap->twd_shift_deg);
    cJSON_AddNumberToObject(root, "countdown", snap->countdown_rem_s);

    cJSON *cur = cJSON_AddObjectToObject(root, "current");
    if (cur) {
        cJSON_AddNumberToObject(cur, "set", snap->set_deg);
        cJSON_AddNumberToObject(cur, "drift", snap->drift_kn);
    }

    cJSON *polars = cJSON_AddObjectToObject(root, "polars");
    if (polars) {
        cJSON_AddNumberToObject(polars, "target_sog", snap->target_sog_kn);
        cJSON_AddNumberToObject(polars, "opt_upwind_twa", snap->opt_upwind_twa);
        cJSON_AddNumberToObject(polars, "opt_downwind_twa", snap->opt_downwind_twa);
        cJSON_AddNumberToObject(polars, "polar_perf_pct", snap->polar_perf_pct);
        cJSON_AddBoolToObject(polars, "custom", snap->custom_polar.valid);
        cJSON_AddStringToObject(polars, "boat_class",
                                snap->custom_polar.valid ? snap->custom_polar.boat_class : "Sabre 36-2");
    }

    float port_lay = 0.0f, stbd_lay = 0.0f;
    if (snap->course.mark_count > 0 && snap->course.active_mark_idx >= 0 &&
        snap->course.active_mark_idx < snap->course.mark_count) {
        const race_mark_t *m = &snap->course.marks[snap->course.active_mark_idx];
        race_calc_laylines(m->lat, m->lon, snap->twd_deg, snap->opt_upwind_twa, &port_lay, &stbd_lay);
    }
    cJSON *lays = cJSON_AddObjectToObject(root, "laylines");
    if (lays) {
        cJSON_AddNumberToObject(lays, "port", port_lay);
        cJSON_AddNumberToObject(lays, "starboard", stbd_lay);
    }

    cJSON *course = cJSON_AddObjectToObject(root, "course");
    if (course) {
        if (snap->course.has_start_line) {
            add_mark_obj(course, "pin", "Pin End", snap->course.start_pin.lat, snap->course.start_pin.lon);
            add_mark_obj(course, "rc", "RC Boat", snap->course.start_boat.lat, snap->course.start_boat.lon);
        }
        if (snap->course.mark_count > 0) {
            int aidx = snap->course.active_mark_idx;
            if (aidx < 0 || aidx >= snap->course.mark_count) aidx = 0;
            const race_mark_t *m = &snap->course.marks[aidx];
            add_mark_obj(course, "windward", m->name, m->lat, m->lon);
            add_mark_obj(course, "active_target", m->name, m->lat, m->lon);
            if (snap->course.mark_count >= 2) {
                add_mark_obj(course, "leeward", snap->course.marks[1].name,
                             snap->course.marks[1].lat, snap->course.marks[1].lon);
            }
            cJSON_AddStringToObject(course, "active_mark", m->name);
            cJSON_AddNumberToObject(course, "active_mark_idx", aidx);
            cJSON_AddNumberToObject(course, "mark_count", snap->course.mark_count);
            cJSON_AddStringToObject(course, "leg", (aidx % 2 == 1 && snap->course.mark_count == 2) ? "leeward" : "windward");

            cJSON *wps = cJSON_AddArrayToObject(course, "waypoints");
            for (int i = 0; wps && i < snap->course.mark_count; i++) {
                cJSON *w = cJSON_CreateObject();
                cJSON_AddStringToObject(w, "name", snap->course.marks[i].name);
                cJSON_AddNumberToObject(w, "lat", snap->course.marks[i].lat);
                cJSON_AddNumberToObject(w, "lon", snap->course.marks[i].lon);
                cJSON_AddStringToObject(w, "rounding",
                                        snap->course.marks[i].rounding == RACE_ROUNDING_STARBOARD ? "starboard" : "port");
                cJSON_AddItemToArray(wps, w);
            }
        }
        cJSON_AddNumberToObject(course, "total_nm", race_course_total_nm(snap));
        cJSON_AddNumberToObject(course, "line_len_m", snap->start_line_len_m);
        cJSON_AddNumberToObject(course, "bias_deg", snap->start_line_bias_deg);
        cJSON_AddNumberToObject(course, "bias_m", snap->start_line_bias_m);
        cJSON_AddNumberToObject(course, "own_dist_to_line_m", snap->own_dist_to_line_m);
        cJSON_AddNumberToObject(course, "own_time_to_burn_s", snap->own_time_to_burn_s);
    }

    cJSON *fleet = cJSON_AddArrayToObject(root, "fleet");
    for (int i = 0; fleet && i < snap->fleet_count; i++) {
        const race_boat_t *b = &snap->fleet[i];
        if (!b->has_pos) continue;
        cJSON *bj = cJSON_CreateObject();
        cJSON_AddNumberToObject(bj, "mmsi", b->mmsi);
        cJSON_AddStringToObject(bj, "sail_no", b->sail_no);
        cJSON_AddStringToObject(bj, "name", b->name[0] ? b->name : "Unknown");
        cJSON_AddStringToObject(bj, "model", b->boat_model[0] ? b->boat_model : "AIS Vessel");
        cJSON_AddNumberToObject(bj, "phrf", b->phrf);
        cJSON_AddNumberToObject(bj, "lat", b->lat);
        cJSON_AddNumberToObject(bj, "lon", b->lon);
        cJSON_AddNumberToObject(bj, "sog", b->sog_kn);
        cJSON_AddNumberToObject(bj, "cog", b->cog_deg);
        cJSON_AddNumberToObject(bj, "heading", b->has_heading ? b->heading : (uint16_t)b->cog_deg);
        cJSON_AddNumberToObject(bj, "dtm", b->dtm_nm);
        cJSON_AddNumberToObject(bj, "brg", b->brg_deg);
        cJSON_AddNumberToObject(bj, "vmc", b->vmc_kn);
        cJSON_AddBoolToObject(bj, "starboard_tack", b->starboard_tack);
        cJSON_AddNumberToObject(bj, "dist_delta_m", b->dist_delta_m);
        cJSON_AddNumberToObject(bj, "corrected_delta_s", b->corrected_delta_s);
        cJSON_AddNumberToObject(bj, "rank", b->rank);
        cJSON_AddNumberToObject(bj, "cpa_nm", b->cpa_dist_nm);
        cJSON_AddNumberToObject(bj, "tcpa_s", b->tcpa_s);
        cJSON_AddBoolToObject(bj, "is_collision_hazard", b->is_collision_hazard);
        cJSON_AddBoolToObject(bj, "is_own_ship", b->is_own_ship);
        cJSON_AddBoolToObject(bj, "is_live", true);
        const char *st = b->match_status == RACE_MATCH_SAVING_TIME ? "SAVING TIME"
                       : b->match_status == RACE_MATCH_LOSING_TIME ? "LOSING TIME"
                       : "TIE";
        cJSON_AddStringToObject(bj, "status", st);
        cJSON_AddItemToArray(fleet, bj);
    }

    cJSON *debrief = race_mgr_debrief_to_json();
    if (debrief) cJSON_AddItemToObject(root, "debrief", debrief);

    free(snap);
    return root;
}

char *race_mgr_dup_json_cached(void)
{
    if (!s_json_lock) {
        cJSON *o = race_mgr_to_json();
        if (!o) return NULL;
        char *s = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return s;
    }
    uint32_t g = s_gen;
    xSemaphoreTake(s_json_lock, portMAX_DELAY);
    if (s_json_cache && s_json_cache_gen == g) {
        char *copy = strdup(s_json_cache);
        xSemaphoreGive(s_json_lock);
        return copy;
    }
    xSemaphoreGive(s_json_lock);

    cJSON *o = race_mgr_to_json();
    if (!o) return NULL;
    char *fresh = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!fresh) return NULL;

    xSemaphoreTake(s_json_lock, portMAX_DELAY);
    free(s_json_cache);
    s_json_cache = fresh;
    s_json_cache_gen = g;
    char *copy = strdup(s_json_cache);
    xSemaphoreGive(s_json_lock);
    return copy;
}
