// Wi-Fi sign-in pages (v1.2, PRD FR-1.6/1.7).
// Detection: when the relay hub can't be reached, a plain-HTTP probe tells an
// open internet from a sign-in page (captive portal) or no internet at all.
// Pass-through: the T-Deck runs a short-lived WPA2 network of its own and
// forwards (NAT) a phone's traffic, so the phone shows the hotel's sign-in
// page and the network authorises the T-Deck. It closes once the internet
// answers. Probing runs on its own task; the session calls are UI-task only.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../core/portal.h"

namespace portal {

void begin();

core::NetStatus status();
// Bumped each time status() becomes Portal (the UI shows a banner once).
uint32_t portalEvents();

// From the hub client: it couldn't connect (maybe a sign-in page) / it did.
void hubFailed();
void hubConnected();
// Probe now (the sign-in screen's "check again").
void checkNow();
// Serial test hook: pretend this network has a sign-in page.
void forceTestPortal();
// Serial experiment (ap_test): start the pass-through with some parts off.
struct TestOpts {
  bool napt = true;
  bool open = false;
  bool dns = true;
  bool classicIp = false;  // 192.168.4.1 instead of 172.31.254.1
  bool ht20 = true;        // 20 MHz channel (iPhones fail with an HT40 soft-AP)
  bool legacy = false;     // 802.11b/g only (no 11n)
};
void apTest(const TestOpts& o);

// ---- pass-through session ----
// Ask the portal task to start / stop the T-Deck's network (Wi-Fi mode
// changes can block for seconds, so they never run on the UI task).
bool startSession();
void stopSession();
bool starting();                             // start requested, not done yet
bool takeStartError(char* out, size_t cap);  // the last start failed (once)
bool sessionActive();
const char* apSsid();
const char* apPassword();
uint32_t sessionAgeMs();
uint8_t stations();  // phones joined
// The internet answered during a session that began behind a sign-in page.
bool signedIn();

}  // namespace portal
