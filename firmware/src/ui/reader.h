// Task reply reader (v1.4.2): a finished task's whole reply, one page at a
// time. Opened with R on a task card's detail screen. The reply is fetched
// from the relay piece by piece (net/relay_client taskReply), shown as soon as
// the first piece arrives, and saved to SD so it opens again without the
// network. UI task only.
//   Space / N / ball right: next page   P / B / ball left: previous page
//   Ball up/down: scroll the page        Backspace / ball press: back
#pragma once
#include <lvgl.h>

#include <functional>

#include "widgets.h"

namespace ui::reader {

void build(lv_obj_t* scr);
// id: the task id (= the card's session id). title: shown until the relay's
// own title arrives (e.g. the card's project).
void open(const char* id, const char* title, std::function<void()> onExit);
bool active();
void input(int key, const Nav& nav, uint32_t now);

// From chat::poll(): a TaskReply event, or an Error while a piece is pending.
bool waiting();
void onPiece(const char* json);
void onError(const char* msg);

}  // namespace ui::reader
