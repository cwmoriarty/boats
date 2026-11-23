// Thread-safe firmware wrapper around the C sailing race handicap engine.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ais.h"
#include "cJSON.h"
#include "race.h"

#ifdef __cplusplus
extern "C" {
#endif

void race_mgr_init(void);
void race_mgr_on_ais(const ais_report_t *r);
void race_mgr_set_own_mmsi(uint32_t mmsi);
void race_mgr_set_wind(float twd_deg, float tws_kn);
bool race_mgr_ping_line(const char *end, double lat, double lon, bool use_own_pos);
void race_mgr_start_countdown(int duration_s);
void race_mgr_sync_countdown(int round_to_min);

// Returns a newly allocated cJSON object representing live race telemetry (/api/race).
// Caller owns the returned cJSON* and must call cJSON_Delete().
cJSON *race_mgr_to_json(void);

#ifdef __cplusplus
}
#endif
