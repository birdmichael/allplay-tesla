#pragma once
#include <stdbool.h>

#define CAR_AUDIO_PATH "/run/allplay-rootd.car-audio"

#ifdef __cplusplus
extern "C" {
#endif

// Read the persisted CarPlay in-car audio switch. Returns false when the
// snapshot is missing or invalid; callers default to enabled.
bool car_audio_read(const char *path, bool *enabled);
// Single rootd writer. Atomically publishes "on\n" or "off\n" (mode 0444).
bool car_audio_publish(const char *path, bool enabled);

#ifdef __cplusplus
}
#endif
