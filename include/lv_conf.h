// SPDX-License-Identifier: MIT
// DualMesh – LVGL v8.4 configuration (phase 4). Everything not set here has LVGL's
// default value (lv_conf_internal.h).
#if 1
#ifndef LV_CONF_H
#define LV_CONF_H

#include <stdint.h>

// ST7789 over SPI: RGB565, byte-swapped (big endian on the bus).
#define LV_COLOR_DEPTH 16
#define LV_COLOR_16_SWAP 1
#define LV_COLOR_SCREEN_TRANSP 0

// Memory: LVGL's objects are in PSRAM (internal RAM is scarce: WiFi, BLE, MQTT).
#define LV_MEM_CUSTOM 1
#define LV_MEM_CUSTOM_INCLUDE "esp_heap_caps.h"
#define LV_MEM_CUSTOM_ALLOC(s) heap_caps_malloc((s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define LV_MEM_CUSTOM_FREE heap_caps_free
#define LV_MEM_CUSTOM_REALLOC(p, s) heap_caps_realloc((p), (s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

// Time from Arduino.
#define LV_TICK_CUSTOM 1
#define LV_TICK_CUSTOM_INCLUDE "Arduino.h"
#define LV_TICK_CUSTOM_SYS_TIME_EXPR (millis())

#define LV_DISP_DEF_REFR_PERIOD 30
#define LV_INDEV_DEF_READ_PERIOD 30
#define LV_DPI_DEF 130

#define LV_USE_LOG 0
#define LV_USE_ASSERT_NULL 1
#define LV_USE_ASSERT_MALLOC 1
#define LV_USE_PERF_MONITOR 0

// Fonts: Montserrat with æøå and European accents (tools/gen_lvgl_font.py); LVGL's
// own Montserrat 14 is only used as the fallback for the symbols (LV_SYMBOL_*).
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_CUSTOM_DECLARE LV_FONT_DECLARE(dm_font_12) LV_FONT_DECLARE(dm_font_14) LV_FONT_DECLARE(dm_font_16) LV_FONT_DECLARE(dm_font_20) LV_FONT_DECLARE(dm_emoji_14) LV_FONT_DECLARE(dm_emoji_color)
#define LV_FONT_DEFAULT &dm_font_14
#define LV_TXT_ENC LV_TXT_ENC_UTF8
// Break lines only at spaces and punctuation, not at '_' and '-': names such as "DualMesh_Anna" and
// "Heltec-test" (e.g. in @ mentions) must not be split in the middle (the user's wish 17 Nov 2026). Words
// longer than a line are still broken.
#define LV_TXT_BREAK_CHARS " ,.;:"

#define LV_USE_SPAN 1
// Color emojis are shown as images in the text (tools/gen_emoji_color.py).
#define LV_USE_IMGFONT 1
// QR codes on the "About" page and the bug report page.
#define LV_USE_QRCODE 1
#define LV_USE_THEME_DEFAULT 1
#define LV_THEME_DEFAULT_DARK 1

// Used widgets and layouts: label, img, line (map tracks), span, qrcode (needs canvas), imgfont, flex, and the
// default theme (applied to every object).
// Turned OFF because the UI does not use them (29 Nov 2026, saves flash; the default theme links
// every enabled widget class even when nothing creates one). To use one again, set it to 1 here
// and check its "Requires" line in lv_conf_internal.h. List and reasons: docs/disabled_features.md.
#define LV_USE_ARC 0
#define LV_USE_BAR 0
#define LV_USE_BTN 0
#define LV_USE_BTNMATRIX 0
#define LV_USE_CHECKBOX 0
#define LV_USE_DROPDOWN 0
#define LV_USE_ROLLER 0
#define LV_USE_SLIDER 0
#define LV_USE_SWITCH 0
#define LV_USE_TEXTAREA 0
#define LV_USE_TABLE 0
#define LV_USE_ANIMIMG 0
#define LV_USE_CALENDAR 0
#define LV_USE_CHART 0
#define LV_USE_COLORWHEEL 0
#define LV_USE_IMGBTN 0
#define LV_USE_KEYBOARD 0
#define LV_USE_LED 0
#define LV_USE_LIST 0
#define LV_USE_MENU 0
#define LV_USE_METER 0
#define LV_USE_MSGBOX 0
#define LV_USE_SPINBOX 0
#define LV_USE_SPINNER 0
#define LV_USE_TABVIEW 0
#define LV_USE_TILEVIEW 0
#define LV_USE_WIN 0
#define LV_USE_GRID 0
#define LV_USE_THEME_BASIC 0
#define LV_USE_THEME_MONO 0

// Not used yet.
#define LV_USE_DEMO_WIDGETS 0
#define LV_BUILD_EXAMPLES 0

#endif  // LV_CONF_H
#endif
