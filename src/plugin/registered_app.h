#pragma once

#include "../../core/common/product_name.h"

namespace allplay {
// QtCar may retain the host registration across an application upgrade.
// Resolve only a view already owned by our exact window. Do not change
// the host's name, launcher entry, favorites or other running windows.
template<class MatchesWindow>
const char *registeredAppName(MatchesWindow matches) {
    if (matches(BM_CARPLAY_NAME)) return BM_CARPLAY_NAME;
    if (matches("AllPlay")) return "AllPlay";
    return nullptr;
}
} // namespace allplay
