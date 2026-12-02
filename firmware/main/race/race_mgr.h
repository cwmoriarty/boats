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

typedef enum {
    RACE_WIND_BUOY = 1,
    RACE_WIND_STATION = 2,
    RACE_WIND_AIS_MET = 3,
    RACE_WIND_NMEA = 4,
} race_wind_src_t;

void race_mgr_init(void);
void race_mgr_on_ais(const ais_report_t *r);
void race_mgr_on_vessel(const vessel_t *v);
void race_mgr_set_own_mmsi(uint32_t mmsi);
void race_mgr_set_wind(float twd_deg, float tws_kn);
void race_mgr_set_wind_source(float twd_deg, float tws_kn, race_wind_src_t src);
void race_mgr_on_mwv(float angle_deg, float speed_kn, bool is_true);
void race_mgr_update_own_water(float hdg_deg, bool has_hdg, float stw_kn, bool has_stw);
void race_mgr_update_own_gps(double lat, double lon, float sog_kn, bool has_sog, float cog_deg, bool has_cog, int heading_deg);
bool race_mgr_ping_line(const char *end, double lat, double lon, bool use_own_pos);
void race_mgr_start_countdown(int duration_s);
void race_mgr_sync_countdown(int round_to_min);
void race_mgr_toggle_countdown(void);

// Returns a newly allocated cJSON object representing live race telemetry (/api/race).
// Caller owns the returned cJSON* and must call cJSON_Delete().
cJSON *race_mgr_to_json(void);

#ifdef __cplusplus
}
#endif
