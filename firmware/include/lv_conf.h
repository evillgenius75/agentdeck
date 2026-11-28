// LVGL 9.2 configuration for AgentDeck. Anything not set here takes the
// default from lv_conf_internal.h.
#pragma once
#define LV_CONF_H  // NOLINT

#define LV_COLOR_DEPTH 16

// LVGL's own allocator, with its pool in PSRAM so widgets don't eat the
// internal RAM that Wi-Fi and the web server need. (Draw buffers are
// allocated separately in internal DMA RAM; see ui/port.cpp.)
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_MEM_SIZE (256 * 1024U)
#define LV_MEM_ADR 0
#define LV_MEM_POOL_INCLUDE <esp_heap_caps.h>
#define LV_MEM_POOL_ALLOC(size) heap_caps_malloc(size, MALLOC_CAP_SPIRAM)
#define LV_USE_STDLIB_STRING LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB

// LVGL is only ever called from the UI task (PRD threading rules).
#define LV_USE_OS LV_OS_NONE

#define LV_DEF_REFR_PERIOD 20
#define LV_DPI_DEF 130

#define LV_USE_LOG 0
#define LV_USE_ASSERT_NULL 1
#define LV_USE_ASSERT_MALLOC 1

#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_FONT_DEFAULT &lv_font_montserrat_14

#define LV_USE_THEME_DEFAULT 1
#define LV_THEME_DEFAULT_DARK 1

// NFR-3: build with -DAGENTDECK_PERF to show the FPS/CPU overlay.
#ifdef AGENTDECK_PERF
#define LV_USE_SYSMON 1
#define LV_USE_PERF_MONITOR 1
#endif

// v1.2: QR code for joining the T-Deck's sign-in pass-through network.
#define LV_USE_QRCODE 1
