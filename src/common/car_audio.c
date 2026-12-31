#define _GNU_SOURCE
#include "car_audio.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CAR_AUDIO_ON "on\n"
#define CAR_AUDIO_OFF "off\n"

static const char *car_audio_path(const char *path) {
    if (path && *path) return path;
    const char *override = getenv("ALLPLAY_ROOTD_CAR_AUDIO");
    return override && *override ? override : CAR_AUDIO_PATH;
}

bool car_audio_read(const char *path, bool *enabled) {
    int fd = open(car_audio_path(path), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    char line[5] = {0};
    ssize_t size = -1;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
              (st.st_uid == 0 || st.st_uid == geteuid()) &&
              (st.st_mode & 07777) == 0444 && st.st_size > 0 &&
              st.st_size <= (off_t)(sizeof line - 1);
    if (ok) {
        size = read(fd, line, sizeof line - 1);
        ok = size == st.st_size;
    }
    close(fd);
    if (!ok) return false;
    if (size == 4 && !memcmp(line, CAR_AUDIO_OFF, 4)) {
        if (enabled) *enabled = false;
        return true;
    }
    if (size == 3 && !memcmp(line, CAR_AUDIO_ON, 3)) {
        if (enabled) *enabled = true;
        return true;
    }
    return false;
}

bool car_audio_publish(const char *path, bool enabled) {
    const char *target = car_audio_path(path);
    const char *line = enabled ? CAR_AUDIO_ON : CAR_AUDIO_OFF;
    size_t size = enabled ? 3 : 4;
    char tmp[512];
    if (snprintf(tmp, sizeof tmp, "%s.XXXXXX", target) >= (int)sizeof tmp) {
        errno = ENAMETOOLONG;
        return false;
    }
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = write(fd, line, size) == (ssize_t)size && fchmod(fd, 0444) == 0;
    if (close(fd) != 0) ok = false;
    if (!ok || rename(tmp, target) != 0) {
        int err = errno;
        unlink(tmp);
        errno = err;
        return false;
    }
    return true;
}

static bool preference_path(const char *directory, char *path, size_t size) {
    struct stat st;
    if (!directory || !*directory || lstat(directory, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0022)) return false;
    int written = snprintf(path, size, "%s/car-audio", directory);
    return written > 0 && (size_t)written < size;
}

bool car_audio_save(const char *directory, bool enabled) {
    char path[512];
    return preference_path(directory, path, sizeof path) && car_audio_publish(path, enabled);
}

bool car_audio_restore(const char *directory) {
    // A service restart preserves the current switch. On a cold boot use
    // the last explicit choice, never infer permission from a read failure.
    bool enabled = false;
    char path[512];
    if (car_audio_read(NULL, &enabled)) return enabled;
    struct stat st;
    if (lstat(car_audio_path(NULL), &st) == 0 || errno != ENOENT) return false;
    return preference_path(directory, path, sizeof path) && car_audio_read(path, &enabled) && enabled;
}
