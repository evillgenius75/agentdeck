#include "textentry.h"

#include <string.h>

#include "widgets.h"

namespace ui::textentry {

static lv_obj_t *s_root, *s_title, *s_prompt, *s_ta, *s_hint;
static Done s_done;
static bool s_password = false;
static bool s_reveal = false;

void build(lv_obj_t* scr) {
  s_root = panel(scr);
  lv_obj_set_style_bg_color(s_root, lv_color_hex(theme::kBg), 0);
  lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

  s_title = label(s_root, &lv_font_montserrat_20, theme::kText);
  lv_obj_set_pos(s_title, 12, 14);
  lv_obj_set_width(s_title, kW - 24);
  lv_label_set_long_mode(s_title, LV_LABEL_LONG_DOT);

  s_prompt = label(s_root, &lv_font_montserrat_14, theme::kMuted);
  lv_obj_set_pos(s_prompt, 12, 46);
  lv_obj_set_width(s_prompt, kW - 24);
  lv_label_set_long_mode(s_prompt, LV_LABEL_LONG_WRAP);

  s_ta = lv_textarea_create(s_root);
  lv_textarea_set_one_line(s_ta, true);
  lv_obj_set_width(s_ta, kW - 24);
  lv_obj_set_pos(s_ta, 12, 96);
  lv_obj_set_style_text_font(s_ta, &lv_font_montserrat_16, 0);
  lv_obj_set_style_bg_color(s_ta, lv_color_hex(theme::kCard), 0);
  lv_obj_set_style_text_color(s_ta, lv_color_hex(theme::kText), 0);
  lv_obj_set_style_border_color(s_ta, lv_color_hex(theme::kBlue), 0);
  lv_obj_set_style_border_width(s_ta, 2, 0);
  lv_textarea_set_password_show_time(s_ta, 800);
  lv_obj_add_state(s_ta, LV_STATE_FOCUSED);  // shows the cursor

  s_hint = label(s_root, &lv_font_montserrat_12, theme::kMuted);
  lv_obj_align(s_hint, LV_ALIGN_BOTTOM_LEFT, 12, -10);
  lv_obj_set_width(s_hint, kW - 24);
  lv_label_set_long_mode(s_hint, LV_LABEL_LONG_WRAP);
  lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

static void updateHint() {
  if (s_password)
    lv_label_set_text(s_hint, s_reveal ? "Enter: OK   Backspace on empty: cancel   Press ball: hide"
                                       : "Enter: OK   Backspace on empty: cancel   Press ball: show");
  else
    lv_label_set_text(s_hint, "Enter: OK   Backspace on empty: cancel   Ball left/right: cursor");
}

void open(const char* title, const char* prompt, const char* initial, bool password, size_t maxLen, Done done) {
  s_done = std::move(done);
  s_password = password;
  s_reveal = false;
  lv_label_set_text(s_title, title);
  lv_label_set_text(s_prompt, prompt ? prompt : "");
  lv_textarea_set_max_length(s_ta, maxLen);
  lv_textarea_set_password_mode(s_ta, password);
  lv_textarea_set_text(s_ta, initial ? initial : "");
  lv_textarea_set_cursor_pos(s_ta, LV_TEXTAREA_CURSOR_LAST);
  updateHint();
  show(s_root, true);  // built after other screens, so it sits above them (approvals stay on top)
}

bool active() { return s_root && visible(s_root); }

void close() { show(s_root, false); }

static void finish(bool ok) {
  // Copy first: the callback may open another entry and reuse the textarea.
  static char buf[256];
  strncpy(buf, lv_textarea_get_text(s_ta), sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  close();
  Done d = std::move(s_done);
  s_done = nullptr;
  if (d) d(ok, buf);
  lv_textarea_set_text(s_ta, "");  // don't keep secrets in the widget
}

void input(int key, const input::Trackball& tb) {
  if (tb.left) for (int i = 0; i < tb.left; i++) lv_textarea_cursor_left(s_ta);
  if (tb.right) for (int i = 0; i < tb.right; i++) lv_textarea_cursor_right(s_ta);
  if (tb.pressed && s_password) {
    s_reveal = !s_reveal;
    lv_textarea_set_password_mode(s_ta, !s_reveal);
    updateHint();
  }
  if (key <= 0) return;
  if (key == '\r' || key == '\n') {
    finish(true);
  } else if (key == 0x08) {
    if (lv_textarea_get_text(s_ta)[0] == 0) finish(false);
    else lv_textarea_delete_char(s_ta);
  } else if (key >= 0x20 && key < 0x7f) {
    lv_textarea_add_char(s_ta, (uint32_t)key);
  }
}

}  // namespace ui::textentry
