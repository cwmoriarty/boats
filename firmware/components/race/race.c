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

    // Own-ship start line metrics
    if (own && own->has_pos && r->start_line_len_m > 5.0f) {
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
