#pragma once
#include <stdbool.h>

#define CAR_AUDIO_PATH "/run/allplay-rootd.car-audio"
#define CAR_AUDIO_STORE "/home/allplay-tesla"

#ifdef __cplusplus
extern "C" {
#endif

// A missing or malformed runtime snapshot must never start cabin playback.
bool car_audio_read(const char *path, bool *enabled);
// Single rootd writer. Atomically publishes "on\n" or "off\n" (mode 0444).
bool car_audio_publish(const char *path, bool enabled);
// Rootd only: persist explicit choices outside the replaceable install tree.
bool car_audio_save(const char *directory, bool enabled);
bool car_audio_restore(const char *directory);

#ifdef __cplusplus
}
#endif
