#include "race.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define EARTH_RADIUS_NM  3440.065
#define METERS_PER_NM    1852.0f
#define DEG2RAD(d)       ((double)(d) * M_PI / 180.0)
#define RAD2DEG(r)       ((double)(r) * 180.0 / M_PI)

// Spherical distance between two points in nautical miles
static double dist_nm(double lat1, double lon1, double lat2, double lon2)
{
    double dlat = DEG2RAD(lat2 - lat1);
    double dlon = DEG2RAD(lon2 - lon1);
    double a = sin(dlat / 2.0) * sin(dlat / 2.0) +
               cos(DEG2RAD(lat1)) * cos(DEG2RAD(lat2)) * sin(dlon / 2.0) * sin(dlon / 2.0);
    return 2.0 * EARTH_RADIUS_NM * atan2(sqrt(a), sqrt(1.0 - a));
}

// Great-circle bearing from (lat1, lon1) to (lat2, lon2) in degrees [0, 360)
static double brg_deg(double lat1, double lon1, double lat2, double lon2)
{
    double p1 = DEG2RAD(lat1), p2 = DEG2RAD(lat2);
    double dlon = DEG2RAD(lon2 - lon1);
    double y = sin(dlon) * cos(p2);
    double x = cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dlon);
    double b = RAD2DEG(atan2(y, x));
    return fmod(b + 360.0, 360.0);
}

void race_init(race_session_t *r)
{
    if (!r) return;
    memset(r, 0, sizeof(*r));
    r->state = RACE_STATE_IDLE;
    r->scoring = RACE_SCORING_PHRF_TOD;
    strcpy(r->division, "PHRF Fleet");
}

void race_set_scoring(race_session_t *r, race_scoring_t scoring)
{
    if (!r) return;
    r->scoring = scoring;
}

void race_start_countdown(race_session_t *r, int duration_s, int64_t now_us)
{
    if (!r) return;
    r->state = RACE_STATE_PRESTART;
    r->countdown_total_s = duration_s;
    r->countdown_rem_s = duration_s;
    r->countdown_start_us = now_us;
}

void race_sync_countdown(race_session_t *r, int round_to_min, int64_t now_us)
{
    if (!r || r->state != RACE_STATE_PRESTART) return;
    (void)now_us;
    if (round_to_min <= 0) round_to_min = 1;
    int step_s = round_to_min * 60;
    // Round to nearest minute boundary
    int rem = ((r->countdown_rem_s + (step_s / 2)) / step_s) * step_s;
    if (rem <= 0) rem = step_s;
    r->countdown_rem_s = rem;
}

void race_cancel_countdown(race_session_t *r)
{
    if (!r) return;
    r->state = RACE_STATE_IDLE;
    r->countdown_rem_s = 0;
}

void race_set_start_line(race_session_t *r, double pin_lat, double pin_lon, double boat_lat, double boat_lon)
{
    if (!r) return;
    strcpy(r->course.start_pin.name, "PIN");
    r->course.start_pin.lat = pin_lat;
    r->course.start_pin.lon = pin_lon;
    r->course.start_pin.rounding = RACE_ROUNDING_STARBOARD;

    strcpy(r->course.start_boat.name, "RC");
    r->course.start_boat.lat = boat_lat;
    r->course.start_boat.lon = boat_lon;
    r->course.start_boat.rounding = RACE_ROUNDING_PORT;
}

bool race_add_mark(race_session_t *r, const char *name, double lat, double lon, race_rounding_t rounding, uint32_t aton_mmsi)
{
    if (!r || r->course.mark_count >= RACE_MAX_MARKS) return false;
    race_mark_t *m = &r->course.marks[r->course.mark_count++];
    memset(m, 0, sizeof(*m));
    if (name) strncpy(m->name, name, sizeof(m->name) - 1);
    m->lat = lat;
    m->lon = lon;
    m->rounding = rounding;
    m->aton_mmsi = aton_mmsi;
    return true;
}

void race_clear_marks(race_session_t *r)
{
    if (!r) return;
    r->course.mark_count = 0;
    r->course.active_mark_idx = 0;
}

bool race_set_active_mark(race_session_t *r, int mark_idx)
{
    if (!r || mark_idx < 0 || mark_idx >= r->course.mark_count) return false;
    r->course.active_mark_idx = mark_idx;
    return true;
}

bool race_advance_mark(race_session_t *r)
{
    if (!r || r->course.active_mark_idx + 1 >= r->course.mark_count) return false;
    r->course.active_mark_idx++;
    return true;
}

bool race_add_boat(race_session_t *r, uint32_t mmsi, const char *sail_no, const char *name, const char *boat_model, int16_t phrf)
{
    if (!r || r->fleet_count >= RACE_MAX_FLEET) return false;
    race_boat_t *b = race_find_boat(r, mmsi);
    if (!b) {
        b = &r->fleet[r->fleet_count++];
        memset(b, 0, sizeof(*b));
        b->mmsi = mmsi;
    }
    if (sail_no) strncpy(b->sail_no, sail_no, sizeof(b->sail_no) - 1);
    if (name) strncpy(b->name, name, sizeof(b->name) - 1);
    if (boat_model) strncpy(b->boat_model, boat_model, sizeof(b->boat_model) - 1);
    b->phrf = phrf;
    b->tcf = race_calc_phrf_tot_factor(phrf, 650.0f, 550.0f);
    b->is_own_ship = (mmsi == r->own_mmsi && mmsi != 0);
    return true;
}

void race_set_own_mmsi(race_session_t *r, uint32_t mmsi)
{
    if (!r) return;
    r->own_mmsi = mmsi;
    for (int i = 0; i < r->fleet_count; i++) {
        r->fleet[i].is_own_ship = (r->fleet[i].mmsi == mmsi && mmsi != 0);
    }
}

race_boat_t *race_find_boat(race_session_t *r, uint32_t mmsi)
{
    if (!r || mmsi == 0) return NULL;
    for (int i = 0; i < r->fleet_count; i++) {
        if (r->fleet[i].mmsi == mmsi) return &r->fleet[i];
    }
    return NULL;
}

const race_boat_t *race_get_own_boat(const race_session_t *r)
{
    if (!r || r->own_mmsi == 0) return NULL;
    for (int i = 0; i < r->fleet_count; i++) {
        if (r->fleet[i].is_own_ship) return &r->fleet[i];
    }
    return NULL;
}

void race_update_boat_telemetry(race_session_t *r, uint32_t mmsi, double lat, double lon, float sog_kn, float cog_deg, uint16_t heading, int64_t now_us)
{
    if (!r || mmsi == 0) return;
    race_boat_t *b = race_find_boat(r, mmsi);
    if (!b) {
        // Automatically add unknown boats heard nearby
        if (!race_add_boat(r, mmsi, "", "", "", 100)) return;
        b = race_find_boat(r, mmsi);
        if (!b) return;
    }
    b->lat = lat;
    b->lon = lon;
    b->sog_kn = sog_kn;
    b->cog_deg = cog_deg;
    b->heading = heading;
    b->has_pos = true;
    b->last_heard_us = now_us;
}

void race_set_wind(race_session_t *r, float twd_deg, float tws_kn)
{
    if (!r) return;
    r->twd_deg = fmodf(twd_deg + 360.0f, 360.0f);
    r->tws_kn = tws_kn;
}

float race_calc_vmc(float sog_kn, float cog_deg, float brg_deg)
{
    float diff_rad = (float)DEG2RAD(cog_deg - brg_deg);
    return sog_kn * cosf(diff_rad);
}

// True = Starboard tack (wind over starboard side, port sails, right of way)
// False = Port tack
bool race_calc_starboard_tack(float cog_deg, float twd_deg)
{
    float rel = fmodf(cog_deg - twd_deg + 360.0f, 360.0f);
    // When sailing roughly upwind or across the wind:
    // rel in (0, 180) means heading is right of wind origin -> wind hits port side -> Port tack!
    // rel in (180, 360) means heading is left of wind origin -> wind hits starboard side -> Starboard tack!
    return (rel >= 180.0f && rel < 360.0f);
}

float race_calc_phrf_tot_factor(int16_t phrf, float a, float b)
{
    if (a <= 0.0f) a = 650.0f;
    if (b <= 0.0f) b = 550.0f;
    float denom = b + (float)phrf;
    if (denom <= 0.1f) denom = 0.1f;
    return a / denom;
}

// Computes projected corrected time delta in seconds between own ship and a competitor.
// Returns:
//   Positive (+) = Own ship is saving its time / leading on corrected time
//   Negative (-) = Competitor is winning on corrected time
float race_calc_phrf_tod_delta(int16_t own_phrf, int16_t comp_phrf, float dist_rem_nm,
                              float own_sog_kn, float comp_sog_kn, float own_dtm_nm, float comp_dtm_nm)
{
    if (own_sog_kn < 0.2f) own_sog_kn = 0.2f;
    if (comp_sog_kn < 0.2f) comp_sog_kn = 0.2f;
    if (dist_rem_nm < 0.01f) dist_rem_nm = (own_dtm_nm + comp_dtm_nm) / 2.0f;
    if (dist_rem_nm < 0.01f) dist_rem_nm = 0.01f;

    // Time allowance owed (in seconds) over remaining distance:
    // If comp_phrf > own_phrf, comp is slower, so own boat owes them time (positive allowance).
    float time_allowance_s = (float)(comp_phrf - own_phrf) * dist_rem_nm;

    // Projected time to reach mark at current speed (in seconds):
    float own_time_s = (own_dtm_nm / own_sog_kn) * 3600.0f;
    float comp_time_s = (comp_dtm_nm / comp_sog_kn) * 3600.0f;

    // Water time lead: positive if competitor takes longer to reach mark
    float water_lead_s = comp_time_s - own_time_s;

    // Corrected lead = water lead minus time owed to competitor
    return water_lead_s - time_allowance_s;
}

// Start line bias and advantage calculations
void race_calc_line_bias(double pin_lat, double pin_lon, double boat_lat, double boat_lon, float twd_deg,
                        float *line_len_m, float *bias_deg, float *bias_m, bool *pin_favored)
{
    if (!line_len_m || !bias_deg || !bias_m) return;
    double len_nm = dist_nm(boat_lat, boat_lon, pin_lat, pin_lon);
    *line_len_m = (float)(len_nm * METERS_PER_NM);

    if (*line_len_m < 1.0f) {
        *bias_deg = 0.0f;
        *bias_m = 0.0f;
        if (pin_favored) *pin_favored = false;
        return;
    }

    // Line bearing: RC boat to Pin
    double line_brg = brg_deg(boat_lat, boat_lon, pin_lat, pin_lon);
    // Square angle perpendicular to line pointing upwind (90 deg to right of RC->Pin)
    double square_angle = fmod(line_brg + 90.0 + 360.0, 360.0);

    // Wind shift relative to perpendicular:
    double diff = fmod((double)twd_deg - square_angle + 540.0, 360.0) - 180.0;
    *bias_deg = (float)fabs(diff);
    *bias_m = *line_len_m * sinf((float)fabs(DEG2RAD(diff)));
    if (pin_favored) {
        *pin_favored = (diff > 0.0);
    }
}

// Computes perpendicular distance to start line segment in meters and OCS status
float race_calc_dist_to_line(double pin_lat, double pin_lon, double boat_lat, double boat_lon,
                            double own_lat, double own_lon, bool *is_ocs)
{
    double mid_lat = (boat_lat + pin_lat) / 2.0;
    double cos_lat = cos(DEG2RAD(mid_lat));

    // Convert to local tangent plane (meters) with RC boat as origin (0,0)
    // x = East, y = North
    double lx = (pin_lon - boat_lon) * DEG2RAD(1.0) * EARTH_RADIUS_NM * METERS_PER_NM * cos_lat;
    double ly = (pin_lat - boat_lat) * DEG2RAD(1.0) * EARTH_RADIUS_NM * METERS_PER_NM;
    double line_len = sqrt(lx * lx + ly * ly);

    if (line_len < 1.0) {
        if (is_ocs) *is_ocs = false;
        return 0.0f;
    }

    double tx = lx / line_len;
    double ty = ly / line_len;

    // Normal pointing towards course side (upwind, 90 deg clockwise from RC->Pin)
    double nx = ty;
    double ny = -tx;

    // Boat relative to RC
    double bx = (own_lon - boat_lon) * DEG2RAD(1.0) * EARTH_RADIUS_NM * METERS_PER_NM * cos_lat;
    double by = (own_lat - boat_lat) * DEG2RAD(1.0) * EARTH_RADIUS_NM * METERS_PER_NM;

    // Position along line tangent (0 = RC, line_len = Pin)
    double s = bx * tx + by * ty;
    // Perpendicular distance to line (positive = pre-start, negative = OCS)
    double d_perp = -(bx * nx + by * ny);

    bool ocs = (d_perp < 0.0);
    if (is_ocs) *is_ocs = ocs;

    // Distance to line segment
    if (s >= 0.0 && s <= line_len) {
        return (float)fabs(d_perp);
    } else if (s < 0.0) {
        // Outside RC boat end
        return (float)sqrt(s * s + d_perp * d_perp);
    } else {
        // Outside Pin end
        double ds = s - line_len;
        return (float)sqrt(ds * ds + d_perp * d_perp);
    }
}

// Computes Time to Burn in seconds (+ early/burn time, - late/accelerate)
float race_calc_time_to_burn(float dist_to_line_m, float sog_kn, int countdown_rem_s)
{
    float sog_ms = sog_kn * 0.514444f;
    if (sog_ms < 0.2f) {
        return (float)countdown_rem_s;
    }
    float time_to_line_s = dist_to_line_m / sog_ms;
    return (float)countdown_rem_s - time_to_line_s;
}

void race_ping_start_pin(race_session_t *r, double lat, double lon)
{
    if (!r) return;
    strcpy(r->course.start_pin.name, "PIN");
    r->course.start_pin.lat = lat;
    r->course.start_pin.lon = lon;
    r->course.start_pin.rounding = RACE_ROUNDING_STARBOARD;
}

void race_ping_start_boat(race_session_t *r, double lat, double lon)
{
    if (!r) return;
    strcpy(r->course.start_boat.name, "RC");
    r->course.start_boat.lat = lat;
    r->course.start_boat.lon = lon;
    r->course.start_boat.rounding = RACE_ROUNDING_PORT;
}

// 2D Polar Performance Matrix (7 TWS columns x 12 TWA rows)
static const float POLAR_TWS_GRID[7] = { 6.0f, 8.0f, 10.0f, 12.0f, 14.0f, 16.0f, 20.0f };
static const float POLAR_TWA_GRID[12] = { 35.0f, 40.0f, 45.0f, 52.0f, 60.0f, 75.0f, 90.0f, 110.0f, 120.0f, 135.0f, 150.0f, 165.0f };
static const float POLAR_SPEED_GRID[7][12] = {
    { 4.1f, 4.8f, 5.2f, 5.5f, 5.8f, 6.0f, 6.0f, 5.9f, 5.6f, 5.0f, 4.3f, 3.6f }, // 6 kn
    { 5.1f, 5.8f, 6.2f, 6.5f, 6.8f, 7.0f, 7.0f, 6.9f, 6.6f, 6.1f, 5.4f, 4.6f }, // 8 kn
    { 5.7f, 6.4f, 6.8f, 7.1f, 7.4f, 7.6f, 7.7f, 7.6f, 7.4f, 6.9f, 6.3f, 5.5f }, // 10 kn
    { 6.0f, 6.7f, 7.1f, 7.4f, 7.7f, 7.9f, 8.1f, 8.1f, 8.0f, 7.6f, 7.0f, 6.3f }, // 12 kn
    { 6.2f, 6.9f, 7.3f, 7.6f, 7.9f, 8.2f, 8.4f, 8.5f, 8.4f, 8.1f, 7.6f, 6.9f }, // 14 kn
    { 6.3f, 7.0f, 7.4f, 7.7f, 8.0f, 8.4f, 8.7f, 8.9f, 8.8f, 8.5f, 8.1f, 7.5f }, // 16 kn
    { 6.4f, 7.1f, 7.5f, 7.8f, 8.2f, 8.6f, 9.1f, 9.4f, 9.5f, 9.3f, 8.9f, 8.3f }, // 20 kn
};

float race_calc_target_speed(float tws_kn, float twa_deg)
{
    float tws = fmaxf(6.0f, fminf(20.0f, tws_kn));
    float twa = fmaxf(35.0f, fminf(165.0f, fabsf(twa_deg)));

    int si = 0;
    while (si < 5 && POLAR_TWS_GRID[si + 1] <= tws) si++;
    int ai = 0;
    while (ai < 10 && POLAR_TWA_GRID[ai + 1] <= twa) ai++;

    float u = (tws - POLAR_TWS_GRID[si]) / (POLAR_TWS_GRID[si + 1] - POLAR_TWS_GRID[si]);
    float v = (twa - POLAR_TWA_GRID[ai]) / (POLAR_TWA_GRID[ai + 1] - POLAR_TWA_GRID[ai]);

    float p00 = POLAR_SPEED_GRID[si][ai];
    float p01 = POLAR_SPEED_GRID[si][ai + 1];
    float p10 = POLAR_SPEED_GRID[si + 1][ai];
    float p11 = POLAR_SPEED_GRID[si + 1][ai + 1];

    return (1.0f - u) * ((1.0f - v) * p00 + v * p01) + u * ((1.0f - v) * p10 + v * p11);
}

void race_calc_target_vmg_angles(float tws_kn, float *opt_upwind_twa, float *opt_downwind_twa, float *target_sog)
{
    float tws = fmaxf(4.0f, fminf(30.0f, tws_kn));
    float up_twa = 44.5f - (tws * 0.22f);
    float dn_twa = 142.0f + (tws * 0.75f);
    if (up_twa < 38.0f) up_twa = 38.0f;
    if (dn_twa > 165.0f) dn_twa = 165.0f;

    if (opt_upwind_twa) *opt_upwind_twa = up_twa;
    if (opt_downwind_twa) *opt_downwind_twa = dn_twa;
    if (target_sog) *target_sog = race_calc_target_speed(tws, up_twa);
}

void race_calc_laylines(double mark_lat, double mark_lon, float twd_deg, float opt_twa_deg,
                        float *port_layline_brg, float *stbd_layline_brg)
{
    (void)mark_lat; (void)mark_lon;
    if (opt_twa_deg < 25.0f) opt_twa_deg = 42.0f;
    // Approach bearing from open water towards mark:
    // Starboard tack boat approaches heading (TWD + 180 + opt_twa)
    // Port tack boat approaches heading (TWD + 180 - opt_twa)
    if (port_layline_brg) {
        *port_layline_brg = fmodf(twd_deg + 180.0f - opt_twa_deg + 720.0f, 360.0f);
    }
    if (stbd_layline_brg) {
        *stbd_layline_brg = fmodf(twd_deg + 180.0f + opt_twa_deg + 720.0f, 360.0f);
    }
}

void race_calc_current(float sog_kn, float cog_deg, float stw_kn, float hdg_deg,
                       float *set_deg, float *drift_kn)
{
    double cog_rad = DEG2RAD(cog_deg);
    double hdg_rad = DEG2RAD(hdg_deg);

    double gx = sog_kn * sin(cog_rad);
    double gy = sog_kn * cos(cog_rad);

    double wx = stw_kn * sin(hdg_rad);
    double wy = stw_kn * cos(hdg_rad);

    double cx = gx - wx;
    double cy = gy - wy;

    double drift = sqrt(cx * cx + cy * cy);
    double set = atan2(cx, cy) * (180.0 / M_PI);
    set = fmod(set + 360.0, 360.0);

    if (drift_kn) *drift_kn = (float)drift;
    if (set_deg) *set_deg = (float)set;
}

void race_calc_cpa(double own_lat, double own_lon, float own_sog_kn, float own_cog_deg,
                   double tgt_lat, double tgt_lon, float tgt_sog_kn, float tgt_cog_deg,
                   float *cpa_nm, float *tcpa_s)
{
    double mid_lat = (own_lat + tgt_lat) * 0.5;
    double cos_lat = cos(DEG2RAD(mid_lat));

    double dx = (tgt_lon - own_lon) * 60.0 * cos_lat;
    double dy = (tgt_lat - own_lat) * 60.0;
    double dist = sqrt(dx * dx + dy * dy);

    double vx_own = own_sog_kn * sin(DEG2RAD(own_cog_deg));
    double vy_own = own_sog_kn * cos(DEG2RAD(own_cog_deg));

    double vx_tgt = tgt_sog_kn * sin(DEG2RAD(tgt_cog_deg));
    double vy_tgt = tgt_sog_kn * cos(DEG2RAD(tgt_cog_deg));

    double vx_rel = vx_tgt - vx_own;
    double vy_rel = vy_tgt - vy_own;
    double v_rel_sq = vx_rel * vx_rel + vy_rel * vy_rel;

    if (v_rel_sq < 0.0001) {
        if (cpa_nm) *cpa_nm = (float)dist;
        if (tcpa_s) *tcpa_s = 0.0f;
        return;
    }

    double t_hours = -(dx * vx_rel + dy * vy_rel) / v_rel_sq;
    if (t_hours < 0.0) {
        if (cpa_nm) *cpa_nm = (float)dist;
        if (tcpa_s) *tcpa_s = 0.0f;
    } else {
        double cpa_x = dx + vx_rel * t_hours;
        double cpa_y = dy + vy_rel * t_hours;
        if (cpa_nm) *cpa_nm = (float)sqrt(cpa_x * cpa_x + cpa_y * cpa_y);
        if (tcpa_s) *tcpa_s = (float)(t_hours * 3600.0);
    }
}

float race_calc_irc_factor(float irc_rating)
{
    if (irc_rating < 0.5f || irc_rating > 2.0f) return 1.0f;
    return irc_rating;
}

float race_calc_orc_factor(float gph_rating, float tws_kn)
{
    if (gph_rating < 300.0f || gph_rating > 1200.0f) return 1.0f;
    float base_tcf = 600.0f / gph_rating;
    if (tws_kn < 9.0f) base_tcf *= 0.98f;
    else if (tws_kn > 15.0f) base_tcf *= 1.02f;
    return base_tcf;
}

static int compare_rank(const void *a, const void *b)
{
    const race_boat_t *ba = (const race_boat_t *)a;
    const race_boat_t *bb = (const race_boat_t *)b;
    // Higher corrected_delta_s means doing better relative to baseline
    if (ba->corrected_delta_s > bb->corrected_delta_s) return -1;
    if (ba->corrected_delta_s < bb->corrected_delta_s) return 1;
    return 0;
}

void race_recompute(race_session_t *r, int64_t now_us)
{
    if (!r) return;

    // Update countdown
    if (r->state == RACE_STATE_PRESTART) {
        int elapsed_s = (int)((now_us - r->countdown_start_us) / 1000000LL);
        int rem = r->countdown_total_s - elapsed_s;
        if (rem <= 0) {
            r->countdown_rem_s = 0;
            r->state = RACE_STATE_RACING;
            r->race_start_us = now_us;
        } else {
            r->countdown_rem_s = rem;
        }
    }

    // Start line calculations
    if (fabs(r->course.start_pin.lat) > 0.001 && fabs(r->course.start_boat.lat) > 0.001) {
        bool pin_fav = false;
        race_calc_line_bias(r->course.start_pin.lat, r->course.start_pin.lon,
                           r->course.start_boat.lat, r->course.start_boat.lon,
                           r->twd_deg,
                           &r->start_line_len_m, &r->start_line_bias_deg, &r->start_line_bias_m, &pin_fav);
    }

    // Wind trend / median tracking
    if (r->twd_median_deg < 0.1f) {
        r->twd_median_deg = r->twd_deg;
    } else {
        float wdiff = fmodf(r->twd_deg - r->twd_median_deg + 540.0f, 360.0f) - 180.0f;
        r->twd_median_deg = fmodf(r->twd_median_deg + (wdiff * 0.02f) + 360.0f, 360.0f);
    }
    r->twd_shift_deg = fmodf(r->twd_deg - r->twd_median_deg + 540.0f, 360.0f) - 180.0f;

    // Target mark
    double mark_lat = 0, mark_lon = 0;
    bool has_mark = false;
    if (r->course.mark_count > 0 && r->course.active_mark_idx < r->course.mark_count) {
        mark_lat = r->course.marks[r->course.active_mark_idx].lat;
        mark_lon = r->course.marks[r->course.active_mark_idx].lon;
        has_mark = true;
    }

    // Own ship lookup
    race_boat_t *own = NULL;
    for (int i = 0; i < r->fleet_count; i++) {
        if (r->fleet[i].is_own_ship) {
            own = &r->fleet[i];
            break;
        }
    }

    // Auto mark-advance when rounding waypoint within ~46m (0.025 nm)
    if (own && own->has_pos && has_mark && r->state == RACE_STATE_RACING) {
        float d_mark = (float)dist_nm(own->lat, own->lon, mark_lat, mark_lon);
        if (d_mark < 0.025f) {
            race_advance_mark(r);
            if (r->course.active_mark_idx < r->course.mark_count) {
                mark_lat = r->course.marks[r->course.active_mark_idx].lat;
                mark_lon = r->course.marks[r->course.active_mark_idx].lon;
            }
        }
    }

    // Per-boat metrics
    for (int i = 0; i < r->fleet_count; i++) {
        race_boat_t *b = &r->fleet[i];
        if (!b->has_pos) continue;

        if (has_mark) {
            b->dtm_nm = (float)dist_nm(b->lat, b->lon, mark_lat, mark_lon);
            b->brg_deg = (float)brg_deg(b->lat, b->lon, mark_lat, mark_lon);
            b->vmc_kn = race_calc_vmc(b->sog_kn, b->cog_deg, b->brg_deg);
        } else {
            b->dtm_nm = 0;
            b->brg_deg = 0;
            b->vmc_kn = b->sog_kn;
        }

        b->starboard_tack = race_calc_starboard_tack(b->cog_deg, r->twd_deg);
    }

    // Own-ship start line metrics, polar targets, current & CPA
    if (own && own->has_pos) {
        race_calc_target_vmg_angles(r->tws_kn, &r->opt_upwind_twa, &r->opt_downwind_twa, NULL);
        float twa = fabsf(fmodf(own->cog_deg - r->twd_deg + 540.0f, 360.0f) - 180.0f);
        r->target_sog_kn = race_calc_target_speed(r->tws_kn, twa);
        if (r->target_sog_kn > 0.5f) {
            r->polar_perf_pct = (own->sog_kn / r->target_sog_kn) * 100.0f;
        } else {
            r->polar_perf_pct = 100.0f;
        }

        float hdg = (own->heading > 0 && own->heading <= 360) ? (float)own->heading : own->cog_deg;
        race_calc_current(own->sog_kn, own->cog_deg, own->sog_kn * 0.98f, hdg, &r->set_deg, &r->drift_kn);

        if (r->start_line_len_m > 5.0f) {
            bool is_ocs = false;
            float d_line = race_calc_dist_to_line(r->course.start_pin.lat, r->course.start_pin.lon,
                                                 r->course.start_boat.lat, r->course.start_boat.lon,
                                                 own->lat, own->lon, &is_ocs);
            r->own_dist_to_line_m = is_ocs ? -d_line : d_line;

            if (r->state == RACE_STATE_PRESTART) {
                r->own_time_to_burn_s = race_calc_time_to_burn(d_line, own->sog_kn, r->countdown_rem_s);
            } else {
                r->own_time_to_burn_s = 0.0f;
            }
        }

        // Safety CPA / TCPA against all vessels
        for (int i = 0; i < r->fleet_count; i++) {
            race_boat_t *b = &r->fleet[i];
            if (b == own || !b->has_pos) continue;

            race_calc_cpa(own->lat, own->lon, own->sog_kn, own->cog_deg,
                          b->lat, b->lon, b->sog_kn, b->cog_deg,
                          &b->cpa_dist_nm, &b->tcpa_s);
            b->is_collision_hazard = (b->cpa_dist_nm < 0.25f && b->tcpa_s > 0.0f && b->tcpa_s < 900.0f);
        }
    }

    // Compute handicap deltas relative to own boat
    if (own && own->has_pos) {
        own->dist_delta_m = 0.0f;
        own->time_owed_s = 0.0f;
        own->corrected_delta_s = 0.0f;
        own->match_status = RACE_MATCH_TIE;

        for (int i = 0; i < r->fleet_count; i++) {
            race_boat_t *b = &r->fleet[i];
            if (b == own || !b->has_pos) continue;

            // Distance delta along course axis (positive = own boat ahead of competitor)
            b->dist_delta_m = (b->dtm_nm - own->dtm_nm) * METERS_PER_NM;

            // Time owed: positive = own boat owes competitor time
            float dist_rem_nm = (own->dtm_nm + b->dtm_nm) / 2.0f;
            b->time_owed_s = (float)(b->phrf - own->phrf) * dist_rem_nm;

            if (r->scoring == RACE_SCORING_PHRF_TOD) {
                b->corrected_delta_s = race_calc_phrf_tod_delta(
                    own->phrf, b->phrf, dist_rem_nm,
                    own->sog_kn, b->sog_kn, own->dtm_nm, b->dtm_nm
                );
            } else if (r->scoring == RACE_SCORING_IRC) {
                float own_tcf = race_calc_irc_factor(own->tcf);
                float comp_tcf = race_calc_irc_factor(b->tcf);
                float own_sog = own->sog_kn > 0.2f ? own->sog_kn : 0.2f;
                float comp_sog = b->sog_kn > 0.2f ? b->sog_kn : 0.2f;
                float own_proj_s = (own->dtm_nm / own_sog) * 3600.0f * own_tcf;
                float comp_proj_s = (b->dtm_nm / comp_sog) * 3600.0f * comp_tcf;
                b->corrected_delta_s = comp_proj_s - own_proj_s;
            } else if (r->scoring == RACE_SCORING_ORC_TRIPLE) {
                float own_tcf = race_calc_orc_factor((float)own->phrf * 4.0f + 250.0f, r->tws_kn);
                float comp_tcf = race_calc_orc_factor((float)b->phrf * 4.0f + 250.0f, r->tws_kn);
                float own_sog = own->sog_kn > 0.2f ? own->sog_kn : 0.2f;
                float comp_sog = b->sog_kn > 0.2f ? b->sog_kn : 0.2f;
                float own_proj_s = (own->dtm_nm / own_sog) * 3600.0f * own_tcf;
                float comp_proj_s = (b->dtm_nm / comp_sog) * 3600.0f * comp_tcf;
                b->corrected_delta_s = comp_proj_s - own_proj_s;
            } else {
                // Time-on-Time calculation
                float own_tcf = own->tcf > 0.01f ? own->tcf : 1.0f;
                float comp_tcf = b->tcf > 0.01f ? b->tcf : 1.0f;
                float own_sog = own->sog_kn > 0.2f ? own->sog_kn : 0.2f;
                float comp_sog = b->sog_kn > 0.2f ? b->sog_kn : 0.2f;

                float own_proj_s = (own->dtm_nm / own_sog) * 3600.0f * own_tcf;
                float comp_proj_s = (b->dtm_nm / comp_sog) * 3600.0f * comp_tcf;
                b->corrected_delta_s = comp_proj_s - own_proj_s;
            }

            if (b->corrected_delta_s > 15.0f) {
                b->match_status = RACE_MATCH_SAVING_TIME; // Own ship is saving time against them!
            } else if (b->corrected_delta_s < -15.0f) {
                b->match_status = RACE_MATCH_LOSING_TIME; // Competitor is winning on handicap
            } else {
                b->match_status = RACE_MATCH_TIE;
            }
        }

        // Rank the fleet based on corrected delta
        race_boat_t sorted[RACE_MAX_FLEET];
        int count = 0;
        for (int i = 0; i < r->fleet_count; i++) {
            if (r->fleet[i].has_pos) {
                sorted[count++] = r->fleet[i];
            }
        }
        qsort(sorted, count, sizeof(sorted[0]), compare_rank);
        for (int rank = 1; rank <= count; rank++) {
            race_boat_t *orig = race_find_boat(r, sorted[rank - 1].mmsi);
            if (orig) orig->rank = rank;
        }
    }
}
