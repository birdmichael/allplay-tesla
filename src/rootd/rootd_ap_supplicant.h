#pragma once

#include <stdbool.h>
#include <dbus/dbus.h>

#ifdef __cplusplus
extern "C" {
#endif

// Read-only observation of the system Wi-Fi client, not the CarPlay AP.
typedef enum { STA_UNKNOWN, STA_JOINING, STA_IDLE, STA_CONNECTED } RootdStationState;
RootdStationState rootd_station_state(DBusConnection *bus, const char *name);

// The caller creates and verifies the dedicated AP netdev before setup.
bool rootd_ap_supplicant_start(DBusConnection *bus, const char *ssid, const char *password,
                               unsigned frequency);
// 1: our network completed, 0: starting or gone, -1: ownership/status uncertain.
int rootd_ap_supplicant_ready(DBusConnection *bus);
// Also valid after confirmed link loss. A failed stop retains ownership for retry.
bool rootd_ap_supplicant_stop(DBusConnection *bus);

#ifdef __cplusplus
}
#endif
