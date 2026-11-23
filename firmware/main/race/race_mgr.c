#include "race_mgr.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "settings.h"

static const char *TAG = "race_mgr";

static SemaphoreHandle_t s_lock;
static race_session_t *s_race;

static uint32_t default_own_mmsi(void)
{
    settings_t cfg;
    settings_get(&cfg);
    return cfg.own_mmsi ? cfg.own_mmsi : 368000001u;
}

void race_mgr_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_race) s_race = heap_caps_calloc(1, sizeof(*s_race), MALLOC_CAP_SPIRAM);
    if (!s_lock || !s_race) {
        ESP_LOGE(TAG, "failed to allocate race session");
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_init(s_race);
    settings_t cfg;
    settings_get(&cfg);
    uint32_t mmsi = cfg.own_mmsi ? cfg.own_mmsi : 368000001u;
    race_set_own_mmsi(s_race, mmsi);
    race_add_boat(s_race, mmsi, "OWN", "Own Ship", "", cfg.own_phrf ? cfg.own_phrf : 108);
    if (cfg.center_lat != 0.0 || cfg.center_lon != 0.0) {
        // Seed initial mark slightly upwind of chart center until pinged/configured
        race_add_mark(s_race, "Mark 1", cfg.center_lat + 0.015, cfg.center_lon, RACE_ROUNDING_PORT, 0);
    }
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "race engine initialized (own MMSI %lu)", (unsigned long)mmsi);
}

void race_mgr_on_ais(const ais_report_t *r)
{
    if (!r || !s_lock || !s_race) return;
    int64_t now_us = esp_timer_get_time();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (r->cls == AIS_CLASS_ATON) {
        if (r->fields & AIS_F_POS) {
            race_update_mark_from_aton(s_race, r->mmsi, r->lat, r->lon);
        }
        xSemaphoreGive(s_lock);
        return;
    }

    uint32_t mmsi = r->mmsi;
    if (r->is_own_ship) {
        if (mmsi == 0) {
            mmsi = s_race->own_mmsi ? s_race->own_mmsi : default_own_mmsi();
        } else if (mmsi != s_race->own_mmsi) {
            race_set_own_mmsi(s_race, mmsi);
        }
    }
    if (mmsi == 0) {
        xSemaphoreGive(s_lock);
        return;
    }

    race_boat_t *existing = race_find_boat(s_race, mmsi);
    if (!existing && (r->fields & (AIS_F_POS | AIS_F_NAME))) {
        race_add_boat(s_race, mmsi, r->callsign, r->name, "", 100);
        existing = race_find_boat(s_race, mmsi);
    }
    if (existing) {
        if ((r->fields & AIS_F_NAME) && r->name[0]) {
            snprintf(existing->name, sizeof(existing->name), "%s", r->name);
        }
        if ((r->fields & AIS_F_CALLSIGN) && r->callsign[0] && !existing->sail_no[0]) {
            snprintf(existing->sail_no, sizeof(existing->sail_no), "%s", r->callsign);
        }
    }
    if (r->fields & AIS_F_POS) {
        float sog = (r->fields & AIS_F_SOG) ? r->sog_kn : (existing ? existing->sog_kn : 0.0f);
        float cog = (r->fields & AIS_F_COG) ? r->cog_deg : (existing ? existing->cog_deg : 0.0f);
        uint16_t hdg = (r->fields & AIS_F_HEADING) ? r->heading : 511;
        race_update_boat_telemetry(s_race, mmsi, r->lat, r->lon, sog, cog, hdg, now_us);
    }
    xSemaphoreGive(s_lock);
}

void race_mgr_set_own_mmsi(uint32_t mmsi)
{
    if (!s_lock || !s_race || mmsi == 0) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_set_own_mmsi(s_race, mmsi);
    xSemaphoreGive(s_lock);
}

void race_mgr_set_wind(float twd_deg, float tws_kn)
{
    if (!s_lock || !s_race) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_set_wind(s_race, twd_deg, tws_kn);
    xSemaphoreGive(s_lock);
}

bool race_mgr_ping_line(const char *end, double lat, double lon, bool use_own_pos)
{
    if (!end || !s_lock || !s_race) return false;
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
        race_clear_marks(s_race);
        race_add_mark(s_race, "Mark 1", lat, lon, RACE_ROUNDING_PORT, 0);
    } else {
        ok = false;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

void race_mgr_start_countdown(int duration_s)
{
    if (!s_lock || !s_race) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_start_countdown(s_race, duration_s, esp_timer_get_time());
    xSemaphoreGive(s_lock);
}

void race_mgr_sync_countdown(int round_to_min)
{
    if (!s_lock || !s_race) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_sync_countdown(s_race, round_to_min, esp_timer_get_time());
    xSemaphoreGive(s_lock);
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

    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    race_recompute(s_race, now_us);

    cJSON_AddNumberToObject(root, "twd", s_race->twd_deg);
    cJSON_AddNumberToObject(root, "tws", s_race->tws_kn);
    cJSON_AddNumberToObject(root, "twd_shift", s_race->twd_shift_deg);
    cJSON_AddNumberToObject(root, "countdown", s_race->countdown_rem_s);

    cJSON *cur = cJSON_AddObjectToObject(root, "current");
    if (cur) {
        cJSON_AddNumberToObject(cur, "set", s_race->set_deg);
        cJSON_AddNumberToObject(cur, "drift", s_race->drift_kn);
    }

    cJSON *polars = cJSON_AddObjectToObject(root, "polars");
    if (polars) {
        cJSON_AddNumberToObject(polars, "target_sog", s_race->target_sog_kn);
        cJSON_AddNumberToObject(polars, "opt_upwind_twa", s_race->opt_upwind_twa);
        cJSON_AddNumberToObject(polars, "opt_downwind_twa", s_race->opt_downwind_twa);
        cJSON_AddNumberToObject(polars, "perf_pct", s_race->polar_perf_pct);
    }

    float port_lay = 0.0f, stbd_lay = 0.0f;
    if (s_race->course.mark_count > 0) {
        const race_mark_t *m = &s_race->course.marks[s_race->course.active_mark_idx];
        race_calc_laylines(m->lat, m->lon, s_race->twd_deg, s_race->opt_upwind_twa, &port_lay, &stbd_lay);
    }
    cJSON *lays = cJSON_AddObjectToObject(root, "laylines");
    if (lays) {
        cJSON_AddNumberToObject(lays, "port_brg", port_lay);
        cJSON_AddNumberToObject(lays, "stbd_brg", stbd_lay);
    }

    cJSON *course = cJSON_AddObjectToObject(root, "course");
    if (course) {
        if (s_race->course.has_start_line) {
            add_mark_obj(course, "pin", "Pin End", s_race->course.start_pin.lat, s_race->course.start_pin.lon);
            add_mark_obj(course, "rc", "RC Boat", s_race->course.start_boat.lat, s_race->course.start_boat.lon);
        }
        if (s_race->course.mark_count > 0) {
            const race_mark_t *m = &s_race->course.marks[s_race->course.active_mark_idx];
            add_mark_obj(course, "windward", m->name, m->lat, m->lon);
            add_mark_obj(course, "active_target", m->name, m->lat, m->lon);
            cJSON_AddStringToObject(course, "active_mark", m->name);
        }
        cJSON_AddNumberToObject(course, "line_len_m", s_race->start_line_len_m);
        cJSON_AddNumberToObject(course, "bias_deg", s_race->start_line_bias_deg);
        cJSON_AddNumberToObject(course, "bias_m", s_race->start_line_bias_m);
        cJSON_AddNumberToObject(course, "own_dist_to_line_m", s_race->own_dist_to_line_m);
        cJSON_AddNumberToObject(course, "own_time_to_burn_s", s_race->own_time_to_burn_s);
    }

    cJSON *fleet = cJSON_AddArrayToObject(root, "fleet");
    for (int i = 0; fleet && i < s_race->fleet_count; i++) {
        const race_boat_t *b = &s_race->fleet[i];
        if (!b->has_pos) continue;
        cJSON *bj = cJSON_CreateObject();
        cJSON_AddNumberToObject(bj, "mmsi", b->mmsi);
        cJSON_AddStringToObject(bj, "sail_no", b->sail_no);
        cJSON_AddStringToObject(bj, "name", b->name[0] ? b->name : "Unknown");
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
        const char *st = b->match_status == RACE_MATCH_SAVING_TIME ? "SAVING TIME"
                       : b->match_status == RACE_MATCH_LOSING_TIME ? "LOSING TIME"
                       : "TIGHT TIE";
        cJSON_AddStringToObject(bj, "status", st);
        cJSON_AddItemToArray(fleet, bj);
    }

    xSemaphoreGive(s_lock);
    return root;
}
