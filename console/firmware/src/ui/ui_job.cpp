// Print job view (design "K2-A + fans") and the end-of-print receipt.
//
// Job view, 480 x 320:
//   y=  4.. 48  back (44x44, chevron only), title 18pt + subtitle 16pt
//               ("Plate 1 . Printing . $0.05 of $0.11", recoloured)
//   y= 58..178  time card x=12 w136: time left (28pt), bar + percent (18pt
//               teal), "Ends hh:mm", layers icon + "14 / 34".
//               temps card x=156 w152: icon rows with Now / Target columns
//               for nozzle, bed, chamber; speed mode. Current temp orange
//               while > 3 deg from target.
//               fans card x=316 w152: Part / Aux / Chamber percent (muted
//               at 0%).
//   y=186..312  filament card: "Filament (g)" | Used | Total | Spool
//               headings, up to 4 rows of 22 px: swatch, "T0 PLA 1.1", bar,
//               used, total, grams left on the spool (red + "!" when that
//               is less than the rest of the print needs).
// Numbers sit in right-aligned columns (no "/"): the column says what the
// second number is. Receipt: status (28pt, coloured), name, headline (22pt),
// one line per spool (16pt), Done (44 px). LCD rules: text >= 16pt, touch
// targets >= 44 px, label widths set before alignment.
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
#define COL_PROGRESS    lv_color_hex(0x2dd4bf)
#define COL_HEAT        lv_color_hex(0xfb923c)
#define COL_GOOD        lv_color_hex(0x22c55e)
#define COL_TRACK       lv_color_hex(0x2a3348)
#define COL_HEX_MUTED   "a9b8cc"

LV_IMAGE_DECLARE(scale_icon_nozzle);
LV_IMAGE_DECLARE(scale_icon_bed);
LV_IMAGE_DECLARE(scale_icon_chamber);
LV_IMAGE_DECLARE(scale_icon_speed);
LV_IMAGE_DECLARE(scale_icon_layers);
LV_IMAGE_DECLARE(scale_icon_fan);

static lv_obj_t* s_job          = nullptr;
static lv_obj_t* s_job_title    = nullptr;
static lv_obj_t* s_job_sub      = nullptr;   // plate . state . cost (recolour)
static lv_obj_t* s_job_pct      = nullptr;
static lv_obj_t* s_job_left     = nullptr;
static lv_obj_t* s_job_bar      = nullptr;
static lv_obj_t* s_job_ends     = nullptr;
static lv_obj_t* s_job_layer    = nullptr;
static lv_obj_t* s_job_layer_ico = nullptr;
enum { TR_NOZZLE, TR_BED, TR_CHAMBER, TR_SPEED, TR_N };
static lv_obj_t* s_job_tnow[TR_N] = {nullptr};
static lv_obj_t* s_job_ttgt[TR_N] = {nullptr};
enum { FR_PART, FR_AUX, FR_CHAMBER, FR_N };
static lv_obj_t* s_job_fan[FR_N] = {nullptr};
static lv_obj_t* s_job_hint     = nullptr;   // "Reading the print file..."
static lv_obj_t* s_job_row[UI_JOB_TOOLS]   = {nullptr};
static lv_obj_t* s_job_sw[UI_JOB_TOOLS]    = {nullptr};
static lv_obj_t* s_job_lbl[UI_JOB_TOOLS]   = {nullptr};
static lv_obj_t* s_job_bar_t[UI_JOB_TOOLS] = {nullptr};
static lv_obj_t* s_job_used[UI_JOB_TOOLS]  = {nullptr};
static lv_obj_t* s_job_tot[UI_JOB_TOOLS]   = {nullptr};
static lv_obj_t* s_job_spool[UI_JOB_TOOLS] = {nullptr};
static lv_obj_t* s_job_short[UI_JOB_TOOLS] = {nullptr};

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

static lv_obj_t* card(lv_obj_t* p, int x, int y, int w, int h) {
    lv_obj_t* c = lv_obj_create(p);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_radius(c, 10, 0);
    lv_obj_set_style_bg_color(c, COL_CARD, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, COL_BORDER, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_CLICKABLE);
    return c;
}

// Fixed-width label at (x, y); right-aligned text when `right`.
static lv_obj_t* cell(lv_obj_t* p, int x, int y, int w, lv_color_t c, const lv_font_t* f, bool right) {
    lv_obj_t* l = label(p, "", c, f);
    lv_obj_set_width(l, w);
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    if (right) lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(l, x, y);
    return l;
}

static lv_obj_t* icon(lv_obj_t* p, const lv_image_dsc_t* src, int x, int y) {
    lv_obj_t* im = lv_image_create(p);
    lv_image_set_src(im, src);
    lv_obj_set_style_image_recolor(im, COL_TEXT_MUTED, 0);
    lv_obj_set_style_image_recolor_opa(im, LV_OPA_COVER, 0);
    lv_obj_set_pos(im, x, y);
    return im;
}

static lv_obj_t* hbar(lv_obj_t* p, int x, int y, int w, int h, lv_color_t ind) {
    lv_obj_t* b = lv_bar_create(p);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, COL_TRACK, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, ind, LV_PART_INDICATOR);
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_radius(b, h / 2, LV_PART_INDICATOR);
    lv_obj_set_style_border_color(b, COL_TEXT_MUTED, LV_PART_INDICATOR);
    lv_obj_set_style_border_width(b, 0, LV_PART_INDICATOR);
    lv_bar_set_range(b, 0, 1000);
    return b;
}

static void build_job() {
    s_job = lv_obj_create(nullptr);
    screen_style(s_job);

    // Header: chevron-only back button, title + subtitle.
    lv_obj_t* back = lv_btn_create(s_job);
    lv_obj_set_pos(back, 8, 4);
    lv_obj_set_size(back, 44, 44);
    lv_obj_set_style_radius(back, 10, 0);
    lv_obj_set_style_bg_color(back, COL_CARD, 0);
    lv_obj_set_style_border_color(back, COL_BORDER, 0);
    lv_obj_set_style_border_width(back, 1, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_t* bl = label(back, LV_SYMBOL_LEFT, COL_TEXT, &spoolhard_mont_18);
    lv_obj_center(bl);
    lv_obj_add_event_cb(back, on_home, LV_EVENT_CLICKED, nullptr);

    s_job_title = label(s_job, "", COL_TEXT, &spoolhard_mont_18);
    lv_obj_set_size(s_job_title, 410, 22);
    lv_label_set_long_mode(s_job_title, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_job_title, 62, 4);

    s_job_sub = label(s_job, "", COL_TEXT_MUTED, &spoolhard_mont_16);
    lv_obj_set_size(s_job_sub, 410, 20);
    lv_label_set_long_mode(s_job_sub, LV_LABEL_LONG_DOT);
    lv_label_set_recolor(s_job_sub, true);
    lv_obj_set_pos(s_job_sub, 62, 27);

    // Time card: time, bar + percent, ends, layers.
    lv_obj_t* tc = card(s_job, 12, 58, 136, 120);
    s_job_left = cell(tc, 12, 8, 114, COL_TEXT, &spoolhard_mont_28, false);
    s_job_bar = hbar(tc, 12, 53, 60, 8, COL_PROGRESS);       // width set per update
    s_job_pct = cell(tc, 64, 46, 60, COL_PROGRESS, &spoolhard_mont_18, true);
    s_job_ends = cell(tc, 12, 74, 112, COL_TEXT_MUTED, &spoolhard_mont_16, false);
    s_job_layer_ico = icon(tc, &scale_icon_layers, 12, 98);
    s_job_layer = cell(tc, 34, 96, 90, COL_TEXT_MUTED, &spoolhard_mont_16, false);

    // Temperatures card: icon column, Now (x 40..84), Target (x 90..142).
    lv_obj_t* pc = card(s_job, 156, 58, 152, 120);
    lv_obj_t* hn = cell(pc, 40, 6, 44, COL_TEXT_MUTED, &spoolhard_mont_16, true);
    lv_label_set_text(hn, "Now");
    lv_obj_t* ht = cell(pc, 88, 6, 54, COL_TEXT_MUTED, &spoolhard_mont_16, true);
    lv_label_set_text(ht, "Target");
    const lv_image_dsc_t* kIcons[TR_N] = {&scale_icon_nozzle, &scale_icon_bed, &scale_icon_chamber, &scale_icon_speed};
    for (int i = 0; i < TR_N; ++i) {
        const int y = 29 + i * 22;
        icon(pc, kIcons[i], 10, y + 2);
        if (i == TR_SPEED) {
            s_job_tnow[i] = cell(pc, 34, y, 108, COL_TEXT, &spoolhard_mont_18, true);
        } else {
            s_job_tnow[i] = cell(pc, 34, y, 50, COL_TEXT, &spoolhard_mont_18, true);
            s_job_ttgt[i] = cell(pc, 88, y + 1, 54, COL_TEXT_MUTED, &spoolhard_mont_16, true);
        }
    }

    // Fans card.
    lv_obj_t* fn = card(s_job, 316, 58, 152, 120);
    icon(fn, &scale_icon_fan, 10, 7);
    lv_obj_t* fh0 = label(fn, "Fans", COL_TEXT_MUTED, &spoolhard_mont_16);
    lv_obj_set_pos(fh0, 34, 6);
    static const char* kFans[FR_N] = {"Part", "Aux", "Chamber"};
    for (int i = 0; i < FR_N; ++i) {
        const int y = 29 + i * 22;
        lv_obj_t* l = label(fn, kFans[i], COL_TEXT_MUTED, &spoolhard_mont_16);
        lv_obj_set_pos(l, 10, y + 1);
        s_job_fan[i] = cell(fn, 82, y, 60, COL_TEXT, &spoolhard_mont_18, true);
    }

    // Filament card: name x 35..161, bar x 167..257, Used x 267..315,
    // Total x 325..373, Spool x 383..431, "!" at 433.
    lv_obj_t* fc = card(s_job, 12, 186, 456, 126);
    lv_obj_t* fh = label(fc, "Filament (g)", COL_TEXT_MUTED, &spoolhard_mont_16);
    lv_obj_set_pos(fh, 11, 5);
    lv_obj_t* hu = cell(fc, 267, 5, 48, COL_TEXT_MUTED, &spoolhard_mont_16, true);
    lv_label_set_text(hu, "Used");
    lv_obj_t* hT = cell(fc, 325, 5, 48, COL_TEXT_MUTED, &spoolhard_mont_16, true);
    lv_label_set_text(hT, "Total");
    lv_obj_t* hS = cell(fc, 383, 5, 48, COL_TEXT_MUTED, &spoolhard_mont_16, true);
    lv_label_set_text(hS, "Spool");

    s_job_hint = label(fc, "Reading the print file\xE2\x80\xA6", COL_TEXT_MUTED, &spoolhard_mont_16);
    lv_obj_set_pos(s_job_hint, 11, 40);

    for (int i = 0; i < UI_JOB_TOOLS; ++i) {
        lv_obj_t* row = lv_obj_create(fc);
        lv_obj_set_pos(row, 0, 29 + i * 22);
        lv_obj_set_size(row, 454, 22);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_CLICKABLE);
        s_job_row[i] = row;

        s_job_sw[i] = swatch(row, 14);
        lv_obj_set_pos(s_job_sw[i], 11, 4);
        s_job_lbl[i] = cell(row, 35, 1, 126, COL_TEXT, &spoolhard_mont_16, false);
        lv_label_set_long_mode(s_job_lbl[i], LV_LABEL_LONG_DOT);
        lv_obj_set_height(s_job_lbl[i], 20);
        lv_label_set_recolor(s_job_lbl[i], true);
        s_job_bar_t[i] = hbar(row, 167, 7, 90, 8, COL_BRAND);
        s_job_used[i] = cell(row, 267, 1, 48, COL_TEXT, &spoolhard_mont_16, true);
        s_job_tot[i]  = cell(row, 325, 1, 48, COL_TEXT_MUTED, &spoolhard_mont_16, true);
        s_job_spool[i] = cell(row, 383, 1, 48, COL_TEXT, &spoolhard_mont_16, true);
        s_job_short[i] = label(row, "!", COL_ERR, &spoolhard_mont_16);
        lv_obj_set_pos(s_job_short[i], 435, 1);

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
    else if (g < 1000.f) snprintf(buf, n, "%.1f", g);
    else snprintf(buf, n, "%.0f", g);
}

// Very dark filament colours vanish on the dark card: outline them.
static bool is_dark(uint32_t rgb) {
    const int r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;
    return rgb == 0 || (r * 299 + g * 587 + b * 114) / 1000 < 48;
}

static void set_temp(int row, int16_t now, int16_t tgt) {
    char b[12];
    if (now == INT16_MIN) snprintf(b, sizeof(b), "--");
    else snprintf(b, sizeof(b), "%d\xC2\xB0", now);
    lv_label_set_text(s_job_tnow[row], b);
    const bool heating = now != INT16_MIN && tgt != INT16_MIN && tgt > 0 && abs(now - tgt) > 3;
    lv_obj_set_style_text_color(s_job_tnow[row], heating ? COL_HEAT : COL_TEXT, 0);
    if (!s_job_ttgt[row]) return;
    if (tgt == INT16_MIN) b[0] = 0;
    else if (tgt <= 0) snprintf(b, sizeof(b), "off");
    else snprintf(b, sizeof(b), "%d\xC2\xB0", tgt);
    lv_label_set_text(s_job_ttgt[row], b);
}

void ui_set_job_view(const UiJobSnapshot* snap) {
    if (!s_job || !snap) return;
    lv_lock();
    if (s_have_last && memcmp(&s_last, snap, sizeof(*snap)) == 0) { lv_unlock(); return; }
    s_last = *snap;
    s_have_last = true;

    ui_home_set_job_cue(snap->active);

    lv_label_set_text(s_job_title, snap->title);
    char buf[96];

    // Subtitle: "Plate 1 . Printing . $0.05 of $0.11"
    const char* st = snap->state;
    const char* human = !strcmp(st, "RUNNING") ? "Printing"
                      : !strcmp(st, "PAUSE")   ? "Paused"
                      : !strcmp(st, "PREPARE") ? "Preparing"
                      : !strcmp(st, "FINISH")  ? "Finished"
                      : !strcmp(st, "FAILED")  ? "Failed" : st;
    const char* stc = !strcmp(st, "PAUSE") ? "f0b429" : !strcmp(st, "FAILED") ? "f87171" : "22c55e";
    const char* dot = " \xE2\x80\xA2 ";
    int n = 0;
    buf[0] = 0;
    if (snap->plate > 0) n += snprintf(buf + n, sizeof(buf) - n, "Plate %d%s", snap->plate, dot);
    if (!snap->active) n += snprintf(buf + n, sizeof(buf) - n, "No print running");
    else n += snprintf(buf + n, sizeof(buf) - n, "#%s %s#", stc, human);
    if (snap->active && snap->cost_now[0] && n < (int)sizeof(buf))
        snprintf(buf + n, sizeof(buf) - n, "%s#f0b429 %s# of %s", dot, snap->cost_now, snap->cost_all);
    lv_label_set_text(s_job_sub, buf);

    // Time card.
    if (snap->progress_pct >= 0) {
        lv_bar_set_value(s_job_bar, snap->progress_pct * 10, LV_ANIM_OFF);
        snprintf(buf, sizeof(buf), "%d%%", snap->progress_pct);
    } else {
        lv_bar_set_value(s_job_bar, 0, LV_ANIM_OFF);
        snprintf(buf, sizeof(buf), "--");
    }
    lv_label_set_text(s_job_pct, buf);
    {
        // Bar fills the space left of the percent (x 12 .. text - 6).
        lv_point_t sz;
        lv_text_get_size(&sz, buf, &spoolhard_mont_18, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int32_t bw = 112 - sz.x - 6;
        if (bw < 20) bw = 20;
        lv_obj_set_width(s_job_bar, bw);
    }
    if (!snap->active || snap->remaining_min < 0) snprintf(buf, sizeof(buf), "--");
    else if (snap->remaining_min >= 60) snprintf(buf, sizeof(buf), "%dh %02dm", snap->remaining_min / 60, snap->remaining_min % 60);
    else snprintf(buf, sizeof(buf), "%dm", snap->remaining_min);
    lv_label_set_text(s_job_left, buf);

    if (snap->ends_at[0]) snprintf(buf, sizeof(buf), "Ends %s", snap->ends_at);
    else buf[0] = 0;
    lv_label_set_text(s_job_ends, buf);
    if (snap->layer_num >= 0 && snap->total_layers > 0) {
        snprintf(buf, sizeof(buf), "%d / %d", snap->layer_num, snap->total_layers);
        lv_label_set_text(s_job_layer, buf);
        lv_obj_clear_flag(s_job_layer_ico, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(s_job_layer, "");
        lv_obj_add_flag(s_job_layer_ico, LV_OBJ_FLAG_HIDDEN);
    }

    // Temperatures + speed.
    set_temp(TR_NOZZLE,  snap->nozzle_c,  snap->nozzle_target_c);
    set_temp(TR_BED,     snap->bed_c,     snap->bed_target_c);
    set_temp(TR_CHAMBER, snap->chamber_c, INT16_MIN);
    static const char* kSpeed[] = {"--", "Silent", "Standard", "Sport", "Ludicrous"};
    lv_label_set_text(s_job_tnow[TR_SPEED],
                      snap->speed_level >= 1 && snap->speed_level <= 4 ? kSpeed[snap->speed_level] : "--");

    // Fans.
    const int fans[FR_N] = {snap->fan_part, snap->fan_aux, snap->fan_chamber};
    for (int i = 0; i < FR_N; ++i) {
        if (fans[i] < 0) snprintf(buf, sizeof(buf), "--");
        else snprintf(buf, sizeof(buf), "%d%%", fans[i]);
        lv_label_set_text(s_job_fan[i], buf);
        lv_obj_set_style_text_color(s_job_fan[i], fans[i] > 0 ? COL_TEXT : COL_TEXT_MUTED, 0);
    }

    // Filament rows.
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
        const bool dark = is_dark(t.color_rgb);
        lv_obj_set_style_border_color(s_job_sw[i], dark ? COL_TEXT_MUTED : COL_BORDER, 0);
        if (i == UI_JOB_TOOLS - 1 && snap->more_tools > 0)
            snprintf(buf, sizeof(buf), "%s #" COL_HEX_MUTED " +%d more#", t.name, snap->more_tools);
        else if (t.slot[0])
            snprintf(buf, sizeof(buf), "%s #" COL_HEX_MUTED " %s#", t.name, t.slot);
        else
            snprintf(buf, sizeof(buf), "%s", t.name);
        lv_label_set_text(s_job_lbl[i], buf);

        lv_obj_set_style_bg_color(s_job_bar_t[i], t.color_rgb ? lv_color_hex(t.color_rgb) : COL_BRAND, LV_PART_INDICATOR);
        lv_obj_set_style_border_width(s_job_bar_t[i], dark ? 1 : 0, LV_PART_INDICATOR);
        int v = t.total_g > 0.f ? (int)(t.used_g * 1000.f / t.total_g) : 0;
        if (v < 0) v = 0;
        if (v > 1000) v = 1000;
        lv_bar_set_value(s_job_bar_t[i], v, LV_ANIM_OFF);
        fmt_g(buf, sizeof(buf), t.used_g);
        lv_label_set_text(s_job_used[i], buf);
        fmt_g(buf, sizeof(buf), t.total_g);
        lv_label_set_text(s_job_tot[i], buf);
        // Spool: grams left (already net of this print's committed grams).
        // Short = less than the rest of the print still needs.
        bool shortOf = false;
        if (t.spool_g < 0.f) {   // no spool mapped / never weighed
            snprintf(buf, sizeof(buf), "-");
        } else {
            const float left = t.spool_g;
            const float need = t.total_g - t.used_g;
            shortOf = need > 0.f && left + 0.5f < need;
            snprintf(buf, sizeof(buf), "%.0f", left);
        }
        lv_label_set_text(s_job_spool[i], buf);
        lv_obj_set_style_text_color(s_job_spool[i], shortOf ? COL_ERR : COL_TEXT, 0);
        if (shortOf) lv_obj_clear_flag(s_job_short[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_job_short[i], LV_OBJ_FLAG_HIDDEN);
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
