#include "portal.h"

#include <string.h>

namespace core {

const char* netStatusName(NetStatus s) {
  switch (s) {
    case NetStatus::Online: return "online";
    case NetStatus::Portal: return "portal";
    case NetStatus::NoInternet: return "no_internet";
    default: return "unknown";
  }
}

NetStatus classifyProbe(int httpStatus, size_t bodyBytes) {
  if (httpStatus == 204) return NetStatus::Online;
  if (httpStatus >= 200 && httpStatus < 300) return bodyBytes ? NetStatus::Portal : NetStatus::Online;
  if ((httpStatus >= 300 && httpStatus < 400) || httpStatus == 511) return NetStatus::Portal;
  return NetStatus::NoInternet;
}

static bool append(char* out, size_t cap, size_t& n, const char* s, bool escape) {
  for (; *s; s++) {
    if (escape && strchr("\\;,:\"", *s)) {
      if (n + 1 >= cap) return false;
      out[n++] = '\\';
    }
    if (n + 1 >= cap) return false;
    out[n++] = *s;
  }
  out[n] = 0;
  return true;
}

size_t wifiQr(const char* ssid, const char* password, char* out, size_t cap) {
  if (!out || !cap) return 0;
  size_t n = 0;
  out[0] = 0;
  bool ok = append(out, cap, n, "WIFI:T:WPA;S:", false) && append(out, cap, n, ssid ? ssid : "", true) &&
            append(out, cap, n, ";P:", false) && append(out, cap, n, password ? password : "", true) &&
            append(out, cap, n, ";;", false);
  if (!ok) {
    out[0] = 0;
    return 0;
  }
  return n;
}

}  // namespace core
