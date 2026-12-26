#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "race.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        printf("FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

#define CHECK_NEAR(a, b, eps) do { \
    if (fabs((double)(a) - (double)(b)) >= (eps)) { \
        printf("FAIL: %s:%d: %s (%f) != %s (%f)\n", __FILE__, __LINE__, #a, (double)(a), #b, (double)(b)); \
        return 1; \
    } \
} while (0)

int main(void)
{
    printf("running race engine tests...\n");

    // 1. Test VMC calculation
    float vmc1 = race_calc_vmc(6.0f, 45.0f, 45.0f);
    CHECK_NEAR(vmc1, 6.0f, 0.01f); // Sailing directly to mark

    float vmc2 = race_calc_vmc(6.0f, 45.0f, 105.0f); // 60 degrees off
    CHECK_NEAR(vmc2, 3.0f, 0.05f); // 6.0 * cos(60) = 3.0

    float vmc3 = race_calc_vmc(6.0f, 0.0f, 90.0f); // 90 degrees off
    CHECK_NEAR(vmc3, 0.0f, 0.01f);

    // 2. Test tack calculation
    // Wind from North (000 deg)
    // Heading 315 (Northwest): wind comes over Starboard side -> Starboard tack (right of way!)
    // Heading 045 (Northeast): wind comes over Port side -> Port tack
    bool tack_nw = race_calc_starboard_tack(315.0f, 0.0f);  // Starboard tack
    bool tack_ne = race_calc_starboard_tack(45.0f, 0.0f);   // Port tack
    CHECK(tack_nw == true);
    CHECK(tack_ne == false);

    // 3. Test PHRF Time-on-Distance delta math
    // Own boat PHRF = 90 (e.g. J/105)
    // Competitor PHRF = 168 (e.g. J/24, owes 78 s/nm)
    // Course distance remaining = 2.0 nm
    // Time allowance = (168 - 90) * 2.0 = 156.0 s
    // If own boat takes 1200 s to finish, and competitor takes 1400 s:
    // Water lead = 1400 - 1200 = 200 s
    // Corrected delta = 200 - 156 = +44 s (Own boat saving time by 44 s!)
    float delta1 = race_calc_phrf_tod_delta(90, 168, 2.0f, 6.0f, 5.142857f, 2.0f, 2.0f);
    // Own boat time: 2.0 / 6.0 * 3600 = 1200 s
    // Comp boat time: 2.0 / 5.142857 * 3600 = 1400 s
    // Water lead = 200 s, Time owed = 156 s -> Delta = +44 s
    CHECK_NEAR(delta1, 44.0f, 1.0f);

    // 4. Test full session state, fleet, and recompute
    race_session_t session;
    race_init(&session);
    race_set_own_mmsi(&session, 368000001);
    race_set_wind(&session, 0.0f, 12.0f); // Wind from 000 deg @ 12 kn

    // Set course: start line and Windward mark 1.5 nm North
    race_set_start_line(&session, 47.6000, -122.3550, 47.6000, -122.3520);
    race_add_mark(&session, "Windward", 47.6250, -122.3535, RACE_ROUNDING_PORT, 0);

    // Add fleet
    race_add_boat(&session, 368000001, "USA 105", "Our J/105", "J/105", 90);
    race_add_boat(&session, 368000002, "USA 42",  "Velocity",  "J/105", 90);
    race_add_boat(&session, 368000003, "118",     "Blue Streak","J/24",  168);

    // Update positions:
    // Own boat: lat 47.6100, lon -122.3535 (closer to mark, SOG 6.2 kn, heading 010)
    race_update_boat_telemetry(&session, 368000001, 47.6100, -122.3535, 6.2f, 10.0f, 10, 1000000);
    // Velocity: same PHRF (90), but slightly further back at 47.6080, SOG 6.0 kn
    race_update_boat_telemetry(&session, 368000002, 47.6080, -122.3535, 6.0f, 10.0f, 10, 1000000);
    // Blue Streak: J/24 (PHRF 168), at 47.6070, SOG 5.2 kn
    race_update_boat_telemetry(&session, 368000003, 47.6070, -122.3535, 5.2f, 10.0f, 10, 1000000);

    race_recompute(&session, 1000000);

    const race_boat_t *own = race_get_own_boat(&session);
    CHECK(own != NULL);
    CHECK_NEAR(own->dtm_nm, 0.90f, 0.15f);

    const race_boat_t *velocity = race_find_boat(&session, 368000002);
    CHECK(velocity != NULL);
    // Since Velocity is behind own boat and has identical PHRF (90), own boat is beating them!
    CHECK(velocity->corrected_delta_s > 0.0f);
    CHECK(velocity->match_status == RACE_MATCH_SAVING_TIME);

    // 5. Test countdown timer & start sequence
    race_start_countdown(&session, 300, 1000000); // 5 min countdown
    CHECK(session.state == RACE_STATE_PRESTART);
    CHECK(session.countdown_rem_s == 300);

    race_recompute(&session, 1000000 + 45 * 1000000LL); // 45 seconds later
    CHECK(session.countdown_rem_s == 255);

    // Gun sync: round to nearest minute, and verify subsequent recompute preserves sync
    race_sync_countdown(&session, 1, 1000000 + 45 * 1000000LL);
    CHECK(session.countdown_rem_s == 240); // Synced to 4:00
    race_recompute(&session, 1000000 + 55 * 1000000LL); // 10s after sync
    CHECK(session.countdown_rem_s == 230); // Must be 3:50, not reverted to 4:05!

    // Check Fleet Rank Order: Own boat is ahead of Velocity (+delta) and Blue Streak -> Own rank == 1
    CHECK(own->rank == 1);
    CHECK(velocity->rank > 1);
    // Add a faster boat well ahead of Own Ship so it beats Own Ship -> negative corrected_delta_s => Rank 1
    race_add_boat(&session, 368000004, "USA 999", "Rocket", "Melges 32", 90);
    race_update_boat_telemetry(&session, 368000004, 47.6200, -122.3535, 8.0f, 0.0f, 0, 1000000);
    race_recompute(&session, 1000000 + 55 * 1000000LL);
    const race_boat_t *rocket = race_find_boat(&session, 368000004);
    CHECK(rocket != NULL);
    CHECK(rocket->corrected_delta_s < 0.0f);
    CHECK(rocket->match_status == RACE_MATCH_LOSING_TIME);
    CHECK(rocket->has_heading == true && rocket->heading == 0); // Due North heading preserved
    CHECK(rocket->rank == 1);
    CHECK(own->rank == 2);

    // 6. Test Start Line Bias, Distance-to-Line, and Time-to-Burn
    // Line: Pin at West (42.5535, -70.7745), RC boat at East (42.5535, -70.7685) ~ 490m East-West
    float line_len_m = 0.0f, bias_deg = 0.0f, bias_m = 0.0f;
    bool pin_fav = false;
    // Wind from 010 deg (NNE): RC boat (East) is upwind of Pin (West) by 85.4m -> RC Boat end favored!
    race_calc_line_bias(42.5535, -70.7745, 42.5535, -70.7685, 10.0f,
                        &line_len_m, &bias_deg, &bias_m, &pin_fav);
    CHECK_NEAR(line_len_m, 492.0f, 10.0f);
    CHECK_NEAR(bias_deg, 10.0f, 1.0f);
    CHECK(pin_fav == false);
    CHECK_NEAR(bias_m, 85.0f, 5.0f);

    // Wind from 350 deg (NNW): Pin (West) is upwind of RC boat (East) -> Pin end favored!
    race_calc_line_bias(42.5535, -70.7745, 42.5535, -70.7685, 350.0f,
                        &line_len_m, &bias_deg, &bias_m, &pin_fav);
    CHECK(pin_fav == true);
    CHECK_NEAR(bias_deg, 10.0f, 1.0f);
    CHECK_NEAR(bias_m, 85.0f, 5.0f);

    // Equator start line & signed bias check on session
    race_session_t eq;
    race_init(&eq);
    race_set_own_mmsi(&eq, 368000001);
    race_set_wind(&eq, 350.0f, 12.0f);
    race_set_start_line(&eq, 0.0, -0.00443, 0.0, 0.0); // Equator E-W line
    race_add_boat(&eq, 368000001, "1", "Own", "J/105", 90);
    race_update_boat_telemetry(&eq, 368000001, -0.002, -0.002, 6.0f, 0.0f, 0, 1000000);
    race_recompute(&eq, 1000000);
    CHECK(eq.course.has_start_line == true);
    CHECK(eq.start_line_len_m > 400.0f);
    CHECK(eq.start_line_bias_deg > 0.0f); // Pin favored -> positive signed bias
    race_set_wind(&eq, 10.0f, 12.0f);
    race_recompute(&eq, 2000000);
    CHECK(eq.start_line_bias_deg < 0.0f); // Boat favored -> negative signed bias

    // Wind at 000 deg North median does not reset every tick
    race_set_wind(&eq, 0.0f, 12.0f);
    eq.has_twd_median = false;
    race_recompute(&eq, 3000000);
    CHECK(eq.has_twd_median == true);
    CHECK_NEAR(eq.twd_median_deg, 0.0f, 0.01f);
    race_set_wind(&eq, 20.0f, 12.0f);
    race_recompute(&eq, 4000000);
    CHECK_NEAR(eq.twd_median_deg, 0.4f, 0.05f);

    // Distance to line from pre-start (South of line at 42.5500, -70.7715 ~ 389m South)
    bool is_ocs = false;
    float dist_prestart = race_calc_dist_to_line(42.5535, -70.7745, 42.5535, -70.7685,
                                                42.5500, -70.7715, &is_ocs);
    CHECK(is_ocs == false);
    CHECK_NEAR(dist_prestart, 389.0f, 10.0f);

    // Distance to line when OCS (North of line at 42.5550, -70.7715 ~ 166m North)
    float dist_ocs = race_calc_dist_to_line(42.5535, -70.7745, 42.5535, -70.7685,
                                           42.5550, -70.7715, &is_ocs);
    CHECK(is_ocs == true);
    CHECK_NEAR(dist_ocs, 166.0f, 10.0f);

    // Time to burn at 6.0 kn (3.086 m/s):
    // 100m to line takes 32.4s. With 60s remaining, burn = 60 - 32.4 = +27.6s (kill time!)
    float ttb_early = race_calc_time_to_burn(100.0f, 6.0f, 60);
    CHECK_NEAR(ttb_early, 27.6f, 0.5f);

    // With 20s remaining, burn = 20 - 32.4 = -12.4s (late / accelerate!)
    float ttb_late = race_calc_time_to_burn(100.0f, 6.0f, 20);
    CHECK_NEAR(ttb_late, -12.4f, 0.5f);

    // Stationary boat 100m away cannot make the line (-999 sentinel)
    CHECK(race_calc_time_to_burn(100.0f, 0.0f, 60) < -500.0f);

    // 7. Test 2D Polar Speed Interpolation and Target VMG Angles
    float spd_upwind = race_calc_target_speed(12.0f, 42.0f);
    CHECK(spd_upwind > 6.5f && spd_upwind < 7.5f); // ~6.9 kn for 36ft cruiser
    float spd_beam = race_calc_target_speed(14.0f, 90.0f);
    CHECK(spd_beam > 8.0f && spd_beam < 9.0f);    // ~8.4 kn on a reach
    float opt_up = 0.0f, opt_dn = 0.0f, opt_sog = 0.0f;
    race_calc_target_vmg_angles(14.0f, &opt_up, &opt_dn, &opt_sog);
    CHECK_NEAR(opt_up, 41.4f, 1.0f);
    CHECK_NEAR(opt_dn, 152.5f, 2.0f);

    // 8. Test Set & Drift Current Calculation
    // Boat heading North (000) at 6.0 kn STW, but SOG is 7.0 kn COG 000 -> 1.0 kn current setting North (000)
    float set = 0.0f, drift = 0.0f;
    race_calc_current(7.0f, 0.0f, 6.0f, 0.0f, &set, &drift);
    CHECK_NEAR(drift, 1.0f, 0.05f);
    CHECK_NEAR(set, 0.0f, 1.0f);

    // 9. Test Laylines Calculation
    // Mark at (42.56, -70.77), TWD 010 deg, opt TWA 42 deg:
    // Starboard tack sails 328 -> approaches mark from 148 deg; Port tack sails 052 -> approaches from 232 deg
    float port_lay = 0.0f, stbd_lay = 0.0f;
    race_calc_laylines(42.56, -70.77, 10.0f, 42.0f, &port_lay, &stbd_lay);
    CHECK_NEAR(stbd_lay, 148.0f, 0.5f);
    CHECK_NEAR(port_lay, 232.0f, 0.5f);

    // 10. Test AIS CPA & TCPA Collision Detection (including antimeridian wrap)
    float cpa_dist = 0.0f, tcpa_sec = 0.0f;
    race_calc_cpa(42.55, -70.77, 10.0f, 0.0f,
                  42.5667, -70.77, 10.0f, 180.0f,
                  &cpa_dist, &tcpa_sec);
    CHECK_NEAR(cpa_dist, 0.0f, 0.05f);
    CHECK_NEAR(tcpa_sec, 180.0f, 10.0f);

    race_calc_cpa(0.0, 179.99, 10.0f, 90.0f,
                  0.0, -179.99, 10.0f, 270.0f,
                  &cpa_dist, &tcpa_sec);
    CHECK_NEAR(cpa_dist, 0.0f, 0.05f);
    CHECK(tcpa_sec > 0.0f && tcpa_sec < 300.0f);

    // 11. Test Line Pinging
    race_ping_start_pin(&session, 42.5510, -70.7750);
    race_ping_start_boat(&session, 42.5510, -70.7690);
    CHECK_NEAR(session.course.start_pin.lat, 42.5510, 0.0001);
    CHECK_NEAR(session.course.start_boat.lon, -70.7690, 0.0001);

    // 12. Test ORC, IRC, and Portsmouth Handicap Calculators
    float irc_factor = race_calc_irc_factor(1.025f);
    CHECK_NEAR(irc_factor, 1.025f, 0.001f);
    float orc_factor = race_calc_orc_factor(600.0f, 12.0f);
    CHECK_NEAR(orc_factor, 1.0f, 0.05f);

    race_set_scoring(&session, RACE_SCORING_PORTSMOUTH);
    race_find_boat(&session, 368000001)->phrf = 900;  // Fast PY 900
    race_find_boat(&session, 368000003)->phrf = 1200; // Slower PY 1200
    race_recompute(&session, 2000000);
    CHECK(isfinite(race_find_boat(&session, 368000003)->corrected_delta_s));

    // 13. Test NaN and negative angle safety + Fleet full update
    CHECK(race_calc_starboard_tack(-45.0f, 0.0f) == true);
    CHECK(race_calc_starboard_tack(-765.0f, 0.0f) == true);
    CHECK(race_calc_phrf_tod_delta(90, 120, NAN, 6.0f, 6.0f, 1.0f, 1.0f) == 0.0f);
    for (uint32_t i = 0; i < RACE_MAX_FLEET + 5; i++) {
        race_update_boat_telemetry(&eq, 368100000 + i, 0.01, 0.01, 5.0f, 0.0f, 511, 1000 + i);
    }
    CHECK(eq.fleet_count == RACE_MAX_FLEET);
    CHECK(race_get_own_boat(&eq) != NULL); // Own boat was not evicted!
    CHECK(race_add_boat(&eq, 368000001, "1", "OwnRenamed", "J/105", 90) == true); // Updating existing works when full
    CHECK(race_add_boat(&eq, 0, "0", "Zero", "None", 100) == false); // mmsi 0 rejected

    // 14. Test AtoN mark update (does not pollute fleet), single-end ping safety,
    //     wind-oriented OCS, sync from IDLE, custom TCF preservation, and zero-TCPA CPA hazard
    race_session_t edge;
    race_init(&edge);
    race_set_own_mmsi(&edge, 368000001);
    race_add_boat(&edge, 368000001, "USA 228", "Kahala", "Sabre 36-2", 108);
    race_set_boat_tcf(&edge, 368000001, 1.075f);
    // Re-adding boat with empty strings and updated PHRF must preserve name/sail/custom TCF
    race_add_boat(&edge, 368000001, "", "", "", 102);
    const race_boat_t *own_edge = race_find_boat(&edge, 368000001);
    CHECK(strcmp(own_edge->name, "Kahala") == 0);
    CHECK(strcmp(own_edge->sail_no, "USA 228") == 0);
    CHECK_NEAR(own_edge->tcf, 1.075f, 0.001f);

    // Sync countdown from IDLE starts a 5-min sequence instead of no-op
    race_sync_countdown(&edge, 1, 1000000);
    CHECK(edge.state == RACE_STATE_PRESTART);
    CHECK(edge.countdown_rem_s == 300);

    // Pinging only Pin must NOT activate a Null-Island start line until RC is also pinged
    race_ping_start_pin(&edge, 42.5535, -70.7745);
    CHECK(edge.course.has_start_line == false);
    race_ping_start_boat(&edge, 42.5535, -70.7685);
    CHECK(edge.course.has_start_line == true);

    // AtoN update moves the tracked mark and never inserts the buoy into fleet[]
    race_add_mark(&edge, "Windward", 42.5690, -70.7720, RACE_ROUNDING_PORT, 993680001);
    int before_fleet = edge.fleet_count;
    CHECK(race_update_mark_from_aton(&edge, 993680001, 42.5700, -70.7710) == true);
    CHECK_NEAR(edge.course.marks[0].lat, 42.5700, 0.0001);
    race_update_boat_telemetry(&edge, 993680001, 42.5705, -70.7715, 0.0f, 0.0f, 511, 2000000);
    CHECK(edge.fleet_count == before_fleet);
    CHECK_NEAR(edge.course.marks[0].lat, 42.5705, 0.0001);

    // Wind-oriented OCS check: Southerly wind (180 deg) makes South the course side
    race_set_wind(&edge, 180.0f, 12.0f);
    race_update_boat_telemetry(&edge, 368000001, 42.5520, -70.7715, 6.0f, 180.0f, 180, 2000000);
    // Add matched-speed parallel vessel 0.10 nm away (tcpa == 0, cpa < 0.25 nm -> collision hazard!)
    race_add_boat(&edge, 368000009, "USA 9", "CloseMate", "J/105", 90);
    race_update_boat_telemetry(&edge, 368000009, 42.5520, -70.7700, 6.0f, 180.0f, 180, 2000000);
    // Add diverging vessel 0.10 nm away heading opposite direction (tcpa < 0 -> NOT a hazard!)
    race_add_boat(&edge, 368000010, "USA 10", "Diverging", "J/105", 90);
    race_update_boat_telemetry(&edge, 368000010, 42.5535, -70.7715, 6.0f, 0.0f, 0, 2000000);
    race_recompute(&edge, 2000000);
    CHECK(edge.own_dist_to_line_m < 0.0f); // South of line with South wind = OCS
    CHECK(race_find_boat(&edge, 368000009)->is_collision_hazard == true);
    CHECK(race_find_boat(&edge, 368000010)->tcpa_s < 0.0f);
    CHECK(race_find_boat(&edge, 368000010)->is_collision_hazard == false);

    // 15. Test full-leg PHRF ToD allowance near mark (does not collapse to 0 as dtm -> 0),
    //     rapid zero-dt recompute wind median stability, and stale AIS expiry
    race_session_t leg;
    race_init(&leg);
    race_set_own_mmsi(&leg, 368000001);
    race_set_wind(&leg, 0.0f, 12.0f);
    race_set_start_line(&leg, 42.5500, -70.7740, 42.5500, -70.7700);
    race_add_mark(&leg, "Windward", 42.5750, -70.7720, RACE_ROUNDING_PORT, 0); // ~1.50 nm leg
    race_add_boat(&leg, 368000001, "USA 1", "FastBoat", "J/105", 90);
    race_add_boat(&leg, 368000002, "USA 2", "SlowBoat", "J/24", 168); // owed 78 s/nm (~117s on 1.5nm leg)
    // Both boats just 0.05 nm short of Windward mark, neck-and-neck on the water:
    // SlowBoat is easily saving its 117s PHRF allowance -> FastBoat is losing time!
    race_update_boat_telemetry(&leg, 368000001, 42.5742, -70.7720, 6.0f, 0.0f, 0, 1000000);
    race_update_boat_telemetry(&leg, 368000002, 42.5741, -70.7720, 5.5f, 0.0f, 0, 1000000);
    race_recompute(&leg, 1000000);
    const race_boat_t *slow_near_mark = race_find_boat(&leg, 368000002);
    CHECK(slow_near_mark != NULL);
    CHECK(slow_near_mark->corrected_delta_s < -90.0f); // FastBoat owes ~117s over the 1.5 nm leg
    CHECK(slow_near_mark->match_status == RACE_MATCH_LOSING_TIME);

    // Rapid HTTP polling at identical timestamps must not drag wind median faster
    race_set_wind(&leg, 30.0f, 12.0f);
    float med_before = leg.twd_median_deg;
    for (int k = 0; k < 50; k++) {
        race_recompute(&leg, 1000000); // dt == 0
    }
    CHECK_NEAR(leg.twd_median_deg, med_before, 0.001f);

    // Expire stale vessels while retaining own boat
    race_update_boat_telemetry(&leg, 368000099, 42.5600, -70.7720, 5.0f, 0.0f, 0, 1000000);
    CHECK(race_find_boat(&leg, 368000099) != NULL);
    int expired = race_expire_stale(&leg, 1000000 + 700LL * 1000000LL, 600LL * 1000000LL);
    CHECK(expired >= 2); // SlowBoat and 368000099 expired; FastBoat (own) kept
    CHECK(race_find_boat(&leg, 368000099) == NULL);
    CHECK(race_get_own_boat(&leg) != NULL);

    // 16. Test Custom ORC / CSV Polar Table Parsing, Bilinear Interpolation, and VMG Angle Solver
    const char *orc_polar =
        "# J/105 ORC Polar\n"
        "twa/tws;6;8;10;12;16;20\n"
        "40;4.9;5.8;6.3;6.6;6.8;6.9\n"
        "52;5.5;6.4;6.9;7.2;7.5;7.7\n"
        "75;5.9;6.8;7.4;7.9;8.5;9.1\n"
        "90;6.0;7.0;7.7;8.3;9.2;10.1\n"
        "120;5.6;6.7;7.6;8.4;9.8;11.4\n"
        "150;4.2;5.4;6.5;7.5;9.1;10.8\n"
        "170;3.4;4.5;5.6;6.6;8.1;9.6\n";
    race_polar_table_t j105_pol;
    CHECK(race_parse_polar_csv(&j105_pol, orc_polar, "J/105") == true);
    CHECK(j105_pol.ntws == 6);
    CHECK(j105_pol.ntwa == 7);
    CHECK_NEAR(race_polar_target_speed(&j105_pol, 12.0f, 90.0f), 8.3f, 0.05f);
    // Midpoint interpolation at 11 kn, 46 deg (between 10/12 kn and 40/52 deg)
    float mid_spd = race_polar_target_speed(&j105_pol, 11.0f, 46.0f);
    CHECK_NEAR(mid_spd, 6.75f, 0.1f);
    float pol_up = 0.0f, pol_dn = 0.0f, pol_vmg_spd = 0.0f;
    race_polar_target_vmg_angles(&j105_pol, 12.0f, &pol_up, &pol_dn, &pol_vmg_spd);
    CHECK(pol_up >= 38.0f && pol_up <= 46.0f);
    CHECK(pol_dn >= 145.0f && pol_dn <= 170.0f);

    race_set_polar_table(&leg, &j105_pol);
    race_set_wind(&leg, 0.0f, 12.0f);
    race_update_boat_telemetry(&leg, 368000001, 42.5600, -70.7720, 8.3f, 90.0f, 90, 2000000);
    race_recompute(&leg, 2000000);
    CHECK_NEAR(leg.target_sog_kn, 8.3f, 0.05f);
    CHECK_NEAR(leg.polar_perf_pct, 100.0f, 1.0f);

    // 17. Test YachtScoring / Clubspot Scratch-Sheet CSV Import & AIS Identity Adoption
    const char *scratch_csv =
        "Boat Name,Sail Number,Boat Type,PHRF,MMSI\n"
        "\"Osprey\",USA 32767,C&C 44,69,\n"
        "Mischief,USA 73335,Frers 38,81,368000003\n"
        "Puffin,USA 227,Pearson 10M,150,\n";
    int n_imp = race_import_scratch_csv(&leg, scratch_csv, true);
    CHECK(n_imp == 3);
    CHECK(race_get_own_boat(&leg) != NULL); // Own boat preserved on replace_non_own
    const race_boat_t *mischief = race_find_boat(&leg, 368000003);
    CHECK(mischief != NULL && mischief->phrf == 81);

    // Osprey had no MMSI in CSV; when real AIS MMSI 368000002 reports "OSPREY", adopt its PHRF 69!
    CHECK(race_adopt_scratch_identity(&leg, 368000002, "OSPREY", "") == true);
    const race_boat_t *osprey = race_find_boat(&leg, 368000002);
    CHECK(osprey != NULL && osprey->phrf == 69 && strcmp(osprey->boat_model, "C&C 44") == 0);

    // 18. Test Multi-Leg Government-Mark Course Distance, Stepping, & Full-Course PHRF Allowance
    race_session_t tri;
    race_init(&tri);
    race_set_own_mmsi(&tri, 368000001);
    race_set_wind(&tri, 10.0f, 14.0f);
    race_set_start_line(&tri, 42.5535, -70.7745, 42.5535, -70.7685);
    race_add_mark(&tri, "House Island", 42.5695, -70.7720, RACE_ROUNDING_PORT, 0);     // Leg 1 (~0.96 nm)
    race_add_mark(&tri, "Newcomb Ledge", 42.5535, -70.7420, RACE_ROUNDING_STARBOARD, 0); // Leg 2 (~1.64 nm)
    race_add_mark(&tri, "Gales Finish", 42.5535, -70.7715, RACE_ROUNDING_PORT, 0);     // Leg 3 (~1.31 nm)
    float total_tri = race_course_total_nm(&tri);
    float tail_tri = race_course_remaining_tail_nm(&tri);
    CHECK(total_tri > 3.7f && total_tri < 4.2f);
    CHECK(tail_tri > 2.7f && tail_tri < 3.2f);
    CHECK(race_step_mark(&tri, 1) == true && tri.course.active_mark_idx == 1);
    CHECK(race_step_mark(&tri, -1) == true && tri.course.active_mark_idx == 0);

    printf("all race engine tests passed!\n");
    return 0;
}
