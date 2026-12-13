// Host bench test for end-to-end NMEA 0183 (!AIVDM/!AIVDO) + Signal K v1 delta
// ingestion into the C race handicap engine (wind damping, North-crossing median,
// tack deadband stability, and PHRF/VMC/polar recomputation).
//
// Usage:
//   bench_race_feed              Run built-in bench assertions (used by run_tests.sh)
//   bench_race_feed --stdin      Read mixed NMEA 0183 and Signal K JSON lines from stdin

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ais.h"
#include "race.h"
#include "signalk_parse.h"

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)

typedef struct {
    race_session_t *race;
    int64_t now_us;
    int ais_msgs;
    int sk_msgs;
} bench_ctx_t;

static void on_sk_msg(const char *json, size_t len, void *user)
{
    (void)len;
    bench_ctx_t *ctx = (bench_ctx_t *)user;
    static signalk_state_t st;
    static bool init = false;
    if (!init) {
        signalk_state_init(&st);
        init = true;
    }
    signalk_event_t ev;
    if (!signalk_parse_json(&st, json, &ev)) return;
    ctx->sk_msgs++;
    if (ev.is_hello) return;

    uint32_t mmsi = ev.mmsi ? ev.mmsi : (ev.is_self ? ctx->race->own_mmsi : 0);
    if (ev.has_pos && mmsi != 0) {
        race_boat_t *b = race_find_boat(ctx->race, mmsi);
        float sog = ev.has_sog ? ev.sog_kn : (b ? b->sog_kn : 0.0f);
        float cog = ev.has_cog ? ev.cog_deg : (b ? b->cog_deg : 0.0f);
        uint16_t hdg = ev.has_heading ? ev.heading_deg : (b ? b->heading : 511);
        race_update_boat_telemetry(ctx->race, mmsi, ev.lat, ev.lon, sog, cog, hdg, ctx->now_us);
    }
    if (ev.is_self && ev.has_stw) {
        race_update_own_stw(ctx->race, ev.stw_kn);
    }
    if (ev.has_true_wind) {
        race_set_wind(ctx->race, ev.twd_deg, ev.tws_kn);
    }
}

static void run_builtin_bench(void)
{
    race_session_t r;
    race_init(&r);
    race_set_own_mmsi(&r, 368000001u);
    race_add_boat(&r, 368000001u, "USA 228", "Kahala", "Sabre 36-2", 108);
    race_add_boat(&r, 368000002u, "USA 32767", "Osprey", "C&C 44", 69);
    race_add_mark(&r, "House Island", 42.5695, -70.7720, RACE_ROUNDING_PORT, 0);

    // 1. Tack deadband stability test:
    // Start cleanly on Starboard tack (TWD 180, COG 135 -> TWA +45).
    int64_t t_us = 10000000LL;
    race_set_wind(&r, 180.0f, 12.0f);
    race_update_boat_telemetry(&r, 368000001u, 42.5535, -70.7710, 6.2f, 135.0f, 135, t_us);
    race_recompute(&r, t_us);
    const race_boat_t *own = race_get_own_boat(&r);
    CHECK(own != NULL);
    CHECK(own->starboard_tack == true);

    // Choppy head-to-wind noise within +-1.5 deg must NOT flip tack.
    const float chop_cogs[] = {179.0f, 181.2f, 178.8f, 181.5f, 179.5f};
    for (size_t i = 0; i < sizeof(chop_cogs) / sizeof(chop_cogs[0]); i++) {
        t_us += 1000000LL;
        race_update_boat_telemetry(&r, 368000001u, 42.5536 + i * 0.0001, -70.7710,
                                   5.8f, chop_cogs[i], (uint16_t)chop_cogs[i], t_us);
        race_recompute(&r, t_us);
        own = race_get_own_boat(&r);
        CHECK(own->starboard_tack == true);
    }

    // Decisive tack to Port (COG 225 -> TWA -45) must flip cleanly to Port.
    t_us += 1000000LL;
    race_update_boat_telemetry(&r, 368000001u, 42.5542, -70.7712, 6.1f, 225.0f, 225, t_us);
    race_recompute(&r, t_us);
    own = race_get_own_boat(&r);
    CHECK(own->starboard_tack == false);

    // 2. Wind median across North (355 deg <-> 5 deg wrap-around on a fresh session):
    race_session_t rn;
    race_init(&rn);
    const float north_twds[] = {356.0f, 358.0f, 1.0f, 3.0f, 359.0f, 2.0f, 357.0f, 4.0f};
    int64_t tn_us = 10000000LL;
    for (size_t i = 0; i < sizeof(north_twds) / sizeof(north_twds[0]); i++) {
        tn_us += 2000000LL;
        race_set_wind(&rn, north_twds[i], 14.0f);
        race_recompute(&rn, tn_us);
    }
    CHECK(rn.has_twd_median);
    // Median of {356..4} must sit near 0/360 (within 6 degrees of North), never near 180!
    float dist_north = fabsf(rn.twd_median_deg > 180.0f ? rn.twd_median_deg - 360.0f : rn.twd_median_deg);
    CHECK(dist_north < 6.0f);
    CHECK(fabsf(rn.twd_shift_deg) < 10.0f);

    // 3. Signal K delta + AIS stream ingestion via signalk_stream_feed:
    signalk_stream_t sks;
    signalk_stream_init(&sks);
    bench_ctx_t ctx = {.race = &r, .now_us = t_us + 2000000LL, .ais_msgs = 0, .sk_msgs = 0};
    const char *sk_frames =
        "{\"version\":\"1.7.0\",\"self\":\"vessels.urn:mrn:imo:mmsi:368000001\"}\n"
        "{\"context\":\"vessels.urn:mrn:imo:mmsi:368000001\",\"updates\":[{\"values\":["
        "{\"path\":\"navigation.position\",\"value\":{\"latitude\":42.5560,\"longitude\":-70.7715}},"
        "{\"path\":\"navigation.speedOverGround\",\"value\":3.29},"
        "{\"path\":\"navigation.courseOverGroundTrue\",\"value\":0.7854},"
        "{\"path\":\"environment.wind.directionTrue\",\"value\":3.14159},"
        "{\"path\":\"environment.wind.speedTrue\",\"value\":6.173}"
        "]}]}\n"
        "{\"context\":\"vessels.urn:mrn:imo:mmsi:368000002\",\"updates\":[{\"values\":["
        "{\"path\":\"navigation.position\",\"value\":{\"latitude\":42.5550,\"longitude\":-70.7718}},"
        "{\"path\":\"navigation.speedOverGround\",\"value\":3.60},"
        "{\"path\":\"navigation.courseOverGroundTrue\",\"value\":0.7500}"
        "]}]}\n";
    CHECK(signalk_stream_feed(&sks, (const uint8_t *)sk_frames, strlen(sk_frames), on_sk_msg, NULL, &ctx));
    CHECK(ctx.sk_msgs == 3);
    race_recompute(&r, ctx.now_us);

    own = race_get_own_boat(&r);
    const race_boat_t *comp = race_find_boat(&r, 368000002u);
    CHECK(own != NULL && comp != NULL);
    CHECK(own->has_pos && comp->has_pos);
    CHECK(fabsf(own->sog_kn - 6.395f) < 0.1f);
    CHECK(fabsf(r.twd_deg - 180.0f) < 1.0f);
    CHECK(fabsf(r.tws_kn - 12.0f) < 0.15f);
    CHECK(r.target_sog_kn > 5.0f && r.polar_perf_pct > 50.0f);
    CHECK(isfinite(comp->corrected_delta_s));

    printf("bench_race_feed: all NMEA/Signal K wind, deadband, and handicap tests passed!\n");
}

static void run_stdin_bench(void)
{
    race_session_t r;
    race_init(&r);
    race_set_own_mmsi(&r, 368000001u);
    race_add_boat(&r, 368000001u, "USA 228", "Kahala", "Sabre 36-2", 108);
    race_add_mark(&r, "House Island", 42.5695, -70.7720, RACE_ROUNDING_PORT, 0);

    ais_parser_t ap;
    ais_parser_init(&ap);
    signalk_stream_t sks;
    signalk_stream_init(&sks);
    bench_ctx_t ctx = {.race = &r, .now_us = 10000000LL, .ais_msgs = 0, .sk_msgs = 0};

    char line[4096];
    while (fgets(line, sizeof(line), stdin)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;
        ctx.now_us += 1000000LL;
        if (line[0] == '{') {
            line[len] = '\n';
            signalk_stream_feed(&sks, (const uint8_t *)line, len + 1, on_sk_msg, NULL, &ctx);
        } else if (line[0] == '!' || line[0] == '$') {
            ais_report_t rep;
            if (ais_parse_line(&ap, line, (uint32_t)(ctx.now_us / 1000LL), &rep) == AIS_RESULT_REPORT &&
                (rep.fields & AIS_F_POS)) {
                ctx.ais_msgs++;
                race_update_boat_telemetry(&r, rep.mmsi, rep.lat, rep.lon,
                                           (rep.fields & AIS_F_SOG) ? rep.sog_kn : 0.0f,
                                           (rep.fields & AIS_F_COG) ? rep.cog_deg : 0.0f,
                                           (rep.fields & AIS_F_HEADING) ? rep.heading : 511,
                                           ctx.now_us);
            }
        }
        race_recompute(&r, ctx.now_us);
    }

    const race_boat_t *own = race_get_own_boat(&r);
    printf("{\"ais_msgs\":%d,\"sk_msgs\":%d,\"fleet\":%d,\"twd\":%.1f,\"tws\":%.1f,\"own_sog\":%.2f,\"polar_pct\":%.1f}\n",
           ctx.ais_msgs, ctx.sk_msgs, r.fleet_count, r.twd_deg, r.tws_kn,
           own ? own->sog_kn : 0.0f, r.polar_perf_pct);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--stdin") == 0) {
        run_stdin_bench();
    } else {
        run_builtin_bench();
    }
    return 0;
}
