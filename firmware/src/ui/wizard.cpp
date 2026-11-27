#include "wizard.h"

#include <Arduino.h>

#include "../api/server.h"
#include "../app/state.h"
#include "../core/config.h"
#include "../net/wifi_manager.h"
#include "../storage/config_store.h"
#include "../storage/logger.h"
#include "textentry.h"

namespace ui::wizard {

enum class Step : uint8_t { Scanning, List, Connecting, Failed, Done };

static constexpr size_t kMaxShown = 12;
static constexpr uint32_t kConnectTimeoutMs = 25000;

static lv_obj_t *s_root, *s_title, *s_status, *s_spinner, *s_list, *s_body, *s_hint;
static Row s_rows[kMaxShown + 2];  // networks + "Other network..." + "Scan again"
static wifi_manager::ScanResult s_found[kMaxShown];
static size_t s_foundCount = 0;
static int s_sel = 0;
static Step s_step = Step::Scanning;
static void renderList();
static char s_ssid[core::kSsidLen];
static uint32_t s_connectStart = 0;
static std::function<void()> s_onExit;

static size_t rowCount() { return s_foundCount + 2; }

void build(lv_obj_t* scr) {
  s_root = panel(scr);
  // Tap on the result screen = Enter (Done: finish, Failed: retype password).
  onTap(s_root, [](int) {
    if (s_step == Step::Done || s_step == Step::Failed) input('\r', Nav{0, 0, false}, millis());
  });
  lv_obj_set_style_bg_color(s_root, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

  s_title = label(s_root, &lv_font_montserrat_20, theme::kText);
  lv_obj_set_pos(s_title, 12, 8);
  s_status = label(s_root, &lv_font_montserrat_14, theme::kMuted);
  lv_obj_set_pos(s_status, 12, 36);
  lv_obj_set_width(s_status, kW - 24);
  lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);

  s_spinner = lv_spinner_create(s_root);
  lv_obj_set_size(s_spinner, 40, 40);
  lv_obj_align(s_spinner, LV_ALIGN_CENTER, 0, 10);
  lv_obj_set_style_arc_color(s_spinner, lv_color_hex(theme::kBlue), LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(s_spinner, lv_color_hex(0x30363D), LV_PART_MAIN);

  s_list = lv_obj_create(s_root);
  lv_obj_remove_style_all(s_list);
  lv_obj_set_pos(s_list, 0, 58);
  lv_obj_set_size(s_list, kW, kH - kBarH - 58 - 22);
  lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_hor(s_list, 8, 0);
  lv_obj_set_style_pad_ver(s_list, 3, 0);
  lv_obj_set_style_pad_row(s_list, 4, 0);
  lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
  for (int i = 0; i < (int)(sizeof(s_rows) / sizeof(s_rows[0])); i++) {
    Row& r = s_rows[i];
    r = makeRow(s_list, 28);
    lv_obj_set_width(r.left, 200);
    lv_label_set_long_mode(r.left, LV_LABEL_LONG_DOT);
    onTap(r.root, [](int idx) {  // tap = select the row + Enter
      if (s_step != Step::List) return;
      s_sel = idx;
      renderList();
      input('\r', Nav{0, 0, false}, millis());
    }, i);
  }

  s_body = label(s_root, &lv_font_montserrat_14, theme::kText);
  lv_obj_set_pos(s_body, 12, 64);
  lv_obj_set_width(s_body, kW - 24);
  lv_label_set_long_mode(s_body, LV_LABEL_LONG_WRAP);

  s_hint = label(s_root, &lv_font_montserrat_12, theme::kMuted);
  lv_obj_align(s_hint, LV_ALIGN_BOTTOM_LEFT, 12, -5);
  lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

static void setStep(Step st) {
  s_step = st;
  show(s_spinner, st == Step::Scanning || st == Step::Connecting);
  show(s_list, st == Step::List);
  show(s_body, st == Step::Failed || st == Step::Done);
  switch (st) {
    case Step::Scanning:
      lv_label_set_text(s_title, LV_SYMBOL_WIFI " Wi-Fi setup");
      lv_label_set_text(s_status, "Looking for networks...");
      lv_label_set_text(s_hint, "Backspace: cancel");
      break;
    case Step::List:
      lv_label_set_text(s_title, LV_SYMBOL_WIFI " Choose a network");
      lv_label_set_text(s_status, "");
      lv_label_set_text(s_hint, "Up/down: choose   Press/Enter: select   Backspace: cancel");
      break;
    case Step::Connecting:
      lv_label_set_text(s_title, LV_SYMBOL_WIFI " Connecting");
      lv_label_set_text(s_hint, "");
      break;
    case Step::Failed:
      lv_label_set_text(s_title, LV_SYMBOL_WARNING " Couldn't connect");
      lv_label_set_text(s_status, "");
      lv_label_set_text(s_hint, "Enter: try password again   Backspace: back to list");
      break;
    case Step::Done:
      lv_label_set_text(s_title, LV_SYMBOL_OK " Connected");
      lv_label_set_text(s_status, "");
      lv_label_set_text(s_hint, "Enter: finish");
      break;
  }
}

static void startScan() {
  wifi_manager::startScan();
  s_foundCount = 0;
  s_sel = 0;
  setStep(Step::Scanning);
}

static void exitWizard() {
  if (s_step != Step::Connecting && s_step != Step::Done) wifi_manager::resume();
  show(s_root, false);
  auto cb = std::move(s_onExit);
  s_onExit = nullptr;
  if (cb) cb();
}

void open(std::function<void()> onExit) {
  s_onExit = std::move(onExit);
  show(s_root, true);
  startScan();
}

bool active() { return s_root && visible(s_root); }

// Save the network (making room by dropping the least recently used one if
// the list is full) and try it right away.
static void saveAndConnect(const char* ssid, const char* psk) {
  auto& cfg = app::config();
  bool exists = false;
  for (uint8_t i = 0; i < cfg.wifiCount; i++)
    if (strcmp(cfg.wifi[i].ssid, ssid) == 0) exists = true;
  if (!exists && cfg.wifiCount >= core::kMaxNetworks) {
    uint8_t victim = 0;
    for (uint8_t i = 1; i < cfg.wifiCount; i++)
      if (cfg.wifi[i].lastSuccess < cfg.wifi[victim].lastSuccess) victim = i;
    logger::printf("[wizard] network list full; forgetting \"%s\"", cfg.wifi[victim].ssid);
    for (uint8_t i = victim; i + 1 < cfg.wifiCount; i++) cfg.wifi[i] = cfg.wifi[i + 1];
    cfg.wifiCount--;
    memset(&cfg.wifi[cfg.wifiCount], 0, sizeof(cfg.wifi[0]));
  }
  if (!core::upsertNetwork(cfg, ssid, psk)) {
    setStep(Step::Failed);
    lv_label_set_text(s_body, "That network name or password isn't valid (max 32 / 63 characters).");
    return;
  }
  config_store::save(cfg);
  snprintf(s_ssid, sizeof(s_ssid), "%s", ssid);
  logger::printf("[wizard] connecting to \"%s\"", ssid);
  wifi_manager::connectNow(ssid);
  s_connectStart = millis();
  setStep(Step::Connecting);
}

static const char* savedPsk(const char* ssid) {
  auto& cfg = app::config();
  for (uint8_t i = 0; i < cfg.wifiCount; i++)
    if (strcmp(cfg.wifi[i].ssid, ssid) == 0) return cfg.wifi[i].psk;
  return nullptr;
}

static void askPassword(const char* ssid) {
  snprintf(s_ssid, sizeof(s_ssid), "%s", ssid);
  char title[64];
  snprintf(title, sizeof(title), "Password for %s", ssid);
  textentry::open(title, "Type the Wi-Fi password. Leave it empty for an open network.", savedPsk(ssid), true,
                  core::kPskLen - 1, [](bool ok, const char* text) {
                    if (ok) saveAndConnect(s_ssid, text);
                  });
}

static void askSsid() {
  textentry::open("Network name", "Type the name (SSID) of a hidden network.", "", false, core::kSsidLen - 1,
                  [](bool ok, const char* text) {
                    if (ok && text[0]) askPassword(text);
                  });
}

static void chooseRow() {
  if (s_sel < (int)s_foundCount) {
    const auto& n = s_found[s_sel];
    if (n.open) saveAndConnect(n.ssid, "");
    else askPassword(n.ssid);
  } else if (s_sel == (int)s_foundCount) {
    askSsid();
  } else {
    startScan();
  }
}

static void renderList() {
  char buf[64];
  for (size_t i = 0; i < kMaxShown + 2; i++) {
    Row& r = s_rows[i];
    if (i >= rowCount()) {
      show(r.root, false);
      continue;
    }
    show(r.root, true);
    selectRow(r, (int)i == s_sel);
    if (i < s_foundCount) {
      const auto& n = s_found[i];
      bool saved = savedPsk(n.ssid) != nullptr;
      snprintf(buf, sizeof(buf), "%s%.32s", n.open ? "" : LV_SYMBOL_EYE_CLOSE " ", n.ssid);
      setText(r.left, buf);
      snprintf(buf, sizeof(buf), "%s%d dBm", saved ? "saved  " : "", n.rssi);
      setText(r.right, buf);
    } else if (i == s_foundCount) {
      setText(r.left, LV_SYMBOL_EDIT " Other network...");
      setText(r.right, "");
    } else {
      setText(r.left, LV_SYMBOL_REFRESH " Scan again");
      setText(r.right, "");
    }
  }
}

void input(int key, const Nav& nav, uint32_t now) {
  (void)now;
  bool back = key == 0x08;
  bool enter = key == '\r' || nav.press;
  switch (s_step) {
    case Step::Scanning:
      if (back) exitWizard();
      break;
    case Step::List:
      if (nav.steps) {
        s_sel += nav.steps;
        if (s_sel < 0) s_sel = 0;
        if (s_sel >= (int)rowCount()) s_sel = (int)rowCount() - 1;
        renderList();
        lv_obj_scroll_to_view(s_rows[s_sel].root, LV_ANIM_ON);
      }
      if (enter) chooseRow();
      else if (back || nav.horiz < 0) exitWizard();
      break;
    case Step::Connecting:
      break;  // wait for the result
    case Step::Failed:
      if (key == '\r') askPassword(s_ssid);
      else if (back || nav.horiz < 0) startScan();
      break;
    case Step::Done:
      if (enter || back) exitWizard();
      break;
  }
}

void render(uint32_t now) {
  if (!active()) return;
  char buf[200];
  switch (s_step) {
    case Step::Scanning:
      if (!wifi_manager::scanning()) {
        s_foundCount = wifi_manager::scanResults(s_found, kMaxShown);
        s_sel = 0;
        setStep(Step::List);
        if (!s_foundCount) lv_label_set_text(s_status, "No networks found.");
        renderList();
      }
      break;
    case Step::List:
      break;
    case Step::Connecting: {
      // s_connectStart is set while handling input, after the loop read `now`,
      // so it can be a few ms ahead: clamp instead of letting it wrap around.
      uint32_t elapsed = (int32_t)(now - s_connectStart) > 0 ? now - s_connectStart : 0;
      snprintf(buf, sizeof(buf), "Joining \"%s\"...  %lus", s_ssid, (unsigned long)(elapsed / 1000));
      setText(s_status, buf);
      auto st = wifi_manager::state();
      if (st == wifi_manager::State::Connected && wifi_manager::ssid() == s_ssid) {
        auto& cfg = app::config();
        snprintf(buf, sizeof(buf), "Wi-Fi: %s\nIP: %s\n\nURL:  http://%s.local:%u\n\nPairing token:\n%s", s_ssid,
                 wifi_manager::ip().c_str(), cfg.hostname, (unsigned)api::kPort, cfg.token);
        lv_label_set_text(s_body, buf);
        setStep(Step::Done);
        logger::printf("[wizard] connected to \"%s\"", s_ssid);
      } else if (elapsed > 1500 && st != wifi_manager::State::Connecting) {
        const char* why = wifi_manager::lastFailure();
        snprintf(buf, sizeof(buf), "\"%s\": %s.\n\nThe network is saved; the device keeps retrying in the background.",
                 s_ssid, why[0] ? why : "failed");
        lv_label_set_text(s_body, buf);
        setStep(Step::Failed);
      } else if (elapsed > kConnectTimeoutMs) {
        snprintf(buf, sizeof(buf), "\"%s\": timed out.", s_ssid);
        lv_label_set_text(s_body, buf);
        setStep(Step::Failed);
      }
      break;
    }
    case Step::Failed:
    case Step::Done:
      break;
  }
}

}  // namespace ui::wizard
