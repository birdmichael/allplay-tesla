#pragma once
#include "layout_protocol.h"
#include <cstdint>

namespace allplay {
// Runtime switch for the service-mode geofence hook. It patches every
// verified in-process copy of VehicleUtils::isServiceModeAllowedOutsideGeofence
// only while the advanced-feature switch is enabled.
class GeofenceFilter {
public:
    explicit GeofenceFilter(std::uintptr_t guiBase) : gui(guiBase) {}
    GeofenceFilter(const GeofenceFilter &) = delete;
    GeofenceFilter &operator=(const GeofenceFilter &) = delete;
    ~GeofenceFilter();
    void sync(bool enabled);
    int status() const { return hookStatus; }

private:
    const std::uintptr_t gui;
    bool requested = false;
    int hookStatus = ALLPLAY_HOOK_INACTIVE;
};
} // namespace allplay
