#pragma once

#include "hotspot.h"
#include "rootd_state.h"

// 1 = TCU (takes precedence), 0 = onboard path, -1 = platform unavailable.
int rootd_wifi_tcu(void);

// Advance the bounded wake retry schedule. Reset attempts on success or new intent.
unsigned rootd_wifi_retry_ms(bool accepted, unsigned *attempts);

// Poll quickly only during bounded onboard wake/retry and confirmation.
unsigned rootd_wifi_poll_ms(bool waking, long long now, long long due,
                            long long confirm_until, long long fast_until);

// Passive checks only. The output is empty unless the live AP is unambiguous.
WifiDevice rootd_wifi_probe(int enabled, long long now_ms, Hotspot *out);

// Passive check for a client already associated with the hotspot. The
// Broadcom virtual AP does not expose stations through nl80211/wl, so use
// complete ARP neighbours and live TCP sockets to the AP subnet.
bool rootd_wifi_station(const Hotspot *ap);
