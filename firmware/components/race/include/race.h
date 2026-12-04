// Sailing race handicap monitor and tactical engine for near boats.
//
// Pure C with no ESP-IDF dependencies so it can run on host, unit tests, and firmware.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RACE_MAX_MARKS      16
#define RACE_MAX_FLEET      32
#define RACE_NAME_MAX       32
#define RACE_MAX_POLAR_TWS  12
#define RACE_MAX_POLAR_TWA  20

typedef struct {
    bool valid;
    char boat_class[24];
    int ntws;
    int ntwa;
    float tws[RACE_MAX_POLAR_TWS];
    float twa[RACE_MAX_POLAR_TWA];
    float speed[RACE_MAX_POLAR_TWS][RACE_MAX_POLAR_TWA];
} race_polar_table_t;

typedef enum {
    RACE_SCORING_PHRF_TOD = 0, // PHRF Time-on-Distance (ratings in sec/nm)
    RACE_SCORING_PHRF_TOT,     // PHRF Time-on-Time (TCF = A / (B + PHRF))
    RACE_SCORING_ORC_TRIPLE,   // ORC Triple Number (Low/Med/High wind)
    RACE_SCORING_IRC,          // IRC Time Correction Factor (TCF)
    RACE_SCORING_PORTSMOUTH,   // Portsmouth Yardstick
} race_scoring_t;

typedef enum {
    RACE_STATE_IDLE = 0,
    RACE_STATE_PRESTART,       // 5-4-1-0 countdown active
    RACE_STATE_RACING,         // Start gun fired, racing on course
    RACE_STATE_FINISHED,
} race_state_t;

typedef enum {
    RACE_ROUNDING_ANY = 0,
    RACE_ROUNDING_PORT,        // Leave mark to port (red)
    RACE_ROUNDING_STARBOARD,   // Leave mark to starboard (green)
} race_rounding_t;

typedef enum {
    RACE_MATCH_UNKNOWN = 0,
    RACE_MATCH_SAVING_TIME,    // Own ship winning on corrected handicap (> +15 s)
    RACE_MATCH_LOSING_TIME,    // Competitor winning on corrected handicap (< -15 s)
    RACE_MATCH_TIE,            // Within +/- 15 seconds
} race_match_status_t;

typedef struct {
    char name[16];
    double lat, lon;
    race_rounding_t rounding;
    uint32_t aton_mmsi;        // AIS AtoN MMSI if this mark broadcasts AIS (0 if virtual)
} race_mark_t;

typedef struct {
    char name[RACE_NAME_MAX];
    bool has_start_line;
    bool has_start_pin;
    bool has_start_boat;
    race_mark_t start_pin;     // Left end of start line (facing upwind)
    race_mark_t start_boat;    // Right end / Race Committee boat
    race_mark_t marks[RACE_MAX_MARKS];
    int mark_count;
    int active_mark_idx;       // 0 to mark_count - 1
} race_course_t;

typedef struct {
    uint32_t mmsi;
    char sail_no[16];
    char name[24];
    char boat_model[20];       // e.g. "J/105", "J/24", "C&C 35"
    int16_t phrf;              // PHRF rating in sec/nm (or Portsmouth Yardstick e.g. 900)
    float tcf;                 // Time Correction Factor (e.g. 0.950)

    // Dynamic telemetry (from AIS or telemetry stream)
    double lat, lon;
    float sog_kn;
    float stw_kn;              // Optional Speed Through Water (from $VHW)
    float cog_deg;
    uint16_t heading;
    bool has_pos;
    bool has_heading;
    bool has_stw;
    bool is_own_ship;
    int64_t last_heard_us;

    // Tactical calculated metrics
    float dtm_nm;              // Distance to active mark (nm)
    float brg_deg;             // Bearing to active mark (deg true)
    float vmc_kn;              // Velocity Made Good to mark (knots)
    bool starboard_tack;       // true = Starboard tack (right of way), false = Port tack

    // Handicap deltas relative to Own Ship
    float dist_delta_m;        // Lead on water along course axis (+ ahead of own ship, - behind)
    float time_owed_s;         // Time owed between boats over remaining course (+ own owes, - comp owes)
    float corrected_delta_s;   // Projected corrected margin (+ own ship saving time, - competitor winning)
    race_match_status_t match_status;
    int rank;                  // Projected fleet rank on corrected time (1 = 1st)

    // AIS Safety & Collision Avoidance
    float cpa_dist_nm;         // Closest Point of Approach distance (nm)
    float tcpa_s;              // Time to Closest Point of Approach (seconds)
    bool is_collision_hazard;  // true if CPA < 0.2 nm and TCPA within 15 min
} race_boat_t;

typedef struct {
    race_state_t state;
    race_scoring_t scoring;
    char division[RACE_NAME_MAX]; // e.g. "PHRF Spinnaker A"
    uint32_t own_mmsi;

    // Start line and countdown timer
    int countdown_total_s;     // Total countdown length (e.g. 300 s)
    int countdown_rem_s;       // Seconds remaining to start gun
    int64_t countdown_start_us;
    int64_t race_start_us;

    // Wind conditions & trends
    float twd_deg;             // True Wind Direction (degrees true)
    float tws_kn;              // True Wind Speed (knots)
    float twd_median_deg;      // Running median TWD for shift calculation
    float twd_shift_deg;       // Current shift relative to median (+ lift, - header)
    bool has_wind;
    bool has_twd_median;
    int64_t last_recompute_us;

    // Current & Tidal Stream (Set & Drift)
    float set_deg;             // Direction tidal current is setting towards (0-360 deg true)
    float drift_kn;            // Speed of current stream in knots

    // Target Polars & Performance
    float target_sog_kn;       // Optimum polar boat speed for current TWS/TWA
    float opt_upwind_twa;      // Optimal upwind target angle
    float opt_downwind_twa;    // Optimal downwind target angle
    float polar_perf_pct;      // Current SOG / target polar speed percentage

    // Start line tactical parameters
    float start_line_len_m;    // Length of start line in meters
    float start_line_bias_deg; // Bias angle (+ = Pin favored, - = Boat favored)
    float start_line_bias_m;   // Distance advantage of favored end (meters)
    float own_dist_to_line_m;  // Own boat distance to line (meters, negative if OCS/over line)
    float own_time_to_burn_s;  // Time to burn before reaching line at current speed (+ early, - late)

    // Course, custom polar table, and fleet
    race_polar_table_t custom_polar;
    race_course_t course;
    race_boat_t fleet[RACE_MAX_FLEET];
    int fleet_count;
} race_session_t;

// Initialize a race session
void race_init(race_session_t *r);

// Configure scoring parameters
void race_set_scoring(race_session_t *r, race_scoring_t scoring);

// Start sequence controls
void race_start_countdown(race_session_t *r, int duration_s, int64_t now_us);
void race_sync_countdown(race_session_t *r, int round_to_min, int64_t now_us); // Gun sync to nearest minute
void race_cancel_countdown(race_session_t *r);

// Course and marks management
void race_set_start_line(race_session_t *r, double pin_lat, double pin_lon, double boat_lat, double boat_lon);
bool race_add_mark(race_session_t *r, const char *name, double lat, double lon, race_rounding_t rounding, uint32_t aton_mmsi);
void race_clear_marks(race_session_t *r);
bool race_set_active_mark(race_session_t *r, int mark_idx);
bool race_advance_mark(race_session_t *r);
bool race_step_mark(race_session_t *r, int delta);
float race_course_total_nm(const race_session_t *r);
float race_course_remaining_tail_nm(const race_session_t *r);

// Fleet management & scratch-sheet import
bool race_add_boat(race_session_t *r, uint32_t mmsi, const char *sail_no, const char *name, const char *boat_model, int16_t phrf);
int race_import_scratch_csv(race_session_t *r, const char *csv, bool replace_non_own);
bool race_adopt_scratch_identity(race_session_t *r, uint32_t real_mmsi, const char *name, const char *callsign);
void race_set_boat_tcf(race_session_t *r, uint32_t mmsi, float tcf);
void race_set_own_mmsi(race_session_t *r, uint32_t mmsi);
race_boat_t *race_find_boat(race_session_t *r, uint32_t mmsi);
const race_boat_t *race_get_own_boat(const race_session_t *r);

// Telemetry update: update a boat's position, speed, and course (heading 511 = unavailable)
void race_update_boat_telemetry(race_session_t *r, uint32_t mmsi, double lat, double lon, float sog_kn, float cog_deg, uint16_t heading, int64_t now_us);
bool race_update_mark_from_aton(race_session_t *r, uint32_t mmsi, double lat, double lon);
void race_update_own_stw(race_session_t *r, float stw_kn);
int race_expire_stale(race_session_t *r, int64_t now_us, int64_t max_age_us);

// Wind update
void race_set_wind(race_session_t *r, float twd_deg, float tws_kn);

// Recompute all race metrics (DTM, VMC, laylines, handicap deltas, ranks)
void race_recompute(race_session_t *r, int64_t now_us);

// Calculations and math helpers
float race_calc_vmc(float sog_kn, float cog_deg, float brg_deg);
bool race_calc_starboard_tack(float cog_deg, float twd_deg);
float race_calc_phrf_tod_delta(int16_t own_phrf, int16_t comp_phrf, float dist_rem_nm,
                              float own_sog_kn, float comp_sog_kn, float own_dtm_nm, float comp_dtm_nm);
float race_calc_phrf_tot_factor(int16_t phrf, float a, float b);

// Start line tactical calculations
void race_calc_line_bias(double pin_lat, double pin_lon, double boat_lat, double boat_lon, float twd_deg,
                        float *line_len_m, float *bias_deg, float *bias_m, bool *pin_favored);
float race_calc_dist_to_line(double pin_lat, double pin_lon, double boat_lat, double boat_lon,
                            double own_lat, double own_lon, bool *is_ocs);
float race_calc_time_to_burn(float dist_to_line_m, float sog_kn, int countdown_rem_s);
void race_ping_start_pin(race_session_t *r, double lat, double lon);
void race_ping_start_boat(race_session_t *r, double lat, double lon);

// 2D Polar Performance & Laylines
bool race_parse_polar_csv(race_polar_table_t *out, const char *csv, const char *boat_class);
void race_set_polar_table(race_session_t *r, const race_polar_table_t *p);
void race_reset_polar_table(race_session_t *r);
float race_polar_target_speed(const race_polar_table_t *p, float tws_kn, float twa_deg);
void race_polar_target_vmg_angles(const race_polar_table_t *p, float tws_kn, float *opt_upwind_twa, float *opt_downwind_twa, float *target_sog);
float race_calc_target_speed(float tws_kn, float twa_deg);
void race_calc_target_vmg_angles(float tws_kn, float *opt_upwind_twa, float *opt_downwind_twa, float *target_sog);
void race_calc_laylines(double mark_lat, double mark_lon, float twd_deg, float opt_twa_deg,
                        float *port_layline_brg, float *stbd_layline_brg);

// Current & Tidal Stream (Set & Drift)
void race_calc_current(float sog_kn, float cog_deg, float stw_kn, float hdg_deg,
                       float *set_deg, float *drift_kn);

// Safety & Collision Avoidance (CPA / TCPA)
void race_calc_cpa(double own_lat, double own_lon, float own_sog_kn, float own_cog_deg,
                   double tgt_lat, double tgt_lon, float tgt_sog_kn, float tgt_cog_deg,
                   float *cpa_nm, float *tcpa_s);

// ORC & IRC Handicap Calculators
float race_calc_irc_factor(float irc_rating);
float race_calc_orc_factor(float gph_rating, float tws_kn);

#ifdef __cplusplus
}
#endif
