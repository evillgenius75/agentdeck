// Line-based JSON commands over USB serial, for provisioning and debugging
// before the on-device setup wizard exists (M5). One JSON object per line:
//   {"cmd":"info"}
//   {"cmd":"wifi_add","ssid":"...","psk":"..."}
//   {"cmd":"wifi_list"}   {"cmd":"wifi_clear"}
//   {"cmd":"clean"}       delete SD chat history, saved replies and logs, restart
// Replies are one JSON line prefixed with "@@ ".
#pragma once

namespace console {

void loop();

}  // namespace console
