// Small LVGL helpers shared by the UI screens (UI task only).
#pragma once
#include <lvgl.h>
#include <string.h>

#include "theme.h"

namespace ui {

constexpr int kW = 320, kH = 240, kBarH = 20;

inline lv_obj_t* label(lv_obj_t* parent, const lv_font_t* font, uint32_t color) {
  lv_obj_t* l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  lv_label_set_text(l, "");
  return l;
}

// Only touch the label when the text changes (avoids needless redraws).
inline void setText(lv_obj_t* l, const char* text) {
  const char* cur = lv_label_get_text(l);
  if (cur && strcmp(cur, text) == 0) return;
  lv_label_set_text(l, text);
}

// Full-width container covering everything below the status bar.
inline lv_obj_t* panel(lv_obj_t* parent) {
  lv_obj_t* o = lv_obj_create(parent);
  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, kW, kH - kBarH);
  lv_obj_set_pos(o, 0, kBarH);
  return o;
}

inline void show(lv_obj_t* o, bool visible) {
  if (visible) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

inline bool visible(lv_obj_t* o) { return !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN); }

inline lv_obj_t* wrapLabel(lv_obj_t* parent, const lv_font_t* font, uint32_t color) {
  lv_obj_t* l = label(parent, font, color);
  lv_obj_set_width(l, lv_pct(100));
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  return l;
}

// Opaque panel with a vertical flex column that scrolls.
inline lv_obj_t* scrollPanel(lv_obj_t* parent) {
  lv_obj_t* p = panel(parent);
  lv_obj_set_style_bg_color(p, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
  lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_all(p, 10, 0);
  lv_obj_set_style_pad_row(p, 6, 0);
  lv_obj_set_scroll_dir(p, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(p, LV_SCROLLBAR_MODE_ACTIVE);
  return p;
}

// Selectable row: left label + right value, used by lists and settings.
struct Row {
  lv_obj_t *root, *left, *right;
};

inline Row makeRow(lv_obj_t* parent, int height = 30) {
  Row r;
  r.root = lv_obj_create(parent);
  lv_obj_remove_style_all(r.root);
  lv_obj_set_size(r.root, lv_pct(100), height);
  lv_obj_set_style_bg_color(r.root, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_bg_opa(r.root, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(r.root, 5, 0);
  lv_obj_set_style_outline_color(r.root, lv_color_hex(theme::kSelect), 0);
  lv_obj_set_style_outline_width(r.root, 0, 0);
  lv_obj_remove_flag(r.root, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(r.root, LV_OBJ_FLAG_CLICKABLE);
  r.left = label(r.root, &lv_font_montserrat_14, theme::kText);
  lv_obj_align(r.left, LV_ALIGN_LEFT_MID, 10, 0);
  r.right = label(r.root, &lv_font_montserrat_14, theme::kMuted);
  lv_obj_align(r.right, LV_ALIGN_RIGHT_MID, -10, 0);
  return r;
}

// Touch (M5c): call cb(index) when `o` is tapped. LVGL doesn't send CLICKED
// after a drag, so swiping a list to scroll it never taps a row.
using TapFn = void (*)(int index);
inline void onTap(lv_obj_t* o, TapFn cb, int index = 0) {
  lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_user_data(o, (void*)(intptr_t)index);
  lv_obj_add_event_cb(
      o,
      [](lv_event_t* e) {
        auto fn = (TapFn)lv_event_get_user_data(e);
        fn((int)(intptr_t)lv_obj_get_user_data((lv_obj_t*)lv_event_get_current_target(e)));
      },
      LV_EVENT_CLICKED, (void*)cb);
}

inline void selectRow(const Row& r, bool selected) {
  lv_obj_set_style_outline_width(r.root, selected ? 2 : 0, 0);
}

}  // namespace ui

namespace ui {
// Trackball movement already converted to list steps by ui.cpp.
struct Nav {
  int steps;   // +down / -up
  int horiz;   // +1 right, -1 left, 0 none
  bool press;
};
}  // namespace ui
