#define _GNU_SOURCE
#include "car_audio.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "car audio test failure at line %d: %s\n", __LINE__, #x); \
    exit(1); } } while (0)

static void write_text(const char *path, const char *text, mode_t mode) {
    CHECK(unlink(path) == 0 || errno == ENOENT);
    FILE *f = fopen(path, "w");
    CHECK(f && fputs(text, f) >= 0 && fclose(f) == 0);
    CHECK(chmod(path, mode) == 0);
}

int main(void) {
    char dir[] = "/tmp/allplay-car-audio-XXXXXX";
    CHECK(mkdtemp(dir));
    char path[256], other[256];
    snprintf(path, sizeof path, "%s/car-audio", dir);
    snprintf(other, sizeof other, "%s/other", dir);

    bool enabled = false;
    CHECK(!car_audio_read(path, &enabled));
    CHECK(car_audio_publish(path, true));
    struct stat st;
    CHECK(!stat(path, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1);
    CHECK((st.st_mode & 07777) == 0444);
    CHECK(car_audio_read(path, &enabled) && enabled);
    CHECK(car_audio_publish(path, false));
    CHECK(car_audio_read(path, &enabled) && !enabled);
    CHECK(car_audio_publish(path, true));
    CHECK(car_audio_read(path, &enabled) && enabled);

    // Missing, malformed and symlinked snapshots must not flip the switch.
    write_text(path, "maybe\n", 0444);
    CHECK(!car_audio_read(path, &enabled) && enabled);
    write_text(path, "on\n", 0644);
    CHECK(!car_audio_read(path, &enabled) && enabled);
    write_text(other, "off\n", 0444);
    CHECK(!unlink(path) && !symlink(other, path));
    CHECK(!car_audio_read(path, &enabled) && enabled);

    // The environment override lets the viewer and receiver share a test path.
    CHECK(!unlink(path) && !unlink(other));
    char env_path[256];
    snprintf(env_path, sizeof env_path, "%s/env-audio", dir);
    CHECK(setenv("ALLPLAY_ROOTD_CAR_AUDIO", env_path, 1) == 0);
    CHECK(car_audio_publish(NULL, false));
    CHECK(car_audio_read(NULL, &enabled) && !enabled);
    CHECK(!car_audio_restore(dir));
    CHECK(car_audio_save(dir, true));
    CHECK(!car_audio_restore(dir)); // live off wins on a service restart
    CHECK(unlink(env_path) == 0 && car_audio_restore(dir)); // cold boot
    CHECK(car_audio_save(dir, false) && !car_audio_restore(dir));
    CHECK(car_audio_save(dir, true));
    write_text(env_path, "bad\n", 0444);
    CHECK(!car_audio_restore(dir)); // never resurrect an invalid snapshot
    char preference[256];
    snprintf(preference, sizeof preference, "%s/car-audio", dir);
    CHECK(unlink(preference) == 0);
    CHECK(!unlink(env_path) && !rmdir(dir));
    puts("OK: car audio switch persistence, validation and environment override");
    return 0;
}
