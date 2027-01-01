#pragma once
#include "hotspot.h"
#include "hotspot_info.h"
#include <net/if.h>
#include <stdint.h>
#include <dbus/dbus.h>

typedef struct {
    char phy[24], station[IF_NAMESIZE];
    unsigned station_frequency, frequency; // MHz. Unassociated station reports 0.
} RootdApPlan;

// Main thread only. This backend never changes the station or the TCU.
// A wake probe never creates an interface or requests a scan. A positive
// frequency means share that channel; zero means independently selectable.
int rootd_ap_wake_frequency(DBusConnection *bus, long long now, long long *idle_since);
// Read-only radio selection. Does not reserve a channel or check IP/credentials.
bool rootd_ap_plan(RootdApPlan *out);
bool rootd_ap_owned(void);
bool rootd_ap_start(DBusConnection *bus, const HotspotInfo *info);
// Explicit lab trial only. Never move an associated station to another band.
bool rootd_ap_start_24ghz(DBusConnection *bus, const HotspotInfo *info);
bool rootd_ap_stop(DBusConnection *bus);
bool rootd_ap_recover(void);
int rootd_ap_beacon(long long now);
int rootd_ap_enabled(DBusConnection *bus);
bool rootd_ap_matches(const Hotspot *link);
// Read the primary channel of the active AP, not the station or desired channel.
bool rootd_ap_channel(const Hotspot *link, uint8_t *out);
// Capture the driver mode on the main thread. The returned reader is stateless.
typedef bool (*RootdChannelReader)(unsigned index, uint8_t *out);
RootdChannelReader rootd_ap_channel_reader(void);
bool rootd_ap_info(HotspotInfo *out);
