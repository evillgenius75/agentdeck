// Wi-Fi sign-in pages (v1.2): classify a connectivity probe and build the
// Wi-Fi QR code for the T-Deck's pass-through network. Pure C++ (native tests).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {

enum class NetStatus : uint8_t { Unknown, Online, Portal, NoInternet };
const char* netStatusName(NetStatus s);  // "unknown", "online", "portal", "no_internet"

// Result of GET http://connectivitycheck.gstatic.com/generate_204 (redirects
// not followed). httpStatus 0 = couldn't connect or resolve; bodyBytes = how
// much body came back (up to what was read).
//   204, or 200 with no body  -> Online
//   3xx, 511, 2xx with a body -> Portal (a sign-in page answered instead)
//   0 or anything else        -> NoInternet
NetStatus classifyProbe(int httpStatus, size_t bodyBytes);

// "WIFI:T:WPA;S:<ssid>;P:<password>;;" with \ ; , : " escaped, as phone
// cameras expect. Returns the length, or 0 if it doesn't fit.
size_t wifiQr(const char* ssid, const char* password, char* out, size_t cap);

}  // namespace core
