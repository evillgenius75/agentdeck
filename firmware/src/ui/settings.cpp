#include "settings.h"

#include <WiFi.h>

#include <Arduino.h>
#include <esp_random.h>
#include <time.h>

#include "../api/server.h"
#include "../app/alerts.h"
#include "../app/state.h"
#include "../audio/audio.h"
#include "../net/wifi_manager.h"
#include "../storage/config_store.h"
#include "../storage/logger.h"
#include "../storage/sdcard.h"
#include "textentry.h"
#include "ui.h"
#include "wizard.h"

namespace ui::settings {

enum Item : uint8_t {
  kVolume,
  kQuiet,
  kBrightness,
  kTimeout,
  kTimezone,
  kNetworks,
  kChat,
  kHub,
  kToken,
  kLegacy,
  kInfo,
  kVersion,
  kReboot,
  kFactory,
  kItemCount
};
static const char* const kItemNames[kItemCount] = {
    "Volume",        "Quiet hours", "Brightness",  "Screen timeout", "Time zone", "Wi-Fi networks",
    "Chat server",   "Hub (any network)", "Pairing token", "Legacy /status", "Device info", "Firmware",     "Reboot",    "Factory reset"};

enum class Page : uint8_t { Main, Networks, Info, Confirm };

struct Tz {
  const char* name;
  const char* posix;
};
static const Tz kZones[] = {
    {"UTC", "UTC0"},
    {"US Eastern", "EST5EDT,M3.2.0,M11.1.0"},
    {"US Central", "CST6CDT,M3.2.0,M11.1.0"},
    {"US Mountain", "MST7MDT,M3.2.0,M11.1.0"},
    {"Arizona", "MST7"},
    {"US Pacific", "PST8PDT,M3.2.0,M11.1.0"},
    {"Alaska", "AKST9AKDT,M3.2.0,M11.1.0"},
    {"Hawaii", "HST10"},
    {"UK / Ireland", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Central Europe", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"India", "IST-5:30"},
    {"Japan", "JST-9"},
    {"Australia East", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
};
static constexpr int kZoneCount = sizeof(kZones) / sizeof(kZones[0]);

static const uint16_t kTimeouts[] = {30, 60, 120, 300, 600, 1800, 0};
static constexpr int kTimeoutCount = sizeof(kTimeouts) / sizeof(kTimeouts[0]);

static constexpr uint32_t kSaveDelayMs = 2000;

static lv_obj_t *s_main, *s_mainList, *s_netPage, *s_netList, *s_info, *s_infoBody, *s_confirm, *s_confirmText;
static Row s_rows[kItemCount];
static Row s_netRows[core::kMaxNetworks + 1];
static Page s_page = Page::Main;
static Page s_confirmReturn = Page::Main;
static int s_sel = 0, s_netSel = 0;
static void renderMain();
static void renderNetworks();
static bool s_dirty = false;
static uint32_t s_changedMs = 0;
static const char* s_cfgSource = "";
static std::function<void()> s_onExit;
static std::function<void()> s_confirmAction;

// ---- helpers ----------------------------------------------------------------
static core::Config& cfg() { return app::config(); }

static void changed() {
  s_dirty = true;
  s_changedMs = millis();
}

static void saveNow() {
  if (!s_dirty) return;
  s_dirty = false;
  bool ok = config_store::save(cfg());
  logger::printf("[settings] saved%s", ok ? "" : " (FAILED)");
  if (ok && !config_store::lastSdOk()) toast("Saved (SD card copy failed)");
}

void applyTimezone() {
  setenv("TZ", cfg().timezone, 1);
  tzset();
}

static int zoneIndex() {
  for (int i = 0; i < kZoneCount; i++)
    if (strcmp(kZones[i].posix, cfg().timezone) == 0) return i;
  return -1;
}

static int timeoutIndex() {
  for (int i = 0; i < kTimeoutCount; i++)
    if (kTimeouts[i] == cfg().screenTimeoutS) return i;
  return 3;  // 5 min
}

static void fmtClock(int16_t m, char* out, size_t cap) {
  unsigned v = (unsigned)m % 1440;
  snprintf(out, cap, "%02u:%02u", v / 60, v % 60);
}

static void showPage(Page p) {
  s_page = p;
  show(s_main, p == Page::Main);
  show(s_netPage, p == Page::Networks);
  show(s_info, p == Page::Info);
  show(s_confirm, p == Page::Confirm);
}

static void confirm(const char* text, std::function<void()> action) {
  s_confirmReturn = s_page;
  lv_label_set_text(s_confirmText, text);
  s_confirmAction = std::move(action);
  showPage(Page::Confirm);
}

// ---- build ------------------------------------------------------------------
// A page: fixed frame with a title, a scrolling list and a hint line pinned
// to the bottom. Returns the frame; *list receives the scrolling container.
static lv_obj_t* listPage(lv_obj_t* scr, const char* title, const char* hint, lv_obj_t** list) {
  lv_obj_t* frame = panel(scr);
  lv_obj_set_style_bg_color(frame, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(frame, LV_OPA_COVER, 0);
  lv_obj_remove_flag(frame, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t* t = label(frame, &lv_font_montserrat_16, theme::kText);
  lv_label_set_text(t, title);
  lv_obj_set_pos(t, 8, 4);

  lv_obj_t* l = lv_obj_create(frame);
  lv_obj_remove_style_all(l);
  lv_obj_set_pos(l, 0, 26);
  lv_obj_set_size(l, kW, kH - kBarH - 26 - 18);
  lv_obj_set_flex_flow(l, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_hor(l, 6, 0);
  lv_obj_set_style_pad_ver(l, 3, 0);
  lv_obj_set_style_pad_row(l, 4, 0);
  lv_obj_set_scroll_dir(l, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(l, LV_SCROLLBAR_MODE_ACTIVE);
  *list = l;

  lv_obj_t* h = label(frame, &lv_font_montserrat_12, theme::kMuted);
  lv_obj_set_style_bg_color(h, lv_color_hex(theme::kBar), 0);
  lv_obj_set_style_bg_opa(h, LV_OPA_COVER, 0);
  lv_obj_set_size(h, kW, 18);
  lv_obj_set_style_pad_left(h, 8, 0);
  lv_obj_set_style_pad_top(h, 2, 0);
  lv_obj_align(h, LV_ALIGN_BOTTOM_LEFT, 0, 0);
  lv_label_set_text(h, hint);
  return frame;
}

void build(lv_obj_t* scr, const char* configSource) {
  s_cfgSource = configSource;

  s_main = listPage(scr, LV_SYMBOL_SETTINGS " Settings",
                    "Up/down: choose  Left/right: change  Press: open  Bksp: back", &s_mainList);
  for (int i = 0; i < kItemCount; i++) {
    s_rows[i] = makeRow(s_mainList, 28);
    lv_label_set_text(s_rows[i].left, kItemNames[i]);
    lv_obj_set_width(s_rows[i].right, 170);
    lv_obj_set_style_text_align(s_rows[i].right, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(s_rows[i].right, LV_LABEL_LONG_DOT);
    onTap(s_rows[i].root, [](int idx) {  // tap = select the row + Enter
      s_sel = idx;
      renderMain();
      input('\r', Nav{0, 0, false}, millis());
    }, i);
  }

  s_netPage = listPage(scr, LV_SYMBOL_WIFI " Wi-Fi networks", "Press: forget / add   Backspace: back", &s_netList);
  for (int i = 0; i < (int)(sizeof(s_netRows) / sizeof(s_netRows[0])); i++) {
    Row& r = s_netRows[i];
    r = makeRow(s_netList, 28);
    lv_obj_set_width(r.left, 220);
    lv_label_set_long_mode(r.left, LV_LABEL_LONG_DOT);
    onTap(r.root, [](int idx) {
      s_netSel = idx;
      renderNetworks();
      input('\r', Nav{0, 0, false}, millis());
    }, i);
  }

  s_info = scrollPanel(scr);
  onTap(s_info, [](int) { input('\r', Nav{0, 0, false}, millis()); });  // tap: back
  lv_obj_t* it = wrapLabel(s_info, &lv_font_montserrat_16, theme::kText);
  lv_label_set_text(it, LV_SYMBOL_LIST " Device info");
  s_infoBody = wrapLabel(s_info, &lv_font_montserrat_14, theme::kText);
  lv_obj_t* ih = wrapLabel(s_info, &lv_font_montserrat_12, theme::kMuted);
  lv_label_set_text(ih, "Backspace or left: back");

  s_confirm = panel(scr);
  lv_obj_set_style_bg_color(s_confirm, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_confirm, LV_OPA_COVER, 0);
  s_confirmText = label(s_confirm, &lv_font_montserrat_16, theme::kText);
  lv_obj_set_width(s_confirmText, kW - 30);
  lv_label_set_long_mode(s_confirmText, LV_LABEL_LONG_WRAP);
  lv_obj_align(s_confirmText, LV_ALIGN_TOP_MID, 0, 30);
  lv_obj_t* yes = label(s_confirm, &lv_font_montserrat_20, theme::kGreen);
  lv_label_set_text(yes, "Y  yes");
  lv_obj_align(yes, LV_ALIGN_BOTTOM_MID, -60, -20);
  lv_obj_t* no = label(s_confirm, &lv_font_montserrat_20, theme::kRed);
  lv_label_set_text(no, "N  no");
  lv_obj_align(no, LV_ALIGN_BOTTOM_MID, 60, -20);

  lv_obj_add_flag(s_main, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_netPage, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_info, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
}

// ---- render -----------------------------------------------------------------
static void renderMain() {
  auto& c = cfg();
  char buf[64];
  static const char* const vol[] = {"Off", "Low", "Medium", "High"};
  for (int i = 0; i < kItemCount; i++) {
    selectRow(s_rows[i], i == s_sel);
    const char* v = buf;
    switch (i) {
      case kVolume: v = vol[(int)c.volume]; break;
      case kQuiet:
        if (c.quietStartMin < 0 || c.quietEndMin < 0 || c.quietStartMin == c.quietEndMin) {
          v = "Off";
        } else {
          char a[12], b[12];
          fmtClock(c.quietStartMin, a, sizeof(a));
          fmtClock(c.quietEndMin, b, sizeof(b));
          snprintf(buf, sizeof(buf), "%s - %s", a, b);
        }
        break;
      case kBrightness: snprintf(buf, sizeof(buf), "%u / 16", c.brightness); break;
      case kTimeout:
        if (!c.screenTimeoutS) v = "Never";
        else if (c.screenTimeoutS < 60) snprintf(buf, sizeof(buf), "%u s", c.screenTimeoutS);
        else snprintf(buf, sizeof(buf), "%u min", c.screenTimeoutS / 60);
        break;
      case kTimezone: {
        int z = zoneIndex();
        v = z >= 0 ? kZones[z].name : c.timezone;
        break;
      }
      case kNetworks: snprintf(buf, sizeof(buf), "%u saved", c.wifiCount); break;
      case kChat: {
        // Show just the host of the relay URL.
        const char* u = c.relayUrl;
        if (!u[0]) {
          v = "Off";
          break;
        }
        const char* h = strstr(u, "://");
        h = h ? h + 3 : u;
        snprintf(buf, sizeof(buf), "%.*s", (int)strcspn(h, "/:"), h);
        break;
      }
      case kHub: v = !c.relayUrl[0] ? "Needs chat server" : c.hubEnabled ? "On" : "Off"; break;
      case kToken: v = c.token; break;
      case kLegacy: v = c.legacyStatusEnabled ? "On" : "Off"; break;
      case kInfo: v = LV_SYMBOL_RIGHT; break;
      case kVersion: v = AGENTDECK_VERSION; break;
      default: v = ""; break;
    }
    setText(s_rows[i].right, v);
  }
}

static void renderNetworks() {
  auto& c = cfg();
  String cur = wifi_manager::ssid();
  char buf[64];
  size_t n = c.wifiCount;
  for (size_t i = 0; i <= core::kMaxNetworks; i++) {
    Row& r = s_netRows[i];
    if (i > n) {
      show(r.root, false);
      continue;
    }
    show(r.root, true);
    selectRow(r, (int)i == s_netSel);
    if (i < n) {
      setText(r.left, c.wifi[i].ssid);
      setText(r.right, cur == c.wifi[i].ssid ? LV_SYMBOL_OK " connected" : "");
    } else {
      snprintf(buf, sizeof(buf), LV_SYMBOL_PLUS " Add network...");
      setText(r.left, buf);
      setText(r.right, "");
    }
  }
}

static void renderInfo() {
  auto& c = cfg();
  char buf[420];
  bool up = wifi_manager::state() == wifi_manager::State::Connected;
  String wifi = up ? wifi_manager::ssid() + " (" + wifi_manager::rssi() + " dBm)"
                   : String(wifi_manager::stateName(wifi_manager::state()));
  snprintf(buf, sizeof(buf),
           "Version  %s\nURL  http://%s.local:%u\nIP  %s\nToken  %s\nWi-Fi  %s\nMAC  %s\nSD  %s   Config  %s\nFree heap  %u KB   "
           "PSRAM  %u KB\nUptime  %lu min\n\nHotel Wi-Fi with a sign-in page: W on Home.",
           AGENTDECK_VERSION, c.hostname, (unsigned)api::kPort, up ? wifi_manager::ip().c_str() : "-", c.token,
           wifi.c_str(), WiFi.macAddress().c_str(), sdcard::statusText(sdcard::status()), s_cfgSource, (unsigned)(ESP.getFreeHeap() / 1024),
           (unsigned)(ESP.getFreePsram() / 1024), (unsigned long)(millis() / 60000));
  setText(s_infoBody, buf);
}

void render(uint32_t now) {
  if (!active()) return;
  // s_changedMs comes from millis() during input, so it can be ahead of now.
  if (s_dirty && (int32_t)(now - s_changedMs) >= (int32_t)kSaveDelayMs) saveNow();
  switch (s_page) {
    case Page::Main: renderMain(); break;
    case Page::Networks: renderNetworks(); break;
    case Page::Info: renderInfo(); break;
    case Page::Confirm: break;
  }
}

// ---- actions ----------------------------------------------------------------
static void adjust(int dir) {
  auto& c = cfg();
  switch (s_sel) {
    case kVolume: {
      int v = ((int)c.volume + dir + 4) % 4;
      c.volume = (core::Volume)v;
      uint8_t pct = alerts::volumePercent(c.volume);
      if (pct) audio::tone(880, 120, pct);  // preview
      changed();
      break;
    }
    case kBrightness: {
      int b = c.brightness + dir;
      if (b < 1) b = 1;
      if (b > 16) b = 16;
      c.brightness = (uint8_t)b;  // the UI's power logic applies it next loop
      changed();
      break;
    }
    case kTimeout: {
      int i = (timeoutIndex() + dir + kTimeoutCount) % kTimeoutCount;
      c.screenTimeoutS = kTimeouts[i];
      changed();
      break;
    }
    case kTimezone: {
      int z = zoneIndex();
      z = z < 0 ? 0 : (z + dir + kZoneCount) % kZoneCount;
      snprintf(c.timezone, sizeof(c.timezone), "%s", kZones[z].posix);
      applyTimezone();
      changed();
      break;
    }
    case kLegacy:
      c.legacyStatusEnabled = !c.legacyStatusEnabled;
      changed();
      break;
    case kHub:
      c.hubEnabled = !c.hubEnabled;
      changed();
      break;
    default:
      break;
  }
}

static void editQuietHours() {
  char start[12] = "";
  if (cfg().quietStartMin >= 0) fmtClock(cfg().quietStartMin, start, sizeof(start));
  textentry::open("Quiet hours start", "24-hour time, e.g. 22:00. Leave empty to turn quiet hours off.", start, false,
                  5, [](bool ok, const char* text) {
                    if (!ok) return;
                    if (!text[0]) {
                      cfg().quietStartMin = cfg().quietEndMin = -1;
                      changed();
                      return;
                    }
                    int16_t m = core::parseClock(text);
                    if (m < 0) {
                      ui::toast("Use HH:MM, e.g. 22:00");
                      return;
                    }
                    static int16_t s_start;
                    s_start = m;
                    char end[12] = "07:00";
                    if (cfg().quietEndMin >= 0) fmtClock(cfg().quietEndMin, end, sizeof(end));
                    textentry::open("Quiet hours end", "24-hour time, e.g. 07:00.", end, false, 5,
                                    [](bool ok2, const char* t2) {
                                      if (!ok2) return;
                                      int16_t e = core::parseClock(t2);
                                      if (e < 0 || e == s_start) {
                                        ui::toast("Use HH:MM, different from the start");
                                        return;
                                      }
                                      cfg().quietStartMin = s_start;
                                      cfg().quietEndMin = e;
                                      changed();
                                    });
                  });
}

static uint32_t rand32() { return esp_random(); }

// Chat server: URL, then token (both editable; an empty URL turns chat off).
static void editChatServer() {
  const char* cur = cfg().relayUrl[0] ? cfg().relayUrl : "https://";
  textentry::open("Chat server URL", "e.g. https://server.tailnet.ts.net  (empty: chat off)", cur, false,
                  core::kRelayUrlLen - 1, [](bool ok, const char* url) {
                    if (!ok) return;
                    if (!url[0] || !strcmp(url, "https://")) {
                      cfg().relayUrl[0] = 0;
                      cfg().relayToken[0] = 0;
                      changed();
                      return;
                    }
                    if (!core::validRelayUrl(url)) {
                      ui::toast("URL must start with https:// or http://");
                      return;
                    }
                    static char s_url[core::kRelayUrlLen];
                    snprintf(s_url, sizeof(s_url), "%s", url);
                    textentry::open("Chat server token", "The relay token from the server's config.", cfg().relayToken,
                                    true, core::kRelayTokenLen - 1, [](bool ok2, const char* tok) {
                                      if (!ok2) return;
                                      if (!core::validRelayToken(tok)) {
                                        ui::toast("Token can't contain spaces");
                                        return;
                                      }
                                      snprintf(cfg().relayUrl, sizeof(cfg().relayUrl), "%s", s_url);
                                      snprintf(cfg().relayToken, sizeof(cfg().relayToken), "%s", tok);
                                      changed();
                                    });
                  });
}

static void activate() {
  switch (s_sel) {
    case kVolume:
    case kBrightness:
    case kTimeout:
    case kTimezone:
    case kLegacy:
    case kHub:
      adjust(+1);
      break;
    case kQuiet: editQuietHours(); break;
    case kChat: editChatServer(); break;
    case kNetworks:
      s_netSel = 0;
      showPage(Page::Networks);
      renderNetworks();
      break;
    case kToken:
      confirm("Make a new pairing token?\n\nHooks using the old token stop working until you run install.py again.",
              [] {
                core::generateToken(cfg().token, rand32);
                changed();
                saveNow();
                logger::printf("[settings] new pairing token");
                ui::toast("New token saved");
              });
      break;
    case kInfo:
      showPage(Page::Info);
      renderInfo();
      lv_obj_scroll_to_y(s_info, 0, LV_ANIM_OFF);
      break;
    case kReboot:
      confirm("Restart the device now?", [] {
        saveNow();
        logger::printf("[settings] reboot");
        logger::flush();
        delay(200);
        ESP.restart();
      });
      break;
    case kFactory:
      confirm("Factory reset?\n\nErases Wi-Fi networks, settings and the pairing token, then restarts into setup.", [] {
        logger::printf("[settings] factory reset");
        logger::flush();
        config_store::erase();
        delay(200);
        ESP.restart();
      });
      break;
    default:
      break;
  }
}

static void forgetNetwork(int idx) {
  auto& c = cfg();
  if (idx < 0 || idx >= c.wifiCount) return;
  bool wasCurrent = wifi_manager::ssid() == c.wifi[idx].ssid;
  logger::printf("[settings] forget network \"%s\"", c.wifi[idx].ssid);
  for (int i = idx; i + 1 < c.wifiCount; i++) c.wifi[i] = c.wifi[i + 1];
  c.wifiCount--;
  memset(&c.wifi[c.wifiCount], 0, sizeof(c.wifi[0]));
  changed();
  saveNow();
  if (wasCurrent) wifi_manager::reload();
}

// ---- public -----------------------------------------------------------------
void open(std::function<void()> onExit) {
  s_onExit = std::move(onExit);
  s_sel = 0;
  showPage(Page::Main);
  lv_obj_scroll_to_y(s_mainList, 0, LV_ANIM_OFF);
  renderMain();
}

bool active() { return s_main && (visible(s_main) || visible(s_netPage) || visible(s_info) || visible(s_confirm)); }

static void leave() {
  saveNow();
  showPage(Page::Main);
  show(s_main, false);
  auto cb = std::move(s_onExit);
  s_onExit = nullptr;
  if (cb) cb();
}

void input(int key, const Nav& nav, uint32_t now) {
  (void)now;
  bool back = key == 0x08;
  bool enter = key == '\r' || nav.press;
  switch (s_page) {
    case Page::Main:
      if (nav.steps) {
        s_sel += nav.steps;
        if (s_sel < 0) s_sel = 0;
        if (s_sel >= kItemCount) s_sel = kItemCount - 1;
        renderMain();
        lv_obj_scroll_to_view(s_rows[s_sel].root, LV_ANIM_ON);
      }
      if (nav.horiz) {
        bool adjustable = s_sel == kVolume || s_sel == kBrightness || s_sel == kTimeout || s_sel == kTimezone ||
                          s_sel == kLegacy || s_sel == kHub;
        if (adjustable) adjust(nav.horiz);
        else if (nav.horiz < 0) leave();
        else activate();
      }
      if (enter) activate();
      else if (back) leave();
      break;
    case Page::Networks: {
      int rows = cfg().wifiCount + 1;
      if (nav.steps) {
        s_netSel += nav.steps;
        if (s_netSel < 0) s_netSel = 0;
        if (s_netSel >= rows) s_netSel = rows - 1;
        renderNetworks();
      }
      if (enter) {
        if (s_netSel < cfg().wifiCount) {
          static int s_idx;
          s_idx = s_netSel;
          char text[96];
          snprintf(text, sizeof(text), "Forget \"%s\"?", cfg().wifi[s_netSel].ssid);
          confirm(text, [] {
            forgetNetwork(s_idx);
            s_netSel = 0;
          });
        } else {
          show(s_netPage, false);
          wizard::open([] {
            showPage(Page::Networks);
            renderNetworks();
          });
        }
      } else if (back || nav.horiz < 0) {
        showPage(Page::Main);
      }
      break;
    }
    case Page::Info:
      if (nav.steps) lv_obj_scroll_by_bounded(s_info, 0, -nav.steps * 28, LV_ANIM_ON);
      if (back || nav.horiz < 0 || enter) showPage(Page::Main);
      break;
    case Page::Confirm: {
      int c = tolower(key);
      if (c == 'y') {
        showPage(s_confirmReturn);
        auto act = std::move(s_confirmAction);
        s_confirmAction = nullptr;
        if (act) act();
      } else if (c == 'n' || back) {
        s_confirmAction = nullptr;
        showPage(s_confirmReturn);
      }
      break;
    }
  }
}

}  // namespace ui::settings
