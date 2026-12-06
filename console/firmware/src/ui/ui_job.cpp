// Print job view ("Ring + tool bars") and the end-of-print receipt.
//
// Job view, 480 x 320:
//   y=  4.. 48  [< Home] 104x44 button, title (22pt) x=124..468
//   y= 60..184  progress ring 124 px (percent 28pt inside)
//               right column x=152..468: time left (28pt), ends/layer (16pt),
//               state (16pt), cost (18pt)
//   y=196..316  up to 4 tool rows of 30 px: swatch, label, bar, grams
// Receipt: status (28pt, coloured), name, headline (22pt), one line per
// spool (16pt), Done (44 px). Both follow the LCD rules: text >= 16pt,
// touch targets >= 44 px, labels sized before alignment.
#include "ui.h"
#include "fonts/spoolhard_fonts.h"
#include <Arduino.h>
#include <lvgl.h>
#include <cstdio>
#include <cstring>
#include "spoolhard/serial_mirror.h"

#define COL_BODY        lv_color_hex(0x05070b)
#define COL_CARD        lv_color_hex(0x1f2638)
#define COL_INPUT       lv_color_hex(0x0d1018)
#define COL_BORDER      lv_color_hex(0x3a4560)
#define COL_BRAND       lv_color_hex(0xf0b429)
#define COL_TEXT        lv_color_hex(0xe2e8f0)
#define COL_TEXT_MUTED  lv_color_hex(0xa9b8cc)
#define COL_OK          lv_color_hex(0x2dd4bf)
#define COL_ERR         lv_color_hex(0xf87171)

static lv_obj_t* s_job          = nullptr;
static lv_obj_t* s_job_title    = nullptr;
static lv_obj_t* s_job_arc      = nullptr;
static lv_obj_t* s_job_pct      = nullptr;
static lv_obj_t* s_job_left     = nullptr;
static lv_obj_t* s_job_ends     = nullptr;
static lv_obj_t* s_job_state    = nullptr;
static lv_obj_t* s_job_cost     = nullptr;
static lv_obj_t* s_job_hint     = nullptr;   // "Reading the print file..."
static lv_obj_t* s_job_row[UI_JOB_TOOLS]   = {nullptr};
static lv_obj_t* s_job_sw[UI_JOB_TOOLS]    = {nullptr};
static lv_obj_t* s_job_lbl[UI_JOB_TOOLS]   = {nullptr};
static lv_obj_t* s_job_bar[UI_JOB_TOOLS]   = {nullptr};
static lv_obj_t* s_job_g[UI_JOB_TOOLS]     = {nullptr};

static lv_obj_t* s_rcpt          = nullptr;
static lv_obj_t* s_rcpt_status   = nullptr;
static lv_obj_t* s_rcpt_name     = nullptr;
static lv_obj_t* s_rcpt_head     = nullptr;
static lv_obj_t* s_rcpt_sw[UI_JOB_TOOLS]  = {nullptr};
static lv_obj_t* s_rcpt_line[UI_JOB_TOOLS] = {nullptr};
static lv_timer_t* s_rcpt_timer  = nullptr;

static UiJobSnapshot s_last = {};
static bool          s_have_last = false;

static constexpr uint32_t kReceiptTimeoutMs = 5 * 60 * 1000;

static lv_obj_t* label(lv_obj_t* p, const char* t, lv_color_t c, const lv_font_t* f) {
    lv_obj_t* l = lv_label_create(p);
    lv_label_set_text(l, t);
    lv_obj_set_style_text_color(l, c, 0);
    lv_obj_set_style_text_font(l, f, 0);
    return l;
}

static void screen_style(lv_obj_t* s) {
    lv_obj_set_style_bg_color(s, COL_BODY, 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(s, COL_TEXT, 0);
    lv_obj_set_style_pad_all(s, 0, 0);
    lv_obj_clear_flag(s, LV_OBJ_FLAG_SCROLLABLE);
}

static lv_obj_t* swatch(lv_obj_t* p, int size) {
    lv_obj_t* s = lv_obj_create(p);
    lv_obj_set_size(s, size, size);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_color(s, COL_BORDER, 0);
    lv_obj_set_style_border_width(s, 1, 0);
    lv_obj_set_style_pad_all(s, 0, 0);
    lv_obj_clear_flag(s, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s, LV_OBJ_FLAG_CLICKABLE);
    return s;
}

static void set_swatch(lv_obj_t* s, uint32_t rgb) {
    lv_obj_set_style_bg_color(s, rgb ? lv_color_hex(rgb) : COL_CARD, 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
}

static void on_home(lv_event_t*) { ui_show_home(); }

static void build_job() {
    s_job = lv_obj_create(nullptr);
    screen_style(s_job);

    lv_obj_t* back = lv_btn_create(s_job);
    lv_obj_set_pos(back, 8, 4);
    lv_obj_set_size(back, 104, 44);
    lv_obj_set_style_radius(back, 8, 0);
    lv_obj_set_style_bg_color(back, COL_CARD, 0);
    lv_obj_set_style_border_color(back, COL_TEXT_MUTED, 0);
    lv_obj_set_style_border_width(back, 1, 0);
    lv_obj_t* bl = label(back, LV_SYMBOL_LEFT " Home", COL_TEXT, &spoolhard_mont_18);
    lv_obj_center(bl);
    lv_obj_add_event_cb(back, on_home, LV_EVENT_CLICKED, nullptr);

    s_job_title = label(s_job, "", COL_TEXT, &spoolhard_mont_22);
    lv_obj_set_width(s_job_title, 344);
    lv_label_set_long_mode(s_job_title, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_job_title, 124, 14);

    s_job_arc = lv_arc_create(s_job);
    lv_obj_set_pos(s_job_arc, 12, 60);
    lv_obj_set_size(s_job_arc, 124, 124);
    lv_arc_set_rotation(s_job_arc, 270);
    lv_arc_set_bg_angles(s_job_arc, 0, 360);
    lv_arc_set_range(s_job_arc, 0, 100);
    lv_arc_set_value(s_job_arc, 0);
    lv_obj_remove_style(s_job_arc, nullptr, LV_PART_KNOB);
    lv_obj_clear_flag(s_job_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_job_arc, 12, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_job_arc, 12, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_job_arc, COL_BORDER, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_job_arc, COL_BRAND, LV_PART_INDICATOR);

    s_job_pct = label(s_job_arc, "--", COL_BRAND, &spoolhard_mont_28);
    lv_obj_center(s_job_pct);

    s_job_left = label(s_job, "", COL_TEXT, &spoolhard_mont_28);
    lv_obj_set_width(s_job_left, 316);
    lv_label_set_long_mode(s_job_left, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_job_left, 152, 62);

    s_job_ends = label(s_job, "", COL_TEXT_MUTED, &spoolhard_mont_16);
    lv_obj_set_width(s_job_ends, 316);
    lv_label_set_long_mode(s_job_ends, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_job_ends, 152, 100);

    s_job_state = label(s_job, "", COL_TEXT_MUTED, &spoolhard_mont_16);
    lv_obj_set_width(s_job_state, 316);
    lv_label_set_long_mode(s_job_state, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_job_state, 152, 124);

    s_job_cost = label(s_job, "", COL_BRAND, &spoolhard_mont_18);
    lv_obj_set_width(s_job_cost, 316);
    lv_label_set_long_mode(s_job_cost, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_job_cost, 152, 154);

    s_job_hint = label(s_job, "Reading the print file\xE2\x80\xA6", COL_TEXT_MUTED, &spoolhard_mont_16);
    lv_obj_set_width(s_job_hint, 456);
    lv_obj_set_pos(s_job_hint, 12, 236);

    // Tool rows: swatch 16 @x=0, label x=24..194 (170), bar x=200..320
    // (120 x 10), grams right-aligned x=328..456 (128).
    for (int i = 0; i < UI_JOB_TOOLS; ++i) {
        lv_obj_t* row = lv_obj_create(s_job);
        lv_obj_set_pos(row, 12, 196 + i * 30);
        lv_obj_set_size(row, 456, 28);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_CLICKABLE);
        s_job_row[i] = row;

        s_job_sw[i] = swatch(row, 16);
        lv_obj_align(s_job_sw[i], LV_ALIGN_LEFT_MID, 0, 0);

        s_job_lbl[i] = label(row, "", COL_TEXT, &spoolhard_mont_16);
        lv_obj_set_width(s_job_lbl[i], 170);
        lv_label_set_long_mode(s_job_lbl[i], LV_LABEL_LONG_DOT);
        lv_obj_align(s_job_lbl[i], LV_ALIGN_LEFT_MID, 24, 0);

        s_job_bar[i] = lv_bar_create(row);
        lv_obj_set_size(s_job_bar[i], 120, 10);
        lv_obj_align(s_job_bar[i], LV_ALIGN_LEFT_MID, 200, 0);
        lv_obj_set_style_bg_color(s_job_bar[i], COL_BORDER, 0);
        lv_obj_set_style_bg_color(s_job_bar[i], COL_BRAND, LV_PART_INDICATOR);
        lv_obj_set_style_radius(s_job_bar[i], 5, 0);
        lv_obj_set_style_radius(s_job_bar[i], 5, LV_PART_INDICATOR);
        lv_bar_set_range(s_job_bar[i], 0, 1000);

        s_job_g[i] = label(row, "", COL_TEXT_MUTED, &spoolhard_mont_16);
        lv_obj_set_width(s_job_g[i], 128);
        lv_obj_set_style_text_align(s_job_g[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_long_mode(s_job_g[i], LV_LABEL_LONG_DOT);
        lv_obj_align(s_job_g[i], LV_ALIGN_RIGHT_MID, 0, 0);

        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }
}

static void rcpt_close() {
    if (s_rcpt_timer) { lv_timer_delete(s_rcpt_timer); s_rcpt_timer = nullptr; }
    ui_show_home();
}

static void build_receipt() {
    s_rcpt = lv_obj_create(nullptr);
    screen_style(s_rcpt);

    s_rcpt_status = label(s_rcpt, "", COL_OK, &spoolhard_mont_28);
    lv_obj_set_width(s_rcpt_status, 456);
    lv_label_set_long_mode(s_rcpt_status, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_rcpt_status, 12, 10);

    s_rcpt_name = label(s_rcpt, "", COL_TEXT, &spoolhard_mont_18);
    lv_obj_set_width(s_rcpt_name, 456);
    lv_label_set_long_mode(s_rcpt_name, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_rcpt_name, 12, 48);

    s_rcpt_head = label(s_rcpt, "", COL_BRAND, &spoolhard_mont_22);
    lv_obj_set_width(s_rcpt_head, 456);
    lv_label_set_long_mode(s_rcpt_head, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_rcpt_head, 12, 80);

    for (int i = 0; i < UI_JOB_TOOLS; ++i) {
        const int y = 122 + i * 30;
        s_rcpt_sw[i] = swatch(s_rcpt, 16);
        lv_obj_set_pos(s_rcpt_sw[i], 12, y + 6);
        s_rcpt_line[i] = label(s_rcpt, "", COL_TEXT, &spoolhard_mont_16);
        lv_obj_set_width(s_rcpt_line[i], 428);
        lv_label_set_long_mode(s_rcpt_line[i], LV_LABEL_LONG_DOT);
        lv_obj_set_pos(s_rcpt_line[i], 36, y + 4);
    }

    lv_obj_t* done = lv_btn_create(s_rcpt);
    lv_obj_set_size(done, 160, 48);
    lv_obj_align(done, LV_ALIGN_BOTTOM_RIGHT, -12, -10);
    lv_obj_set_style_radius(done, 8, 0);
    lv_obj_set_style_bg_color(done, COL_BRAND, 0);
    lv_obj_set_style_border_width(done, 0, 0);
    lv_obj_t* dl = label(done, "Done", COL_INPUT, &spoolhard_mont_18);
    lv_obj_center(dl);
    lv_obj_add_event_cb(done, [](lv_event_t*) { rcpt_close(); }, LV_EVENT_CLICKED, nullptr);
}

void ui_job_build() {
    build_job();
    build_receipt();
}

static void fmt_g(char* buf, size_t n, float g) {
    if (g < 0.f) snprintf(buf, n, "-");
    else if (g < 100.f) snprintf(buf, n, "%.1f", g);
    else snprintf(buf, n, "%.0f", g);
}

void ui_set_job_view(const UiJobSnapshot* snap) {
    if (!s_job || !snap) return;
    lv_lock();
    if (s_have_last && memcmp(&s_last, snap, sizeof(*snap)) == 0) { lv_unlock(); return; }
    s_last = *snap;
    s_have_last = true;

    ui_home_set_job_cue(snap->active);

    lv_label_set_text(s_job_title, snap->title);
    char buf[64];
    if (snap->progress_pct >= 0) {
        lv_arc_set_value(s_job_arc, snap->progress_pct);
        snprintf(buf, sizeof(buf), "%d%%", snap->progress_pct);
    } else {
        lv_arc_set_value(s_job_arc, 0);
        snprintf(buf, sizeof(buf), "--");
    }
    lv_label_set_text(s_job_pct, buf);

    if (!snap->active) {
        lv_label_set_text(s_job_left, "No print running");
    } else if (snap->remaining_min >= 60) {
        snprintf(buf, sizeof(buf), "%d h %02d m left", snap->remaining_min / 60, snap->remaining_min % 60);
        lv_label_set_text(s_job_left, buf);
    } else if (snap->remaining_min >= 0) {
        snprintf(buf, sizeof(buf), "%d m left", snap->remaining_min);
        lv_label_set_text(s_job_left, buf);
    } else {
        lv_label_set_text(s_job_left, "");
    }

    char ends[24] = "", layer[32] = "";
    if (snap->ends_at[0]) snprintf(ends, sizeof(ends), "ends %s", snap->ends_at);
    if (snap->layer_num >= 0 && snap->total_layers > 0)
        snprintf(layer, sizeof(layer), "layer %d/%d", snap->layer_num, snap->total_layers);
    snprintf(buf, sizeof(buf), "%s%s%s", ends, (ends[0] && layer[0]) ? " \xE2\x80\xA2 " : "", layer);
    lv_label_set_text(s_job_ends, buf);

    const char* st = snap->state;
    const char* human = !strcmp(st, "RUNNING") ? "Printing"
                      : !strcmp(st, "PAUSE")   ? "Paused"
                      : !strcmp(st, "PREPARE") ? "Preparing"
                      : !strcmp(st, "FINISH")  ? "Finished"
                      : !strcmp(st, "FAILED")  ? "Failed" : st;
    lv_label_set_text(s_job_state, human);
    lv_obj_set_style_text_color(s_job_state, !strcmp(st, "PAUSE") ? COL_BRAND : COL_TEXT_MUTED, 0);

    lv_label_set_text(s_job_cost, snap->cost_line);

    if (!snap->analysed) {
        lv_obj_clear_flag(s_job_hint, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_job_hint, snap->active ? "Reading the print file\xE2\x80\xA6" : "");
    } else {
        lv_obj_add_flag(s_job_hint, LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < UI_JOB_TOOLS; ++i) {
        if (!snap->analysed || i >= snap->n_tools) {
            lv_obj_add_flag(s_job_row[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        const UiJobTool& t = snap->tools[i];
        lv_obj_clear_flag(s_job_row[i], LV_OBJ_FLAG_HIDDEN);
        set_swatch(s_job_sw[i], t.color_rgb);
        if (i == UI_JOB_TOOLS - 1 && snap->more_tools > 0) {
            snprintf(buf, sizeof(buf), "%s +%d more", t.label, snap->more_tools);
            lv_label_set_text(s_job_lbl[i], buf);
        } else {
            lv_label_set_text(s_job_lbl[i], t.label);
        }
        int v = t.total_g > 0.f ? (int)(t.used_g * 1000.f / t.total_g) : 0;
        if (v < 0) v = 0;
        if (v > 1000) v = 1000;
        lv_bar_set_value(s_job_bar[i], v, LV_ANIM_OFF);
        char u[12], tot[12];
        fmt_g(u, sizeof(u), t.used_g);
        fmt_g(tot, sizeof(tot), t.total_g);
        snprintf(buf, sizeof(buf), "%s/%s g", u, tot);
        lv_label_set_text(s_job_g[i], buf);
    }
    lv_unlock();
}

void ui_show_job_view() {
    if (!s_job) return;
    lv_lock();
    lv_screen_load(s_job);
    lv_unlock();
}

bool ui_job_view_visible() {
    lv_lock();
    bool v = s_job && lv_screen_active() == s_job;
    lv_unlock();
    return v;
}

bool ui_job_may_take_screen() {
    lv_lock();
    lv_obj_t* cur = lv_screen_active();
    bool v = (s_job && cur == s_job) || (s_rcpt && cur == s_rcpt) || ui_home_visible();
    lv_unlock();
    return v;
}

void ui_show_job_receipt(const UiJobReceipt* r) {
    if (!s_rcpt || !r) return;
    lv_lock();
    const char* s = r->status;
    char buf[48];
    lv_color_t col = COL_TEXT_MUTED;
    if (!strcmp(s, "finished")) {
        snprintf(buf, sizeof(buf), LV_SYMBOL_OK " Print finished");
        col = COL_OK;
    } else if (!strcmp(s, "failed")) {
        snprintf(buf, sizeof(buf), "Print failed at %d%%", r->progress_pct);
        col = COL_ERR;
    } else if (!strcmp(s, "cancelled")) {
        snprintf(buf, sizeof(buf), "Print stopped at %d%%", r->progress_pct);
    } else {
        snprintf(buf, sizeof(buf), "Print ended (%s)", s);
    }
    lv_label_set_text(s_rcpt_status, buf);
    lv_obj_set_style_text_color(s_rcpt_status, col, 0);
    lv_label_set_text(s_rcpt_name, r->name);
    lv_label_set_text(s_rcpt_head, r->headline);
    for (int i = 0; i < UI_JOB_TOOLS; ++i) {
        const bool on = i < r->n_lines;
        if (on) {
            set_swatch(s_rcpt_sw[i], r->lines[i].color_rgb);
            lv_label_set_text(s_rcpt_line[i], r->lines[i].text);
            lv_obj_clear_flag(s_rcpt_sw[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_rcpt_line[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_rcpt_sw[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_rcpt_line[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_rcpt_timer) lv_timer_delete(s_rcpt_timer);
    s_rcpt_timer = lv_timer_create([](lv_timer_t*) {
        s_rcpt_timer = nullptr;   // one-shot: LVGL deletes it after this run
        if (lv_screen_active() == s_rcpt) ui_show_home();
    }, kReceiptTimeoutMs, nullptr);
    lv_timer_set_repeat_count(s_rcpt_timer, 1);
    lv_screen_load(s_rcpt);
    lv_unlock();
}
