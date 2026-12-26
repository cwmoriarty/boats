// Thread-safe firmware wrapper around the C sailing race handicap engine.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ais.h"
#include "cJSON.h"
#include "race.h"
#include "vessel_db.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RACE_TRACK_MAX 1800

typedef enum {
    RACE_WIND_BUOY = 1,
    RACE_WIND_STATION = 2,
    RACE_WIND_AIS_MET = 3,
    RACE_WIND_NMEA = 4,
    RACE_WIND_SIGNALK = 5,
} race_wind_src_t;

typedef struct {
    uint32_t epoch_s;
    float lat;
    float lon;
    float sog_kn;
    float vmc_kn;
    uint16_t cog_deg;
    uint16_t twd_deg;
    uint8_t starboard_tack;
    uint8_t mark_idx;
} race_track_pt_t;

typedef struct {
    uint32_t samples;
    uint32_t duration_s;
    uint16_t tacks;
    uint16_t gybes;
    float dist_nm;
    float avg_sog_kn;
    float max_sog_kn;
    float avg_vmc_kn;
    float avg_polar_pct;
} race_debrief_t;

void race_mgr_init(void);
void race_mgr_on_ais(const ais_report_t *r);
void race_mgr_on_vessel(const vessel_t *v);
void race_mgr_set_own_mmsi(uint32_t mmsi);
void race_mgr_set_wind(float twd_deg, float tws_kn);
void race_mgr_set_wind_source(float twd_deg, float tws_kn, race_wind_src_t src);
void race_mgr_on_mwv(float angle_deg, float speed_kn, bool is_true);
void race_mgr_update_own_water(float hdg_deg, bool has_hdg, float stw_kn, bool has_stw);
void race_mgr_update_own_motion(float sog_kn, bool has_sog, float cog_deg, bool has_cog, int heading_deg);
void race_mgr_update_own_gps(double lat, double lon, float sog_kn, bool has_sog, float cog_deg, bool has_cog, int heading_deg);
bool race_mgr_ping_line(const char *end, double lat, double lon, bool use_own_pos);
void race_mgr_start_countdown(int duration_s);
void race_mgr_sync_countdown(int round_to_min);
void race_mgr_toggle_countdown(void);
void race_mgr_stop(void);

// Multi-leg courses, custom polars, scratch-sheet import, snapshots, and debrief/GPX
bool race_mgr_get_snapshot(race_session_t *out);
uint32_t race_mgr_generation(void);
bool race_mgr_set_waypoints(const race_mark_t *marks, int count, int active_idx);
int race_mgr_step_mark(int delta);
int race_mgr_import_scratch(const char *csv, bool replace_non_own);
bool race_mgr_set_polar_csv(const char *csv, const char *boat_class);
void race_mgr_reset_polar(void);
void race_mgr_get_debrief(race_debrief_t *out);
void race_mgr_reset_track(void);
int race_mgr_copy_track(race_track_pt_t *out, int max_pts);
cJSON *race_mgr_debrief_to_json(void);

// Returns a newly allocated cJSON object representing live race telemetry (/api/race).
// Caller owns the returned cJSON* and must call cJSON_Delete().
cJSON *race_mgr_to_json(void);

// Returns a newly strdup'd serialized JSON string for /api/race, backed by a
// generation-keyed cache so multi-crew polling avoids redundant recomputes and
// cJSON serialization. Caller must free() the returned pointer.
char *race_mgr_dup_json_cached(void);

#ifdef __cplusplus
}
#endif
