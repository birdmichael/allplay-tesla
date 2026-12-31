#pragma once

#include "carplay_controls.h"
#include <limits.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// All three processes must agree on the byte count, including BGR0 compact
// frames and full-size status pages. Split describes layout, not source size.
static inline size_t carplay_payload_bytes(int width, bool native, bool compact,
                                           bool split, bool rgb565, bool status) {
    bool crop = native && compact && split && !status;
    size_t pixels = crop ? CARPLAY_NARROW * CARPLAY_HEIGHT :
                           width * carplay_frame_height(width, native);
    return pixels * (rgb565 && !status ? 2 : 4);
}

// A negotiated native frame uses one RGB565 slot, or both together for
// a 32-bit status page. No extra full-frame status buffers. The four-byte tag
// replaces the width with 2048 + 2*viewer_epoch + slot. Timing, split and
// codec are unchanged. An old notification cannot release a new viewer's slot.
// A viewer releases a slot only after XPutImage has consumed all its pixels.
enum {
    CARPLAY_SLOT_WIDTH = 2048,
    CARPLAY_SLOT_COUNT = 2, CARPLAY_EPOCHS = 1024,
    CARPLAY_ALL_SLOTS = (1 << CARPLAY_SLOT_COUNT) - 1,
    CARPLAY_SLOTS_READY = -1, CARPLAY_STATUS_DONE = -2,
    CARPLAY_COLOR_READY = -3, CARPLAY_COLOR_DONE = -4, CARPLAY_COLOR_OFF = -5,
    CARPLAY_SLOT_BYTES = CARPLAY_WIDE * CARPLAY_NATIVE_WIDE_HEIGHT * 2,
    CARPLAY_SHARED_BYTES = CARPLAY_SLOT_COUNT * CARPLAY_SLOT_BYTES
};
#define CARPLAY_FRAME_FD "ALLPLAY_FRAME_FD"

static inline unsigned carplay_shared_width(unsigned epoch, unsigned slot) {
    return CARPLAY_SLOT_WIDTH + epoch * CARPLAY_SLOT_COUNT + slot;
}

// Width codes 1..1024 identify a BGR0 video frame and its viewer.
// Both slots are leased until the viewer replies. Only v2 peers use this.
static inline bool carplay_color_tag(unsigned width) {
    return width >= 1 && width <= CARPLAY_EPOCHS;
}

static inline bool carplay_shared_tag(unsigned width) {
    return width >= CARPLAY_SLOT_WIDTH && width < (1u << 12);
}

static inline unsigned char *carplay_map_frames(bool writer, int *keep_fd) {
    const char *value = getenv(CARPLAY_FRAME_FD);
    if (!value || !*value) return NULL;
    char *end;
    long fd = strtol(value, &end, 10);
    if (*end || fd < 3 || fd > INT_MAX) return NULL;
    struct stat st;
    if (fstat((int)fd, &st) || !S_ISREG(st.st_mode) || st.st_size != CARPLAY_SHARED_BYTES)
        return NULL;
    void *map = mmap(NULL, CARPLAY_SHARED_BYTES, PROT_READ | (writer ? PROT_WRITE : 0),
                     MAP_SHARED, (int)fd, 0);
    if (keep_fd && map != MAP_FAILED) *keep_fd = (int)fd;
    else close((int)fd);
    unsetenv(CARPLAY_FRAME_FD);
    return map == MAP_FAILED ? NULL : (unsigned char *)map;
}
