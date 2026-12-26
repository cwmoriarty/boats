// Sailing race mode for the 800x800 round display:
// 1. Draws start line, multi-leg course marks, active leg, and port/starboard
//    laylines directly on the chart layer.
// 2. Provides a gloved-hand round Race Cockpit overlay (5m Start, Sync Gun,
//    Ping Pin/RC/Mark, Prev/Next Leg, Rank, Handicap Delta, Polar %, VMC/DTM).

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif
#include "esp_timer.h"
#include "geo.h"
#include "race.h"
#include "race_mgr.h"
#include "ui.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define TOAST_DURATION_MS 2500
#define LAYLINE_LEN_NM    1.5f
#define LAYLINE_MAX_PX    320.0f

static lv_obj_t *s_root;
static lv_obj_t *s_title_lbl, *s_sub_lbl;
static lv_obj_t *s_clock_lbl, *s_line_lbl, *s_rank_lbl, *s_delta_lbl;
static lv_obj_t *s_card_val[4], *s_card_sub[4];
static lv_obj_t *s_layer_btn_lbl;
static lv_timer_t *s_timer;

static bool s_map_layer_on = true;
static uint32_t s_toast_since;
static char s_toast_msg[64];
static race_session_t *s_snap;
static uint32_t s_snap_gen = UINT32_MAX;

static race_session_t *take_snap(void)
{
    if (!s_snap) {
#ifdef ESP_PLATFORM
        s_snap = heap_caps_calloc(1, sizeof(race_session_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
        if (!s_snap) s_snap = calloc(1, sizeof(race_session_t));
    }
    uint32_t g = race_mgr_generation();
    if (s_snap && g != s_snap_gen) {
        race_mgr_get_snapshot(s_snap);
        s_snap_gen = g;
    }
    return s_snap;
}

// ---------------------------------------------------------------------------
// Map drawing helpers (chart canvas)
// ---------------------------------------------------------------------------

static void draw_seg(lv_layer_t *layer, lv_point_precise_t a, lv_point_precise_t b,
                     lv_color_t color, int width, lv_opa_t opa)
{
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.p1 = a;
    d.p2 = b;
    d.color = color;
    d.width = width;
    d.opa = opa;
    d.round_start = d.round_end = 1;
    lv_draw_line(layer, &d);
}

static void draw_dashed(lv_layer_t *layer, lv_point_precise_t a, lv_point_precise_t b,
                        lv_color_t color, int width, lv_opa_t opa, float dash_px, float gap_px)
{
    float dx = b.x - a.x, dy = b.y - a.y;
    float len = hypotf(dx, dy);
    if (len < 1.0f) return;
    float ux = dx / len, uy = dy / len;
    for (float t = 0.0f; t < len; t += dash_px + gap_px) {
        float t1 = fminf(t + dash_px, len);
        lv_point_precise_t p0 = {a.x + ux * t, a.y + uy * t};
        lv_point_precise_t p1 = {a.x + ux * t1, a.y + uy * t1};
        draw_seg(layer, p0, p1, color, width, opa);
    }
}

static void draw_halo_dashed(lv_layer_t *layer, lv_point_precise_t a, lv_point_precise_t b,
                             lv_color_t color, int width, lv_opa_t opa, float dash_px, float gap_px)
{
    draw_dashed(layer, a, b, lv_color_hex(0x0b1520), width + 4, (lv_opa_t)(opa * 75 / 100), dash_px, gap_px);
    draw_dashed(layer, a, b, color, width, opa, dash_px, gap_px);
}

static void draw_diamond(lv_layer_t *layer, float cx, float cy, float r, lv_color_t fill, lv_color_t rim)
{
    lv_point_precise_t top = {cx, cy - r}, right = {cx + r, cy}, bot = {cx, cy + r}, left = {cx - r, cy};
    lv_draw_triangle_dsc_t t;
    lv_draw_triangle_dsc_init(&t);
    t.color = fill;
    t.opa = LV_OPA_COVER;
    t.p[0] = top; t.p[1] = right; t.p[2] = bot;
    lv_draw_triangle(layer, &t);
    t.p[0] = top; t.p[1] = bot; t.p[2] = left;
    lv_draw_triangle(layer, &t);

    lv_point_precise_t pts[5] = {top, right, bot, left, top};
    for (int i = 0; i < 4; i++) {
        draw_seg(layer, pts[i], pts[i + 1], lv_color_hex(0x0b1520), 5, LV_OPA_80);
        draw_seg(layer, pts[i], pts[i + 1], rim, 2, LV_OPA_COVER);
    }
}

static void draw_badge(lv_layer_t *layer, float cx, float y_top, const char *txt, lv_color_t text_col)
{
    if (!txt || !txt[0]) return;
    lv_point_t sz;
    lv_text_get_size(&sz, txt, &lv_font_montserrat_14, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_area_t bg = {
        (int32_t)cx - sz.x / 2 - 6,
        (int32_t)y_top,
        (int32_t)cx + sz.x / 2 + 6,
        (int32_t)y_top + sz.y + 4,
    };
    lv_draw_rect_dsc_t r;
    lv_draw_rect_dsc_init(&r);
    r.bg_color = lv_color_hex(0x0d1b2a);
    r.bg_opa = LV_OPA_80;
    r.radius = 6;
    r.border_color = text_col;
    r.border_width = 1;
    r.border_opa = LV_OPA_60;
    lv_draw_rect(layer, &r, &bg);

    lv_draw_label_dsc_t l;
    lv_draw_label_dsc_init(&l);
    l.text = txt;
    l.text_local = 1;
    l.font = &lv_font_montserrat_14;
    l.color = text_col;
    l.align = LV_TEXT_ALIGN_CENTER;
    lv_area_t ta = {bg.x1, bg.y1 + 2, bg.x2, bg.y2};
    lv_draw_label(layer, &l, &ta);
}

static bool on_round_screen(float x, float y, float pad)
{
    float dx = x - UI_CENTER, dy = y - UI_CENTER;
    float lim = (float)UI_CENTER + pad;
    return (dx * dx + dy * dy) <= lim * lim;
}

bool ui_race_map_enabled(void)
{
    return s_map_layer_on;
}

void ui_race_draw_map(lv_layer_t *layer, const void *bbox_ptr, float m_per_px)
{
    if (!s_map_layer_on || !layer || !bbox_ptr) return;
    const geo_bbox_t *bbox = (const geo_bbox_t *)bbox_ptr;

    const race_session_t *rp = take_snap();
    if (!rp) return;
    if (rp->state == RACE_STATE_IDLE && !rp->course.has_start_line && rp->course.mark_count <= 0) {
        return;
    }

    // 1. Multi-leg course lines
    lv_point_precise_t prev_pt = {0, 0};
    bool have_prev = false;
    if (rp->course.has_start_line) {
        double mid_lat = (rp->course.start_pin.lat + rp->course.start_boat.lat) * 0.5;
        double dlon = rp->course.start_pin.lon - rp->course.start_boat.lon;
        if (dlon > 180.0) dlon -= 360.0;
        else if (dlon < -180.0) dlon += 360.0;
        double mid_lon = rp->course.start_boat.lon + dlon * 0.5;
        geo_project(bbox, UI_SIZE, UI_SIZE, mid_lat, mid_lon, &prev_pt.x, &prev_pt.y);
        have_prev = true;
    }

    for (int i = 0; i < rp->course.mark_count; i++) {
        lv_point_precise_t mp;
        geo_project(bbox, UI_SIZE, UI_SIZE, rp->course.marks[i].lat, rp->course.marks[i].lon, &mp.x, &mp.y);
        if (have_prev && (on_round_screen(prev_pt.x, prev_pt.y, 260) || on_round_screen(mp.x, mp.y, 260))) {
            bool active_leg = (i == rp->course.active_mark_idx);
            draw_halo_dashed(layer, prev_pt, mp,
                             active_leg ? UI_COLOR_RACE : UI_COLOR_MUTED,
                             active_leg ? 3 : 2,
                             active_leg ? LV_OPA_90 : LV_OPA_60,
                             10.0f, 7.0f);
        }
        prev_pt = mp;
        have_prev = true;
    }

    // 2. Port & starboard laylines from active mark (only when racing/prestart with valid wind)
    if (rp->has_wind && rp->state != RACE_STATE_IDLE && rp->course.mark_count > 0 && rp->course.active_mark_idx >= 0 &&
        rp->course.active_mark_idx < rp->course.mark_count && m_per_px > 0.05f) {
        const race_mark_t *am = &rp->course.marks[rp->course.active_mark_idx];
        lv_point_precise_t mk;
        geo_project(bbox, UI_SIZE, UI_SIZE, am->lat, am->lon, &mk.x, &mk.y);
        if (on_round_screen(mk.x, mk.y, 280)) {
            const race_boat_t *own = race_get_own_boat(rp);
            bool downwind = false;
            if (own && own->has_pos) {
                float diff = fmodf(own->brg_deg - rp->twd_deg + 540.0f, 360.0f) - 180.0f;
                downwind = (fabsf(diff) > 95.0f);
            }
            float port_brg = 0.0f, stbd_brg = 0.0f;
            float lay_twa = 42.0f;
            if (downwind) {
                lay_twa = (rp->opt_downwind_twa >= 110.0f && rp->opt_downwind_twa <= 175.0f)
                              ? rp->opt_downwind_twa : 145.0f;
            } else {
                lay_twa = rp->opt_upwind_twa > 20.0f ? rp->opt_upwind_twa : 42.0f;
            }
            race_calc_laylines(am->lat, am->lon, rp->twd_deg, lay_twa, &port_brg, &stbd_brg);
            float ray_px = fminf((LAYLINE_LEN_NM * 1852.0f) / m_per_px, LAYLINE_MAX_PX);

            float pr = port_brg * (float)M_PI / 180.0f;
            float sr = stbd_brg * (float)M_PI / 180.0f;
            lv_point_precise_t p_end = {mk.x + sinf(pr) * ray_px, mk.y - cosf(pr) * ray_px};
            lv_point_precise_t s_end = {mk.x + sinf(sr) * ray_px, mk.y - cosf(sr) * ray_px};

            // Starboard tack approach in milkweed green; Port tack approach in coral red
            draw_halo_dashed(layer, mk, s_end, UI_COLOR_RACE, 2, LV_OPA_80, 7.0f, 6.0f);
            draw_halo_dashed(layer, mk, p_end, UI_COLOR_BAD, 2, LV_OPA_80, 7.0f, 6.0f);
        }
    }

    // 3. Start line (Pin + RC)
    if (rp->course.has_start_line) {
        lv_point_precise_t pin, rc;
        geo_project(bbox, UI_SIZE, UI_SIZE, rp->course.start_pin.lat, rp->course.start_pin.lon, &pin.x, &pin.y);
        geo_project(bbox, UI_SIZE, UI_SIZE, rp->course.start_boat.lat, rp->course.start_boat.lon, &rc.x, &rc.y);
        if (on_round_screen(pin.x, pin.y, 200) || on_round_screen(rc.x, rc.y, 200)) {
            bool ocs = (rp->state == RACE_STATE_PRESTART && rp->own_dist_to_line_m < 0.0f);
            draw_halo_dashed(layer, pin, rc, ocs ? UI_COLOR_BAD : UI_COLOR_WARN, 3, LV_OPA_COVER, 8.0f, 5.0f);
            if (on_round_screen(pin.x, pin.y, 20)) {
                draw_diamond(layer, pin.x, pin.y, 8.0f, UI_COLOR_WARN, lv_color_white());
                draw_badge(layer, pin.x, pin.y + 11.0f, "Pin", UI_COLOR_WARN);
            }
            if (on_round_screen(rc.x, rc.y, 20)) {
                draw_diamond(layer, rc.x, rc.y, 8.0f, UI_COLOR_RACE, lv_color_white());
                draw_badge(layer, rc.x, rc.y + 11.0f, "RC", UI_COLOR_RACE);
            }
        }
    }

    // 4. Ordered course marks
    for (int i = 0; i < rp->course.mark_count; i++) {
        const race_mark_t *m = &rp->course.marks[i];
        float mx, my;
        geo_project(bbox, UI_SIZE, UI_SIZE, m->lat, m->lon, &mx, &my);
        if (!on_round_screen(mx, my, 20)) continue;
        bool active = (i == rp->course.active_mark_idx);
        draw_diamond(layer, mx, my, active ? 10.0f : 7.0f,
                     active ? UI_COLOR_RACE : UI_COLOR_PANEL,
                     active ? lv_color_white() : UI_COLOR_MUTED);
        char tag[24];
        if (m->name[0]) snprintf(tag, sizeof(tag), "M%d %s", i + 1, m->name);
        else snprintf(tag, sizeof(tag), "M%d", i + 1);
        draw_badge(layer, mx, my + (active ? 13.0f : 10.0f), tag, active ? UI_COLOR_RACE : UI_COLOR_TEXT);
    }
}

// ---------------------------------------------------------------------------
// Rim pill text
// ---------------------------------------------------------------------------

static const race_boat_t *find_nearest_rival(const race_session_t *r, const race_boat_t *own)
{
    if (!r || !own) return NULL;
    const race_boat_t *best = NULL;
    float best_abs = 1e9f;
    for (int i = 0; i < r->fleet_count; i++) {
        const race_boat_t *b = &r->fleet[i];
        if (b == own || !b->has_pos) continue;
        float a = fabsf(b->corrected_delta_s);
        if (a < best_abs) {
            best_abs = a;
            best = b;
        }
    }
    return best;
}

void ui_race_pill_text(char *buf, size_t cap)
{
    if (!buf || cap == 0) return;
    const race_session_t *rp = take_snap();
    if (!rp) {
        snprintf(buf, cap, "Race");
        return;
    }
    if (rp->state == RACE_STATE_PRESTART) {
        int rem = rp->countdown_rem_s;
        if (rem < 0) rem = 0;
        if (rp->course.has_start_line && rp->own_dist_to_line_m < 0.0f) {
            snprintf(buf, cap, "#f2545b OCS -%02d:%02d#", rem / 60, rem % 60);
        } else {
            snprintf(buf, cap, "#74c69d -%02d:%02d#", rem / 60, rem % 60);
        }
        return;
    }

    if (rp->state == RACE_STATE_RACING) {
        const race_boat_t *own = race_get_own_boat(rp);
        const race_boat_t *riv = find_nearest_rival(rp, own);
        if (own && own->rank > 0 && riv) {
            int ds = (int)lroundf(riv->corrected_delta_s);
            snprintf(buf, cap, "%s P%d %+ds#", ds >= 0 ? "#74c69d" : "#f2545b", own->rank, ds);
        } else if (own && own->rank > 0) {
            snprintf(buf, cap, "#74c69d P%d#", own->rank);
        } else {
            snprintf(buf, cap, "#74c69d Racing#");
        }
        return;
    }

    snprintf(buf, cap, "Race");
}

// ---------------------------------------------------------------------------
// Round Race Cockpit overlay
// ---------------------------------------------------------------------------

static void show_toast(const char *msg)
{
    strlcpy(s_toast_msg, msg, sizeof(s_toast_msg));
    s_toast_since = lv_tick_get() | 1u;
}

static void set_lbl_if_changed(lv_obj_t *lbl, const char *txt)
{
    if (!lbl || !txt) return;
    const char *cur = lv_label_get_text(lbl);
    if (!cur || strcmp(cur, txt) != 0) lv_label_set_text(lbl, txt);
}

static void refresh_cockpit(void)
{
    if (!s_root || lv_obj_is_hidden(s_root)) return;

    const race_session_t *rp = take_snap();
    if (!rp) return;
    race_debrief_t db;
    race_mgr_get_debrief(&db);

    const race_boat_t *own = race_get_own_boat(rp);
    const race_boat_t *riv = find_nearest_rival(rp, own);
    int64_t now_us = esp_timer_get_time();

    // Header & subtitle / transient toast
    const char *st_str = rp->state == RACE_STATE_PRESTART ? "Pre-start"
                       : (rp->state == RACE_STATE_RACING ? "Racing"
                       : (rp->state == RACE_STATE_FINISHED ? "Finished" : "Standby"));
    char buf[96];
    if (rp->course.mark_count > 0) {
        int idx = rp->course.active_mark_idx;
        if (idx < 0 || idx >= rp->course.mark_count) idx = 0;
        const char *mname = rp->course.marks[idx].name[0] ? rp->course.marks[idx].name : "Mark";
        snprintf(buf, sizeof(buf), "Race cockpit  ·  %s  ·  Leg %d/%d %s",
                 st_str, idx + 1, rp->course.mark_count, mname);
    } else {
        snprintf(buf, sizeof(buf), "Race cockpit  ·  %s", st_str);
    }
    set_lbl_if_changed(s_title_lbl, buf);

    if (s_toast_since && lv_tick_elaps(s_toast_since) < TOAST_DURATION_MS) {
        set_lbl_if_changed(s_sub_lbl, s_toast_msg);
    } else {
        s_toast_since = 0;
        const char *pol_name = rp->custom_polar.valid ? rp->custom_polar.boat_class : "Sabre 36-2";
        snprintf(buf, sizeof(buf), "Polar: %s   Course: %.2f nm", pol_name, race_course_total_nm(rp));
        set_lbl_if_changed(s_sub_lbl, buf);
    }

    // Primary timer + start line bias/burn
    if (rp->state == RACE_STATE_PRESTART) {
        int rem = rp->countdown_rem_s < 0 ? 0 : rp->countdown_rem_s;
        snprintf(buf, sizeof(buf), "-%02d:%02d", rem / 60, rem % 60);
        set_lbl_if_changed(s_clock_lbl, buf);
        lv_obj_set_style_text_color(s_clock_lbl, rem <= 60 ? UI_COLOR_WARN : UI_COLOR_RACE, 0);
    } else if (rp->state == RACE_STATE_RACING && rp->race_start_us > 0 && now_us >= rp->race_start_us) {
        int el = (int)((now_us - rp->race_start_us) / 1000000LL);
        if (el >= 3600) snprintf(buf, sizeof(buf), "%d:%02d:%02d", el / 3600, (el / 60) % 60, el % 60);
        else snprintf(buf, sizeof(buf), "%02d:%02d", el / 60, el % 60);
        set_lbl_if_changed(s_clock_lbl, buf);
        lv_obj_set_style_text_color(s_clock_lbl, UI_COLOR_TEXT, 0);
    } else {
        set_lbl_if_changed(s_clock_lbl, "05:00");
        lv_obj_set_style_text_color(s_clock_lbl, UI_COLOR_MUTED, 0);
    }

    if (rp->course.has_start_line) {
        if (rp->own_dist_to_line_m < 0.0f) {
            snprintf(buf, sizeof(buf), "#f2545b OCS %.0f m#", fabsf(rp->own_dist_to_line_m));
        } else if (rp->state == RACE_STATE_PRESTART) {
            if (rp->own_time_to_burn_s <= -998.0f) {
                snprintf(buf, sizeof(buf), "%s %.0f deg  ·  Burn --",
                         rp->start_line_bias_deg >= 0 ? "Pin" : "RC",
                         fabsf(rp->start_line_bias_deg));
            } else {
                snprintf(buf, sizeof(buf), "%s %.0f deg  ·  Burn %+.0fs",
                         rp->start_line_bias_deg >= 0 ? "Pin" : "RC",
                         fabsf(rp->start_line_bias_deg), rp->own_time_to_burn_s);
            }
        } else {
            snprintf(buf, sizeof(buf), "Line %.0f m  ·  %s %.0f deg",
                     rp->start_line_len_m, rp->start_line_bias_deg >= 0 ? "Pin" : "RC", fabsf(rp->start_line_bias_deg));
        }
    } else {
        strcpy(buf, "Ping Pin and RC to set line");
    }
    set_lbl_if_changed(s_line_lbl, buf);

    // Fleet standing & handicap delta
    int positioned = 0;
    for (int i = 0; i < rp->fleet_count; i++) if (rp->fleet[i].has_pos) positioned++;
    if (own && own->rank > 0) {
        snprintf(buf, sizeof(buf), "P%d / %d", own->rank, positioned);
        set_lbl_if_changed(s_rank_lbl, buf);
    } else {
        snprintf(buf, sizeof(buf), "-- / %d", positioned);
        set_lbl_if_changed(s_rank_lbl, buf);
    }

    if (riv) {
        int ds = (int)lroundf(riv->corrected_delta_s);
        const char *rname = riv->name[0] ? riv->name : "Rival";
        snprintf(buf, sizeof(buf), "%s %+ds vs %.10s#",
                 ds >= 15 ? "#74c69d" : (ds <= -15 ? "#f2545b" : "#8fa3b8"),
                 ds, rname);
    } else {
        strcpy(buf, "#8fa3b8 Waiting for fleet#");
    }
    set_lbl_if_changed(s_delta_lbl, buf);

    // Card 0: Boat speed & polar %
    if (own && own->has_pos) {
        snprintf(buf, sizeof(buf), "%.1f kn", own->sog_kn);
        set_lbl_if_changed(s_card_val[0], buf);
        snprintf(buf, sizeof(buf), "%.0f%% polar (tgt %.1f kn)", rp->polar_perf_pct, rp->target_sog_kn);
        set_lbl_if_changed(s_card_sub[0], buf);
    } else {
        set_lbl_if_changed(s_card_val[0], "--.- kn");
        set_lbl_if_changed(s_card_sub[0], "No own-ship GPS");
    }

    // Card 1: Active mark DTM / Bearing / VMC
    if (own && own->has_pos && rp->course.mark_count > 0) {
        snprintf(buf, sizeof(buf), "%.2f nm", own->dtm_nm);
        set_lbl_if_changed(s_card_val[1], buf);
        snprintf(buf, sizeof(buf), "BRG %03.0f  ·  VMC %.1f kn", own->brg_deg, own->vmc_kn);
        set_lbl_if_changed(s_card_sub[1], buf);
    } else {
        set_lbl_if_changed(s_card_val[1], "--.-- nm");
        set_lbl_if_changed(s_card_sub[1], "Ping or load a mark");
    }

    // Card 2: Wind & shift
    if (rp->has_wind) {
        snprintf(buf, sizeof(buf), "%.1f kn @ %03.0f", rp->tws_kn, rp->twd_deg);
        set_lbl_if_changed(s_card_val[2], buf);
        snprintf(buf, sizeof(buf), "Shift %+.0f deg  ·  Up %.0f deg", rp->twd_shift_deg, rp->opt_upwind_twa);
        set_lbl_if_changed(s_card_sub[2], buf);
    } else {
        set_lbl_if_changed(s_card_val[2], "-- kn");
        set_lbl_if_changed(s_card_sub[2], "Waiting for wind");
    }

    // Card 3: Track debrief summary
    snprintf(buf, sizeof(buf), "%.2f nm", db.dist_nm);
    set_lbl_if_changed(s_card_val[3], buf);
    snprintf(buf, sizeof(buf), "%u tacks  ·  %u gybes  ·  max %.1f",
             (unsigned)db.tacks, (unsigned)db.gybes, db.max_sog_kn);
    set_lbl_if_changed(s_card_sub[3], buf);

    set_lbl_if_changed(s_layer_btn_lbl, s_map_layer_on ? "Chart On" : "Chart Off");
}

static void timer_cb(lv_timer_t *t)
{
    (void)t;
    refresh_cockpit();
}

static void close_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_set_hidden(s_root, true);
    ui_map_invalidate_overlay();
}

enum {
    ACT_START_5M = 1,
    ACT_SYNC_GUN,
    ACT_STOP,
    ACT_PING_PIN,
    ACT_PING_RC,
    ACT_PING_MARK,
    ACT_PREV_LEG,
    ACT_NEXT_LEG,
    ACT_TOGGLE_LAYER,
};

static void action_cb(lv_event_t *e)
{
    int act = (int)(intptr_t)lv_event_get_user_data(e);
    char tbuf[48];
    switch (act) {
    case ACT_START_5M:
        race_mgr_start_countdown(300);
        show_toast("#74c69d 5:00 countdown started#");
        break;
    case ACT_SYNC_GUN:
        race_mgr_sync_countdown(1);
        show_toast("#74c69d Synced to nearest minute#");
        break;
    case ACT_STOP:
        race_mgr_stop();
        show_toast("Race timer stopped");
        break;
    case ACT_PING_PIN:
        show_toast(race_mgr_ping_line("pin", 0.0, 0.0, true) ? "#74c69d Pin end pinged#" : "#f2545b Need own-ship GPS fix#");
        break;
    case ACT_PING_RC:
        show_toast(race_mgr_ping_line("rc", 0.0, 0.0, true) ? "#74c69d RC boat pinged#" : "#f2545b Need own-ship GPS fix#");
        break;
    case ACT_PING_MARK:
        show_toast(race_mgr_ping_line("windward", 0.0, 0.0, true) ? "#74c69d Active mark pinged#" : "#f2545b Need own-ship GPS fix#");
        break;
    case ACT_PREV_LEG:
        snprintf(tbuf, sizeof(tbuf), "#74c69d Active mark: M%d#", race_mgr_step_mark(-1) + 1);
        show_toast(tbuf);
        break;
    case ACT_NEXT_LEG:
        snprintf(tbuf, sizeof(tbuf), "#74c69d Active mark: M%d#", race_mgr_step_mark(1) + 1);
        show_toast(tbuf);
        break;
    case ACT_TOGGLE_LAYER:
        s_map_layer_on = !s_map_layer_on;
        show_toast(s_map_layer_on ? "#74c69d Course shown on chart#" : "Course hidden on chart");
        break;
    default:
        break;
    }
    refresh_cockpit();
    ui_map_invalidate_overlay();
}

static lv_obj_t *make_btn(lv_obj_t *parent, const char *txt, int32_t w, int32_t h, int act, bool accent)
{
    lv_obj_t *b = ui_round_button(parent, txt, w, h);
    lv_obj_t *l = lv_obj_get_child(b, 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    if (accent) {
        lv_obj_set_style_border_color(b, UI_COLOR_RACE, 0);
    }
    lv_obj_add_event_cb(b, action_cb, LV_EVENT_CLICKED, (void *)(intptr_t)act);
    return b;
}

static lv_obj_t *make_btn_row(lv_obj_t *parent, int32_t y, int32_t gap)
{
    lv_obj_t *r = lv_obj_create(parent);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(r, gap, 0);
    lv_obj_align(r, LV_ALIGN_TOP_MID, 0, y);
    return r;
}

lv_obj_t *ui_race_create(lv_obj_t *parent)
{
    s_root = ui_overlay_create(parent, close_cb);

    s_title_lbl = lv_label_create(s_root);
    lv_obj_set_width(s_title_lbl, 520);
    lv_obj_set_style_text_align(s_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_title_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_title_lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_title_lbl, UI_COLOR_TEXT, 0);
    lv_obj_align(s_title_lbl, LV_ALIGN_TOP_MID, 0, 120);

    s_sub_lbl = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_sub_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_sub_lbl, UI_COLOR_MUTED, 0);
    lv_label_set_recolor(s_sub_lbl, true);
    lv_obj_align(s_sub_lbl, LV_ALIGN_TOP_MID, 0, 150);

    // Primary hero bar (552 x 92)
    lv_obj_t *hero = lv_obj_create(s_root);
    lv_obj_remove_style_all(hero);
    lv_obj_set_size(hero, 552, 92);
    lv_obj_set_style_bg_color(hero, UI_COLOR_PANEL, 0);
    lv_obj_set_style_bg_opa(hero, LV_OPA_90, 0);
    lv_obj_set_style_radius(hero, 20, 0);
    lv_obj_set_style_border_color(hero, UI_COLOR_RACE, 0);
    lv_obj_set_style_border_width(hero, 1, 0);
    lv_obj_set_style_border_opa(hero, LV_OPA_50, 0);
    lv_obj_set_style_pad_hor(hero, 20, 0);
    lv_obj_set_style_pad_ver(hero, 10, 0);
    lv_obj_align(hero, LV_ALIGN_TOP_MID, 0, 178);

    s_clock_lbl = lv_label_create(hero);
    lv_obj_set_style_text_font(s_clock_lbl, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(s_clock_lbl, UI_COLOR_RACE, 0);
    lv_obj_align(s_clock_lbl, LV_ALIGN_TOP_LEFT, 0, -2);

    s_line_lbl = lv_label_create(hero);
    lv_obj_set_style_text_font(s_line_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_line_lbl, UI_COLOR_MUTED, 0);
    lv_label_set_recolor(s_line_lbl, true);
    lv_obj_align(s_line_lbl, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    s_rank_lbl = lv_label_create(hero);
    lv_obj_set_style_text_font(s_rank_lbl, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(s_rank_lbl, UI_COLOR_TEXT, 0);
    lv_obj_align(s_rank_lbl, LV_ALIGN_TOP_RIGHT, 0, 4);

    s_delta_lbl = lv_label_create(hero);
    lv_obj_set_style_text_font(s_delta_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_delta_lbl, UI_COLOR_MUTED, 0);
    lv_label_set_recolor(s_delta_lbl, true);
    lv_obj_align(s_delta_lbl, LV_ALIGN_BOTTOM_RIGHT, 0, 0);

    // 2x2 telemetry cards (270 x 72 each, 12 px gap -> 552 x 156)
    static const char *const k_hdrs[4] = {"Speed & polar", "Active mark", "True wind", "Session track"};
    for (int i = 0; i < 4; i++) {
        int col = i & 1, row = i >> 1;
        lv_obj_t *c = lv_obj_create(s_root);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, 270, 74);
        lv_obj_set_style_bg_color(c, UI_COLOR_PANEL, 0);
        lv_obj_set_style_bg_opa(c, LV_OPA_80, 0);
        lv_obj_set_style_radius(c, 16, 0);
        lv_obj_set_style_pad_hor(c, 14, 0);
        lv_obj_set_style_pad_ver(c, 6, 0);
        lv_obj_align(c, LV_ALIGN_TOP_MID, col ? 141 : -141, 280 + row * 82);

        lv_obj_t *h = lv_label_create(c);
        lv_label_set_text(h, k_hdrs[i]);
        lv_obj_set_style_text_font(h, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(h, UI_COLOR_MUTED, 0);
        lv_obj_align(h, LV_ALIGN_TOP_LEFT, 0, 0);

        s_card_val[i] = lv_label_create(c);
        lv_obj_set_style_text_font(s_card_val[i], &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(s_card_val[i], UI_COLOR_TEXT, 0);
        lv_obj_align(s_card_val[i], LV_ALIGN_LEFT_MID, 0, 2);

        s_card_sub[i] = lv_label_create(c);
        lv_obj_set_style_text_font(s_card_sub[i], &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(s_card_sub[i], UI_COLOR_MUTED, 0);
        lv_obj_align(s_card_sub[i], LV_ALIGN_BOTTOM_LEFT, 0, 0);
    }

    // Gloved-hand tactile rows inside the lower circle chord
    lv_obj_t *r1 = make_btn_row(s_root, 450, 12);
    make_btn(r1, "5m Start", 172, 60, ACT_START_5M, true);
    make_btn(r1, "Sync Gun", 172, 60, ACT_SYNC_GUN, false);
    make_btn(r1, "Stop",     144, 60, ACT_STOP,     false);

    lv_obj_t *r2 = make_btn_row(s_root, 520, 12);
    make_btn(r2, "Ping Pin",  164, 58, ACT_PING_PIN,  false);
    make_btn(r2, "Ping RC",   164, 58, ACT_PING_RC,   false);
    make_btn(r2, "Ping Mark", 164, 58, ACT_PING_MARK, false);

    lv_obj_t *r3 = make_btn_row(s_root, 588, 10);
    make_btn(r3, "Prev Leg", 142, 54, ACT_PREV_LEG, false);
    make_btn(r3, "Next Leg", 142, 54, ACT_NEXT_LEG, false);
    lv_obj_t *lb = make_btn(r3, "Chart On", 148, 54, ACT_TOGGLE_LAYER, false);
    s_layer_btn_lbl = lv_obj_get_child(lb, 0);

    s_timer = lv_timer_create(timer_cb, 500, NULL);
    refresh_cockpit();
    return s_root;
}

void ui_race_open(void)
{
    if (!s_root) return;
    refresh_cockpit();
    lv_obj_set_hidden(s_root, false);
}
