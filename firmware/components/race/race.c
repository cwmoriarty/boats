#include "race.h"

#include <ctype.h>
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

static float norm_deg_f(float deg)
{
    if (!isfinite(deg)) return 0.0f;
    float d = fmodf(deg, 360.0f);
    if (d < 0.0f) d += 360.0f;
    return d;
}

static double wrap_dlon(double dlon_deg)
{
    double d = fmod(dlon_deg + 540.0, 360.0) - 180.0;
    return d;
}

// Spherical distance between two points in nautical miles
static double dist_nm(double lat1, double lon1, double lat2, double lon2)
{
    double dlat = DEG2RAD(lat2 - lat1);
    double dlon = DEG2RAD(wrap_dlon(lon2 - lon1));
    double a = sin(dlat / 2.0) * sin(dlat / 2.0) +
               cos(DEG2RAD(lat1)) * cos(DEG2RAD(lat2)) * sin(dlon / 2.0) * sin(dlon / 2.0);
    if (a < 0.0) a = 0.0;
    if (a > 1.0) a = 1.0;
    return 2.0 * EARTH_RADIUS_NM * atan2(sqrt(a), sqrt(1.0 - a));
}

// Great-circle bearing from (lat1, lon1) to (lat2, lon2) in degrees [0, 360)
static double brg_deg(double lat1, double lon1, double lat2, double lon2)
{
    double p1 = DEG2RAD(lat1), p2 = DEG2RAD(lat2);
    double dlon = DEG2RAD(wrap_dlon(lon2 - lon1));
    double y = sin(dlon) * cos(p2);
    double x = cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dlon);
    double b = RAD2DEG(atan2(y, x));
    b = fmod(b, 360.0);
    if (b < 0.0) b += 360.0;
    return b;
}

void race_init(race_session_t *r)
{
    if (!r) return;
    memset(r, 0, sizeof(*r));
    r->state = RACE_STATE_IDLE;
    r->scoring = RACE_SCORING_PHRF_TOD;
    snprintf(r->division, sizeof(r->division), "%s", "PHRF Fleet");
}

void race_set_scoring(race_session_t *r, race_scoring_t scoring)
{
    if (!r) return;
    r->scoring = scoring;
}

void race_start_countdown(race_session_t *r, int duration_s, int64_t now_us)
{
    if (!r) return;
    if (duration_s < 0) duration_s = 0;
    r->state = RACE_STATE_PRESTART;
    r->countdown_total_s = duration_s;
    r->countdown_rem_s = duration_s;
    r->countdown_start_us = now_us;
}

void race_sync_countdown(race_session_t *r, int round_to_min, int64_t now_us)
{
    if (!r) return;
    if (round_to_min <= 0) round_to_min = 1;
    if (r->state == RACE_STATE_IDLE) {
        race_start_countdown(r, 300, now_us);
        return;
    }
    if (r->state != RACE_STATE_PRESTART) return;
    int step_s = round_to_min * 60;
    // Recompute current remaining time at now_us first before rounding
    int elapsed_s = (now_us >= r->countdown_start_us)
                        ? (int)((now_us - r->countdown_start_us) / 1000000LL)
                        : 0;
    int cur_rem = r->countdown_total_s - elapsed_s;
    if (cur_rem < 0) cur_rem = 0;
    // Round to nearest minute boundary and reset anchor so recompute stays synced
    int rem = ((cur_rem + (step_s / 2)) / step_s) * step_s;
    if (rem <= 0) rem = step_s;
    r->countdown_total_s = rem;
    r->countdown_rem_s = rem;
    r->countdown_start_us = now_us;
}

void race_cancel_countdown(race_session_t *r)
{
    if (!r) return;
    r->state = RACE_STATE_IDLE;
    r->countdown_total_s = 0;
    r->countdown_rem_s = 0;
}

void race_set_start_line(race_session_t *r, double pin_lat, double pin_lon, double boat_lat, double boat_lon)
{
    if (!r) return;
    snprintf(r->course.start_pin.name, sizeof(r->course.start_pin.name), "%s", "PIN");
    r->course.start_pin.lat = pin_lat;
    r->course.start_pin.lon = pin_lon;
    r->course.start_pin.rounding = RACE_ROUNDING_STARBOARD;

    snprintf(r->course.start_boat.name, sizeof(r->course.start_boat.name), "%s", "RC");
    r->course.start_boat.lat = boat_lat;
    r->course.start_boat.lon = boat_lon;
    r->course.start_boat.rounding = RACE_ROUNDING_PORT;
    r->course.has_start_pin = true;
    r->course.has_start_boat = true;
    r->course.has_start_line = true;
}

bool race_add_mark(race_session_t *r, const char *name, double lat, double lon, race_rounding_t rounding, uint32_t aton_mmsi)
{
    if (!r || r->course.mark_count >= RACE_MAX_MARKS) return false;
    race_mark_t *m = &r->course.marks[r->course.mark_count++];
    memset(m, 0, sizeof(*m));
    if (name) snprintf(m->name, sizeof(m->name), "%s", name);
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
    if (!r || r->course.mark_count <= 0) return false;
    if (r->course.active_mark_idx + 1 >= r->course.mark_count) {
        if (r->state == RACE_STATE_RACING) {
            r->state = RACE_STATE_FINISHED;
        }
        return false;
    }
    r->course.active_mark_idx++;
    return true;
}

bool race_step_mark(race_session_t *r, int delta)
{
    if (!r || r->course.mark_count <= 0) return false;
    int next = r->course.active_mark_idx + delta;
    if (next < 0) next = 0;
    if (next >= r->course.mark_count) next = r->course.mark_count - 1;
    bool changed = (next != r->course.active_mark_idx);
    r->course.active_mark_idx = next;
    return changed;
}

float race_course_total_nm(const race_session_t *r)
{
    if (!r || r->course.mark_count <= 0) return 0.0f;
    double sum = 0.0;
    if (r->course.has_start_line) {
        double mid_lat = (r->course.start_pin.lat + r->course.start_boat.lat) * 0.5;
        double mid_lon = r->course.start_boat.lon + wrap_dlon(r->course.start_pin.lon - r->course.start_boat.lon) * 0.5;
        sum += dist_nm(mid_lat, mid_lon, r->course.marks[0].lat, r->course.marks[0].lon);
    }
    for (int i = 1; i < r->course.mark_count; i++) {
        sum += dist_nm(r->course.marks[i - 1].lat, r->course.marks[i - 1].lon,
                       r->course.marks[i].lat, r->course.marks[i].lon);
    }
    return (float)sum;
}

float race_course_remaining_tail_nm(const race_session_t *r)
{
    if (!r || r->course.mark_count <= 1) return 0.0f;
    int idx = r->course.active_mark_idx;
    if (idx < 0) idx = 0;
    if (idx >= r->course.mark_count - 1) return 0.0f;
    double tail = 0.0;
    for (int i = idx + 1; i < r->course.mark_count; i++) {
        tail += dist_nm(r->course.marks[i - 1].lat, r->course.marks[i - 1].lon,
                        r->course.marks[i].lat, r->course.marks[i].lon);
    }
    return (float)tail;
}

#define SCRATCH_SYNTH_BASE 369900000u
#define SCRATCH_SYNTH_SPAN 89999u

static void trim_inplace(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    size_t len = strlen(p);
    while (len > 0 && isspace((unsigned char)p[len - 1])) len--;
    if (len >= 2 && ((p[0] == '"' && p[len - 1] == '"') || (p[0] == '\'' && p[len - 1] == '\''))) {
        p++;
        len -= 2;
        while (*p && len > 0 && isspace((unsigned char)*p)) { p++; len--; }
        while (len > 0 && isspace((unsigned char)p[len - 1])) len--;
    }
    if (p != s) memmove(s, p, len);
    s[len] = '\0';
}

static bool str_ieq_compact(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a || *b) {
        while (*a && (isspace((unsigned char)*a) || *a == '-' || *a == '_')) a++;
        while (*b && (isspace((unsigned char)*b) || *b == '-' || *b == '_')) b++;
        if (!*a && !*b) return true;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return true;
}

static bool str_icontains(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nlen) return true;
    }
    return false;
}

static uint32_t scratch_hash_mmsi(const char *name, const char *sail_no)
{
    uint32_t h = 2166136261u;
    const char *srcs[2] = {name ? name : "", sail_no ? sail_no : ""};
    for (int s = 0; s < 2; s++) {
        for (const char *p = srcs[s]; *p; p++) {
            if (!isspace((unsigned char)*p)) {
                h ^= (uint32_t)toupper((unsigned char)*p);
                h *= 16777619u;
            }
        }
        h ^= (uint32_t)'|';
        h *= 16777619u;
    }
    return SCRATCH_SYNTH_BASE + (h % SCRATCH_SYNTH_SPAN) + 1u;
}

static int split_csv_fields(const char *line, char (*fields)[48], int max_fields)
{
    // Pick predominant delimiter outside quotes: tab > semicolon > comma
    int tabs = 0, semis = 0, commas = 0;
    bool in_q = false;
    for (const char *p = line; *p; p++) {
        if (*p == '"') in_q = !in_q;
        else if (!in_q) {
            if (*p == '\t') tabs++;
            else if (*p == ';') semis++;
            else if (*p == ',') commas++;
        }
    }
    char delim = (tabs > 0 && tabs >= commas && tabs >= semis) ? '\t' : (semis > commas ? ';' : ',');

    int nf = 0;
    const char *p = line;
    while (*p && nf < max_fields) {
        size_t o = 0;
        in_q = false;
        while (*p) {
            if (*p == '"') {
                if (in_q && p[1] == '"') {
                    if (o + 1 < sizeof(fields[0])) fields[nf][o++] = '"';
                    p += 2;
                    continue;
                }
                in_q = !in_q;
                p++;
                continue;
            }
            if (!in_q && *p == delim) {
                p++;
                break;
            }
            if (o + 1 < sizeof(fields[0])) fields[nf][o++] = *p;
            p++;
        }
        fields[nf][o] = '\0';
        trim_inplace(fields[nf]);
        nf++;
        if (*p == '\0' && p > line && p[-1] == delim && nf < max_fields) {
            fields[nf][0] = '\0';
            nf++;
        }
    }
    return nf;
}

static bool parse_int_strict(const char *s, long *out)
{
    if (!s || !*s) return false;
    char *end = NULL;
    double dv = strtod(s, &end);
    if (!end || end == s) return false;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '\0' || !isfinite(dv)) return false;
    *out = lround(dv);
    return true;
}

int race_import_scratch_csv(race_session_t *r, const char *csv, bool replace_non_own)
{
    if (!r || !csv) return 0;

    if (replace_non_own) {
        int dst = 0;
        for (int i = 0; i < r->fleet_count; i++) {
            if (r->fleet[i].is_own_ship) {
                if (dst != i) r->fleet[dst] = r->fleet[i];
                dst++;
            }
        }
        r->fleet_count = dst;
    }

    int col_name = -1, col_sail = -1, col_model = -1, col_phrf = -1, col_mmsi = -1;
    bool header_checked = false;
    int imported = 0;

    const char *cur = csv;
    while (*cur) {
        const char *eol = cur;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        char line[384];
        size_t llen = (size_t)(eol - cur);
        if (llen >= sizeof(line)) llen = sizeof(line) - 1;
        memcpy(line, cur, llen);
        line[llen] = '\0';
        cur = eol;
        while (*cur == '\r' || *cur == '\n') cur++;

        trim_inplace(line);
        if (!line[0] || line[0] == '#') continue;

        char f[10][48];
        int nf = split_csv_fields(line, f, 10);
        if (nf < 2) continue;

        if (!header_checked) {
            header_checked = true;
            bool looks_header = false;
            for (int i = 0; i < nf; i++) {
                if (str_icontains(f[i], "phrf") || str_icontains(f[i], "rating") || str_icontains(f[i], "handicap") ||
                    str_ieq_compact(f[i], "tod") || str_icontains(f[i], "mmsi") ||
                    str_icontains(f[i], "boat") || str_icontains(f[i], "yacht")) {
                    looks_header = true;
                }
            }
            if (looks_header) {
                for (int i = 0; i < nf; i++) {
                    if (col_mmsi < 0 && str_icontains(f[i], "mmsi")) col_mmsi = i;
                    else if (col_phrf < 0 && (str_icontains(f[i], "phrf") || str_icontains(f[i], "rating") ||
                                              str_icontains(f[i], "handicap") || str_ieq_compact(f[i], "tod"))) col_phrf = i;
                    else if (col_sail < 0 && str_icontains(f[i], "sail")) col_sail = i;
                    else if (col_model < 0 && (str_icontains(f[i], "type") || str_icontains(f[i], "model") ||
                                               str_icontains(f[i], "design") || str_icontains(f[i], "make") ||
                                               str_ieq_compact(f[i], "class"))) col_model = i;
                    else if (col_name < 0 && (str_icontains(f[i], "boat") || str_icontains(f[i], "yacht") ||
                                              str_icontains(f[i], "name"))) col_name = i;
                }
                continue;
            }
        }

        const char *name = "";
        const char *sail = "";
        const char *model = "";
        long phrf_val = 100;
        bool has_phrf = false;
        uint32_t mmsi = 0;

        if (col_name >= 0 || col_phrf >= 0) {
            if (col_name >= 0 && col_name < nf) name = f[col_name];
            if (col_sail >= 0 && col_sail < nf) sail = f[col_sail];
            if (col_model >= 0 && col_model < nf) model = f[col_model];
            if (col_phrf >= 0 && col_phrf < nf && parse_int_strict(f[col_phrf], &phrf_val)) has_phrf = true;
            long mv = 0;
            if (col_mmsi >= 0 && col_mmsi < nf && parse_int_strict(f[col_mmsi], &mv) && mv >= 100000000L && mv <= 999999999L) {
                mmsi = (uint32_t)mv;
            }
        } else {
            // Heuristic headerless row: Name, PHRF  OR  Name, SailNo, Model, PHRF[, MMSI]
            name = f[0];
            if (nf == 2 && parse_int_strict(f[1], &phrf_val)) {
                has_phrf = true;
            } else if (nf == 3 && parse_int_strict(f[2], &phrf_val)) {
                sail = f[1];
                has_phrf = true;
            } else if (nf >= 4 && parse_int_strict(f[3], &phrf_val)) {
                sail = f[1];
                model = f[2];
                has_phrf = true;
                long mv = 0;
                if (nf >= 5 && parse_int_strict(f[4], &mv) && mv >= 100000000L && mv <= 999999999L) {
                    mmsi = (uint32_t)mv;
                }
            }
        }

        if (!name[0] || !has_phrf || phrf_val < -250 || phrf_val > 2000) continue;
        if (mmsi == 0) {
            // Check if fleet already has a boat with this exact name so we update its PHRF instead of duplicating
            for (int i = 0; i < r->fleet_count; i++) {
                if (str_ieq_compact(r->fleet[i].name, name)) {
                    mmsi = r->fleet[i].mmsi;
                    break;
                }
            }
            if (mmsi == 0) mmsi = scratch_hash_mmsi(name, sail);
        }

        if (race_add_boat(r, mmsi, sail, name, model, (int16_t)phrf_val)) {
            imported++;
        }
    }
    return imported;
}

bool race_adopt_scratch_identity(race_session_t *r, uint32_t real_mmsi, const char *name, const char *callsign)
{
    if (!r || real_mmsi == 0) return false;
    if (real_mmsi >= SCRATCH_SYNTH_BASE && real_mmsi <= SCRATCH_SYNTH_BASE + SCRATCH_SYNTH_SPAN + 1u) return false;
    if ((!name || !name[0]) && (!callsign || !callsign[0])) return false;

    int synth_idx = -1;
    for (int i = 0; i < r->fleet_count; i++) {
        const race_boat_t *b = &r->fleet[i];
        if (b->mmsi < SCRATCH_SYNTH_BASE || b->mmsi > SCRATCH_SYNTH_BASE + SCRATCH_SYNTH_SPAN + 1u) continue;
        bool name_match = (name && name[0] && b->name[0] && str_ieq_compact(name, b->name));
        bool sail_match = (callsign && callsign[0] && b->sail_no[0] && str_ieq_compact(callsign, b->sail_no));
        if (name_match || sail_match) {
            synth_idx = i;
            break;
        }
    }
    if (synth_idx < 0) return false;

    race_boat_t scratch_copy = r->fleet[synth_idx];
    race_boat_t *real_boat = race_find_boat(r, real_mmsi);
    if (real_boat) {
        real_boat->phrf = scratch_copy.phrf;
        real_boat->tcf = scratch_copy.tcf;
        if (scratch_copy.name[0]) snprintf(real_boat->name, sizeof(real_boat->name), "%s", scratch_copy.name);
        if (scratch_copy.sail_no[0]) snprintf(real_boat->sail_no, sizeof(real_boat->sail_no), "%s", scratch_copy.sail_no);
        if (scratch_copy.boat_model[0]) snprintf(real_boat->boat_model, sizeof(real_boat->boat_model), "%s", scratch_copy.boat_model);
        // Remove synthetic placeholder
        r->fleet[synth_idx] = r->fleet[--r->fleet_count];
    } else {
        r->fleet[synth_idx].mmsi = real_mmsi;
        r->fleet[synth_idx].is_own_ship = (real_mmsi == r->own_mmsi && real_mmsi != 0);
    }
    return true;
}

bool race_add_boat(race_session_t *r, uint32_t mmsi, const char *sail_no, const char *name, const char *boat_model, int16_t phrf)
{
    if (!r || mmsi == 0) return false;
    race_boat_t *b = race_find_boat(r, mmsi);
    if (!b) {
        if (r->fleet_count >= RACE_MAX_FLEET) return false;
        b = &r->fleet[r->fleet_count++];
        memset(b, 0, sizeof(*b));
        b->mmsi = mmsi;
        b->tcf = race_calc_phrf_tot_factor(phrf, 650.0f, 550.0f);
    } else if (b->tcf <= 0.01f ||
               (b->phrf != phrf && fabsf(b->tcf - race_calc_phrf_tot_factor(b->phrf, 650.0f, 550.0f)) < 1e-4f)) {
        b->tcf = race_calc_phrf_tot_factor(phrf, 650.0f, 550.0f);
    }
    if (sail_no && sail_no[0]) snprintf(b->sail_no, sizeof(b->sail_no), "%s", sail_no);
    if (name && name[0]) snprintf(b->name, sizeof(b->name), "%s", name);
    if (boat_model && boat_model[0]) snprintf(b->boat_model, sizeof(b->boat_model), "%s", boat_model);
    b->phrf = phrf;
    b->is_own_ship = (mmsi == r->own_mmsi && mmsi != 0);
    return true;
}

void race_set_boat_tcf(race_session_t *r, uint32_t mmsi, float tcf)
{
    if (!r || mmsi == 0 || !isfinite(tcf) || tcf <= 0.0f) return;
    race_boat_t *b = race_find_boat(r, mmsi);
    if (b) b->tcf = tcf;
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

bool race_update_mark_from_aton(race_session_t *r, uint32_t mmsi, double lat, double lon)
{
    if (!r || mmsi == 0) return false;
    if (!isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) return false;
    bool updated = false;
    for (int i = 0; i < r->course.mark_count; i++) {
        if (r->course.marks[i].aton_mmsi == mmsi) {
            r->course.marks[i].lat = lat;
            r->course.marks[i].lon = lon;
            updated = true;
        }
    }
    if (r->course.start_pin.aton_mmsi == mmsi) {
        r->course.start_pin.lat = lat;
        r->course.start_pin.lon = lon;
        r->course.has_start_pin = true;
        r->course.has_start_line = r->course.has_start_pin && r->course.has_start_boat;
        updated = true;
    }
    if (r->course.start_boat.aton_mmsi == mmsi) {
        r->course.start_boat.lat = lat;
        r->course.start_boat.lon = lon;
        r->course.has_start_boat = true;
        r->course.has_start_line = r->course.has_start_pin && r->course.has_start_boat;
        updated = true;
    }
    return updated;
}

void race_update_boat_telemetry(race_session_t *r, uint32_t mmsi, double lat, double lon, float sog_kn, float cog_deg, uint16_t heading, int64_t now_us)
{
    if (!r || mmsi == 0) return;
    if (!isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) return;

    // Update AtoN mark positions without inserting static buoys into the competing fleet
    if (race_update_mark_from_aton(r, mmsi, lat, lon)) return;

    race_boat_t *b = race_find_boat(r, mmsi);
    if (!b) {
        // Automatically add unknown boats heard nearby (evict oldest stale non-own boat if full)
        if (!race_add_boat(r, mmsi, "", "", "", 100)) {
            int oldest_idx = -1;
            int64_t oldest_us = INT64_MAX;
            for (int i = 0; i < r->fleet_count; i++) {
                if (!r->fleet[i].is_own_ship && r->fleet[i].last_heard_us < oldest_us) {
                    oldest_us = r->fleet[i].last_heard_us;
                    oldest_idx = i;
                }
            }
            if (oldest_idx < 0) return;
            b = &r->fleet[oldest_idx];
            memset(b, 0, sizeof(*b));
            b->mmsi = mmsi;
            b->phrf = 100;
            b->tcf = race_calc_phrf_tot_factor(100, 650.0f, 550.0f);
            b->is_own_ship = (mmsi == r->own_mmsi && mmsi != 0);
        } else {
            b = race_find_boat(r, mmsi);
            if (!b) return;
        }
    }
    b->lat = lat;
    b->lon = lon;
    b->sog_kn = isfinite(sog_kn) && sog_kn >= 0.0f ? sog_kn : 0.0f;
    b->cog_deg = norm_deg_f(cog_deg);
    b->has_heading = (heading < 360);
    b->heading = b->has_heading ? heading : 511;
    b->has_pos = true;
    b->last_heard_us = now_us;
}

void race_update_own_stw(race_session_t *r, float stw_kn)
{
    if (!r || !isfinite(stw_kn) || stw_kn < 0.0f) return;
    for (int i = 0; i < r->fleet_count; i++) {
        if (r->fleet[i].is_own_ship) {
            r->fleet[i].stw_kn = stw_kn;
            r->fleet[i].has_stw = true;
            break;
        }
    }
}

int race_expire_stale(race_session_t *r, int64_t now_us, int64_t max_age_us)
{
    if (!r || max_age_us <= 0) return 0;
    int removed = 0;
    for (int i = 0; i < r->fleet_count;) {
        const race_boat_t *b = &r->fleet[i];
        if (!b->is_own_ship && b->last_heard_us > 0 && (now_us - b->last_heard_us) > max_age_us) {
            r->fleet[i] = r->fleet[--r->fleet_count];
            removed++;
        } else {
            i++;
        }
    }
    return removed;
}

void race_set_wind(race_session_t *r, float twd_deg, float tws_kn)
{
    if (!r) return;
    r->twd_deg = norm_deg_f(twd_deg);
    r->tws_kn = (isfinite(tws_kn) && tws_kn >= 0.0f) ? tws_kn : 0.0f;
    r->has_wind = true;
}

float race_calc_vmc(float sog_kn, float cog_deg, float brg_deg_val)
{
    if (!isfinite(sog_kn) || !isfinite(cog_deg) || !isfinite(brg_deg_val)) return 0.0f;
    float diff_rad = (float)DEG2RAD(cog_deg - brg_deg_val);
    return sog_kn * cosf(diff_rad);
}

// True = Starboard tack (wind over starboard side, port sails, right of way)
// False = Port tack
bool race_calc_starboard_tack(float cog_deg, float twd_deg)
{
    float rel = norm_deg_f(cog_deg - twd_deg);
    // rel in (0, 180) means heading is right of wind origin -> wind hits port side -> Port tack!
    // rel in [180, 360) means heading is left of wind origin -> wind hits starboard side -> Starboard tack!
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
    if (!isfinite(own_sog_kn) || !isfinite(comp_sog_kn) || !isfinite(own_dtm_nm) ||
        !isfinite(comp_dtm_nm) || !isfinite(dist_rem_nm)) {
        return 0.0f;
    }
    if (own_dtm_nm <= 0.0f && comp_dtm_nm <= 0.0f) return 0.0f;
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

// Start line bias and advantage calculations (ping-order invariant via dot product with TWD vector)
void race_calc_line_bias(double pin_lat, double pin_lon, double boat_lat, double boat_lon, float twd_deg,
                        float *line_len_m, float *bias_deg, float *bias_m, bool *pin_favored)
{
    if (!line_len_m || !bias_deg || !bias_m) return;
    double mid_lat = (boat_lat + pin_lat) * 0.5;
    double cos_lat = cos(DEG2RAD(mid_lat));
    double m_per_deg = DEG2RAD(1.0) * EARTH_RADIUS_NM * METERS_PER_NM;
    double dx = wrap_dlon(pin_lon - boat_lon) * m_per_deg * cos_lat; // East (RC -> Pin)
    double dy = (pin_lat - boat_lat) * m_per_deg;                    // North (RC -> Pin)
    double len_m = sqrt(dx * dx + dy * dy);
    *line_len_m = (float)len_m;

    if (len_m < 1.0) {
        *bias_deg = 0.0f;
        *bias_m = 0.0f;
        if (pin_favored) *pin_favored = false;
        return;
    }

    // Unit vector pointing INTO the wind (upwind)
    double twd_rad = DEG2RAD(twd_deg);
    double wx = sin(twd_rad);
    double wy = cos(twd_rad);

    // Projection of (Pin - RC) onto upwind vector:
    // Positive => Pin is farther upwind (Pin favored)
    // Negative => RC Boat is farther upwind (Boat favored)
    double pin_adv_m = dx * wx + dy * wy;
    double ratio = fabs(pin_adv_m) / len_m;
    if (ratio > 1.0) ratio = 1.0;

    *bias_m = (float)fabs(pin_adv_m);
    *bias_deg = (float)RAD2DEG(asin(ratio));
    if (pin_favored) {
        *pin_favored = (pin_adv_m > 0.0);
    }
}

static float calc_dist_to_line_oriented(double pin_lat, double pin_lon, double boat_lat, double boat_lon,
                                        double own_lat, double own_lon, float twd_deg, bool use_wind, bool *is_ocs)
{
    double mid_lat = (boat_lat + pin_lat) / 2.0;
    double cos_lat = cos(DEG2RAD(mid_lat));
    double m_per_deg = DEG2RAD(1.0) * EARTH_RADIUS_NM * METERS_PER_NM;

    // Convert to local tangent plane (meters) with RC boat as origin (0,0)
    // x = East, y = North
    double lx = wrap_dlon(pin_lon - boat_lon) * m_per_deg * cos_lat;
    double ly = (pin_lat - boat_lat) * m_per_deg;
    double line_len = sqrt(lx * lx + ly * ly);

    if (line_len < 1.0) {
        if (is_ocs) *is_ocs = false;
        return 0.0f;
    }

    double tx = lx / line_len;
    double ty = ly / line_len;

    // Default course-side normal: 90 deg clockwise from RC->Pin
    double nx = ty;
    double ny = -tx;
    if (use_wind) {
        // Orient course-side normal into the wind so swapped ping order or port-end RC stays accurate
        double twd_rad = DEG2RAD(twd_deg);
        double wx = sin(twd_rad);
        double wy = cos(twd_rad);
        if (nx * wx + ny * wy < 0.0) {
            nx = -nx;
            ny = -ny;
        }
    }

    // Boat relative to RC
    double bx = wrap_dlon(own_lon - boat_lon) * m_per_deg * cos_lat;
    double by = (own_lat - boat_lat) * m_per_deg;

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
        return (float)sqrt(s * s + d_perp * d_perp);
    } else {
        double ds = s - line_len;
        return (float)sqrt(ds * ds + d_perp * d_perp);
    }
}

// Computes perpendicular distance to start line segment in meters and OCS status
float race_calc_dist_to_line(double pin_lat, double pin_lon, double boat_lat, double boat_lon,
                            double own_lat, double own_lon, bool *is_ocs)
{
    return calc_dist_to_line_oriented(pin_lat, pin_lon, boat_lat, boat_lon, own_lat, own_lon, 0.0f, false, is_ocs);
}

// Computes Time to Burn in seconds (+ early/burn time, - late/accelerate)
// Positive dist_to_line_m = pre-start side; Negative dist_to_line_m = OCS
float race_calc_time_to_burn(float dist_to_line_m, float sog_kn, int countdown_rem_s)
{
    if (!isfinite(dist_to_line_m) || !isfinite(sog_kn)) return 0.0f;
    float sog_ms = sog_kn * 0.514444f;
    if (dist_to_line_m < 0.0f) {
        // Already OCS: must return at least |dist| / speed plus countdown remaining
        if (sog_ms < 0.2f) return (float)countdown_rem_s;
        return (float)countdown_rem_s + (fabsf(dist_to_line_m) / sog_ms);
    }
    if (sog_ms < 0.2f) {
        // Essentially stationary: if right on line burn full countdown, otherwise signal cannot make line
        return (dist_to_line_m < 5.0f) ? (float)countdown_rem_s : -999.0f;
    }
    float time_to_line_s = dist_to_line_m / sog_ms;
    return (float)countdown_rem_s - time_to_line_s;
}

void race_ping_start_pin(race_session_t *r, double lat, double lon)
{
    if (!r || !isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) return;
    snprintf(r->course.start_pin.name, sizeof(r->course.start_pin.name), "%s", "PIN");
    r->course.start_pin.lat = lat;
    r->course.start_pin.lon = lon;
    r->course.start_pin.rounding = RACE_ROUNDING_STARBOARD;
    r->course.has_start_pin = true;
    r->course.has_start_line = r->course.has_start_pin && r->course.has_start_boat;
}

void race_ping_start_boat(race_session_t *r, double lat, double lon)
{
    if (!r || !isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) return;
    snprintf(r->course.start_boat.name, sizeof(r->course.start_boat.name), "%s", "RC");
    r->course.start_boat.lat = lat;
    r->course.start_boat.lon = lon;
    r->course.start_boat.rounding = RACE_ROUNDING_PORT;
    r->course.has_start_boat = true;
    r->course.has_start_line = r->course.has_start_pin && r->course.has_start_boat;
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
    if (!isfinite(tws_kn) || tws_kn <= 0.05f) return 0.0f;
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

    float spd = (1.0f - u) * ((1.0f - v) * p00 + v * p01) + u * ((1.0f - v) * p10 + v * p11);
    if (tws_kn < 6.0f) spd *= (tws_kn / 6.0f);
    return spd;
}

bool race_parse_polar_csv(race_polar_table_t *out, const char *csv, const char *boat_class)
{
    if (!out || !csv) return false;
    memset(out, 0, sizeof(*out));
    if (boat_class && boat_class[0]) {
        snprintf(out->boat_class, sizeof(out->boat_class), "%s", boat_class);
    } else {
        snprintf(out->boat_class, sizeof(out->boat_class), "%s", "Custom Polar");
    }

    bool have_header = false;
    const char *cur = csv;
    while (*cur) {
        const char *eol = cur;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        char line[384];
        size_t llen = (size_t)(eol - cur);
        if (llen >= sizeof(line)) llen = sizeof(line) - 1;
        memcpy(line, cur, llen);
        line[llen] = '\0';
        cur = eol;
        while (*cur == '\r' || *cur == '\n') cur++;

        trim_inplace(line);
        if (!line[0] || line[0] == '#' || line[0] == '!') continue;

        char f[RACE_MAX_POLAR_TWS + 2][48];
        int nf = split_csv_fields(line, f, RACE_MAX_POLAR_TWS + 2);
        if (nf < 3) continue;

        if (!have_header) {
            // Header row: e.g. twa/tws;6;8;10;12;14;16;20
            int ntws = 0;
            for (int c = 1; c < nf && ntws < RACE_MAX_POLAR_TWS; c++) {
                char *end = NULL;
                double w = strtod(f[c], &end);
                if (!end || end == f[c] || !isfinite(w) || w <= 0.0 || w > 60.0) break;
                if (ntws > 0 && (float)w <= out->tws[ntws - 1]) break;
                out->tws[ntws++] = (float)w;
            }
            if (ntws >= 2) {
                out->ntws = ntws;
                have_header = true;
            }
            continue;
        }

        if (out->ntwa >= RACE_MAX_POLAR_TWA) break;
        char *end_a = NULL;
        double twa = strtod(f[0], &end_a);
        if (!end_a || end_a == f[0] || !isfinite(twa) || twa <= 0.0 || twa > 180.0) continue;

        // Find sorted insertion slot by TWA
        int ins = out->ntwa;
        bool duplicate = false;
        for (int r = 0; r < out->ntwa; r++) {
            if (fabsf(out->twa[r] - (float)twa) < 0.05f) {
                ins = r;
                duplicate = true;
                break;
            }
            if ((float)twa < out->twa[r]) {
                ins = r;
                break;
            }
        }
        if (!duplicate) {
            for (int r = out->ntwa; r > ins; r--) {
                out->twa[r] = out->twa[r - 1];
                for (int s = 0; s < out->ntws; s++) out->speed[s][r] = out->speed[s][r - 1];
            }
            out->ntwa++;
        }
        out->twa[ins] = (float)twa;
        for (int s = 0; s < out->ntws; s++) {
            float val = 0.0f;
            if (s + 1 < nf) {
                char *end_v = NULL;
                double dv = strtod(f[s + 1], &end_v);
                if (end_v && end_v != f[s + 1] && isfinite(dv) && dv >= 0.0 && dv <= 50.0) {
                    val = (float)dv;
                }
            }
            out->speed[s][ins] = val;
        }
    }

    if (!have_header || out->ntws < 2 || out->ntwa < 3) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    out->valid = true;
    return true;
}

void race_set_polar_table(race_session_t *r, const race_polar_table_t *p)
{
    if (!r || !p || !p->valid) return;
    r->custom_polar = *p;
}

void race_reset_polar_table(race_session_t *r)
{
    if (!r) return;
    memset(&r->custom_polar, 0, sizeof(r->custom_polar));
}

float race_polar_target_speed(const race_polar_table_t *p, float tws_kn, float twa_deg)
{
    if (!p || !p->valid || p->ntws < 2 || p->ntwa < 2) {
        return race_calc_target_speed(tws_kn, twa_deg);
    }
    float raw_tws = isfinite(tws_kn) ? tws_kn : p->tws[0];
    float light_scale = (raw_tws < p->tws[0] && p->tws[0] > 0.1f) ? fmaxf(0.0f, raw_tws / p->tws[0]) : 1.0f;
    float tws = fmaxf(p->tws[0], fminf(p->tws[p->ntws - 1], raw_tws));

    float abs_twa = isfinite(twa_deg) ? fabsf(twa_deg) : p->twa[0];
    float pinch_scale = 1.0f;
    if (abs_twa < p->twa[0] && p->twa[0] > 0.1f) {
        float ratio = fmaxf(0.0f, abs_twa / p->twa[0]);
        pinch_scale = ratio * ratio;
    }
    float twa = fmaxf(p->twa[0], fminf(p->twa[p->ntwa - 1], abs_twa));

    int si = 0;
    while (si + 2 < p->ntws && p->tws[si + 1] <= tws) si++;
    int ai = 0;
    while (ai + 2 < p->ntwa && p->twa[ai + 1] <= twa) ai++;

    float dw = p->tws[si + 1] - p->tws[si];
    float da = p->twa[ai + 1] - p->twa[ai];
    float u = dw > 0.001f ? (tws - p->tws[si]) / dw : 0.0f;
    float v = da > 0.001f ? (twa - p->twa[ai]) / da : 0.0f;

    float p00 = p->speed[si][ai];
    float p01 = p->speed[si][ai + 1];
    float p10 = p->speed[si + 1][ai];
    float p11 = p->speed[si + 1][ai + 1];
    float base = (1.0f - u) * ((1.0f - v) * p00 + v * p01) + u * ((1.0f - v) * p10 + v * p11);
    return base * light_scale * pinch_scale;
}

void race_polar_target_vmg_angles(const race_polar_table_t *p, float tws_kn, float *opt_upwind_twa, float *opt_downwind_twa, float *target_sog)
{
    if (!p || !p->valid || p->ntws < 2 || p->ntwa < 3) {
        race_calc_target_vmg_angles(tws_kn, opt_upwind_twa, opt_downwind_twa, target_sog);
        return;
    }
    float best_up_vmg = -1.0f, best_up_twa = 42.0f, best_up_spd = 0.0f;
    for (int deg = 30; deg <= 72; deg++) {
        float spd = race_polar_target_speed(p, tws_kn, (float)deg);
        float vmg = spd * cosf((float)DEG2RAD((double)deg));
        if (vmg > best_up_vmg) {
            best_up_vmg = vmg;
            best_up_twa = (float)deg;
            best_up_spd = spd;
        }
    }
    float best_dn_vmg = -1.0f, best_dn_twa = 148.0f;
    for (int deg = 115; deg <= 178; deg++) {
        float spd = race_polar_target_speed(p, tws_kn, (float)deg);
        float vmg = -spd * cosf((float)DEG2RAD((double)deg));
        if (vmg > best_dn_vmg) {
            best_dn_vmg = vmg;
            best_dn_twa = (float)deg;
        }
    }
    if (opt_upwind_twa) *opt_upwind_twa = best_up_twa;
    if (opt_downwind_twa) *opt_downwind_twa = best_dn_twa;
    if (target_sog) *target_sog = best_up_spd;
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
    if (!isfinite(opt_twa_deg) || opt_twa_deg < 25.0f) opt_twa_deg = 42.0f;
    // Radial bearings FROM the windward mark out into open water where boats approach:
    // - A Starboard tack boat sails heading (TWD - opt_twa) toward the mark, so it approaches from (TWD + 180 - opt_twa)
    // - A Port tack boat sails heading (TWD + opt_twa) toward the mark, so it approaches from (TWD + 180 + opt_twa)
    if (stbd_layline_brg) {
        *stbd_layline_brg = norm_deg_f(twd_deg + 180.0f - opt_twa_deg);
    }
    if (port_layline_brg) {
        *port_layline_brg = norm_deg_f(twd_deg + 180.0f + opt_twa_deg);
    }
}

void race_calc_current(float sog_kn, float cog_deg, float stw_kn, float hdg_deg,
                       float *set_deg, float *drift_kn)
{
    if (!isfinite(sog_kn) || !isfinite(cog_deg) || !isfinite(stw_kn) || !isfinite(hdg_deg)) {
        if (drift_kn) *drift_kn = 0.0f;
        if (set_deg) *set_deg = 0.0f;
        return;
    }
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
    set = fmod(set, 360.0);
    if (set < 0.0) set += 360.0;

    if (drift_kn) *drift_kn = (float)drift;
    if (set_deg) *set_deg = (float)set;
}

void race_calc_cpa(double own_lat, double own_lon, float own_sog_kn, float own_cog_deg,
                   double tgt_lat, double tgt_lon, float tgt_sog_kn, float tgt_cog_deg,
                   float *cpa_nm, float *tcpa_s)
{
    if (!isfinite(own_lat) || !isfinite(own_lon) || !isfinite(tgt_lat) || !isfinite(tgt_lon) ||
        !isfinite(own_sog_kn) || !isfinite(own_cog_deg) || !isfinite(tgt_sog_kn) || !isfinite(tgt_cog_deg)) {
        if (cpa_nm) *cpa_nm = 999.0f;
        if (tcpa_s) *tcpa_s = 0.0f;
        return;
    }
    double mid_lat = (own_lat + tgt_lat) * 0.5;
    double cos_lat = cos(DEG2RAD(mid_lat));

    double dx = wrap_dlon(tgt_lon - own_lon) * 60.0 * cos_lat;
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
        if (tcpa_s) *tcpa_s = -1.0f;
    } else {
        double cpa_x = dx + vx_rel * t_hours;
        double cpa_y = dy + vy_rel * t_hours;
        if (cpa_nm) *cpa_nm = (float)sqrt(cpa_x * cpa_x + cpa_y * cpa_y);
        if (tcpa_s) *tcpa_s = (float)(t_hours * 3600.0);
    }
}

float race_calc_irc_factor(float irc_rating)
{
    if (!isfinite(irc_rating) || irc_rating < 0.5f || irc_rating > 2.0f) return 1.0f;
    return irc_rating;
}

float race_calc_orc_factor(float gph_rating, float tws_kn)
{
    if (!isfinite(gph_rating) || gph_rating < 300.0f || gph_rating > 1200.0f) return 1.0f;
    float base_tcf = 600.0f / gph_rating;
    if (tws_kn < 9.0f) base_tcf *= 0.98f;
    else if (tws_kn > 15.0f) base_tcf *= 1.02f;
    return base_tcf;
}

static float calc_tot_delta(float own_dtm_nm, float comp_dtm_nm, float own_sog_kn, float comp_sog_kn,
                            float own_tcf, float comp_tcf, float elapsed_s)
{
    if (own_dtm_nm <= 0.0f && comp_dtm_nm <= 0.0f && elapsed_s <= 0.0f) return 0.0f;
    float own_sog = own_sog_kn > 0.2f ? own_sog_kn : 0.2f;
    float comp_sog = comp_sog_kn > 0.2f ? comp_sog_kn : 0.2f;
    float own_total_s = (elapsed_s + (own_dtm_nm / own_sog) * 3600.0f) * own_tcf;
    float comp_total_s = (elapsed_s + (comp_dtm_nm / comp_sog) * 3600.0f) * comp_tcf;
    return comp_total_s - own_total_s;
}

void race_recompute(race_session_t *r, int64_t now_us)
{
    if (!r) return;

    // Update countdown
    if (r->state == RACE_STATE_PRESTART) {
        int elapsed_s = (now_us >= r->countdown_start_us)
                            ? (int)((now_us - r->countdown_start_us) / 1000000LL)
                            : 0;
        int rem = r->countdown_total_s - elapsed_s;
        if (rem <= 0) {
            r->countdown_rem_s = 0;
            r->state = RACE_STATE_RACING;
            r->race_start_us = r->countdown_start_us + (int64_t)r->countdown_total_s * 1000000LL;
        } else {
            r->countdown_rem_s = rem;
        }
    }

    // Start line calculations (signed bias: + = Pin favored, - = Boat favored)
    if (r->course.has_start_line) {
        bool pin_fav = false;
        float bias_mag = 0.0f;
        race_calc_line_bias(r->course.start_pin.lat, r->course.start_pin.lon,
                           r->course.start_boat.lat, r->course.start_boat.lon,
                           r->twd_deg,
                           &r->start_line_len_m, &bias_mag, &r->start_line_bias_m, &pin_fav);
        r->start_line_bias_deg = pin_fav ? bias_mag : -bias_mag;
    } else {
        r->start_line_len_m = 0.0f;
        r->start_line_bias_deg = 0.0f;
        r->start_line_bias_m = 0.0f;
    }

    // Wind trend / median tracking (only latch once wind has been set; dt-scaled EMA)
    if (r->has_wind) {
        if (!r->has_twd_median) {
            r->twd_median_deg = r->twd_deg;
            r->has_twd_median = true;
            r->last_recompute_us = now_us;
        } else if (r->last_recompute_us <= 0) {
            r->last_recompute_us = now_us;
        } else if (now_us > r->last_recompute_us) {
            double dt_s = (double)(now_us - r->last_recompute_us) / 1000000.0;
            if (dt_s > 60.0) dt_s = 60.0;
            float alpha = (float)(1.0 - exp(-dt_s / 50.0));
            float wdiff = fmodf(r->twd_deg - r->twd_median_deg + 540.0f, 360.0f) - 180.0f;
            r->twd_median_deg = norm_deg_f(r->twd_median_deg + (wdiff * alpha));
            r->last_recompute_us = now_us;
        }
        r->twd_shift_deg = fmodf(r->twd_deg - r->twd_median_deg + 540.0f, 360.0f) - 180.0f;
    } else {
        r->twd_shift_deg = 0.0f;
        if (now_us > r->last_recompute_us) r->last_recompute_us = now_us;
    }

    // Target mark
    double mark_lat = 0, mark_lon = 0;
    bool has_mark = false;
    if (r->course.mark_count > 0 && r->course.active_mark_idx >= 0 &&
        r->course.active_mark_idx < r->course.mark_count) {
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
            if (race_advance_mark(r)) {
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
            b->dtm_nm = 0.0f;
            b->brg_deg = 0.0f;
            b->vmc_kn = b->sog_kn;
        }

        float hdg_or_cog = b->has_heading ? (float)b->heading : b->cog_deg;
        float rel = norm_deg_f(hdg_or_cog - r->twd_deg);
        float dist_head = (rel <= 180.0f) ? rel : (360.0f - rel);
        float dist_dead = fabsf(rel - 180.0f);
        if (dist_head > 2.0f && dist_dead > 2.0f) {
            b->starboard_tack = race_calc_starboard_tack(hdg_or_cog, r->twd_deg);
        }
    }

    // Own-ship start line metrics, polar targets, current & CPA
    if (own && own->has_pos) {
        if (r->has_wind) {
            if (r->custom_polar.valid) {
                race_polar_target_vmg_angles(&r->custom_polar, r->tws_kn, &r->opt_upwind_twa, &r->opt_downwind_twa, NULL);
            } else {
                race_calc_target_vmg_angles(r->tws_kn, &r->opt_upwind_twa, &r->opt_downwind_twa, NULL);
            }
            float own_dir = own->has_heading ? (float)own->heading : own->cog_deg;
            float twa = fabsf(fmodf(own_dir - r->twd_deg + 540.0f, 360.0f) - 180.0f);
            r->target_sog_kn = r->custom_polar.valid
                                   ? race_polar_target_speed(&r->custom_polar, r->tws_kn, twa)
                                   : race_calc_target_speed(r->tws_kn, twa);
            if (r->target_sog_kn > 0.5f) {
                r->polar_perf_pct = (own->sog_kn / r->target_sog_kn) * 100.0f;
            } else {
                r->polar_perf_pct = 0.0f;
            }
        } else {
            r->target_sog_kn = 0.0f;
            r->polar_perf_pct = 0.0f;
        }

        // Only compute real Set & Drift when true STW and true heading are available (do not fabricate drift)
        if (own->has_stw && own->has_heading) {
            race_calc_current(own->sog_kn, own->cog_deg, own->stw_kn, (float)own->heading, &r->set_deg, &r->drift_kn);
        } else {
            r->set_deg = 0.0f;
            r->drift_kn = 0.0f;
        }

        if (r->course.has_start_line && r->start_line_len_m > 5.0f) {
            bool is_ocs = false;
            float d_line = calc_dist_to_line_oriented(r->course.start_pin.lat, r->course.start_pin.lon,
                                                      r->course.start_boat.lat, r->course.start_boat.lon,
                                                      own->lat, own->lon, r->twd_deg, r->has_wind, &is_ocs);
            r->own_dist_to_line_m = is_ocs ? -d_line : d_line;

            if (r->state == RACE_STATE_PRESTART) {
                r->own_time_to_burn_s = race_calc_time_to_burn(r->own_dist_to_line_m, own->sog_kn, r->countdown_rem_s);
            } else {
                r->own_time_to_burn_s = 0.0f;
            }
        } else {
            r->own_dist_to_line_m = 0.0f;
            r->own_time_to_burn_s = 0.0f;
        }

        // Safety CPA / TCPA against all vessels
        for (int i = 0; i < r->fleet_count; i++) {
            race_boat_t *b = &r->fleet[i];
            if (b == own || !b->has_pos) continue;

            race_calc_cpa(own->lat, own->lon, own->sog_kn, own->cog_deg,
                          b->lat, b->lon, b->sog_kn, b->cog_deg,
                          &b->cpa_dist_nm, &b->tcpa_s);
            b->is_collision_hazard = (b->cpa_dist_nm < 0.25f && b->tcpa_s >= 0.0f && b->tcpa_s < 900.0f);
        }
    } else {
        r->own_dist_to_line_m = 0.0f;
        r->own_time_to_burn_s = 0.0f;
        for (int i = 0; i < r->fleet_count; i++) {
            r->fleet[i].cpa_dist_nm = 0.0f;
            r->fleet[i].tcpa_s = 0.0f;
            r->fleet[i].is_collision_hazard = false;
            r->fleet[i].dist_delta_m = 0.0f;
            r->fleet[i].corrected_delta_s = 0.0f;
            r->fleet[i].rank = 0;
        }
    }

    // Compute handicap deltas relative to own boat
    if (own && own->has_pos) {
        own->dist_delta_m = 0.0f;
        own->time_owed_s = 0.0f;
        own->corrected_delta_s = 0.0f;
        own->match_status = RACE_MATCH_TIE;

        // Nominal course distance and remaining multi-leg tail for PHRF Time-on-Distance allowance
        float total_course_nm = race_course_total_nm(r);
        float tail_nm = race_course_remaining_tail_nm(r);
        float base_leg_nm = total_course_nm;
        if (base_leg_nm <= 0.0f && has_mark && r->course.active_mark_idx > 0) {
            const race_mark_t *prev = &r->course.marks[r->course.active_mark_idx - 1];
            base_leg_nm = (float)dist_nm(prev->lat, prev->lon, mark_lat, mark_lon) + tail_nm;
        }

        for (int i = 0; i < r->fleet_count; i++) {
            race_boat_t *b = &r->fleet[i];
            if (b == own || !b->has_pos) continue;

            float own_rem_nm = own->dtm_nm + tail_nm;
            float comp_rem_nm = b->dtm_nm + tail_nm;

            // Distance delta along course axis (positive = own boat ahead of competitor)
            b->dist_delta_m = (comp_rem_nm - own_rem_nm) * METERS_PER_NM;

            // Full course distance (floored by max current remaining distance when start line is unset)
            float allowance_dist_nm = fmaxf(base_leg_nm, fmaxf(own_rem_nm, comp_rem_nm));
            b->time_owed_s = (float)(b->phrf - own->phrf) * allowance_dist_nm;

            float elapsed_race_s = 0.0f;
            if (r->state == RACE_STATE_RACING && r->race_start_us > 0 && now_us > r->race_start_us) {
                elapsed_race_s = (float)((double)(now_us - r->race_start_us) / 1000000.0);
            }

            if (r->scoring == RACE_SCORING_PHRF_TOD) {
                b->corrected_delta_s = race_calc_phrf_tod_delta(
                    own->phrf, b->phrf, allowance_dist_nm,
                    own->sog_kn, b->sog_kn, own_rem_nm, comp_rem_nm
                );
            } else if (r->scoring == RACE_SCORING_IRC) {
                float own_tcf = race_calc_irc_factor(own->tcf);
                float comp_tcf = race_calc_irc_factor(b->tcf);
                b->corrected_delta_s = calc_tot_delta(own_rem_nm, comp_rem_nm, own->sog_kn, b->sog_kn, own_tcf, comp_tcf, elapsed_race_s);
            } else if (r->scoring == RACE_SCORING_ORC_TRIPLE) {
                float own_gph = fmaxf(350.0f, 520.0f + (float)own->phrf * 1.15f);
                float comp_gph = fmaxf(350.0f, 520.0f + (float)b->phrf * 1.15f);
                float own_tcf = race_calc_orc_factor(own_gph, r->tws_kn);
                float comp_tcf = race_calc_orc_factor(comp_gph, r->tws_kn);
                b->corrected_delta_s = calc_tot_delta(own_rem_nm, comp_rem_nm, own->sog_kn, b->sog_kn, own_tcf, comp_tcf, elapsed_race_s);
            } else if (r->scoring == RACE_SCORING_PORTSMOUTH) {
                // Portsmouth Yardstick stored in phrf field (typical PY ~ 800-1300; fallback 1000)
                float own_py = (own->phrf >= 400 && own->phrf <= 2000) ? (float)own->phrf : 1000.0f;
                float comp_py = (b->phrf >= 400 && b->phrf <= 2000) ? (float)b->phrf : 1000.0f;
                b->corrected_delta_s = calc_tot_delta(own_rem_nm, comp_rem_nm, own->sog_kn, b->sog_kn,
                                                      1000.0f / own_py, 1000.0f / comp_py, elapsed_race_s);
            } else {
                // Time-on-Time calculation
                float own_tcf = own->tcf > 0.01f ? own->tcf : 1.0f;
                float comp_tcf = b->tcf > 0.01f ? b->tcf : 1.0f;
                b->corrected_delta_s = calc_tot_delta(own_rem_nm, comp_rem_nm, own->sog_kn, b->sog_kn, own_tcf, comp_tcf, elapsed_race_s);
            }

            if (b->corrected_delta_s > 15.0f) {
                b->match_status = RACE_MATCH_SAVING_TIME; // Own ship is saving time against them!
            } else if (b->corrected_delta_s < -15.0f) {
                b->match_status = RACE_MATCH_LOSING_TIME; // Competitor is winning on handicap
            } else {
                b->match_status = RACE_MATCH_TIE;
            }
        }

        // Rank fleet directly via small index array (avoids 5.1 KB stack spike):
        // corrected_delta_s is own minus competitor (+ = own beats comp, - = comp beats own),
        // so SMALLER corrected_delta_s means better standing (1st = lowest delta / leading).
        int idx[RACE_MAX_FLEET];
        int count = 0;
        for (int i = 0; i < r->fleet_count; i++) {
            if (r->fleet[i].has_pos) {
                idx[count++] = i;
            } else {
                r->fleet[i].rank = 0;
            }
        }
        for (int i = 1; i < count; i++) {
            int key = idx[i];
            float kd = r->fleet[key].corrected_delta_s;
            int j = i - 1;
            while (j >= 0 && r->fleet[idx[j]].corrected_delta_s > kd) {
                idx[j + 1] = idx[j];
                j--;
            }
            idx[j + 1] = key;
        }
        for (int rank = 1; rank <= count; rank++) {
            r->fleet[idx[rank - 1]].rank = rank;
        }
    }
}
