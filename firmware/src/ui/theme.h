// Colours and icons (PRD FR-4: dark theme; every state has colour + icon).
#pragma once
#include <lvgl.h>

#include "../core/session.h"

namespace ui::theme {

constexpr uint32_t kBg = 0x0B0F14;
constexpr uint32_t kCard = 0x161B22;
constexpr uint32_t kBar = 0x0F141A;
constexpr uint32_t kText = 0xE6EDF3;
constexpr uint32_t kMuted = 0x8B949E;
constexpr uint32_t kSelect = 0xE6EDF3;

constexpr uint32_t kBlue = 0x3B82F6;
constexpr uint32_t kAmber = 0xF59E0B;
constexpr uint32_t kRed = 0xEF4444;
constexpr uint32_t kGreen = 0x22C55E;
constexpr uint32_t kGrey = 0x6B7280;

inline lv_color_t color(core::State s, bool stale) {
  if (stale) return lv_color_hex(kGrey);
  switch (s) {
    case core::State::Working: return lv_color_hex(kBlue);
    case core::State::Waiting: return lv_color_hex(kAmber);
    case core::State::Approval:
    case core::State::Error: return lv_color_hex(kRed);
    case core::State::Done: return lv_color_hex(kGreen);
    default: return lv_color_hex(kGrey);
  }
}

inline const char* icon(core::State s) {
  switch (s) {
    case core::State::Working: return LV_SYMBOL_REFRESH;
    case core::State::Waiting: return LV_SYMBOL_BELL;
    case core::State::Approval: return LV_SYMBOL_WARNING;
    case core::State::Error: return LV_SYMBOL_CLOSE;
    case core::State::Done: return LV_SYMBOL_OK;
    default: return LV_SYMBOL_MINUS;
  }
}

}  // namespace ui::theme
