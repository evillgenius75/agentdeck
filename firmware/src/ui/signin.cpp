#include "signin.h"

#include <Arduino.h>
#include <WiFi.h>

#include "../audio/audio.h"
#include "../core/portal.h"
#include "../net/portal.h"
#include "ui.h"

namespace ui::signin {

static constexpr uint32_t kSessionMaxMs = 10 * 60 * 1000;
static constexpr uint32_t kCloseAfterSignInMs = 5000;  // let the phone finish the page

static lv_obj_t *s_root, *s_title, *s_body, *s_qr, *s_info, *s_hint;
static std::function<void()> s_onExit;
static uint32_t s_signedInAt = 0;
static bool s_shownQr = false;

void build(lv_obj_t* scr) {
  s_root = panel(scr);
  lv_obj_set_style_bg_color(s_root, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

  s_title = label(s_root, &lv_font_montserrat_16, theme::kText);
  lv_obj_set_pos(s_title, 10, 6);

  s_body = label(s_root, &lv_font_montserrat_14, theme::kText);
  lv_obj_set_pos(s_body, 10, 32);
  lv_obj_set_width(s_body, kW - 20);
  lv_label_set_long_mode(s_body, LV_LABEL_LONG_WRAP);

  s_qr = lv_qrcode_create(s_root);
  lv_qrcode_set_size(s_qr, 128);
  lv_qrcode_set_dark_color(s_qr, lv_color_hex(0x000000));
  lv_qrcode_set_light_color(s_qr, lv_color_hex(0xFFFFFF));
  lv_obj_set_style_border_color(s_qr, lv_color_hex(0xFFFFFF), 0);
  lv_obj_set_style_border_width(s_qr, 4, 0);
  lv_obj_set_pos(s_qr, 10, 32);

  s_info = label(s_root, &lv_font_montserrat_14, theme::kText);
  lv_obj_set_pos(s_info, 150, 32);
  lv_obj_set_width(s_info, kW - 160);
  lv_label_set_long_mode(s_info, LV_LABEL_LONG_WRAP);

  s_hint = label(s_root, &lv_font_montserrat_12, theme::kMuted);
  lv_obj_align(s_hint, LV_ALIGN_BOTTOM_LEFT, 10, -4);
  lv_obj_set_width(s_hint, kW - 20);
  lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

bool active() { return s_root && visible(s_root); }

static void showIntro() {
  core::NetStatus st = portal::status();
  setText(s_title, LV_SYMBOL_WIFI " Wi-Fi sign-in");
  String ssid = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String("(not connected)");
  char buf[420];
  const char* what = st == core::NetStatus::Portal       ? "needs a sign-in page"
                     : st == core::NetStatus::Online     ? "seems to be online already"
                     : st == core::NetStatus::NoInternet ? "has no internet right now"
                                                         : "hasn't been checked yet";
  snprintf(buf, sizeof(buf),
           "\"%s\" %s.\n\nPress Enter and the T-Deck starts a small Wi-Fi network of its own. Join it from your "
           "phone (scan the QR code); the hotel's sign-in page opens there. Sign in, and the T-Deck is let "
           "online too.\n\nMAC address: %s",
           ssid.c_str(), what, WiFi.macAddress().c_str());
  setText(s_body, buf);
  show(s_body, true);
  show(s_qr, false);
  show(s_info, false);
  setText(s_hint, "Enter: start   C: check again   Backspace: back");
}

static void showSession() {
  char qr[96];
  size_t n = core::wifiQr(portal::apSsid(), portal::apPassword(), qr, sizeof(qr));
  if (n) lv_qrcode_update(s_qr, qr, n);
  lv_label_set_text(s_title, LV_SYMBOL_WIFI " Sign in from your phone");
  show(s_body, false);
  show(s_qr, true);
  show(s_info, true);
  s_shownQr = true;
  lv_label_set_text(s_hint, "Backspace: stop the T-Deck's network");
}

void open(std::function<void()> onExit) {
  s_onExit = std::move(onExit);
  s_signedInAt = 0;
  if (portal::sessionActive()) showSession();
  else showIntro();
  show(s_root, true);
}

static void leave() {
  portal::stopSession();
  s_shownQr = false;
  show(s_root, false);
  auto cb = std::move(s_onExit);
  s_onExit = nullptr;
  if (cb) cb();
}

static void start() {
  portal::startSession();
  setText(s_hint, "Starting the T-Deck's network...");
}

void input(int key, const Nav& nav, uint32_t now) {
  (void)now;
  if (key == 0x08 || nav.horiz < 0) {
    leave();
    return;
  }
  if (portal::sessionActive() || portal::starting()) return;
  if (key == '\r' || key == '\n' || nav.press) start();
  else if (key == 'c' || key == 'C') {
    portal::checkNow();
    toast("Checking the connection...");
  }
}

void render(uint32_t now) {
  if (!active()) return;
  char err[120];
  if (portal::takeStartError(err, sizeof(err))) toast(err);
  if (portal::starting()) return;
  if (portal::sessionActive() && !s_shownQr) {
    audio::tone(1200, 60, 40);
    showSession();
  }
  if (!portal::sessionActive()) {
    if (s_shownQr) leave();  // stopped elsewhere
    else showIntro();        // keep the status line fresh
    return;
  }
  uint32_t age = portal::sessionAgeMs();
  if (portal::signedIn()) {
    if (!s_signedInAt) {
      s_signedInAt = now ? now : 1;
      audio::tone(1320, 120, 60);
      lv_label_set_text(s_title, LV_SYMBOL_OK " Signed in");
    }
    if (now - s_signedInAt >= kCloseAfterSignInMs) {
      leave();
      toast(LV_SYMBOL_OK " Online: the T-Deck is signed in to this Wi-Fi");
    }
    return;
  }
  if (age >= kSessionMaxMs) {
    leave();
    toast("Sign-in timed out; the T-Deck's network is off");
    return;
  }
  uint32_t left = (kSessionMaxMs - age) / 1000;
  char buf[260];
  snprintf(buf, sizeof(buf),
           "1. On your phone, scan this code (or join Wi-Fi \"%s\", password %s).\n2. Sign in on the page "
           "that opens.\n\n%s   %lu:%02lu",
           portal::apSsid(), portal::apPassword(),
           portal::stations() ? LV_SYMBOL_OK " phone joined" : "Waiting for your phone...", (unsigned long)(left / 60),
           (unsigned long)(left % 60));
  setText(s_info, buf);
}

}  // namespace ui::signin
