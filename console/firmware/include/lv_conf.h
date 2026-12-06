/**
 * LVGL 9 configuration for SpoolHard Console.
 *
 * Only non-default settings are called out; everything else uses the built-in
 * defaults from lv_conf_internal.h. See:
 *   https://docs.lvgl.io/master/intro/add-library/configuration.html
 */
#ifndef LV_CONF_H
#define LV_CONF_H

#include <stdint.h>

/*=====================
 * Color settings
 *=====================*/
#define LV_COLOR_DEPTH     16
// LVGL 9 ignores LV_COLOR_16_SWAP; it always emits RGB565 in host byte order.
// The byte swap for the panel happens in display.cpp's flush_cb via
// pushPixels(..., swap=true). Keeping this 0 to avoid confusion.
#define LV_COLOR_16_SWAP   0

/*=========================
 * Memory settings
 *=========================*/
/* Route the LVGL widget/style heap to PSRAM. CUSTOM selects the
 * lv_*_core implementations in src/lvgl_psram_mem.cpp (PSRAM-preferred
 * heap_caps allocs with internal-DRAM fallback). The draw buffers are
 * separate and already PSRAM (display.cpp). STRING/SPRINTF stay CLIB —
 * they operate on caller-provided buffers and never allocate. */
#define LV_USE_STDLIB_MALLOC    LV_STDLIB_CUSTOM
#define LV_USE_STDLIB_STRING    LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF   LV_STDLIB_CLIB
/* LV_MEM_SIZE only applies to LV_STDLIB_BUILTIN — unused here. */

/*====================
 * HAL settings
 *====================*/
#define LV_TICK_CUSTOM              1
#define LV_TICK_CUSTOM_INCLUDE      "Arduino.h"
#define LV_TICK_CUSTOM_SYS_TIME_EXPR (millis())

#define LV_DISP_DEF_REFR_PERIOD     16
#define LV_INDEV_DEF_READ_PERIOD    16

/*====================
 * Operating system
 *====================*/
#define LV_USE_OS               LV_OS_FREERTOS
// SW draw thread ("swdraw"): LVGL's 8 KB default stack, observed peak
// use ~1.9 KB (no FreeType/ThorVG). 4 KB keeps 2x headroom and returns
// ~4 KB of internal DRAM. Re-measure via /api/heap before enabling any
// vector/font renderer.
#define LV_DRAW_THREAD_STACK_SIZE (4 * 1024)

/*=================
 * Feature flags
 *=================*/
#define LV_USE_LOG              1
#define LV_LOG_LEVEL            LV_LOG_LEVEL_WARN
#define LV_LOG_PRINTF           1

#define LV_USE_ASSERT_NULL          1
#define LV_USE_ASSERT_MALLOC        1
#define LV_USE_ASSERT_STYLE         0
#define LV_USE_ASSERT_MEM_INTEGRITY 0
#define LV_USE_ASSERT_OBJ           0

/* Debug LCD snapshot (GET /api/debug/lcd.bmp, display.cpp). Code is only
 * exercised while the Config -> Debug toggle is on. */
#define LV_USE_SNAPSHOT         1

/* SW renderer pixel formats. The display and snapshot are RGB565; opacity
 * layers use ARGB8888 and glyph masks A8 — keep those (+ PREMULTIPLIED, RGB565).
 * No images are ever loaded, so the remaining formats' blend/convert code is
 * dead weight. */
#define LV_DRAW_SW_SUPPORT_RGB565_SWAPPED   0
#define LV_DRAW_SW_SUPPORT_RGB565A8         0
#define LV_DRAW_SW_SUPPORT_RGB888           0
#define LV_DRAW_SW_SUPPORT_XRGB8888         0
#define LV_DRAW_SW_SUPPORT_L8               0
#define LV_DRAW_SW_SUPPORT_AL88             0
#define LV_DRAW_SW_SUPPORT_I1               0

#define LV_USE_PERF_MONITOR     0
#define LV_USE_MEM_MONITOR      0

/*=================
 * Themes
 *=================*/
#define LV_USE_THEME_DEFAULT    1
#define LV_THEME_DEFAULT_DARK   1
/* Only the default theme is applied (display.cpp never calls
 * lv_theme_simple/mono_init); grid layout is unused (flex only). */
#define LV_USE_THEME_SIMPLE     0
#define LV_USE_THEME_MONO       0
#define LV_USE_GRID             0

/*=================
 * Widgets
 *=================*/
/* Used by the src/ui sources: obj, label, button (lv_btn_create), bar, led, list
 * (lv_list_add_btn), image (pulled in by lv_list), flex layout. Everything
 * else is compiled out (verified unreferenced via grep of lv_* identifiers
 * in console/firmware/src). Re-enable the specific widget if the UI grows
 * one. */
#define LV_USE_ANIMIMG      0
#define LV_USE_ARC          1   /* print job view progress ring */
#define LV_USE_ARCLABEL     0
#define LV_USE_BUTTONMATRIX 0
#define LV_USE_CALENDAR     0
#define LV_USE_CANVAS       0
#define LV_USE_CHART        0
#define LV_USE_CHECKBOX     0
#define LV_USE_DROPDOWN     0
#define LV_USE_IMAGEBUTTON  0
#define LV_USE_KEYBOARD     0
#define LV_USE_LINE         0
#define LV_USE_MENU         0
#define LV_USE_MSGBOX       0
#define LV_USE_ROLLER       0
#define LV_USE_SCALE        0
#define LV_USE_SLIDER       0
#define LV_USE_SPAN         0
#define LV_USE_SPINBOX      0
#define LV_USE_SPINNER      0
#define LV_USE_SWITCH       0
#define LV_USE_TABLE        0
#define LV_USE_TABVIEW      0
#define LV_USE_TEXTAREA     0
#define LV_USE_TILEVIEW     0
#define LV_USE_WIN          0

/*=================
 * Fonts
 *=================*/
/* We ship our own Montserrat builds (console/firmware/src/fonts/) with
   extra general-punctuation glyphs baked in — see spoolhard_fonts.h and
   console/scripts/build_fonts.sh. LVGL's defaults are disabled to avoid
   duplicating ~350 KB of font bitmaps in flash. */
#define LV_FONT_MONTSERRAT_14   0
#define LV_FONT_MONTSERRAT_16   0
#define LV_FONT_MONTSERRAT_18   0
#define LV_FONT_MONTSERRAT_22   0
#define LV_FONT_MONTSERRAT_28   0
#define LV_FONT_MONTSERRAT_36   0

/* Declare our custom fonts in every translation unit that includes lvgl.h,
   so LVGL internals (themes, default label font) can reference them too. */
#define LV_FONT_CUSTOM_DECLARE \
    LV_FONT_DECLARE(spoolhard_mont_14) \
    LV_FONT_DECLARE(spoolhard_mont_16) \
    LV_FONT_DECLARE(spoolhard_mont_18) \
    LV_FONT_DECLARE(spoolhard_mont_22) \
    LV_FONT_DECLARE(spoolhard_mont_28) \
    LV_FONT_DECLARE(spoolhard_mont_36)

/* Theme + default label font point at our 14px build instead of LVGL's. */
#define LV_FONT_DEFAULT &spoolhard_mont_14

/*=====================
 * File system
 *=====================*/
#define LV_USE_FS_LITTLEFS      0   /* we access LittleFS directly, not via LVGL */

#endif /* LV_CONF_H */
