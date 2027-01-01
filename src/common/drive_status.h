#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

// One anonymous snapshot per supervisor generation. No location,
// title or phone identity is written to a named file or global X property.
#define DRIVE_BYTES 32768
#define DRIVE_ART 80
#define DRIVE_SPEED_OFFSET 1024
typedef struct { int64_t stamp; int kmh; int assist; } DriveSpeed;
static inline int drive_speed_value(DriveSpeed value, int64_t now) {
    return value.stamp>0 && value.stamp<=now && now-value.stamp<=750 &&
           value.kmh>=0 && value.kmh<=400 ? value.kmh : -1;
}
#define DRIVE_FD "ALLPLAY_DRIVE_FD"
enum { DRIVE_WHEEL_AUTO, DRIVE_WHEEL_CAR, DRIVE_WHEEL_CARPLAY, DRIVE_WHEEL_COUNT };
enum { DRIVE_MUSIC_IDLE, DRIVE_MUSIC_PLAYING, DRIVE_MUSIC_HELD, DRIVE_MUSIC_MUTED, DRIVE_MUSIC_ERROR, DRIVE_MUSIC_WAITING, DRIVE_MUSIC_UNAVAILABLE };
enum { DRIVE_CAP_ATOM_VOICE = 1 << 0 };
typedef struct {
    char instruction[160], lane[96], title[128], artist[96];
    int next_m, remaining_m, remaining_s;
    char album[96];
    uint64_t track;
    uint32_t elapsed_ms, duration_ms;
    int playback;
} DriveCards;
typedef struct {
    int64_t stamp, connected_since;
    int stage, night, path, fps, slow, cpu, rss, paused, buffered, failure;
    DriveCards cards;
    unsigned art;
    int music;
    int wheel_target; // 0 if the active plugin does not report routing support
    unsigned capabilities;
} DriveStatus;

static inline int drive_fd(void) {
    const char *env = getenv(DRIVE_FD);
    if (!env || !*env) return -1;
    char *end;
    long fd = strtol(env, &end, 10);
    struct stat st;
    if (*end || fd < 3 || fd > 1048576 || fstat((int)fd, &st) ||
        !S_ISREG(st.st_mode) || st.st_size != DRIVE_BYTES || st.st_nlink) return -1;
    fcntl((int)fd, F_SETFD, FD_CLOEXEC);
    return (int)fd;
}
