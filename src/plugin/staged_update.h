#pragma once
#include "layout_protocol.h"
#include <cstdint>

namespace allplay {
// One controller per AllPlay view. The staged scan and software page
// request share the ordinary OTA switch on the verified QtCar GUI.
class StagedUpdateFilter {
public:
    explicit StagedUpdateFilter(std::uintptr_t guiBase) : gui(guiBase) {}
    StagedUpdateFilter(const StagedUpdateFilter &) = delete;
    StagedUpdateFilter &operator=(const StagedUpdateFilter &) = delete;
    ~StagedUpdateFilter();
    void sync(bool enabled);
    int status() const;

private:
    const std::uintptr_t gui;
    bool requested = false, detachFailed = false;
};
} // namespace allplay
