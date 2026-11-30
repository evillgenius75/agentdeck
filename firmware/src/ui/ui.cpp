#include "ui.h"

#include <Arduino.h>
#include <ctype.h>
#include <lvgl.h>
#include <string.h>
#include <time.h>

#include "../api/server.h"
#include "../app/alerts.h"
#include "../app/approvals.h"
#include "../app/ota.h"
#include "../app/state.h"
#include "../core/alerts.h"
#include "../audio/audio.h"
#include "../board/board.h"
#include "../board/watchdog.h"
#include "../core/format.h"
#include "../core/keyguard.h"
#include "../input/input.h"
#include "../input/touch.h"
#include "../net/hub_client.h"
#include "../net/portal.h"
#include "../net/wifi_manager.h"
#include "../storage/config_store.h"
#include "../storage/chatlog.h"
#include "../storage/logger.h"
#include "../storage/sdcard.h"
#include "chat.h"
#include "port.h"
#include "reason.h"
#include "signin.h"
#include "usage.h"
#include "settings.h"
#include "reader.h"
#include "textentry.h"
#include "wizard.h"
#include "theme.h"
#include "widgets.h"

namespace ui {

static void openUsage();  // v1.4, defined below

using core::Session;
using core::State;

enum class View : uint8_t { Home, Detail, Overlay };  // Overlay: settings or wizard

static constexpr int kCardH = 48;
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
static core::HoldToApprove s_hold;   // touch: Allow needs a 1 s hold (never a tap)
static bool s_touchSwallow = false;  // FR-7.3: the touch that woke the screen does nothing else

// ---- widgets ---------------------------------------------------------------
struct Card {
  lv_obj_t *root, *icon, *spinner, *project, *right, *detail;
};
static Card s_cards[core::kMaxSessions];
static lv_obj_t *s_barTime, *s_barAttn, *s_barMute, *s_barWifi, *s_barBatt, *s_barHub, *s_barRing;
static lv_obj_t *s_list, *s_idle, *s_detail;
static lv_obj_t *s_idleClock, *s_idleDate, *s_idleNet, *s_idleHint;
static lv_obj_t *s_dTitle, *s_dState, *s_dMeta, *s_dMsg, *s_dTools;
static lv_obj_t* s_toast;
static lv_obj_t* s_flash;
static lv_obj_t *s_mAllow, *s_mAllowFill, *s_mDeny;
// M6 firmware-update prompt (below the approval modal: approvals win).
static lv_obj_t *s_oModal, *s_oBody, *s_oFoot, *s_oFill;
static core::HoldToApprove s_oHold;
static bool s_oShown = false;
static uint32_t s_oShownMs = 0;
// v1.4.4 (audit S-1): Y/N arm only after a pause in typing, and start locked
// (a trackball click unlocks) if the user was typing when the prompt appeared.
static core::KeyGuard s_kg;   // approval modal
static core::KeyGuard s_okg;  // firmware prompt
static lv_obj_t *s_mNote, *s_mYes;
static bool s_mSeenAll = false;  // v1.5.0 (N-4): the body has been scrolled to its end
static void otaDecide(bool install, core::DecidedVia via);
static void otaKey(bool install);
static bool s_oNeedsHold = false;  // v1.4.4: downgrade or other project: Install needs the 1 s hold
static lv_obj_t *s_modal, *s_mHead, *s_mTime, *s_mProject, *s_mBody, *s_mSummary, *s_mDetail, *s_mFoot;

// ---- helpers ---------------------------------------------------------------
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
  lv_obj_align(s_barMute, LV_ALIGN_RIGHT_MID, -120, 0);
  s_barHub = label(bar, &lv_font_montserrat_14, theme::kMuted);  // v1.1: relay hub stream
  lv_obj_align(s_barHub, LV_ALIGN_RIGHT_MID, -98, 0);
  // v1.4: plan usage ring (current session), tap for the breakdown.
  s_barRing = lv_arc_create(bar);
  lv_obj_set_size(s_barRing, 14, 14);
  lv_obj_align(s_barRing, LV_ALIGN_RIGHT_MID, -146, 0);
  lv_arc_set_rotation(s_barRing, 270);
  lv_arc_set_bg_angles(s_barRing, 0, 360);
  lv_arc_set_range(s_barRing, 0, 100);
  lv_arc_set_value(s_barRing, 0);
  lv_obj_remove_style(s_barRing, nullptr, LV_PART_KNOB);
  lv_obj_set_style_arc_width(s_barRing, 3, LV_PART_MAIN);
  lv_obj_set_style_arc_width(s_barRing, 3, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(s_barRing, lv_color_hex(theme::kMuted), LV_PART_MAIN);
  lv_obj_set_style_pad_all(s_barRing, 0, 0);
  lv_obj_set_ext_click_area(s_barRing, 12);
  lv_obj_remove_flag(s_barRing, LV_OBJ_FLAG_SCROLLABLE);
  onTap(s_barRing, [](int) { openUsage(); });
}

static void openDetail();
static void goHome();
static void decideFront(bool allow, core::DecidedVia via, uint32_t now);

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
  onTap(c.root, [](int i) {  // tap a card: select it and open its detail
    if (i >= (int)s_n) return;
    s_sel = i;
    core::copyStr(s_selId, sizeof(s_selId), s_snap[i].id);
    openDetail();
  }, (int)(&c - s_cards));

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

static void buildDetail(lv_obj_t* scr) {
  s_detail = scrollPanel(scr);
  onTap(s_detail, [](int) { goHome(); });
  s_dTitle = wrapLabel(s_detail, &lv_font_montserrat_20, theme::kText);
  s_dState = wrapLabel(s_detail, &lv_font_montserrat_14, theme::kText);
  s_dMeta = wrapLabel(s_detail, &lv_font_montserrat_12, theme::kMuted);
  s_dMsg = wrapLabel(s_detail, &lv_font_montserrat_14, theme::kText);
  s_dTools = wrapLabel(s_detail, &lv_font_montserrat_12, theme::kMuted);
}

// Install firmware? Y / 1 s hold installs; N / tap Cancel / 2 min discards.
static void buildOtaModal(lv_obj_t* scr) {
  s_oModal = panel(scr);
  lv_obj_set_style_bg_color(s_oModal, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_oModal, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_oModal, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t* head = lv_obj_create(s_oModal);
  lv_obj_remove_style_all(head);
  lv_obj_set_size(head, kW, 26);
  lv_obj_set_style_bg_color(head, lv_color_hex(theme::kBlue), 0);
  lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
  lv_obj_t* ht = label(head, &lv_font_montserrat_16, 0xFFFFFF);
  lv_label_set_text(ht, LV_SYMBOL_DOWNLOAD " Firmware update");
  lv_obj_align(ht, LV_ALIGN_LEFT_MID, 8, 0);
  s_oBody = wrapLabel(s_oModal, &lv_font_montserrat_16, theme::kText);
  lv_obj_set_pos(s_oBody, 10, 40);
  lv_obj_set_width(s_oBody, kW - 20);

  s_oFoot = lv_obj_create(s_oModal);
  lv_obj_remove_style_all(s_oFoot);
  lv_obj_set_size(s_oFoot, kW, 34);
  lv_obj_align(s_oFoot, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(s_oFoot, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_bg_opa(s_oFoot, LV_OPA_COVER, 0);
  lv_obj_t* inst = lv_obj_create(s_oFoot);
  lv_obj_remove_style_all(inst);
  lv_obj_set_size(inst, kW / 2 - 6, 30);
  lv_obj_align(inst, LV_ALIGN_LEFT_MID, 4, 0);
  lv_obj_set_style_radius(inst, 6, 0);
  lv_obj_set_style_border_color(inst, lv_color_hex(theme::kGreen), 0);
  lv_obj_set_style_border_width(inst, 1, 0);
  lv_obj_set_style_clip_corner(inst, true, 0);
  lv_obj_remove_flag(inst, LV_OBJ_FLAG_SCROLLABLE);
  s_oFill = lv_obj_create(inst);
  lv_obj_remove_style_all(s_oFill);
  lv_obj_set_size(s_oFill, 0, lv_pct(100));
  lv_obj_set_style_bg_color(s_oFill, lv_color_hex(theme::kGreen), 0);
  lv_obj_set_style_bg_opa(s_oFill, LV_OPA_50, 0);
  lv_obj_remove_flag(s_oFill, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_t* il = label(inst, &lv_font_montserrat_14, theme::kGreen);
  lv_label_set_text(il, "Y  /  hold: install");
  lv_obj_center(il);
  lv_obj_add_event_cb(inst, [](lv_event_t*) { s_oHold.press(millis()); }, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(inst, [](lv_event_t*) { s_oHold.release(); }, LV_EVENT_RELEASED, nullptr);
  lv_obj_add_event_cb(inst, [](lv_event_t*) { s_oHold.release(); }, LV_EVENT_PRESS_LOST, nullptr);
  lv_obj_t* cancel = lv_obj_create(s_oFoot);
  lv_obj_remove_style_all(cancel);
  lv_obj_set_size(cancel, kW / 2 - 6, 30);
  lv_obj_align(cancel, LV_ALIGN_RIGHT_MID, -4, 0);
  lv_obj_set_style_radius(cancel, 6, 0);
  lv_obj_set_style_border_color(cancel, lv_color_hex(theme::kRed), 0);
  lv_obj_set_style_border_width(cancel, 1, 0);
  lv_obj_remove_flag(cancel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t* cl = label(cancel, &lv_font_montserrat_14, theme::kRed);
  lv_label_set_text(cl, "N  /  tap: cancel");
  lv_obj_center(cl);
  onTap(cancel, [](int) {
    if ((int32_t)(millis() - s_oShownMs) >= (int32_t)core::kKeyGuardMs) otaDecide(false, core::DecidedVia::Touch);
  });
  lv_obj_add_flag(s_oModal, LV_OBJ_FLAG_HIDDEN);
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
  s_mNote = wrapLabel(s_mBody, &lv_font_montserrat_14, theme::kAmber);  // v1.4.4: locked / not shown in full
  lv_obj_add_flag(s_mNote, LV_OBJ_FLAG_HIDDEN);
  s_mSummary = wrapLabel(s_mBody, &lv_font_montserrat_16, theme::kText);
  s_mDetail = wrapLabel(s_mBody, &lv_font_montserrat_12, theme::kMuted);

  lv_obj_t* foot = lv_obj_create(s_modal);
  lv_obj_remove_style_all(foot);
  lv_obj_set_size(foot, kW, 34);
  lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(foot, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_bg_opa(foot, LV_OPA_COVER, 0);
  // Allow: Y key, or hold this button for 1 s (a green fill shows progress).
  s_mAllow = lv_obj_create(foot);
  lv_obj_remove_style_all(s_mAllow);
  lv_obj_set_size(s_mAllow, kW / 2 - 6, 30);
  lv_obj_align(s_mAllow, LV_ALIGN_LEFT_MID, 4, 0);
  lv_obj_set_style_radius(s_mAllow, 6, 0);
  lv_obj_set_style_border_color(s_mAllow, lv_color_hex(theme::kGreen), 0);
  lv_obj_set_style_border_width(s_mAllow, 1, 0);
  lv_obj_set_style_clip_corner(s_mAllow, true, 0);
  lv_obj_remove_flag(s_mAllow, LV_OBJ_FLAG_SCROLLABLE);
  s_mAllowFill = lv_obj_create(s_mAllow);
  lv_obj_remove_style_all(s_mAllowFill);
  lv_obj_set_size(s_mAllowFill, 0, lv_pct(100));
  lv_obj_set_style_bg_color(s_mAllowFill, lv_color_hex(theme::kGreen), 0);
  lv_obj_set_style_bg_opa(s_mAllowFill, LV_OPA_50, 0);
  lv_obj_remove_flag(s_mAllowFill, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_t* yes = label(s_mAllow, &lv_font_montserrat_14, theme::kGreen);
  lv_label_set_text(yes, "Y  /  hold: allow");
  lv_obj_center(yes);
  s_mYes = yes;
  lv_obj_add_event_cb(s_mAllow, [](lv_event_t*) {
    // S-4: not shown in full, can't be allowed here; N-4: nor before it was all on screen.
    if (!s_appr.hiddenBytes && s_mSeenAll) s_hold.press(millis());
  }, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(s_mAllow, [](lv_event_t*) { s_hold.release(); }, LV_EVENT_RELEASED, nullptr);
  lv_obj_add_event_cb(s_mAllow, [](lv_event_t*) { s_hold.release(); }, LV_EVENT_PRESS_LOST, nullptr);

  // Deny: N key, or tap (failing safe, so a tap is enough).
  s_mDeny = lv_obj_create(foot);
  lv_obj_remove_style_all(s_mDeny);
  lv_obj_set_size(s_mDeny, kW / 2 - 6, 30);
  lv_obj_align(s_mDeny, LV_ALIGN_RIGHT_MID, -4, 0);
  lv_obj_set_style_radius(s_mDeny, 6, 0);
  lv_obj_set_style_border_color(s_mDeny, lv_color_hex(theme::kRed), 0);
  lv_obj_set_style_border_width(s_mDeny, 1, 0);
  lv_obj_remove_flag(s_mDeny, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t* no = label(s_mDeny, &lv_font_montserrat_14, theme::kRed);
  lv_label_set_text(no, "N  /  tap: deny");
  lv_obj_center(no);
  onTap(s_mDeny, [](int) {
    uint32_t now = millis();
    if ((int32_t)(now - s_modalShownMs) < (int32_t)core::kKeyGuardMs) return;  // FR-6.1 guard
    decideFront(false, core::DecidedVia::Touch, now);
  });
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
  {  // v1.4 usage ring: current session, coloured by level; grey when unknown
    core::Usage u;
    uint32_t at = 0;
    static core::Usage last{};
    if (hub::usage(u, at)) {
      const core::UsageWindow* w = core::findWindow(u, "five_hour");
      if (!w && u.n) w = &u.w[0];
      uint8_t pct = w ? w->pct : 0;
      lv_arc_set_value(s_barRing, pct);
      uint8_t lvl = core::usageLevel(pct);
      lv_obj_set_style_arc_color(s_barRing, lv_color_hex(lvl == 2 ? theme::kRed : lvl == 1 ? theme::kAmber : theme::kGreen),
                                 LV_PART_INDICATOR);
      if (const core::UsageWindow* hi = core::crossedHigh(last, u)) {
        char lb[40], when[24], msg[112];
        usage::resetText(hi->resetsAt, when, sizeof(when));
        snprintf(msg, sizeof(msg), LV_SYMBOL_WARNING " %s: %u%% used%s%s", core::windowLabel(hi->name, lb, sizeof(lb)),
                 (unsigned)hi->pct, when[0] ? ", resets " : "", when);
        toast(msg);
      }
      last = u;
    } else {
      lv_arc_set_value(s_barRing, 0);
    }
  }
  hub::Status hs = hub::status();
  bool behindPortal = portal::status() == core::NetStatus::Portal;  // v1.2
  lv_obj_set_style_text_color(s_barHub, lv_color_hex(hs == hub::Status::Connected ? theme::kGreen : theme::kAmber), 0);
  setText(s_barHub, behindPortal ? LV_SYMBOL_LOOP "!" : hs == hub::Status::Off ? "" : LV_SYMBOL_LOOP);
  static uint32_t seenPortal = 0;
  if (portal::portalEvents() != seenPortal) {
    seenPortal = portal::portalEvents();
    if (behindPortal && !signin::active()) {
      toast(LV_SYMBOL_WIFI " This Wi-Fi needs a sign-in page: press W on Home");
      audio::tone(880, 80, 50);
    }
  }
  if (uint32_t lost = hub::takeSendFailures()) {
    (void)lost;
    toast(LV_SYMBOL_WARNING " Couldn't send the decision: answer in the terminal");
  }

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
    char line[core::kHostLen + 220];
    core::cardLine(s, line, sizeof(line));
    setText(c.detail, line);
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
  if (ws == wifi_manager::State::NoNetworks) setText(s_idleHint, "No Wi-Fi saved: press S, then Wi-Fi networks");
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
  if (v == View::Detail) lv_obj_scroll_to_y(s_detail, 0, LV_ANIM_OFF);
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
  if (chat::isTask(s->id) && s->state != State::Done && s->state != State::Error && n < (int)sizeof(buf))
    n += snprintf(buf + n, sizeof(buf) - n, "\n\nStarted from this device.  K: stop the task");
  if ((s->state == State::Done || s->state == State::Error) && n < (int)sizeof(buf))  // v1.4.2
    snprintf(buf + n, sizeof(buf) - n, "\n\nR: read a task's full reply");
  setText(s_dTools, buf);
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
    // N-13: a text field had the keyboard, so the user may be mid-sentence.
    bool textOpen = reason::active() || textentry::active() || chat::active() || wizard::active();
    reason::finishNow();  // a new approval takes the screen: send any reason typed so far
    s_modalShownMs = now;
    s_kg.onShow(now, textOpen);  // typing just before this, or typing context? keys start locked (S-1)
    s_hold.reset(now);
    chat::cancelVoice();  // FR-10.5: approvals come first
    lv_obj_scroll_to_y(s_mBody, 0, LV_ANIM_OFF);
    s_mSeenAll = false;
    logger::printf("[approval] showing %s %s: %s\n", s_appr.id, s_appr.tool, s_appr.summary);
  }
  if (!s_apprActive) s_hold.release();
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
  // N-4: allow only once everything has been on screen (the body fits, or
  // it has been scrolled to the end). Latched per approval.
  if (!s_mSeenAll) {
    lv_obj_update_layout(s_mBody);
    s_mSeenAll = lv_obj_get_scroll_bottom(s_mBody) <= 2;
  }
  // FR-6.1 / S-1: keys arm after a pause in typing; dim the footer until then.
  bool armed = s_kg.armed(now);
  lv_obj_set_style_opa(s_mFoot, armed || s_kg.locked() ? LV_OPA_COVER : LV_OPA_30, 0);
  if (s_appr.hiddenBytes) {
    snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " %u more bytes not shown: allow it in the terminal",
             (unsigned)s_appr.hiddenBytes);
    setText(s_mNote, buf);
    lv_obj_set_style_text_color(s_mNote, lv_color_hex(theme::kRed), 0);
  } else if (s_kg.locked()) {
    setText(s_mNote, LV_SYMBOL_KEYBOARD " Keys locked while you type: click the trackball to use Y / N");
    lv_obj_set_style_text_color(s_mNote, lv_color_hex(theme::kAmber), 0);
  } else if (!s_mSeenAll) {
    setText(s_mNote, LV_SYMBOL_DOWN " More below: scroll to the end to allow");
    lv_obj_set_style_text_color(s_mNote, lv_color_hex(theme::kAmber), 0);
  }
  show(s_mNote, s_appr.hiddenBytes || s_kg.locked() || !s_mSeenAll);
  setText(s_mYes, s_appr.hiddenBytes ? "Terminal only" : s_mSeenAll ? "Y  /  hold: allow" : "Scroll to allow");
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
    lv_obj_scroll_by_bounded(s_detail, 0, -steps * 28, LV_ANIM_ON);
  }
}

static void formatKey(uint32_t now) {
  if (!sdFormattable()) return;
  if (s_formatArmedMs && now - s_formatArmedMs < 5000) {
    s_formatArmedMs = 0;
    toast("Formatting SD card...");
    lv_refr_now(nullptr);
    watchdog::pause();  // formatting a large card blocks for minutes
    sdcard::formatFat32();
    watchdog::resume();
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
      setView(View::Overlay);
      settings::open([] { goHome(); });
      break;
    case 't':
      setView(View::Overlay);
      chat::open([] { goHome(); });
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
    case 'u':  // v1.4: plan usage limits
      openUsage();
      break;
    case 'w':  // v1.2: hotel / airport Wi-Fi sign-in
      setView(View::Overlay);
      signin::open([] { goHome(); });
      break;
  }
  s_pending = true;
}

// v1.1 tasks: K on a task's detail screen, then Y within 5 s, stops it.
static uint32_t s_stopArmedMs = 0;
static void openReply();
static void detailKey(int k, uint32_t now) {
  int c = tolower(k);
  if (c == 'r') {  // v1.4.2: the task's whole reply, page by page
    s_stopArmedMs = 0;
    openReply();
  } else if (c == 'k' && chat::isTask(s_detailId)) {
    s_stopArmedMs = now ? now : 1;
    toast("Stop this task? Press Y");
  } else if (c == 'y' && s_stopArmedMs && now - s_stopArmedMs < 5000) {
    s_stopArmedMs = 0;
    if (chat::stopTask(s_detailId)) toast("Stopping the task...");
  } else {
    s_stopArmedMs = 0;
  }
}

static void power(uint32_t now);

// v1.4: the usage breakdown (ring tap or U on Home), over whatever is showing.
static void openUsage() {
  if (s_apprActive || usage::active()) return;
  View back = s_view;
  setView(View::Overlay);
  usage::open([back] {
    if (back == View::Overlay) setView(View::Overlay);
    else goHome();
  });
}

// v1.4.2: R on a card: the task's full reply (from SD, else the relay).
static void openReply() {
  if (s_apprActive || reader::active()) return;
  const Session* s = findSnap(s_detailId);
  char id[core::kIdLen], title[core::kProjectLen];
  core::copyStr(id, sizeof(id), s_detailId);
  core::copyStr(title, sizeof(title), s && s->project[0] ? s->project : "Task reply");
  setView(View::Overlay);
  reader::open(id, title, [id] {
    // Back to the card if it's still there.
    if (findSnap(id)) {
      core::copyStr(s_detailId, sizeof(s_detailId), id);
      setView(View::Detail);
    } else {
      goHome();
    }
  });
}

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
  logger::printf("[alert] %s%s\n", core::alertName(a), sound ? "" : " (silent)");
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

static void modalInput(int k, const input::Trackball& tb, uint32_t now, bool armed) {
  int dy = tb.down - tb.up;
  if (dy) lv_obj_scroll_by_bounded(s_mBody, 0, -dy * 14, LV_ANIM_ON);
  if (tb.pressed && s_kg.locked()) {  // the deliberate unlock (S-1)
    s_kg.unlock();
    logger::printf("[approval] keys unlocked\n");
    return;
  }
  int c = tolower(k);
  if (c != 'y' && c != 'n') return;
  if (!armed) {
    logger::printf("[approval] %c ignored (%s)\n", c, s_kg.locked() ? "locked" : "guard");
    return;
  }
  if (c == 'y' && s_appr.hiddenBytes) {
    toast("Not shown in full: answer it in the terminal");
    return;
  }
  if (c == 'y' && !s_mSeenAll) {  // N-4
    toast("Scroll to the end first");
    return;
  }
  decideFront(c == 'y', core::DecidedVia::Key, now);
}

// The single place a decision is made from the device (FR-6): a Y/N key, a
// tap on Deny, or a completed 1 s hold on Allow.
static void decideFront(bool allow, core::DecidedVia via, uint32_t now) {
  (void)now;
  char id[core::kApprovalIdLen];
  memcpy(id, s_appr.id, sizeof(id));
  char tool[core::kToolLen];
  memcpy(tool, s_appr.tool, sizeof(tool));
  s_hold.release();
  if (approvals::decide(id, allow, via)) {
    char buf[64];
    snprintf(buf, sizeof(buf), allow ? LV_SYMBOL_OK " Allowed %s" : LV_SYMBOL_CLOSE " Denied %s", tool);
    toast(buf);
    logger::printf("[approval] %s %s via %s", allow ? "allowed" : "denied", id, core::viaName(via));
    if (!allow) {  // v1.1: offer to tell Claude why while the hook waits
      uint32_t until = 0;
      app::withAll([&](core::SessionStore&, core::ApprovalQueue& q) {
        const core::Approval* a = q.find(id);
        if (a && a->reasonOpen) until = a->reasonUntilMs;
        return true;
      });
      if (until) reason::open(id, tool, until);
    }
  } else {
    toast("That request already ended");
  }
  s_pending = true;
}

static void otaDecide(bool install, core::DecidedVia via) {
  s_oHold.release();
  if (install) {
    if (ota::confirm(via)) {
      lv_label_set_text(s_oBody, LV_SYMBOL_REFRESH " Installing... the device restarts in a moment.");
      show(s_oFoot, false);
    } else {
      toast("That update is no longer available");
    }
  } else {
    ota::decline(via);
    toast("Firmware update cancelled");
  }
}

// Y/N on the firmware prompt (already past the key guard).
static void otaKey(bool install) {
  if (install && s_oNeedsHold) {
    toast("Hold Install for 1 s to confirm this one");
    return;
  }
  otaDecide(install, core::DecidedVia::Key);
}

// Every loop: show/hide the firmware prompt and advance a hold on Install.
static void refreshOta(uint32_t now) {
  bool want = ota::waiting() && !s_apprActive;
  if (want && !s_oShown) {
    char version[core::kOtaVersionLen], buf[200];
    size_t bytes = 0;
    ota::info(version, sizeof(version), &bytes, nullptr, 0);
    s_oNeedsHold = ota::olderThanRunning();  // SEC-2: a downgrade needs the 1 s hold
    if (s_oNeedsHold)
      snprintf(buf, sizeof(buf), "OLDER firmware %s (%.1f MB) than the running %s.\n\nInstall it only if you meant to go back: hold Install for 1 s.",
               version, bytes / 1048576.0, AGENTDECK_VERSION);
    else
      snprintf(buf, sizeof(buf), "Install firmware %s (%.1f MB)?\n\nSigned with your update key. Now running %s. If the new version fails to start, the device goes back to this one.",
               version, bytes / 1048576.0, AGENTDECK_VERSION);
    lv_label_set_text(s_oBody, buf);
    lv_obj_set_style_text_color(s_oBody, lv_color_hex(s_oNeedsHold ? theme::kRed : theme::kText), 0);
    show(s_oFoot, true);
    s_oShown = true;
    s_oShownMs = now;
    s_okg.onShow(now);
    s_oHold.reset(now);
    show(s_oModal, true);
    s_boost = true;
    wake(now);
    audio::tone(880, 120, 50);
  } else if (!want && s_oShown && ota::state() != core::OtaState::Installing) {
    s_oShown = false;
    s_oHold.release();
    show(s_oModal, false);
  }
  if (s_oShown) {
    lv_obj_set_width(s_oFill, lv_pct(s_oHold.progressPercent(now)));
    if (s_oHold.tick(now)) otaDecide(true, core::DecidedVia::Touch);
  }
  static bool toldRollback = false, toldInstalled = false;  // once per boot
  if (!toldRollback && ota::rolledBackFrom()[0] && now > 3000) {
    toldRollback = true;
    char buf[96];
    snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " Update to %s failed; back on %s", ota::rolledBackFrom(), AGENTDECK_VERSION);
    toast(buf);
  }
  if (!toldInstalled && ota::justInstalled()[0]) {
    toldInstalled = true;
    char buf[64];
    snprintf(buf, sizeof(buf), LV_SYMBOL_OK " Firmware %s installed", ota::justInstalled());
    toast(buf);
  }
}

// Every loop: advance a touch hold on Allow and draw its progress.
static void tickHold(uint32_t now) {
  if (!s_apprActive) return;
  lv_obj_set_width(s_mAllowFill, lv_pct(s_hold.progressPercent(now)));
  if (s_hold.tick(now)) decideFront(true, core::DecidedVia::Touch, now);
}

// LVGL pointer input from the GT911. Also applies the wake rule (FR-7.3) and
// counts touch as activity for the screen timeout.
static void touchRead(lv_indev_t*, lv_indev_data_t* d) {
  static int16_t lastX = 0, lastY = 0;
  int16_t x, y;
  bool down = input::touch::read(x, y);
  uint32_t now = millis();
  if (down) {
    lastX = x;
    lastY = y;
    if (s_screen == core::Screen::Off && !s_touchSwallow) {
      s_boost = false;
      wake(now);
      s_touchSwallow = true;  // until the finger lifts
      s_modalShownMs = now;   // the modal only became visible now
      s_kg.restart(now);
      s_okg.restart(now);
      s_hold.reset(now);
    } else if (!s_touchSwallow) {
      stopFlash();
      s_lastActivity = now;
      if (s_screen == core::Screen::Dim) power(now);
    }
  } else {
    s_touchSwallow = false;
  }
  d->point.x = lastX;
  d->point.y = lastY;
  d->state = down && !s_touchSwallow ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void handleInput(uint32_t now) {
  int k = input::readKey();
  input::Trackball tb = input::readTrackball();
  bool moved = tb.up || tb.down || tb.left || tb.right;
  if (k <= 0 && !moved && !tb.pressed) return;
  // S-1: judge this key against the guards before it counts as typing.
  bool armedA = s_kg.armed(now), armedO = s_okg.armed(now);
  if (k > 0) {
    s_kg.noteKey(now);
    s_okg.noteKey(now);
  }

  stopFlash();  // any input acknowledges the flash
  // FR-7.3: the input that wakes the screen does nothing else.
  if (s_screen == core::Screen::Off) {
    s_boost = false;
    wake(now);
    s_vAccum = s_hAccum = 0;
    s_modalShownMs = now;  // the modal only became visible now
    s_kg.restart(now);
    s_okg.restart(now);
    return;
  }
  s_lastActivity = now;
  if (s_screen == core::Screen::Dim) power(now);
  if (s_apprActive) {
    modalInput(k, tb, now, armedA);
    return;
  }
  if (s_oShown) {  // firmware prompt: only Y / N, with the same guard as approvals
    if (tb.pressed && s_okg.locked()) {
      s_okg.unlock();
      return;
    }
    int c = tolower(k);
    if ((c == 'y' || c == 'n') && armedO) otaKey(c == 'y');
    return;
  }

  if (reason::active()) {  // v1.1: optional reason after a deny
    reason::input(k, tb);
    return;
  }
  // Text entry takes the raw keys and trackball (cursor movement).
  if (textentry::active()) {
    textentry::input(k, tb);
    return;
  }

  // Convert trackball edges into list steps and left/right gestures.
  Nav nav{0, 0, tb.pressed};
  if (moved) {
    if (now - s_lastTrackball > kTrackballIdleMs) s_vAccum = s_hAccum = 0;
    s_lastTrackball = now;
    s_vAccum += tb.down - tb.up;
    s_hAccum += tb.right - tb.left;
    nav.steps = s_vAccum / kTicksPerStep;
    if (nav.steps) {
      s_vAccum -= nav.steps * kTicksPerStep;
      s_hAccum = 0;
    } else if (s_hAccum <= -kTicksHoriz) {
      s_hAccum = s_vAccum = 0;
      nav.horiz = -1;
    } else if (s_hAccum >= kTicksHoriz) {
      s_hAccum = s_vAccum = 0;
      nav.horiz = 1;
    }
  }

  if (signin::active()) {
    signin::input(k, nav, now);
    return;
  }
  if (usage::active()) {
    usage::input(k, nav, now);
    return;
  }
  if (reader::active()) {
    reader::input(k, nav, now);
    return;
  }
  if (wizard::active()) {
    wizard::input(k, nav, now);
    return;
  }
  if (settings::active()) {
    settings::input(k, nav, now);
    return;
  }
  if (chat::active()) {
    chat::input(k, nav, now);
    return;
  }

  if (nav.steps) moveSelection(nav.steps);
  else if (nav.horiz < 0 && s_view != View::Home) goHome();
  else if (nav.horiz > 0 && s_view == View::Home) openDetail();

  if (nav.press || k == '\r') {
    if (s_view == View::Home) openDetail();
    else goHome();
  } else if (k == 0x08 || k == 0x1B) {
    if (s_view != View::Home) goHome();
  } else if (k > 0 && s_view == View::Home) {
    homeKey(k, now);
  } else if (k > 0 && s_view == View::Detail) {
    detailKey(k, now);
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

static void openWizard();

// FR-4.7: also run the wizard when no saved network has connected within a
// minute of boot (once per boot, and only from Home).
static void autoWizard(uint32_t now) {
  static bool done = false;
  static bool everConnected = false;
  if (wifi_manager::state() == wifi_manager::State::Connected) everConnected = true;
  if (done || everConnected || now < 60000) return;
  done = true;
  if (app::config().wifiCount > 0 && s_view == View::Home && !s_apprActive) {
    logger::printf("[wizard] no network connected within 60 s; opening setup");
    openWizard();
  }
}

// The wizard returns to Home when it closes.
static void openWizard() {
  setView(View::Overlay);
  wizard::open([] { goHome(); });
}

void begin(TDeckDisplay& tft, const char* configSource) {
  s_cfgSource = configSource;
  port::begin(tft);
  if (input::touch::present()) {
    lv_indev_t* ind = lv_indev_create();
    lv_indev_set_type(ind, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(ind, touchRead);
  }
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
  settings::build(scr, configSource);
  wizard::build(scr);
  chat::build(scr);
  textentry::build(scr);
  signin::build(scr);   // v1.2 Wi-Fi sign-in screen, under every prompt
  usage::build(scr);    // v1.4 usage limits screen
  reader::build(scr);   // v1.4.2 task reply reader
  reason::build(scr);   // under both prompts
  buildOtaModal(scr);  // under the approval modal
  buildModal(scr);
  buildFlash();
  buildToast();
  setView(View::Home);
  settings::applyTimezone();
  if (app::config().wifiCount == 0) openWizard();  // FR-4.7: first boot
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
    // Log and chat-history writes happen on the storage task (P-1).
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
  tickHold(now);
  reason::tick(now);
  refreshOta(now);
  wizard::render(now);
  settings::render(now);
  signin::render(now);
  usage::render(now);
  chat::poll(now);
  autoWizard(now);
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
