#include "usage.h"

#include <Arduino.h>
#include <time.h>

#include "../app/state.h"
#include "../net/hub_client.h"

namespace ui::usage {

static lv_obj_t *s_root, *s_title, *s_footer;
static lv_obj_t *s_name[core::kMaxUsageWindows], *s_bar[core::kMaxUsageWindows], *s_info[core::kMaxUsageWindows];
static std::function<void()> s_onExit;
static constexpr size_t kShown = 3;  // rows that fit above the footer

static uint32_t levelColor(uint8_t pct) {
  switch (core::usageLevel(pct)) {
    case 2: return theme::kRed;
    case 1: return theme::kAmber;
    default: return theme::kGreen;
  }
}

void resetText(uint32_t epoch, char* buf, size_t cap) {
  buf[0] = 0;
  time_t now = time(nullptr);
  if (!epoch || now < 1700000000) return;
  time_t t = (time_t)epoch;
  struct tm lt, ln;
  localtime_r(&t, &lt);
  localtime_r(&now, &ln);
  int h = lt.tm_hour % 12 ? lt.tm_hour % 12 : 12;
  const char* ap = lt.tm_hour < 12 ? "AM" : "PM";
  static const char* kDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  if (lt.tm_yday == ln.tm_yday && lt.tm_year == ln.tm_year)
    snprintf(buf, cap, "%d:%02d %s", h, lt.tm_min, ap);
  else
    snprintf(buf, cap, "%s %d:%02d %s", kDays[lt.tm_wday], h, lt.tm_min, ap);
}

void build(lv_obj_t* scr) {
  s_root = panel(scr);
  lv_obj_set_style_bg_color(s_root, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
  s_title = label(s_root, &lv_font_montserrat_16, theme::kText);
  lv_label_set_text(s_title, "Usage limits");
  lv_obj_set_pos(s_title, 10, 6);
  for (size_t i = 0; i < core::kMaxUsageWindows; i++) {
    // Name, then the bar, then "70%  resets 3:10 PM" under it (the screen
    // is short on width, not height).
    int y = 32 + (int)i * 52;
    s_name[i] = label(s_root, &lv_font_montserrat_14, theme::kText);
    lv_obj_set_pos(s_name[i], 10, y);
    s_bar[i] = lv_bar_create(s_root);
    lv_obj_set_size(s_bar[i], kW - 20, 8);
    lv_obj_set_pos(s_bar[i], 10, y + 20);
    s_info[i] = label(s_root, &lv_font_montserrat_12, theme::kMuted);
    lv_obj_set_pos(s_info[i], 10, y + 31);
    lv_bar_set_range(s_bar[i], 0, 100);
    lv_obj_set_style_bg_color(s_bar[i], lv_color_hex(theme::kCard), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar[i], LV_OPA_COVER, LV_PART_MAIN);
  }
  s_footer = label(s_root, &lv_font_montserrat_12, theme::kMuted);
  lv_obj_align(s_footer, LV_ALIGN_BOTTOM_LEFT, 10, -4);
  lv_obj_set_width(s_footer, kW - 20);
  lv_label_set_long_mode(s_footer, LV_LABEL_LONG_WRAP);
  onTap(s_root, [](int) {
    show(s_root, false);
    auto cb = std::move(s_onExit);
    s_onExit = nullptr;
    if (cb) cb();
  });
  lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

bool active() { return s_root && visible(s_root); }

void open(std::function<void()> onExit) {
  s_onExit = std::move(onExit);
  show(s_root, true);
  render(millis());
}

void input(int key, const Nav& nav, uint32_t now) {
  (void)now;
  if (key == 0x08 || key == '\r' || key == 'u' || key == 'U' || nav.press || nav.horiz < 0) {
    show(s_root, false);
    auto cb = std::move(s_onExit);
    s_onExit = nullptr;
    if (cb) cb();
  }
}

void render(uint32_t now) {
  if (!active()) return;
  core::Usage u;
  uint32_t at = 0;
  bool have = hub::usage(u, at);
  char buf[112], label[40], when[24];
  for (size_t i = 0; i < core::kMaxUsageWindows; i++) {
    bool used = have && i < u.n && i < kShown;
    show(s_name[i], used);
    show(s_info[i], used);
    show(s_bar[i], used);
    if (!used) continue;
    const core::UsageWindow& w = u.w[i];
    setText(s_name[i], core::windowLabel(w.name, label, sizeof(label)));
    resetText(w.resetsAt, when, sizeof(when));
    if (when[0]) snprintf(buf, sizeof(buf), "%u%%  resets %s", (unsigned)w.pct, when);
    else snprintf(buf, sizeof(buf), "%u%%", (unsigned)w.pct);
    setText(s_info[i], buf);
    lv_bar_set_value(s_bar[i], w.pct, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar[i], lv_color_hex(levelColor(w.pct)), LV_PART_INDICATOR);
  }
  if (!have) {
    setText(s_footer, "No usage data yet. It arrives with the next chat or task from this device, or from "
                      "Claude Code on a computer with the AgentDeck status line installed.");
    return;
  }
  uint32_t age = u.ageS + (now - at) / 1000;
  char ago[24];
  if (age < 60) snprintf(ago, sizeof(ago), "just now");
  else if (age < 3600) snprintf(ago, sizeof(ago), "%lu min ago", (unsigned long)(age / 60));
  else snprintf(ago, sizeof(ago), "%lu h ago", (unsigned long)(age / 3600));
  snprintf(buf, sizeof(buf), "Updated %s%s%s", ago, u.host[0] ? " from " : "", u.host);
  setText(s_footer, buf);
}

}  // namespace ui::usage
