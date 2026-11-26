#include "ui.h"

#include <Arduino.h>
#include <ctype.h>
#include <lvgl.h>
#include <string.h>
#include <time.h>

#include "../api/server.h"
#include "../app/alerts.h"
#include "../app/approvals.h"
#include "../app/state.h"
#include "../core/alerts.h"
#include "../audio/audio.h"
#include "../board/board.h"
#include "../core/format.h"
#include "../input/input.h"
#include "../net/wifi_manager.h"
#include "../storage/config_store.h"
#include "../storage/sdcard.h"
#include "port.h"
#include "theme.h"

namespace ui {

using core::Session;
using core::State;

enum class View : uint8_t { Home, Detail, Settings };

static constexpr int kW = 320, kH = 240, kBarH = 20, kCardH = 48;
static constexpr int kTicksPerStep = 2;  // trackball edges per list step
static constexpr int kTicksHoriz = 3;    // edges for back/open (less twitchy)
static constexpr uint32_t kTrackballIdleMs = 400;
static constexpr uint32_t kMuteMs = 60u * 60u * 1000u;  // FR-7.2: 1 hour
static constexpr uint32_t kToastMs = 3000;
static constexpr uint32_t kFlashMs = 10000;      // border flash length per alert
static constexpr uint32_t kFlashPeriodMs = 250;  // on/off half-period
static constexpr uint8_t kFullBrightness = 16;   // FR-5.3

// ---- snapshot of the store (copied under the mutex) -----------------------
static Session s_snap[core::kMaxSessions];
static size_t s_n = 0;
static size_t s_attention = 0;
static uint32_t s_version = UINT32_MAX;

// ---- view state ------------------------------------------------------------
static View s_view = View::Home;
static int s_sel = 0;
static char s_selId[core::kIdLen];
static char s_detailId[core::kIdLen];
static const char* s_cfgSource = "";

static core::Screen s_screen = core::Screen::Bright;
static bool s_boost = false;  // alert woke us: full brightness until we dim
static uint32_t s_lastActivity = 0;
static core::AlertTracker s_tracker;
static uint32_t s_flashUntil = 0;
static int s_vAccum = 0, s_hAccum = 0;
static uint32_t s_lastTrackball = 0;
static uint32_t s_formatArmedMs = 0;
static bool s_pending = true;
static uint32_t s_toastUntil = 0;

// ---- approval modal state (FR-4.4, FR-6) -----------------------------------
static core::Approval s_appr;      // copy of the front pending approval
static bool s_apprActive = false;
static size_t s_apprCount = 0;
static uint32_t s_apprVersion = UINT32_MAX;
static uint32_t s_modalShownMs = 0;  // FR-6.1 guard starts when it becomes visible

// ---- widgets ---------------------------------------------------------------
struct Card {
  lv_obj_t *root, *icon, *spinner, *project, *right, *detail;
};
static Card s_cards[core::kMaxSessions];
static lv_obj_t *s_barTime, *s_barAttn, *s_barMute, *s_barWifi, *s_barBatt;
static lv_obj_t *s_list, *s_idle, *s_detail, *s_settings;
static lv_obj_t *s_idleClock, *s_idleDate, *s_idleNet, *s_idleHint;
static lv_obj_t *s_dTitle, *s_dState, *s_dMeta, *s_dMsg, *s_dTools;
static lv_obj_t* s_sBody;
static lv_obj_t* s_toast;
static lv_obj_t* s_flash;
static lv_obj_t *s_modal, *s_mHead, *s_mTime, *s_mProject, *s_mBody, *s_mSummary, *s_mDetail, *s_mFoot;

// ---- helpers ---------------------------------------------------------------
static lv_obj_t* label(lv_obj_t* parent, const lv_font_t* font, uint32_t color) {
  lv_obj_t* l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  lv_label_set_text(l, "");
  return l;
}

static void setText(lv_obj_t* l, const char* text) {
  // Avoid needless redraws: only touch the label when the text changes.
  const char* cur = lv_label_get_text(l);
  if (cur && strcmp(cur, text) == 0) return;
  lv_label_set_text(l, text);
}

static lv_obj_t* panel(lv_obj_t* parent) {
  lv_obj_t* o = lv_obj_create(parent);
  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, kW, kH - kBarH);
  lv_obj_set_pos(o, 0, kBarH);
  return o;
}

static void show(lv_obj_t* o, bool visible) {
  if (visible) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static bool sdFormattable() {
  auto s = sdcard::status();
  return s == sdcard::Status::NotFat32 || s == sdcard::Status::MountFailed;
}

static const Session* findSnap(const char* id) {
  for (size_t i = 0; i < s_n; i++)
    if (strcmp(s_snap[i].id, id) == 0) return &s_snap[i];
  return nullptr;
}

// ---- build -----------------------------------------------------------------
static void buildBar(lv_obj_t* scr) {
  lv_obj_t* bar = lv_obj_create(scr);
  lv_obj_remove_style_all(bar);
  lv_obj_set_size(bar, kW, kBarH);
  lv_obj_set_style_bg_color(bar, lv_color_hex(theme::kBar), 0);
  lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);

  s_barTime = label(bar, &lv_font_montserrat_14, theme::kText);
  lv_obj_align(s_barTime, LV_ALIGN_LEFT_MID, 6, 0);
  s_barAttn = label(bar, &lv_font_montserrat_14, theme::kRed);
  lv_obj_align(s_barAttn, LV_ALIGN_LEFT_MID, 60, 0);
  s_barBatt = label(bar, &lv_font_montserrat_14, theme::kText);
  lv_obj_align(s_barBatt, LV_ALIGN_RIGHT_MID, -6, 0);
  s_barWifi = label(bar, &lv_font_montserrat_14, theme::kText);
  lv_obj_align(s_barWifi, LV_ALIGN_RIGHT_MID, -72, 0);
  s_barMute = label(bar, &lv_font_montserrat_14, theme::kAmber);
  lv_obj_align(s_barMute, LV_ALIGN_RIGHT_MID, -98, 0);
}

static void buildCard(Card& c) {
  c.root = lv_obj_create(s_list);
  lv_obj_remove_style_all(c.root);
  lv_obj_set_size(c.root, lv_pct(100), kCardH);
  lv_obj_set_style_bg_color(c.root, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_bg_opa(c.root, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(c.root, 6, 0);
  lv_obj_set_style_border_side(c.root, LV_BORDER_SIDE_LEFT, 0);
  lv_obj_set_style_border_width(c.root, 4, 0);
  lv_obj_set_style_outline_color(c.root, lv_color_hex(theme::kSelect), 0);
  lv_obj_set_style_outline_width(c.root, 0, 0);
  lv_obj_set_style_outline_pad(c.root, 0, 0);
  lv_obj_remove_flag(c.root, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(c.root, LV_OBJ_FLAG_CLICKABLE);

  c.icon = label(c.root, &lv_font_montserrat_16, theme::kGrey);
  lv_obj_align(c.icon, LV_ALIGN_LEFT_MID, 10, 0);

  c.spinner = lv_spinner_create(c.root);
  lv_spinner_set_anim_params(c.spinner, 1000, 90);
  lv_obj_set_size(c.spinner, 18, 18);
  lv_obj_align(c.spinner, LV_ALIGN_LEFT_MID, 9, 0);
  lv_obj_set_style_arc_width(c.spinner, 3, LV_PART_MAIN);
  lv_obj_set_style_arc_width(c.spinner, 3, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(c.spinner, lv_color_hex(0x30363D), LV_PART_MAIN);
  lv_obj_set_style_arc_color(c.spinner, lv_color_hex(theme::kBlue), LV_PART_INDICATOR);
  lv_obj_add_flag(c.spinner, LV_OBJ_FLAG_HIDDEN);

  c.project = label(c.root, &lv_font_montserrat_16, theme::kText);
  lv_obj_set_pos(c.project, 36, 5);
  lv_obj_set_width(c.project, 150);
  lv_label_set_long_mode(c.project, LV_LABEL_LONG_DOT);

  c.right = label(c.root, &lv_font_montserrat_12, theme::kGrey);
  lv_obj_align(c.right, LV_ALIGN_TOP_RIGHT, -8, 8);

  c.detail = label(c.root, &lv_font_montserrat_12, theme::kMuted);
  lv_obj_set_pos(c.detail, 36, 27);
  lv_obj_set_width(c.detail, kW - 8 - 36 - 12);
  lv_label_set_long_mode(c.detail, LV_LABEL_LONG_DOT);

  lv_obj_add_flag(c.root, LV_OBJ_FLAG_HIDDEN);
}

static void buildList(lv_obj_t* scr) {
  s_list = panel(scr);
  lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_all(s_list, 5, 0);
  lv_obj_set_style_pad_row(s_list, 5, 0);
  lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_ACTIVE);
  for (auto& c : s_cards) buildCard(c);
}

static void buildIdle(lv_obj_t* scr) {
  s_idle = panel(scr);
  s_idleClock = label(s_idle, &lv_font_montserrat_48, theme::kText);
  lv_obj_align(s_idleClock, LV_ALIGN_TOP_MID, 0, 34);
  s_idleDate = label(s_idle, &lv_font_montserrat_20, theme::kMuted);
  lv_obj_align(s_idleDate, LV_ALIGN_TOP_MID, 0, 96);
  s_idleNet = label(s_idle, &lv_font_montserrat_14, theme::kMuted);
  lv_obj_set_style_text_align(s_idleNet, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(s_idleNet, LV_ALIGN_TOP_MID, 0, 136);
  s_idleHint = label(s_idle, &lv_font_montserrat_14, theme::kAmber);
  lv_obj_align(s_idleHint, LV_ALIGN_BOTTOM_MID, 0, -8);
}

static lv_obj_t* wrapLabel(lv_obj_t* parent, const lv_font_t* font, uint32_t color) {
  lv_obj_t* l = label(parent, font, color);
  lv_obj_set_width(l, lv_pct(100));
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  return l;
}

static lv_obj_t* scrollPanel(lv_obj_t* scr) {
  lv_obj_t* p = panel(scr);
  lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_all(p, 10, 0);
  lv_obj_set_style_pad_row(p, 6, 0);
  lv_obj_set_scroll_dir(p, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(p, LV_SCROLLBAR_MODE_ACTIVE);
  return p;
}

static void buildDetail(lv_obj_t* scr) {
  s_detail = scrollPanel(scr);
  s_dTitle = wrapLabel(s_detail, &lv_font_montserrat_20, theme::kText);
  s_dState = wrapLabel(s_detail, &lv_font_montserrat_14, theme::kText);
  s_dMeta = wrapLabel(s_detail, &lv_font_montserrat_12, theme::kMuted);
  s_dMsg = wrapLabel(s_detail, &lv_font_montserrat_14, theme::kText);
  s_dTools = wrapLabel(s_detail, &lv_font_montserrat_12, theme::kMuted);
}

static void buildSettings(lv_obj_t* scr) {
  s_settings = scrollPanel(scr);
  lv_obj_t* title = wrapLabel(s_settings, &lv_font_montserrat_20, theme::kText);
  lv_label_set_text(title, LV_SYMBOL_SETTINGS " Device info");
  s_sBody = wrapLabel(s_settings, &lv_font_montserrat_14, theme::kText);
  lv_obj_t* foot = wrapLabel(s_settings, &lv_font_montserrat_12, theme::kMuted);
  lv_label_set_text(foot, "Editable settings arrive in M5. Left or Backspace: back.");
}

static void buildModal(lv_obj_t* scr) {
  s_modal = panel(scr);
  lv_obj_set_style_bg_color(s_modal, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_modal, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t* head = lv_obj_create(s_modal);
  lv_obj_remove_style_all(head);
  lv_obj_set_size(head, kW, 26);
  lv_obj_set_style_bg_color(head, lv_color_hex(theme::kRed), 0);
  lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
  s_mHead = label(head, &lv_font_montserrat_16, 0xFFFFFF);
  lv_obj_align(s_mHead, LV_ALIGN_LEFT_MID, 8, 0);
  s_mTime = label(head, &lv_font_montserrat_16, 0xFFFFFF);
  lv_obj_align(s_mTime, LV_ALIGN_RIGHT_MID, -8, 0);

  s_mProject = label(s_modal, &lv_font_montserrat_14, theme::kMuted);
  lv_obj_set_pos(s_mProject, 10, 32);
  lv_obj_set_width(s_mProject, kW - 20);
  lv_label_set_long_mode(s_mProject, LV_LABEL_LONG_DOT);

  s_mBody = lv_obj_create(s_modal);
  lv_obj_remove_style_all(s_mBody);
  lv_obj_set_pos(s_mBody, 0, 52);
  lv_obj_set_size(s_mBody, kW, kH - kBarH - 52 - 34);
  lv_obj_set_flex_flow(s_mBody, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_hor(s_mBody, 10, 0);
  lv_obj_set_style_pad_row(s_mBody, 6, 0);
  lv_obj_set_scroll_dir(s_mBody, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s_mBody, LV_SCROLLBAR_MODE_ACTIVE);
  s_mSummary = wrapLabel(s_mBody, &lv_font_montserrat_16, theme::kText);
  s_mDetail = wrapLabel(s_mBody, &lv_font_montserrat_12, theme::kMuted);

  lv_obj_t* foot = lv_obj_create(s_modal);
  lv_obj_remove_style_all(foot);
  lv_obj_set_size(foot, kW, 34);
  lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(foot, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_bg_opa(foot, LV_OPA_COVER, 0);
  lv_obj_t* yes = label(foot, &lv_font_montserrat_20, theme::kGreen);
  lv_label_set_text(yes, "Y  allow");
  lv_obj_align(yes, LV_ALIGN_CENTER, -70, 0);
  lv_obj_t* no = label(foot, &lv_font_montserrat_20, theme::kRed);
  lv_label_set_text(no, "N  deny");
  lv_obj_align(no, LV_ALIGN_CENTER, 70, 0);
  s_mFoot = foot;
  lv_obj_add_flag(s_modal, LV_OBJ_FLAG_HIDDEN);
}

static void buildFlash() {
  s_flash = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(s_flash);
  lv_obj_set_size(s_flash, kW, kH);
  lv_obj_set_style_border_width(s_flash, 6, 0);
  lv_obj_set_style_border_opa(s_flash, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_flash, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(s_flash, LV_OBJ_FLAG_HIDDEN);
}

static void buildToast() {
  s_toast = label(lv_layer_top(), &lv_font_montserrat_14, theme::kText);
  lv_obj_set_style_bg_color(s_toast, lv_color_hex(0x30363D), 0);
  lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_toast, 8, 0);
  lv_obj_set_style_pad_hor(s_toast, 12, 0);
  lv_obj_set_style_pad_ver(s_toast, 6, 0);
  lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -10);
  lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
}

// ---- render ----------------------------------------------------------------
static bool refreshSnapshot() {
  return app::withStore([](core::SessionStore& st) {
    if (st.version() == s_version) return false;
    s_version = st.version();
    const Session* ptrs[core::kMaxSessions];
    s_n = st.sorted(ptrs, core::kMaxSessions);
    for (size_t i = 0; i < s_n; i++) s_snap[i] = *ptrs[i];
    s_attention = st.attentionCount();
    return true;
  });
}

static void fixSelection() {
  if (s_n == 0) {
    s_sel = 0;
    s_selId[0] = 0;
    return;
  }
  for (size_t i = 0; i < s_n; i++) {
    if (strcmp(s_snap[i].id, s_selId) == 0) {
      s_sel = (int)i;
      return;
    }
  }
  if (s_sel >= (int)s_n) s_sel = (int)s_n - 1;
  if (s_sel < 0) s_sel = 0;
  core::copyStr(s_selId, sizeof(s_selId), s_snap[s_sel].id);
}

static void renderBar(uint32_t now) {
  char buf[48];
  time_t t = time(nullptr);
  struct tm lt;
  localtime_r(&t, &lt);
  if (app::epochNow()) strftime(buf, sizeof(buf), "%H:%M", &lt);
  else strcpy(buf, "--:--");
  setText(s_barTime, buf);

  if (s_attention) snprintf(buf, sizeof(buf), LV_SYMBOL_BELL " %u", (unsigned)s_attention);
  else buf[0] = 0;
  setText(s_barAttn, buf);

  // Amber: muted with M. Grey: quiet hours (sound off, flashes still shown).
  bool quiet = alerts::inQuietHours();
  lv_obj_set_style_text_color(s_barMute, lv_color_hex(app::muted() ? theme::kAmber : theme::kMuted), 0);
  setText(s_barMute, app::muted() || quiet ? LV_SYMBOL_MUTE : "");

  bool up = wifi_manager::state() == wifi_manager::State::Connected;
  int bars = up ? wifi_manager::bars() : 0;
  uint32_t wc = !up ? theme::kRed : bars >= 3 ? theme::kGreen : bars >= 2 ? theme::kText : theme::kAmber;
  lv_obj_set_style_text_color(s_barWifi, lv_color_hex(wc), 0);
  setText(s_barWifi, up ? LV_SYMBOL_WIFI : LV_SYMBOL_WIFI "!");

  static uint32_t lastBatt = 0;
  if (lastBatt == 0 || now - lastBatt > 5000) {
    lastBatt = now;
    uint32_t mv = board::batteryMillivolts();
    int pct = board::batteryPercent();
    const char* sym = mv > 4300           ? LV_SYMBOL_CHARGE
                      : pct > 80          ? LV_SYMBOL_BATTERY_FULL
                      : pct > 55          ? LV_SYMBOL_BATTERY_3
                      : pct > 30          ? LV_SYMBOL_BATTERY_2
                      : pct > 10          ? LV_SYMBOL_BATTERY_1
                                          : LV_SYMBOL_BATTERY_EMPTY;
    snprintf(buf, sizeof(buf), "%s %d%%", sym, pct);
    lv_obj_set_style_text_color(s_barBatt, lv_color_hex(pct <= 10 && mv <= 4300 ? theme::kRed : theme::kText), 0);
    setText(s_barBatt, buf);
  }
}

static void renderCards(uint32_t now) {
  char buf[48], dur[16];
  for (size_t i = 0; i < core::kMaxSessions; i++) {
    Card& c = s_cards[i];
    if (i >= s_n) {
      show(c.root, false);
      continue;
    }
    const Session& s = s_snap[i];
    bool stale = s.stale(now);
    lv_color_t col = theme::color(s.state, stale);
    show(c.root, true);
    lv_obj_set_style_border_color(c.root, col, 0);
    lv_obj_set_style_outline_width(c.root, (int)i == s_sel ? 2 : 0, 0);
    lv_obj_set_style_opa(c.root, s.removeAtMs ? LV_OPA_40 : LV_OPA_COVER, 0);

    bool spin = s.state == State::Working && !stale;
    show(c.spinner, spin);
    show(c.icon, !spin);
    lv_obj_set_style_text_color(c.icon, col, 0);
    setText(c.icon, theme::icon(s.state));

    lv_obj_set_style_text_color(c.project, lv_color_hex(stale ? theme::kMuted : theme::kText), 0);
    setText(c.project, s.project[0] ? s.project : "(unknown)");

    core::formatDuration(core::cardElapsedMs(s, now), dur, sizeof(dur));
    snprintf(buf, sizeof(buf), "%s  %s", stale ? "stale" : core::stateName(s.state), dur);
    lv_obj_set_style_text_color(c.right, col, 0);
    setText(c.right, buf);
    setText(c.detail, core::cardDetail(s));
  }
}

static void renderIdle() {
  char buf[96];
  time_t t = time(nullptr);
  struct tm lt;
  localtime_r(&t, &lt);
  if (app::epochNow()) {
    strftime(buf, sizeof(buf), "%H:%M", &lt);
    setText(s_idleClock, buf);
    strftime(buf, sizeof(buf), "%A, %d %B %Y", &lt);
    setText(s_idleDate, buf);
  } else {
    setText(s_idleClock, "--:--");
    setText(s_idleDate, "waiting for time sync");
  }
  auto& cfg = app::config();
  auto ws = wifi_manager::state();
  if (ws == wifi_manager::State::Connected) {
    snprintf(buf, sizeof(buf), "No sessions\n%s.local:%u   %s", cfg.hostname, (unsigned)api::kPort,
             wifi_manager::ip().c_str());
  } else {
    snprintf(buf, sizeof(buf), "No sessions\nWi-Fi: %s", wifi_manager::stateName(ws));
  }
  setText(s_idleNet, buf);
  if (ws == wifi_manager::State::NoNetworks) setText(s_idleHint, "Add Wi-Fi: python3 tools/provision.py");
  else if (sdFormattable()) setText(s_idleHint, "SD not FAT32: press F twice to format");
  else setText(s_idleHint, "");
}

static void renderDetail(uint32_t now);

static void setView(View v) {
  s_view = v;
  bool home = v == View::Home;
  show(s_list, home && s_n > 0);
  show(s_idle, home && s_n == 0);
  show(s_detail, v == View::Detail);
  show(s_settings, v == View::Settings);
  if (v != View::Home) lv_obj_scroll_to_y(v == View::Detail ? s_detail : s_settings, 0, LV_ANIM_OFF);
}

static void renderDetail(uint32_t now) {
  const Session* s = findSnap(s_detailId);
  if (!s) {
    setView(View::Home);
    return;
  }
  char buf[320], a[16], b[16];
  bool stale = s->stale(now);
  lv_color_t col = theme::color(s->state, stale);
  snprintf(buf, sizeof(buf), "%s  %s", theme::icon(s->state), s->project[0] ? s->project : "(unknown)");
  lv_obj_set_style_text_color(s_dTitle, col, 0);
  setText(s_dTitle, buf);

  core::formatDuration(core::cardElapsedMs(*s, now), a, sizeof(a));
  snprintf(buf, sizeof(buf), "%s%s for %s", core::stateName(s->state), stale ? " (stale)" : "", a);
  if (s->state == State::Done) snprintf(buf, sizeof(buf), "done, ran %s", a);
  lv_obj_set_style_text_color(s_dState, col, 0);
  setText(s_dState, buf);

  char sid[12];
  core::shortId(s->id, sid, sizeof(sid));
  uint32_t run = s->state == State::Done ? s->stateSinceMs - s->runStartMs : now - s->runStartMs;
  core::formatDuration(run, a, sizeof(a));
  core::formatDuration(now - s->startedMs, b, sizeof(b));
  snprintf(buf, sizeof(buf), "Host %s   Session %s\nRun time %s   First seen %s ago", s->host[0] ? s->host : "-", sid,
           a, b);
  setText(s_dMeta, buf);

  setText(s_dMsg, s->lastMessage[0] ? s->lastMessage : "(no message)");

  int n = snprintf(buf, sizeof(buf), "Recent tools");
  if (s->toolsCount == 0) snprintf(buf + n, sizeof(buf) - n, "\n  none yet");
  for (uint8_t k = 0; k < s->toolsCount && n < (int)sizeof(buf); k++) {
    const core::ToolUse& t = s->tools[(s->toolsHead + core::kToolHistory - 1 - k) % core::kToolHistory];
    core::formatDuration(now - t.atMs, a, sizeof(a));
    n += snprintf(buf + n, sizeof(buf) - n, "\n  %s   %s ago", t.tool, a);
  }
  setText(s_dTools, buf);
}

static void renderSettings() {
  auto& cfg = app::config();
  char buf[400];
  bool up = wifi_manager::state() == wifi_manager::State::Connected;
  String wifi = up ? wifi_manager::ssid() + " (" + wifi_manager::rssi() + " dBm)"
                   : String(wifi_manager::stateName(wifi_manager::state()));
  snprintf(buf, sizeof(buf),
           "Version  %s\nURL  http://%s.local:%u\nIP  %s\nToken  %s\nWi-Fi  %s\nSD  %s   Config  %s\nFree heap  %u KB   "
           "PSRAM  %u KB",
           AGENTDECK_VERSION, cfg.hostname, (unsigned)api::kPort, up ? wifi_manager::ip().c_str() : "-", cfg.token,
           wifi.c_str(), sdcard::statusText(sdcard::status()), s_cfgSource, (unsigned)(ESP.getFreeHeap() / 1024),
           (unsigned)(ESP.getFreePsram() / 1024));
  setText(s_sBody, buf);
}

static bool refreshApproval(uint32_t now) {
  bool changed = app::withAll([](core::SessionStore&, core::ApprovalQueue& q) {
    if (q.version() == s_apprVersion) return false;
    s_apprVersion = q.version();
    const core::Approval* f = q.front();
    s_apprCount = q.pendingCount();
    bool wasId = s_apprActive;
    char prevId[core::kApprovalIdLen];
    memcpy(prevId, s_appr.id, sizeof(prevId));
    s_apprActive = f != nullptr;
    if (f) s_appr = *f;
    // A different approval at the front gets a fresh keypress guard.
    return !wasId || !f || strcmp(prevId, f->id) != 0;
  });
  if (changed && s_apprActive) {
    s_modalShownMs = now;
    lv_obj_scroll_to_y(s_mBody, 0, LV_ANIM_OFF);
    Serial.printf("[approval] showing %s %s: %s\n", s_appr.id, s_appr.tool, s_appr.summary);
  }
  show(s_modal, s_apprActive);
  return changed;
}

static void renderModal(uint32_t now) {
  if (!s_apprActive) return;
  char buf[96];
  if (s_apprCount > 1) snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " %s   1 of %u", s_appr.tool, (unsigned)s_apprCount);
  else snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " %s", s_appr.tool);
  setText(s_mHead, buf);
  snprintf(buf, sizeof(buf), "%u s", (unsigned)((s_appr.remainingMs(now) + 999) / 1000));
  setText(s_mTime, buf);
  if (s_appr.host[0]) snprintf(buf, sizeof(buf), "%s  on %s", s_appr.project[0] ? s_appr.project : "(unknown)", s_appr.host);
  else snprintf(buf, sizeof(buf), "%s", s_appr.project[0] ? s_appr.project : "(unknown)");
  setText(s_mProject, buf);
  setText(s_mSummary, s_appr.summary[0] ? s_appr.summary : "(no summary)");
  setText(s_mDetail, s_appr.detail);
  // FR-6.1: keys are ignored for the first 500 ms; show that by dimming.
  bool armed = now - s_modalShownMs >= core::kKeyGuardMs;
  lv_obj_set_style_opa(s_mFoot, armed ? LV_OPA_COVER : LV_OPA_30, 0);
}

static void render(uint32_t now) {
  fixSelection();
  renderBar(now);
  if (s_view == View::Home) {
    show(s_list, s_n > 0);
    show(s_idle, s_n == 0);
    if (s_n) renderCards(now);
    else renderIdle();
  } else if (s_view == View::Detail) {
    renderDetail(now);
    if (s_view == View::Home) render(now);  // session vanished
  } else {
    renderSettings();
  }
}

// ---- input -----------------------------------------------------------------
static void openDetail() {
  if (s_n == 0) return;
  core::copyStr(s_detailId, sizeof(s_detailId), s_snap[s_sel].id);
  setView(View::Detail);
}

static void goHome() {
  setView(View::Home);
  if (s_n) lv_obj_scroll_to_view(s_cards[s_sel].root, LV_ANIM_OFF);
}

static void moveSelection(int steps) {
  if (s_view == View::Home) {
    if (s_n == 0) return;
    int sel = s_sel + steps;
    if (sel < 0) sel = 0;
    if (sel >= (int)s_n) sel = (int)s_n - 1;
    s_sel = sel;
    core::copyStr(s_selId, sizeof(s_selId), s_snap[s_sel].id);
    renderCards(millis());
    lv_obj_scroll_to_view(s_cards[s_sel].root, LV_ANIM_ON);
  } else {
    lv_obj_t* p = s_view == View::Detail ? s_detail : s_settings;
    lv_obj_scroll_by_bounded(p, 0, -steps * 28, LV_ANIM_ON);
  }
}

static void formatKey(uint32_t now) {
  if (!sdFormattable()) return;
  if (s_formatArmedMs && now - s_formatArmedMs < 5000) {
    s_formatArmedMs = 0;
    toast("Formatting SD card...");
    lv_refr_now(nullptr);
    sdcard::formatFat32();
    config_store::save(app::config());
    bool ok = sdcard::status() == sdcard::Status::Ok;
    audio::tone(ok ? 1320 : 300, 200);
    toast(ok ? "SD card formatted" : "SD format failed");
  } else {
    s_formatArmedMs = now;
    audio::tone(600, 60);
    toast("Press F again to format the SD card");
  }
}

static void homeKey(int k, uint32_t now) {
  char buf[48];
  switch (tolower(k)) {
    case 's':
      setView(View::Settings);
      renderSettings();
      break;
    case 'd': {
      if (s_n == 0) break;
      const char* id = s_snap[s_sel].id;
      bool ok = app::withStore([id](core::SessionStore& st) { return st.dismissIfDone(id); });
      toast(ok ? "Dismissed" : "Only done sessions can be dismissed");
      break;
    }
    case 'c': {
      size_t n = app::withStore([](core::SessionStore& st) { return st.clearDone(); });
      snprintf(buf, sizeof(buf), n ? "Cleared %u done session%s" : "No done sessions", (unsigned)n,
               n == 1 ? "" : "s");
      toast(buf);
      break;
    }
    case 'm':
      if (app::muted()) {
        app::unmute();
        toast("Alerts unmuted");
      } else {
        app::muteFor(kMuteMs);
        toast(LV_SYMBOL_MUTE " Alerts muted for 1 hour");
      }
      break;
    case 'f':
      formatKey(now);
      break;
  }
  s_pending = true;
}

static void power(uint32_t now);

static void wake(uint32_t now) {
  s_lastActivity = now;
  power(now);
}

static void stopFlash() {
  s_flashUntil = 0;
  show(s_flash, false);
}

static void raiseAlert(core::Alert a, uint32_t now) {
  bool sound = alerts::play(a);
  Serial.printf("[alert] %s%s\n", core::alertName(a), sound ? "" : " (silent)");
  s_boost = true;  // FR-5.3: wake at full brightness
  wake(now);
  if (a == core::Alert::Waiting || a == core::Alert::Approval) {  // FR-5.2
    uint32_t col = a == core::Alert::Approval ? theme::kRed : theme::kAmber;
    lv_obj_set_style_border_color(s_flash, lv_color_hex(col), 0);
    s_flashUntil = now + kFlashMs;
    if (!s_flashUntil) s_flashUntil = 1;
  }
}

static void renderFlash(uint32_t now) {
  if (!s_flashUntil) return;
  if ((int32_t)(now - s_flashUntil) >= 0) {
    stopFlash();
    return;
  }
  show(s_flash, ((s_flashUntil - now) / kFlashPeriodMs) % 2 == 0);
}

static void modalInput(int k, const input::Trackball& tb, uint32_t now) {
  int dy = tb.down - tb.up;
  if (dy) lv_obj_scroll_by_bounded(s_mBody, 0, -dy * 14, LV_ANIM_ON);
  int c = tolower(k);
  if (c != 'y' && c != 'n') return;
  if (now - s_modalShownMs < core::kKeyGuardMs) {
    Serial.printf("[approval] %c ignored (guard)\n", c);
    return;
  }
  bool allow = c == 'y';
  char id[core::kApprovalIdLen];
  memcpy(id, s_appr.id, sizeof(id));
  char tool[core::kToolLen];
  memcpy(tool, s_appr.tool, sizeof(tool));
  if (approvals::decide(id, allow)) {
    char buf[64];
    snprintf(buf, sizeof(buf), allow ? LV_SYMBOL_OK " Allowed %s" : LV_SYMBOL_CLOSE " Denied %s", tool);
    toast(buf);
  } else {
    toast("That request already ended");
  }
  s_pending = true;
}

static void handleInput(uint32_t now) {
  int k = input::readKey();
  input::Trackball tb = input::readTrackball();
  bool moved = tb.up || tb.down || tb.left || tb.right;
  if (k <= 0 && !moved && !tb.pressed) return;

  stopFlash();  // any input acknowledges the flash
  // FR-7.3: the input that wakes the screen does nothing else.
  if (s_screen == core::Screen::Off) {
    s_boost = false;
    wake(now);
    s_vAccum = s_hAccum = 0;
    s_modalShownMs = now;  // the modal only became visible now
    return;
  }
  s_lastActivity = now;
  if (s_screen == core::Screen::Dim) power(now);
  if (s_apprActive) {
    modalInput(k, tb, now);
    return;
  }

  if (moved) {
    if (now - s_lastTrackball > kTrackballIdleMs) s_vAccum = s_hAccum = 0;
    s_lastTrackball = now;
    s_vAccum += tb.down - tb.up;
    s_hAccum += tb.right - tb.left;
    int steps = s_vAccum / kTicksPerStep;
    if (steps) {
      s_vAccum -= steps * kTicksPerStep;
      s_hAccum = 0;
      moveSelection(steps);
    } else if (s_hAccum <= -kTicksHoriz) {
      s_hAccum = s_vAccum = 0;
      if (s_view != View::Home) goHome();
    } else if (s_hAccum >= kTicksHoriz) {
      s_hAccum = s_vAccum = 0;
      if (s_view == View::Home) openDetail();
    }
  }

  if (tb.pressed || k == '\r') {
    if (s_view == View::Home) openDetail();
    else goHome();
  } else if (k == 0x08 || k == 0x1B) {
    if (s_view != View::Home) goHome();
  } else if (k > 0 && s_view == View::Home) {
    homeKey(k, now);
  }
  if (s_view == View::Detail) renderDetail(now);
}

// NFR-10: bright, dim to 30% after 30 s idle, off at the screen timeout.
static void power(uint32_t now) {
  auto& cfg = app::config();
  core::Screen want = core::screenFor(now - s_lastActivity, cfg.screenTimeoutS);
  if (want != core::Screen::Bright) s_boost = false;
  uint8_t level = want == core::Screen::Off   ? 0
                  : want == core::Screen::Dim ? core::dimLevel(cfg.brightness)
                  : s_boost                   ? kFullBrightness
                                              : cfg.brightness;
  if (level != board::backlight()) board::setBacklight(level);
  s_screen = want;
}

// ---- public ----------------------------------------------------------------
void toast(const char* text) {
  lv_label_set_text(s_toast, text);
  show(s_toast, true);
  lv_obj_move_foreground(s_toast);
  s_toastUntil = millis() + kToastMs;
}

void previewAlert(core::Alert a) { raiseAlert(a, millis()); }

void begin(TDeckDisplay& tft, const char* configSource) {
  s_cfgSource = configSource;
  port::begin(tft);
  lv_obj_t* scr = lv_screen_active();
  lv_obj_remove_style_all(scr);
  lv_obj_set_style_bg_color(scr, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
  lv_obj_set_style_text_color(scr, lv_color_hex(theme::kText), 0);
  lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

  buildBar(scr);
  buildList(scr);
  buildIdle(scr);
  buildDetail(scr);
  buildSettings(scr);
  buildModal(scr);
  buildFlash();
  buildToast();
  setView(View::Home);
  s_lastActivity = millis();
  render(millis());
  lv_refr_now(nullptr);
}

void loop() {
  uint32_t now = millis();
  handleInput(now);

  static uint32_t lastSec = 0;
  bool sec = now - lastSec >= 1000;
  if (sec) {
    lastSec = now;
    if (app::withStore([now](core::SessionStore& st) { return st.tick(now); })) s_pending = true;
    approvals::tick();
  }
  if (s_pending || sec) {
    s_pending = false;
    refreshSnapshot();
    const Session* ptrs[core::kMaxSessions];
    for (size_t i = 0; i < s_n; i++) ptrs[i] = &s_snap[i];
    core::Alert a = s_tracker.update(ptrs, s_n, now);
    if (a != core::Alert::None) raiseAlert(a, now);
    render(now);
    refreshApproval(now);
  }
  renderModal(now);
  power(now);
  renderFlash(now);
  if (s_toastUntil && (int32_t)(now - s_toastUntil) >= 0) {
    s_toastUntil = 0;
    show(s_toast, false);
  }

  uint32_t wait = port::handle();
  if (wait > 5) wait = 5;
  app::Change c;
  if (app::waitChange(&c, wait)) {
    s_pending = true;
    while (app::waitChange(&c, 0)) {
    }
  }
}

}  // namespace ui
