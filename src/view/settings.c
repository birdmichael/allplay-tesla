#define _GNU_SOURCE
#include "../../core/common/product_name.h"
#include "settings.h"
#include "update_client.h"
#define CARPLAY_CONTROLS_CAIRO
#include "carplay_controls.h"
#include "car_audio.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

// Backend hooks. carplay-view runs as tesla; a datagram only asks the
// root-owned allplay-rootd (started by restart_media.sh) to perform the
// privileged settings changes. Sending is deliberately
// non-blocking and best-effort so a missing daemon cannot stall the viewer.
static int rootd_endpoint(void) {
    const char *path = getenv("ALLPLAY_ROOTD_SOCK");
    if (!path || !*path) path = "/run/allplay-rootd.sock";
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a.sun_path) {
        close(fd);
        return -1;
    }
    strcpy(a.sun_path, path);
    // A pathname survives a daemon crash. Probe the actual listener without
    // sending any command, including when only a stale snapshot remains.
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool ask_allplay_rootd(const char *what, const char *arg) {
    int fd = rootd_endpoint();
    if (fd < 0) return false;
    char line[64];
    int n = snprintf(line, sizeof line, "%s %s\n", what, arg);
    bool sent = n > 0 && (size_t)n < sizeof line &&
                send(fd, line, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT) == n;
    if (!sent && getenv("ALLPLAY_SETTINGS_DEBUG"))
        perror("allplay settings request");
    close(fd);
    return sent;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void settings_clear_hotspot_info(AllPlaySettings *s) {
    // A deadline denotes a live socket, including fd 0 in a detached view.
    if (s->hotspot_info.deadline) close(s->hotspot_info.fd);
    explicit_bzero(&s->hotspot_info, sizeof s->hotspot_info);
}

static int request_hotspot_info(void) {
    const char *path = getenv("ALLPLAY_ROOTD_SIM_INFO");
    if (!path || !*path) path = HOTSPOT_INFO_PATH;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (*path != '/' || strlen(path) >= sizeof addr.sun_path) return -1;
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    struct ucred peer;
    socklen_t size = sizeof peer;
    uid_t owner = !strcmp(path, HOTSPOT_INFO_PATH) ? 0 : geteuid();
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) ||
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) ||
        size != sizeof peer || peer.uid != owner) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool valid_hotspot_text(const char *text, size_t capacity) {
    // Reject invalid UTF-8, control characters and directional overrides.
    // Ignore edge spaces only for validation. Render the original verbatim.
    if (!memchr(text, 0, capacity)) return false;
    text += strspn(text, " ");
    size_t n = strlen(text);
    while (n && text[n-1] == ' ') --n;
    char clean[sizeof ((HotspotInfo *)0)->password];
    bool valid = device_copy_name(clean, sizeof clean, text) && strlen(clean) == n &&
                 !memcmp(clean, text, n);
    explicit_bzero(clean, sizeof clean);
    return valid;
}

// One private packet per request. Poll alongside the regular 250 ms state
// refresh so the settings page never waits for rootd or the radio service.
static bool refresh_hotspot_info(AllPlaySettings *s, long long now) {
    bool visible = s->hotspot_info.value.ssid[0] != 0;
    if (!s->open || (s->quick && s->tab!=PANEL_HOTSPOT) || s->search.phones.adapter[0] || s->confirm_id[0] ||
        s->sim_share.state <= 0 || s->sim_share.wait_until || !s->hotspot.on ||
        s->hotspot.pending || s->hotspot.unknown || s->hotspot.wait_until ||
        s->radios.wifi != WIFI_READY || !hotspot_valid(&s->network)) {
        settings_clear_hotspot_info(s);
        return visible;
    }
    if (!s->hotspot_info.deadline) {
        if (now < s->hotspot_info.next_request) return false;
        int fd = request_hotspot_info();
        if (fd >= 0) {
            s->hotspot_info.fd = fd;
            s->hotspot_info.deadline = now + 3000;
            return false;
        }
    } else if (now < s->hotspot_info.deadline) {
        HotspotInfo next;
        ssize_t n = recv(s->hotspot_info.fd, &next, sizeof next, MSG_TRUNC | MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return false;
        bool valid = n == sizeof next && valid_hotspot_text(next.ssid, sizeof next.ssid) &&
                     valid_hotspot_text(next.password, sizeof next.password);
        if (valid) {
            bool changed = memcmp(&s->hotspot_info.value, &next, sizeof next) != 0;
            if (changed) s->reveal = s->qr = false;
            settings_clear_hotspot_info(s);
            s->hotspot_info.value = next;
            s->hotspot_info.next_request = now + 5000;
            explicit_bzero(&next, sizeof next);
            return changed;
        }
        explicit_bzero(&next, sizeof next);
    }
    settings_clear_hotspot_info(s);
    s->hotspot_info.next_request = now + 3000;
    return visible;
}

static void toggle(AllPlaySettings *all, SettingsSwitch *s, const char *name) {
    if (s->pending || s->wait_until) return;
    bool target = !s->on;
    if (!ask_allplay_rootd(name, target ? "on" : "off")) {
        s->wait_until = 0;
        s->error = "发送失败，请重试";
        all->notice = "请求发送失败，请确认后台服务运行";
        all->notice_until = now_ms() + 3500;
        return;
    }
    s->prev_on = s->on;
    s->on = target;
    if (!s->on) s->starting = false;
    s->error = NULL;
    // Allow rootd a short time to publish its pending bit or final state.
    s->wait_until = now_ms() + 3000;
}

static bool sync_switch(SettingsSwitch *s, int actual, unsigned mask, unsigned bit, long long now) {
    bool pending = mask & bit;
    // The other switch may still be occupying rootd's serial command loop.
    if (!pending && s->wait_until && actual != s->on && (mask || now < s->wait_until))
        return false;
    // Bluetooth recovery reports off while it re-registers the controller.
    // Preserve a known on position until recovery finishes or the user cancels.
    bool keep = pending && (s->wait_until || s->pending || (bit == 1 && s->on));
    bool on = (keep || actual < 0) ? s->on : actual != 0;
    // A viewer opened during startup shows the reported off position. Keep
    // the startup label across polls unless the user requests off.
    bool starting = bit == 1 && pending && actual == 0 && (!keep || s->on || s->starting);
    bool changed = s->wait_until || on != s->on || pending != s->pending || (actual < 0) != s->unknown ||
                   starting != s->starting || s->error != NULL;
    bool previous = pending && (s->wait_until || s->pending) ? s->prev_on : on;
    *s = (SettingsSwitch){.on = on, .prev_on = previous, .pending = pending, .unknown = actual < 0,
                          .starting = starting, .wait_until = 0, .error = NULL};
    return changed;
}

static bool expire_switch(SettingsSwitch *s, long long now) {
    if (!s->pending && (!s->wait_until || now < s->wait_until)) return false;
    s->on = s->prev_on;
    s->wait_until = 0;
    s->pending = false;
    s->starting = false;
    s->unknown = true;
    s->error = "确认超时，请重试";
    return true;
}

ToggleState settings_confirmed_state(const ConfirmedSwitch *c) {
    if (c->state < 0) return TOGGLE_UNAVAILABLE;
    if (c->wait_until) return TOGGLE_PENDING;
    return TOGGLE_READY;
}

const char *settings_toggle_label(ToggleState state) {
    return state == TOGGLE_PENDING ? "请稍候" : "不可用";
}

void settings_sync_hooks(AllPlaySettings *s, int geofence_hook, int ota_hook) {
    bool recovering = s->geofence_hook == ALLPLAY_HOOK_DETACH_FAILED;
    s->geofence_hook = geofence_hook;
    s->ota_hook = ota_hook;
    if (geofence_hook == ALLPLAY_HOOK_FAILED && s->geofence) {
        s->geofence = false;
        s->geofence_error = "底层 Hook 安装失败，未生效";
    } else if (geofence_hook == ALLPLAY_HOOK_DETACH_FAILED) {
        s->geofence_error = "关闭失败，仍可能生效，正在重试";
    } else if (geofence_hook == ALLPLAY_HOOK_ACTIVE || recovering) {
        s->geofence_error = NULL;
    }
}

// Never show an optimistic change. In particular, a transition from waiting
// for the hotspot to active does not acknowledge a pending request to stop.
static bool sync_confirmed(ConfirmedSwitch *s, int state, long long now) {
    bool changed = s->state != state;
    if (changed && (s->state <= 0 || state <= 0)) {
        s->wait_until = 0;
        s->error = NULL;
    }
    s->state = state;
    if (s->wait_until && now >= s->wait_until) {
        s->wait_until = 0;
        s->error = "确认超时，请重试";
        changed = true;
    }
    return changed;
}

static bool refresh_switches(AllPlaySettings *s, long long now) {
    // Each snapshot is atomically replaced in /run. Reopen it to follow
    // restarts and changes made outside the settings page.
    RootdState next = {.radios.hci = HCI_UNKNOWN};
    int endpoint = rootd_endpoint();
    bool online = endpoint >= 0;
    if (online) close(endpoint);
    bool available = online && rootd_state_read(getenv("ALLPLAY_ROOTD_STATE"), &next);
    // The endpoint can change without a switch or readiness transition.
    Hotspot network = {0};
    if (next.radios.wifi == WIFI_READY) {
        const char *path = getenv("ALLPLAY_ROOTD_HOTSPOT");
        if (!hotspot_read(path && *path ? path : HOTSPOT_PATH, &network)) network = (Hotspot){0};
    }
    bool new_network = !hotspot_equal(&s->network, &network);
    if (new_network) {
        s->reveal = s->qr = false;
        s->no_clients = 0;
        settings_clear_hotspot_info(s);
    }
    bool changed = s->radios.hci != next.radios.hci || s->radios.role != next.radios.role ||
                   s->radios.wifi != next.radios.wifi || s->mfi_missing != next.mfi_missing || new_network;
    s->mfi_missing = next.mfi_missing;
    s->radios = next.radios;
    s->network = network;
    if (sync_confirmed(&s->va_block, available ? next.va_block : -1, now)) changed = true;
    if (sync_confirmed(&s->sim_share, available ? next.sim_share : SIM_SHARE_UNAVAILABLE, now))
        changed = true;
    bool car_enabled = false;
    int car_state = online && car_audio_read(NULL, &car_enabled) ? (car_enabled ? 1 : 0) : -1;
    if (sync_confirmed(&s->car_audio, car_state, now)) changed = true;
    if (available) {
        if (sync_switch(&s->bluetooth, next.bluetooth, next.pending, 1, now)) changed = true;
        if (sync_switch(&s->hotspot, next.hotspot, next.pending, 2, now)) changed = true;
    } else {
        if (expire_switch(&s->bluetooth, now)) changed = true;
        if (expire_switch(&s->hotspot, now)) changed = true;
    }
    if (refresh_hotspot_info(s, now)) changed = true;
    return changed;
}

enum {
    PAGE_W = 1180, MARGIN = 64, BACK_X = 86, BACK_Y = 66,
    HEADER_H = BACK_Y + 48,
    SWITCH_X = PAGE_W - 150, STATS_X = SWITCH_X - 178,
    FIRST_Y = 246, ROW_H = 114, DEVICES_Y = 468 + ROW_H, LIST_Y = 518 + ROW_H,
    DEVICE_ROW_H = 88, ADVANCED_HEADER_H = 64, ADVANCED_ROW_H = 80,
    HOTSPOT_INFO_H = 64,
    DELAY_STEP = 90, DELAY_X = SWITCH_X - DELAY_STEP,
    BOTTOM_PAD = 14,
    // Keep the original page height so the added wireless row scrolls
    // instead of shrinking controls on a short display.
    PAGE_H = LIST_Y - ROW_H + SETTINGS_ROWS * DEVICE_ROW_H + ADVANCED_HEADER_H + ADVANCED_ROW_H + BOTTOM_PAD,
    SEARCH_W = 200, SEARCH_X = PAGE_W - MARGIN - SEARCH_W/2,
    NEXT_X = SEARCH_X - SEARCH_W/2 - 64, PREVIOUS_X = NEXT_X - 176,
    CONNECT_X = 800, FORGET_X = 1000, KEEP_X = 420, CONFIRM_X = 760, CONFIRM_Y = PAGE_H/2 + 100,
    GEAR_SIZE = 88, GEAR_MARGIN = 24, RAIL_W = 80, RAIL_STEP = 88,
    STRIP_H = 80, STRIP_STEP = 172
};
static const double tau = 6.283185307179586;

static double page_scale(int w, int h) {
    double scale = w < PAGE_W ? (double)w / PAGE_W : 1;
    return h < PAGE_H * scale ? (double)h / PAGE_H : scale;
}

static bool searching(const AllPlaySettings *s) {
    return s->search.phones.adapter[0] != 0;
}

static const PairedDevices *visible_devices(const AllPlaySettings *s) {
    return searching(s) ? &s->search.phones : &s->devices;
}

static size_t pages(const AllPlaySettings *s) {
    return (visible_devices(s)->count + SETTINGS_ROWS - 1) / SETTINGS_ROWS;
}

static int device_rows(const AllPlaySettings *s) {
    size_t count = visible_devices(s)->count;
    size_t first = s->page * SETTINGS_ROWS;
    // Leave room for the illustration and instructions in an empty list.
    if (count <= first || count - first >= SETTINGS_ROWS) return SETTINGS_ROWS;
    return (int)(count - first);
}

static int advanced_top(const AllPlaySettings *s) {
    return LIST_Y + device_rows(s) * DEVICE_ROW_H + ADVANCED_HEADER_H;
}

static int hotspot_info_height(const AllPlaySettings *s) {
    return s->hotspot_info.value.ssid[0] ? HOTSPOT_INFO_H : 0;
}

static int advanced_height(const AllPlaySettings *s) {
    return ADVANCED_ROW_H * (s->native ? 6 : 2) + hotspot_info_height(s);
}

// The original settings page defines the initial scale and top inset.
// New rows extend below it without shrinking controls on a short display.
static int scroll_limit(const AllPlaySettings *s, int w, int h) {
    if (!s->open || searching(s) || s->quick) return 0;
    double scale = page_scale(w, h);
    int bottom = advanced_top(s) + advanced_height(s) + BOTTOM_PAD;
    double overflow = (h - PAGE_H * scale) / 2 + bottom * scale - h;
    return overflow > 0 ? (int)(overflow + .5) : 0;
}

bool settings_scroll(AllPlaySettings *s, int w, int h, int delta_pixels) {
    if (s->confirm_id[0] && delta_pixels) return false;
    int limit = scroll_limit(s, w, h);
    long long target = (long long)s->scroll_y + delta_pixels;
    int offset = target < 0 ? 0 : target > limit ? limit : (int)target;
    if (offset == s->scroll_y) return false;
    s->scroll_y = offset;
    return true;
}

static bool can_discover(const AllPlaySettings *s) {
    if (!s->bluetooth.on || s->bluetooth.pending || s->bluetooth.unknown ||
        s->bluetooth.wait_until || s->radios.hci < 0 || !s->devices_available ||
        (s->radios.role != ADAPTER_FRONT && s->radios.role != ADAPTER_REAR)) return false;
    // Either selected controller can discover phones while idle, even with Wi-Fi off.
    for (size_t i = 0; i < s->devices.count; ++i)
        if (s->devices.items[i].flags & (DEVICE_ACTIVE | DEVICE_CONNECTING | DEVICE_REMOVING))
            return false;
    return true;
}

static bool can_pair(const AllPlaySettings *s, const PairedDevice *d) {
    if (!s->search.phones.ready || s->search.requested[0] || d->flags) return false;
    for (size_t i = 0; i < s->devices.count; ++i)
        if (!strcmp(d->id, s->devices.items[i].id)) return false;
    return true;
}

static bool can_connect(const AllPlaySettings *s, const PairedDevice *d) {
    return s->bluetooth.on && !s->bluetooth.pending && !s->bluetooth.unknown &&
           s->hotspot.on && !s->hotspot.pending && !s->hotspot.unknown &&
           s->devices.ready && (d->flags & DEVICE_IAP) &&
           !(d->flags & (DEVICE_ACTIVE | DEVICE_BLOCKED | DEVICE_CONNECTING | DEVICE_REMOVING));
}

static bool can_forget(const PairedDevice *d) {
    return !(d->flags & (DEVICE_ACTIVE | DEVICE_REMOVING));
}

// A confirmation belongs to a Bluetooth identity, never a display name or row.
static const PairedDevice *confirmation(const AllPlaySettings *s) {
    if (!s->confirm_id[0]) return NULL;
    for (size_t i = 0; i < s->devices.count; ++i) {
        const PairedDevice *d = &s->devices.items[i];
        if (!strcmp(d->id, s->confirm_id) && can_forget(d)) return d;
    }
    return NULL;
}

static bool same_devices(const PairedDevices *a, const PairedDevices *b) {
    if (a->ready != b->ready || a->count != b->count || strcmp(a->adapter, b->adapter)) return false;
    for (size_t i = 0; i < a->count; ++i) {
        const PairedDevice *x = &a->items[i], *y = &b->items[i];
        if (x->flags != y->flags || strcmp(x->id, y->id) || strcmp(x->name, y->name))
            return false;
    }
    return true;
}

static void end_search(AllPlaySettings *s, bool cancel) {
    if (!searching(s)) return;
    if (cancel) ask_allplay_rootd("cancel", s->search.phones.adapter);
    s->page = s->search.previous_page;
    memset(&s->search, 0, sizeof s->search);
    s->notice = NULL;
    if (s->page >= pages(s)) s->page = pages(s) ? pages(s) - 1 : 0;
}

static bool refresh_search(AllPlaySettings *s, long long now) {
    if (!searching(s)) return false;
    PairedDevices *phones = &s->search.phones;
    if (!can_discover(s) || s->search.hci != s->radios.hci ||
        strcmp(phones->adapter, s->devices.adapter)) {
        end_search(s, true);
        return true;
    }
    const char *path = getenv("ALLPLAY_ROOTD_PAIRING");
    PairedDevices next;
    if (!devices_read(path && *path ? path : PAIRING_PATH, &next) ||
        strcmp(next.adapter, phones->adapter)) {
        // The first publication may lag the request. Once seen, withdrawal
        // ends this search, including success and timeout.
        if (now < s->search.wait_until) return false;
        bool starting = s->search.wait_until != 0;
        end_search(s, starting);
        if (starting) {
            s->notice = "未能开始搜索，请重试";
            s->notice_until = now + 3500;
        }
        return true;
    }
    if (!s->search.wait_until && same_devices(phones, &next)) return false;
    s->search.wait_until = 0;
    *phones = next;
    return true;
}

bool settings_refresh(AllPlaySettings *s) {
    long long now = now_ms();
    if (now < s->next_refresh) return false;
    s->next_refresh = now + 250;
    bool changed = refresh_switches(s, now);
    const char *path = getenv("ALLPLAY_ROOTD_DEVICES");
    PairedDevices next = {0};
    bool available = devices_read(path && *path ? path : DEVICES_PATH, &next);
    if (!available) next = (PairedDevices){0};
    if (available != s->devices_available || !same_devices(&s->devices, &next)) {
        // The same phone may have independent bonds on two controllers.
        if (strcmp(s->devices.adapter, next.adapter)) s->confirm_id[0] = 0;
        s->devices_available = available;
        s->devices = next;
        if (!confirmation(s)) s->confirm_id[0] = 0;
        s->notice = NULL;
        changed = true;
    }
    if (refresh_search(s, now)) changed = true;
    if (s->page >= pages(s)) s->page = pages(s) ? pages(s) - 1 : 0;
    if ((s->qr || s->reveal) && (now>=s->reveal_until || !*s->hotspot_info.value.ssid)) {
        s->qr=s->reveal=false;
        changed=true;
    }
    if (s->notice && now >= s->notice_until) {
        s->notice = NULL;
        changed = true;
    }
    return changed;
}

static bool phone_request(const AllPlaySettings *s, const PairedDevice *d, const char *command) {
    char target[sizeof s->devices.adapter + sizeof d->id];
    snprintf(target, sizeof target, "%s %s", s->devices.adapter, d->id);
    return ask_allplay_rootd(command, target);
}

static void device_request(AllPlaySettings *s, const PairedDevice *d, bool forget) {
    bool sent = phone_request(s, d, forget ? "forget" : "connect");
    s->notice = !sent ? "请求发送失败，请稍后重试" :
                forget ? "已发送取消配对请求" : "已发送连接请求";
    s->notice_until = now_ms() + 3500;
}

static SettingsAction car_audio_action(const AllPlaySettings *s);
typedef enum { HOME_WAIT, HOME_NEW, HOME_CONNECTING, HOME_ERROR, HOME_PAUSED } HomeState;

static HomeState home_state(const AllPlaySettings *s) {
    if (s->live.paused) return HOME_PAUSED;
    if (s->live.stage == 3) return HOME_ERROR;
    if (s->live.stage == 1 || s->live.stage == 2) return HOME_CONNECTING;
    if (s->devices_available && s->devices.ready && !s->devices.count) return HOME_NEW;
    return HOME_WAIT;
}

#include "drive_preferences.h"

// Placement, painting and touch use the same local coordinates. The native
// phone image stays intact even when the controls sit on the left dock.
void settings_place(AllPlaySettings *s, bool native, int w, int h,
                    int video_x, int video_y, int video_h) {
    // Layout restoration and video timing are only available in native QtCar.
    s->native = native;
    // Resizing and list changes can both shorten the visible page.
    settings_scroll(s, w, h, 0);
    if (!native) {
        s->bar = (SettingsBar){w - GEAR_MARGIN - GEAR_SIZE, h - GEAR_MARGIN - GEAR_SIZE,
                               GEAR_SIZE, GEAR_SIZE, SETTINGS_CORNER};
        return;
    }
    const int count = (s->layout_flags & ALLPLAY_CONTROLS) ? 2 : 1;
    int below = h - video_y - video_h;
    if (below >= STRIP_H + 16) {
        // The 1180x1020 right window has 178 spare rows below a 16:9 image.
        s->bar = (SettingsBar){(w - count * STRIP_STEP) / 2, h - (below + STRIP_H) / 2,
                               count * STRIP_STEP, STRIP_H, SETTINGS_BELOW};
    } else {
        // At 1920x1080 the gap between the last recent app and Home is
        // y=694..1005 on the left dock. Prefer a side margin when available.
        int cx = video_x >= RAIL_W + 16 ? video_x / 2 : video_x + (58 * video_h + 540) / 1080;
        int cy = video_y + (840 * video_h + 540) / 1080;
        int x = cx - RAIL_W / 2, y = cy - count * RAIL_STEP / 2;
        s->bar = (SettingsBar){x < 0 ? 0 : x, y < 0 ? 0 : y,
                               RAIL_W, count * RAIL_STEP, SETTINGS_RAIL};
    }
}

static SettingsAction width_action(unsigned flags) {
    if (flags & ALLPLAY_WIDE) return SETTINGS_SHRINK;
    return flags & ALLPLAY_CAN_EXPAND ? SETTINGS_EXPAND : SETTINGS_DISABLED;
}

static SettingsAction confirmed_action(const AllPlaySettings *s, bool sim) {
    const ConfirmedSwitch *control = sim ? &s->sim_share : &s->va_block;
    if (control->state < 0 || control->wait_until) return SETTINGS_DISABLED;
    // A change between press and release invalidates the original gesture.
    if (sim) return control->state ? SETTINGS_SIM_SHARE_OFF : SETTINGS_SIM_SHARE_ON;
    return control->state ? SETTINGS_VA_BLOCK_OFF : SETTINGS_VA_BLOCK_ON;
}

static SettingsAction car_audio_action(const AllPlaySettings *s) {
    const ConfirmedSwitch *control = &s->car_audio;
    if (control->state < 0 || control->wait_until) return SETTINGS_DISABLED;
    return control->state ? SETTINGS_CAR_AUDIO_OFF : SETTINGS_CAR_AUDIO_ON;
}

static SettingsAction advanced_action(const AllPlaySettings *s, double x, double y) {
    if (y < ADVANCED_ROW_H) return confirmed_action(s, false);
    if (y < 2 * ADVANCED_ROW_H) return confirmed_action(s, true);
    y -= hotspot_info_height(s);
    if (y < 2 * ADVANCED_ROW_H) return SETTINGS_REVEAL;
    if (y < 3 * ADVANCED_ROW_H) return SETTINGS_FIXED_SIZE;
    if (y < 4 * ADVANCED_ROW_H) return SETTINGS_AUTO_RESTORE;
    if (y < 5 * ADVANCED_ROW_H) {
        x -= DELAY_X;
        if (x >= -3*DELAY_STEP/2 && x < -DELAY_STEP/2 &&
            s->restore_seconds > ALLPLAY_RESTORE_MIN_SECONDS) return SETTINGS_DELAY_DECREASE;
        if (x >= DELAY_STEP/2 && x < 3*DELAY_STEP/2 &&
            s->restore_seconds < ALLPLAY_RESTORE_MAX_SECONDS) return SETTINGS_DELAY_INCREASE;
        return SETTINGS_DISABLED;
    }
    if (y < 6 * ADVANCED_ROW_H) return SETTINGS_GEOFENCE;
    return SETTINGS_DISABLED;
}

static SettingsAction panel_hit(const AllPlaySettings *s, int w, int h, double x, double y);

SettingsAction settings_hit(const AllPlaySettings *s, int w, int h, long x, long y) {
    if (!s->open && !settings_home_visible(s)) {
        const SettingsBar *bar = &s->bar;
        x -= bar->x;
        y -= bar->y;
        if (x < 0 || y < 0 || x >= bar->w || y >= bar->h) return SETTINGS_NONE;
        if (bar->position == SETTINGS_CORNER) {
            const int r = GEAR_SIZE / 2;
            return (x-r)*(x-r) + (y-r)*(y-r) <= r*r ? SETTINGS_OPEN : SETTINGS_NONE;
        }
        if (!(s->layout_flags & ALLPLAY_CONTROLS)) return SETTINGS_OPEN;
        int offset = bar->position == SETTINGS_RAIL ? y - RAIL_STEP : x - STRIP_STEP;
        if (offset >= -4 && offset < 4) return SETTINGS_DISABLED;
        return offset < 0 ? width_action(s->layout_flags) : SETTINGS_OPEN;
    }
    double scale = page_scale(w, h);
    double px = (x - w / 2.) / scale + PAGE_W / 2.;
    double py = (y - h / 2.) / scale + PAGE_H / 2.;
    if (s->qr) return SETTINGS_QR;
    if (s->confirm_id[0]) {
        if (py >= CONFIRM_Y-40 && py < CONFIRM_Y+40) {
            if (px >= KEEP_X-153 && px < KEEP_X+153) return SETTINGS_KEEP;
            if (px >= CONFIRM_X-153 && px < CONFIRM_X+153) return SETTINGS_CONFIRM;
        }
        return SETTINGS_DISABLED;
    }
    if (s->quick || settings_home_visible(s)) return panel_hit(s,w,h,px,py);
    if (py >= BACK_Y-48 && py < HEADER_H) {
        if (px >= BACK_X-48 && px < BACK_X+48)
            return searching(s) ? SETTINGS_CANCEL_SEARCH : SETTINGS_BACK;
        if (s->drive>=0 && px>=620 && px<814 && !searching(s)) return SETTINGS_QUICK;
        if (s->native && px >= STATS_X-24 && px < PAGE_W-MARGIN) return SETTINGS_STATS;
    }
    if (py < HEADER_H || px < MARGIN || px >= PAGE_W - MARGIN) return SETTINGS_NONE;
    py += s->scroll_y / scale;
    if (!searching(s)) {
        double y_in_group = py - advanced_top(s);
        if (y_in_group >= 0 && y_in_group < advanced_height(s))
            return advanced_action(s, px, y_in_group);
    }
    if (py >= FIRST_Y - ROW_H/2 && py < FIRST_Y + ROW_H/2)
        return (s->bluetooth.pending || s->bluetooth.wait_until) ? SETTINGS_DISABLED : SETTINGS_BLUETOOTH;
    if (py >= FIRST_Y + ROW_H/2 && py < FIRST_Y + 3*ROW_H/2)
        return (s->hotspot.pending || s->hotspot.wait_until) ? SETTINGS_DISABLED : SETTINGS_HOTSPOT;
    if (py >= FIRST_Y + 3*ROW_H/2 && py < FIRST_Y + 5*ROW_H/2) return car_audio_action(s);
    if (py >= DEVICES_Y - 40 && py < DEVICES_Y + 40) {
        if (px >= SEARCH_X-SEARCH_W/2-10 && px < SEARCH_X+SEARCH_W/2+10) {
            if (searching(s)) return SETTINGS_CANCEL_SEARCH;
            if (can_discover(s)) return SETTINGS_DISCOVER;
        }
        if (s->page && px >= PREVIOUS_X-40 && px < PREVIOUS_X+40) return SETTINGS_PREVIOUS;
        if (s->page + 1 < pages(s) && px >= NEXT_X-40 && px < NEXT_X+40) return SETTINGS_NEXT;
    }
    if (py >= LIST_Y && py < LIST_Y + device_rows(s) * DEVICE_ROW_H) {
        int row = (int)(py - LIST_Y) / DEVICE_ROW_H;
        size_t index = s->page * SETTINGS_ROWS + row;
        const PairedDevices *list = visible_devices(s);
        if (index < list->count) {
            const PairedDevice *d = &list->items[index];
            if (searching(s)) {
                if (px >= FORGET_X-92 && px < FORGET_X+92)
                    return can_pair(s, d) ? SETTINGS_PAIR + row : SETTINGS_DISABLED;
                return SETTINGS_NONE;
            }
            if (s->drive>=0 && (d->flags & DEVICE_IAP) && px>=425 && px<560)
                return SETTINGS_AUTO_LINK+row;
            if (s->drive>=0 && px>=565 && px<702) return SETTINGS_PRIMARY+row;
            if (px >= CONNECT_X-86 && px < CONNECT_X+86)
                return can_connect(s, d) || switching_possible(s,d) ? SETTINGS_CONNECT + row : SETTINGS_DISABLED;
            if (px >= FORGET_X-92 && px < FORGET_X+92)
                return can_forget(d) ? SETTINGS_FORGET + row : SETTINGS_DISABLED;
        }
    }
    return SETTINGS_NONE;
}

void settings_activate(AllPlaySettings *s, SettingsAction action) {
    if (settings_home_visible(s)) {
        if (action == SETTINGS_PHONES) action=SETTINGS_TAB+PANEL_PHONES;
        if (action>=SETTINGS_TAB && action<SETTINGS_THEME)
            settings_activate(s, SETTINGS_OPEN);
        if (action == SETTINGS_RESUME) {
            if (s->live.paused) drive_action(s, action);
            return;
        }
    }
    if (action==SETTINGS_AUTO_OPEN) {
        s->prefs.auto_open=!s->prefs.auto_open;
        drive_save(s);
        return;
    }
    if (action==SETTINGS_QR) { s->qr=false; return; }
    if (action==SETTINGS_REVEAL) {
        s->reveal=!s->reveal;
        s->reveal_until=now_ms()+30000;
        return;
    }
    if (action==SETTINGS_QUICK) {
        if (!s->open) settings_activate(s,SETTINGS_OPEN);
        if (s->drive>=0 && !searching(s) && !s->confirm_id[0]) {
            s->quick=true;
            s->tab=PANEL_HOME;
            s->scroll_y=0;
        }
        return;
    }
    if (s->quick && action>=SETTINGS_TAB && action<SETTINGS_THEME) {
        if (s->confirm_id[0]) return;
        if (searching(s)) end_search(s,true);
        s->update_open=false; s->update_confirm=SETTINGS_NONE;
        s->tab=(PanelPage)(action-SETTINGS_TAB);
        s->reveal=s->qr=false;
        s->notice=NULL;
        s->page=0;
        if (s->tab!=PANEL_HOTSPOT) settings_clear_hotspot_info(s);
        return;
    }
    if (s->quick && action>=SETTINGS_THEME && action<SETTINGS_PRIMARY) {
        drive_action(s,action);
        return;
    }
    if (action>=SETTINGS_AUTO_LINK && action<SETTINGS_CONNECT) {
        size_t i=s->page*SETTINGS_ROWS+action-SETTINGS_AUTO_LINK;
        if (i>=s->devices.count || searching(s)) return;
        const PairedDevice *d=&s->devices.items[i];
        if (!(d->flags & DEVICE_IAP)) return;
        bool automatic=d->flags & DEVICE_MANUAL_ONLY;
        bool sent=phone_request(s,d,automatic?"enable":"manual");
        s->notice=sent ? "已请求更改自动回连，保留原车配对" : "请求发送失败，请重试";
        s->notice_until=now_ms()+3000;
        return;
    }
    if (action>=SETTINGS_PRIMARY && action<SETTINGS_PRIMARY_END) {
        size_t i=s->page*SETTINGS_ROWS+action-SETTINGS_PRIMARY;
        if (i>=s->devices.count || searching(s)) return;
        const PairedDevice *d=&s->devices.items[i];
        bool prefer=strcmp(d->id,s->prefs.primary) || strcmp(s->prefs.adapter,s->devices.adapter);
        if (phone_request(s,d,prefer?"prefer":"normal")) {
            strcpy(s->prefs.primary,prefer?d->id:"");
            strcpy(s->prefs.adapter,s->devices.adapter);
            s->next_primary=now_ms()+60000;
            drive_save(s);
        }
        return;
    }
    if (action == SETTINGS_DISCOVER || (action >= SETTINGS_PAIR && action < SETTINGS_PAIR + SETTINGS_ROWS)) {
        // A new snapshot can arrive between the last repaint and release.
        // As on a refresh during a press, discard a stale row selection.
        s->next_refresh = 0;
        if (settings_refresh(s) || s->confirm_id[0] || !can_discover(s)) return;
        if (action == SETTINGS_DISCOVER) {
            if (searching(s)) return;
            if (ask_allplay_rootd("discover", s->devices.adapter)) {
                settings_clear_hotspot_info(s);
                s->scroll_y = 0;
                strcpy(s->search.phones.adapter, s->devices.adapter);
                s->search.hci = s->radios.hci;
                s->search.wait_until = now_ms() + 5000;
                s->search.previous_page = s->page;
                s->page = 0;
                s->notice = NULL;
                return;
            }
        } else {
            size_t index = s->page * SETTINGS_ROWS + (action - SETTINGS_PAIR);
            if (!searching(s) || index >= s->search.phones.count) return;
            const PairedDevice *d = &s->search.phones.items[index];
            if (!can_pair(s, d)) return;
            if (phone_request(s, d, "pair")) {
                strcpy(s->search.requested, d->id);
                s->notice = NULL;
                return;
            }
        }
        s->notice = "请求发送失败，请稍后重试";
        s->notice_until = now_ms() + 3500;
        return;
    }
    if (action >= SETTINGS_CONNECT && action < SETTINGS_FORGET + SETTINGS_ROWS) {
        if (searching(s)) return;
        bool forget = action >= SETTINGS_FORGET;
        int row = action - (forget ? SETTINGS_FORGET : SETTINGS_CONNECT);
        size_t index = s->page * SETTINGS_ROWS + row;
        if (index >= s->devices.count || s->confirm_id[0]) return;
        const PairedDevice *d = &s->devices.items[index];
        if (forget && can_forget(d)) {
            settings_clear_hotspot_info(s);
            strcpy(s->confirm_id, d->id);
        } else if (!forget && switching_possible(s,d)) {
            strcpy(s->pending_phone,d->id);
            strcpy(s->pending_adapter,s->devices.adapter);
            s->switch_until=now_ms()+15000;
            printf("session %d 0\n",s->live.paused ? 0 : 2);
            s->notice="正在切换，等待当前连接结束";
            s->notice_until=s->switch_until;
        } else if (!forget && can_connect(s, d)) device_request(s, d, false);
        return;
    }
    switch (action) {
    case SETTINGS_OPEN:
        s->quick=s->drive>=0;
        s->tab=PANEL_HOME;
        s->reveal=s->qr=false;
        s->open = true;
        s->next_refresh = 0;
        settings_refresh(s);
        s->confirm_id[0] = 0;
        s->notice = NULL;
        s->page = 0;
        s->scroll_y = 0;
        break;
    case SETTINGS_CANCEL_SEARCH: end_search(s, true); break;
    case SETTINGS_BACK:
        if (s->update_open) { s->update_open=false; s->update_confirm=SETTINGS_NONE; break; }
        if (s->quick && searching(s)) { end_search(s,true); break; }
        s->quick=s->reveal=s->qr=false;
        s->scroll_y = 0;
        if (searching(s)) end_search(s, true);
        else {
            settings_clear_hotspot_info(s);
            s->open = false;
        }
        break;
    case SETTINGS_STATS: s->show_stats = !s->show_stats; break;
    case SETTINGS_BLUETOOTH:
        end_search(s, true);
        toggle(s, &s->bluetooth, "bluetooth");
        break;
    case SETTINGS_HOTSPOT:
        settings_clear_hotspot_info(s);
        toggle(s, &s->hotspot, "hotspot");
        break;
    case SETTINGS_FIXED_SIZE:
    case SETTINGS_AUTO_RESTORE:
    case SETTINGS_DELAY_DECREASE:
    case SETTINGS_DELAY_INCREASE:
        if (!s->native || !s->open || searching(s) || s->confirm_id[0]) break;
        if (action == SETTINGS_FIXED_SIZE) s->fixed_size = !s->fixed_size;
        if (action == SETTINGS_AUTO_RESTORE) s->auto_restore = !s->auto_restore;
        if (action == SETTINGS_DELAY_DECREASE && s->restore_seconds > ALLPLAY_RESTORE_MIN_SECONDS)
            --s->restore_seconds;
        if (action == SETTINGS_DELAY_INCREASE && s->restore_seconds < ALLPLAY_RESTORE_MAX_SECONDS)
            ++s->restore_seconds;
        drive_save_options(s);
        break;
    case SETTINGS_GEOFENCE:
        if (!s->native || !s->open || searching(s) || s->confirm_id[0]) break;
        s->geofence_error = NULL;
        s->geofence = !s->geofence;
        break;
    case SETTINGS_CAR_AUDIO_ON:
    case SETTINGS_CAR_AUDIO_OFF: {
        if (!s->open || searching(s) || s->confirm_id[0]) break;
        long long now = now_ms();
        refresh_switches(s, now);
        if (action != car_audio_action(s)) break;
        bool sent = ask_allplay_rootd("car-audio", action == SETTINGS_CAR_AUDIO_ON ? "on" : "off");
        s->car_audio.wait_until = sent ? now + 3000 : 0;
        s->car_audio.error = sent ? NULL : "发送失败，请重试";
        break;
    }
    case SETTINGS_VA_BLOCK_ON:
    case SETTINGS_VA_BLOCK_OFF:
    case SETTINGS_SIM_SHARE_ON:
    case SETTINGS_SIM_SHARE_OFF: {
        if (!s->open || searching(s) || s->confirm_id[0]) break;
        long long now = now_ms();
        refresh_switches(s, now);
        bool sim = action == SETTINGS_SIM_SHARE_ON || action == SETTINGS_SIM_SHARE_OFF;
        if (action != confirmed_action(s, sim)) break;
        ConfirmedSwitch *control = sim ? &s->sim_share : &s->va_block;
        bool sent = ask_allplay_rootd(sim ? "sim-share" : "va-block", control->state ? "off" : "on");
        if (sim && sent) settings_clear_hotspot_info(s);
        control->wait_until = sent ? now + 3000 : 0;
        control->error = sent ? NULL : "发送失败，请重试";
        break;
    }
    case SETTINGS_PREVIOUS: if (s->page) --s->page; break;
    case SETTINGS_NEXT: if (s->page + 1 < pages(s)) ++s->page; break;
    case SETTINGS_KEEP: s->confirm_id[0] = 0; break;
    case SETTINGS_CONFIRM: {
        const PairedDevice *d = confirmation(s);
        if (d) device_request(s, d, true);
        s->confirm_id[0] = 0;
        break;
    }
    default: break;
    }
}

// Shared light palette for the settings page, device list and confirmation.
enum {
    PAGE_BG = 0xf4f5f6, SURFACE = 0xffffff, SUBTLE = 0xedeef0,
    INK = 0x202124, SECONDARY = 0x666a70, SECTION = 0x44474c,
    ICON = 0x41454b, DIVIDER = 0xe6e7e9, MUTED = 0x85888d,
    CONNECTED = 0x18a058, PENDING = 0xd58a15, FAILED = 0xd64545
};

static bool dark_palette;
static void color(cairo_t *c, unsigned rgb) {
    if (dark_palette) {
        switch (rgb) {
        case PAGE_BG: rgb=0x101214; break;
        case SURFACE: rgb=0x202326; break;
        case SUBTLE: rgb=0x32373d; break;
        case INK: rgb=0xf3f5f8; break;
        case ICON: case SECTION: rgb=0xdce1e8; break;
        case SECONDARY: rgb=0xb2bbc7; break;
        case DIVIDER: rgb=0x383d43; break;
        case MUTED: rgb=0x9ca6b2; break;
        case 0xe5f5eb: rgb=0x173f34; break;
        case 0x117440: case CONNECTED: rgb=0x66e1ad; break;
        case 0xffeeee: rgb=0x45292d; break;
        case 0xb52d2d: case FAILED: rgb=0xff9999; break;
        }
    }
    cairo_set_source_rgb(c, (rgb >> 16) / 255., ((rgb >> 8) & 255) / 255., (rgb & 255) / 255.);
}

static void disc(cairo_t *c, double x, double y, double r, unsigned rgb) {
    color(c, rgb);
    cairo_arc(c, x, y, r, 0, tau);
    cairo_fill(c);
}

static void label(cairo_t *c, const char *text, int x, int y, int size, bool bold, unsigned rgb) {
    color(c, rgb);
    cairo_select_font_face(c, "Noto Sans CJK SC", CAIRO_FONT_SLANT_NORMAL,
                           bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(c, size);
    cairo_font_extents_t ext;
    cairo_font_extents(c, &ext);
    cairo_move_to(c, x, y + (ext.ascent - ext.descent) / 2);
    cairo_show_text(c, text);
    cairo_new_path(c);
}

static void gear_icon(cairo_t *c, int x, int y, double scale) {
    cairo_save(c);
    cairo_translate(c, x, y);
    cairo_scale(c, scale, scale);
    cairo_set_line_width(c, 3.5);
    for (int i = 0; i < 8; ++i) {
        cairo_rotate(c, tau/8);
        cairo_line_to(c, 16, -6);
        cairo_line_to(c, 21, -4);
        cairo_line_to(c, 21, 4);
        cairo_line_to(c, 16, 6);
    }
    cairo_close_path(c);
    cairo_new_sub_path(c);
    cairo_arc(c, 0, 0, 7, 0, tau);
    cairo_stroke(c);
    cairo_restore(c);
}

static void width_icon(cairo_t *c, int x, int y, bool wide) {
    cairo_set_line_width(c, 3);
    for (int i = 0; i < 4; ++i) {
        int dx = (i & 1) ? 1 : -1, dy = (i & 2) ? 1 : -1;
        int r = wide ? 5 : 15, end = wide ? 15 : 5;
        cairo_move_to(c, x + dx*end, y + dy*r);
        cairo_line_to(c, x + dx*r, y + dy*r);
        cairo_line_to(c, x + dx*r, y + dy*end);
    }
    cairo_stroke(c);
}

static void toolbar(cairo_t *c, const AllPlaySettings *s) {
    const SettingsBar bar = s->bar;
    const unsigned ink = s->status_page ? INK : 0xffffff;
    int w = bar.w, h = bar.h;
    if (bar.position == SETTINGS_CORNER) {
        color(c, ink);
        gear_icon(c, w/2, h/2, 1);
        return;
    }

    const bool rail = bar.position == SETTINGS_RAIL;
    const bool controls = s->layout_flags & ALLPLAY_CONTROLS;
    const SettingsAction action = width_action(s->layout_flags);
    for (int i = 0; i <= (int)controls; ++i) {
        bool resize = controls && i == 0;
        int cx = rail ? w/2 : STRIP_STEP/2 + i*STRIP_STEP;
        int cy = rail ? RAIL_STEP/2 + i*RAIL_STEP : h/2;
        int ix = cx - (rail ? 0 : 35), iy = cy - (rail ? 13 : 0);
        if (resize) {
            color(c, action == SETTINGS_DISABLED ? 0x999999 : ink);
            width_icon(c, ix, iy, action == SETTINGS_SHRINK);
        } else {
            color(c, ink);
            gear_icon(c, ix, iy, .78);
        }
        const char *text = resize ? (action == SETTINGS_SHRINK ? "收窄" : "全屏") : "设置";
        carplay_label(c, text, cx + (rail ? 0 : 19), cy + (rail ? 19 : 0), rail ? 19 : 24, true);
    }
}

static void arrow(cairo_t *c, int x, int y, int dx, bool active) {
    color(c, active ? INK : 0xbabdc2);
    cairo_set_line_width(c, 4);
    cairo_move_to(c, x - dx/2, y - 12);
    cairo_line_to(c, x + dx/2, y);
    cairo_line_to(c, x - dx/2, y + 12);
    cairo_stroke(c);
}

static void divider(cairo_t *c, int y) {
    color(c, DIVIDER);
    cairo_rectangle(c, 188, y, PAGE_W - MARGIN - 220, 1);
    cairo_fill(c);
}

static void draw_switch(cairo_t *c, int y, bool on) {
    carplay_rounded(c, SWITCH_X, y, 96, 54, 27);
    color(c, on ? 0x21b667 : 0xc7c9cd);
    cairo_fill(c);
    disc(c, SWITCH_X + (on ? 21 : -21), y, 22, SURFACE);
}

static void wireless_row(cairo_t *c, bool bluetooth, const AllPlaySettings *s) {
    const SettingsSwitch *state = bluetooth ? &s->bluetooth : &s->hotspot;
    int y = bluetooth ? FIRST_Y : FIRST_Y + ROW_H;
    cairo_save(c);
    cairo_translate(c, 128, y);
    color(c, PAGE_BG);
    carplay_rounded(c, 0, 0, 66, 66, 18);
    cairo_fill(c);
    color(c, ICON);
    cairo_set_line_width(c, 3.5);
    if (bluetooth) {
        cairo_move_to(c, -10, -10);
        cairo_line_to(c, 11, 9);
        cairo_line_to(c, 0, 19);
        cairo_line_to(c, 0, -19);
        cairo_line_to(c, 11, -9);
        cairo_line_to(c, -10, 10);
        cairo_stroke(c);
    } else {
        for (int r = 12; r <= 28; r += 8) {
            cairo_arc(c, 0, 14, r, -.375*tau, -.125*tau);
            cairo_stroke(c);
        }
        disc(c, 0, 13, 3, ICON);
    }
    cairo_restore(c);
    label(c, bluetooth ? "投屏蓝牙" : "Wi-Fi 热点", 188, y-18, 30, true, INK);
    label(c, bluetooth ? "开启后，已配对的 iPhone 靠近时自动重连" : "为无线投屏提供网络连接",
          188, y+23, 22, false, SECONDARY);
    const RootdRadios r = s->radios;
    char name[40];
    const char *detail = "设备状态未知";
    bool error = false;
    if (bluetooth) {
        if (r.hci == HCI_MISSING) {
            detail = "无可用蓝牙设备";
            error = true;
        } else if (r.hci >= 0) {
            const char *seat = r.role == ADAPTER_REAR ? "后排 · " :
                               r.role == ADAPTER_FRONT ? "前排 · " : "";
            snprintf(name, sizeof name, "%shci%d", seat, r.hci);
            detail = name;
        } else if (state->pending) {
            detail = state->starting ? "正在识别蓝牙设备" : NULL;
        }
    } else {
        switch (r.wifi) {
        case WIFI_MISSING: detail = "无可用热点设备"; error = true; break;
        case WIFI_NO_LINK: detail = "热点接口未就绪"; error = true; break;
        case WIFI_STANDBY: detail = "热点待机"; break;
        case WIFI_READY: detail = "热点已就绪"; break;
        case WIFI_STARTING: detail = "热点准备中"; break;
        case WIFI_UNKNOWN: break;
        }
    }
    if (state->pending) {
        const char *progress = state->starting && r.hci != HCI_MISSING ? "服务启动中" : "切换中";
        label(c, progress, SWITCH_X-178, y-14, 22, false, SECONDARY);
    } else if (state->unknown && (bluetooth ? r.hci != HCI_UNKNOWN : r.wifi != WIFI_UNKNOWN)) {
        label(c, "状态未知", SWITCH_X-178, y-14, 22, false, SECONDARY);
    }
    draw_switch(c, y-14, state->on);
    color(c, error ? FAILED : SECONDARY);
    if (!bluetooth && r.wifi == WIFI_READY && s->network.ifname[0]) {
        // Center short endpoints under the track. Longer names can use the
        // space to its left, keeping the final IPv4 octet inside the card.
        snprintf(name, sizeof name, "%s · %s", s->network.ifname, s->network.ip);
        cairo_select_font_face(c, "Noto Sans CJK SC", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(c, 18);
        cairo_text_extents_t ext;
        cairo_text_extents(c, name, &ext);
        double right = PAGE_W - MARGIN - 18;
        double center = SWITCH_X;
        if (center + ext.width / 2 > right) center = right - ext.width / 2;
        carplay_label(c, name, center, y+29, 18, false);
    } else if (detail) {
        carplay_label(c, detail, SWITCH_X, y+29, 19, false);
    }
}

static void car_audio_row(cairo_t *c, const AllPlaySettings *s) {
    const int y = FIRST_Y + 2 * ROW_H;
    cairo_save(c);
    cairo_translate(c, 128, y);
    color(c, PAGE_BG);
    carplay_rounded(c, 0, 0, 66, 66, 18);
    cairo_fill(c);
    color(c, ICON);
    cairo_set_line_width(c, 3.5);
    cairo_move_to(c, -17, -7);
    cairo_line_to(c, -7, -7);
    cairo_line_to(c, 6, -18);
    cairo_line_to(c, 6, 18);
    cairo_line_to(c, -7, 7);
    cairo_line_to(c, -17, 7);
    cairo_close_path(c);
    cairo_stroke(c);
    cairo_arc(c, 6, 0, 11, -.28*tau, .28*tau);
    cairo_stroke(c);
    cairo_arc(c, 6, 0, 20, -.25*tau, .25*tau);
    cairo_stroke(c);
    cairo_restore(c);
    label(c, "蓝牙连接时，音频在车机播放", 188, y - 18, 30, true, INK);
    label(c, "关闭后投屏保持连接，车机不播放声音", 188, y + 23, 22, false, SECONDARY);
    if (s->car_audio.state < 0) {
        color(c, MUTED);
        carplay_label(c, "不可用", SWITCH_X, y - 14, 22, false);
        return;
    }
    if (s->car_audio.wait_until)
        label(c, "切换中", SWITCH_X - 178, y - 14, 22, false, SECONDARY);
    else if (s->car_audio.error)
        label(c, s->car_audio.error, SWITCH_X - 280, y - 14, 21, false, FAILED);
    draw_switch(c, y - 14, s->car_audio.state > 0);
}

static void phone(cairo_t *c, int x, int y, double scale) {
    cairo_save(c);
    cairo_translate(c, x, y);
    cairo_scale(c, scale, scale);
    color(c, ICON);
    cairo_set_line_width(c, 3);
    carplay_rounded(c, 0, 0, 26, 42, 6);
    cairo_move_to(c, -4, 15);
    cairo_line_to(c, 4, 15);
    cairo_stroke(c);
    cairo_restore(c);
}

static void device_name(cairo_t *c, const PairedDevice *d, int x, int y, int width, bool center) {
    // Keep long UTF-8 aliases clear of the buttons, including in the prompt.
    cairo_save(c);
    cairo_rectangle(c, center ? x - width/2 : x, y-22, width, 44);
    cairo_clip(c);
    char name[sizeof d->name + 3];
    strcpy(name, d->name);
    size_t len = strlen(name);
    cairo_select_font_face(c, "Noto Sans CJK SC", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(c, 28);
    cairo_text_extents_t ext;
    while (len) {
        cairo_text_extents(c, name, &ext);
        if (ext.width <= width) break;
        do --len; while (len && ((unsigned char)name[len] & 0xc0) == 0x80);
        strcpy(name + len, "…");
    }
    if (center) {
        color(c, INK);
        carplay_label(c, name, x, y, 28, true);
    } else label(c, name, x, y, 28, true, INK);
    cairo_restore(c);
}

static void button(cairo_t *c, int x, int y, int w, int h, const char *title,
                   unsigned bg, unsigned fg, bool enabled) {
    color(c, enabled ? bg : SUBTLE);
    carplay_rounded(c, x, y, w, h, h/2);
    cairo_fill(c);
    color(c, enabled ? fg : MUTED);
    carplay_label(c, title, x, y, 24, true);
}

static void device_row(cairo_t *c, const AllPlaySettings *s, const PairedDevice *d, int y) {
    const unsigned f = d->flags;
    bool scan = searching(s);
    bool waiting = scan && ((f & DEVICE_CONNECTING) || !strcmp(s->search.requested, d->id));
    bool eligible = scan && can_pair(s, d);
    const char *status = "未连接";
    unsigned tint = 0x96999e;
    if (scan) {
        status = waiting ? "等待 iPhone 确认" : (f & DEVICE_BLOCKED) ? "蓝牙已阻止" :
                 eligible ? "可配对" : "暂不可配对";
        if (waiting) tint = PENDING;
        else if (f & DEVICE_BLOCKED) tint = FAILED;
    } else if (f & DEVICE_ACTIVE) {
        status = "投屏已连接";
        tint = CONNECTED;
    } else if (f & DEVICE_REMOVING) {
        status = "正在取消配对";
        tint = PENDING;
    } else if (f & DEVICE_BLOCKED) {
        status = "蓝牙已阻止";
        tint = FAILED;
    } else if (f & DEVICE_CONNECTING) {
        status = "正在连接投屏";
        tint = PENDING;
    } else if (f & DEVICE_CONNECTED) {
        status = "蓝牙已连接";
        tint = 0x4d796d;
    }
    const char *detail = "";
    if (!scan) {
        if (f & DEVICE_ACTIVE) detail = s->drive>=0 ? "" : " · 请先结束投屏再取消配对";
        else if (f & (DEVICE_REMOVE_FAILED | DEVICE_CONNECT_FAILED)) {
            detail = f & DEVICE_REMOVE_FAILED ? " · 取消配对失败" : " · 投屏连接失败";
            tint = FAILED;
        } else if (!(f & DEVICE_IAP)) detail = " · 无车载投屏服务";
    }

    color(c, PAGE_BG);
    carplay_rounded(c, 128, y, 66, 66, 18);
    cairo_fill(c);
    phone(c, 128, y, .88);
    device_name(c,d,188,y-20,s->drive>=0 && !scan ? 226 : 504,false);
    disc(c, 193, y+21, 5, tint);
    char line[160];
    snprintf(line, sizeof line, "%s  ·  %.2s:%.2s%s", status, d->id+12, d->id+15, detail);
    label(c, line, 208, y+21, 21, false, SECONDARY);
    if (scan) {
        button(c, FORGET_X, y, 168, 66, waiting ? "等待确认" : "配对", 0xe5f5eb, 0x117440, eligible);
        return;
    }
    if (s->drive>=0) {
        if (d->flags & DEVICE_IAP) {
            bool manual=(d->flags & DEVICE_MANUAL_ONLY)!=0;
            button(c,492,y,130,62,manual?"仅手动":"自动连",manual?SUBTLE:0xe5f5eb,
                   manual?INK:0x117440,true);
        }
        bool primary=!strcmp(d->id,s->prefs.primary) && !strcmp(s->prefs.adapter,s->devices.adapter);
        button(c,634,y,132,62,primary?"主力手机":"设主力",primary?0xe5f5eb:SUBTLE,primary?0x117440:INK,true);
    }
    const char *connect = switching_possible(s,d) ? "切换" : f & DEVICE_ACTIVE ? "已连接" : f & DEVICE_CONNECTING ? "连接中" : "连接";
    button(c, CONNECT_X, y, 156, 66, connect, 0xe5f5eb, 0x117440, can_connect(s,d) || switching_possible(s,d));
    button(c, FORGET_X, y, 168, 66, "取消配对", 0xffeeee, 0xb52d2d, can_forget(d));
}

static void confirm_forget(cairo_t *c, const PairedDevice *d) {
    cairo_set_source_rgba(c, .08, .08, .09, .26);
    cairo_paint(c);
    color(c, SURFACE);
    carplay_rounded(c, PAGE_W/2, PAGE_H/2, 758, 364, 32);
    cairo_fill(c);
    color(c, INK);
    carplay_label(c, "取消与这台设备的配对？", PAGE_W/2, PAGE_H/2 - 124, 32, true);
    device_name(c, d, PAGE_W/2, PAGE_H/2 - 62, 652, true);
    char address[DEVICE_ID_SIZE];
    strcpy(address, d->id);
    for (char *p = address; *p; ++p) if (*p == '_') *p = ':';
    color(c, SECONDARY);
    carplay_label(c, address, PAGE_W/2, PAGE_H/2 - 20, 21, false);
    carplay_label(c, "车机会移除此设备，以后连接需要重新配对。", PAGE_W/2, PAGE_H/2 + 25, 23, false);
    button(c, KEEP_X, CONFIRM_Y, 306, 80, "保留配对", SUBTLE, INK, true);
    button(c, CONFIRM_X, CONFIRM_Y, 306, 80, "确认取消配对", 0xc83535, 0xffffff, true);
}

static void begin_advanced_icon(cairo_t *c, int y) {
    cairo_save(c);
    cairo_translate(c, 128, y);
    color(c, PAGE_BG);
    carplay_rounded(c, 0, 0, 60, 60, 17);
    cairo_fill(c);
    color(c, ICON);
    cairo_set_line_width(c, 3);
}

static void draw_confirmed_switch(cairo_t *c, int y, const ConfirmedSwitch *control) {
    if (control->state < 0) {
        color(c, MUTED);
        carplay_label(c, "不可用", SWITCH_X, y, 22, false);
        return;
    }
    if (control->wait_until)
        label(c, "切换中", SWITCH_X - 154, y, 22, false, SECONDARY);
    else if (control->error)
        label(c, control->error, SWITCH_X - 230, y, 21, false, FAILED);
    draw_switch(c, y, control->state > 0);
}

static void draw_va_block(cairo_t *c, const AllPlaySettings *s, int y) {
    begin_advanced_icon(c, y);
    cairo_move_to(c, 0, -18);
    cairo_line_to(c, 15, -12);
    cairo_curve_to(c, 15, 3, 14, 11, 0, 19);
    cairo_curve_to(c, -14, 11, -15, 3, -15, -12);
    cairo_close_path(c);
    cairo_move_to(c, -6, -1);
    cairo_line_to(c, 6, -1);
    cairo_stroke(c);
    cairo_restore(c);
    label(c, "屏蔽 OTA 更新", 188, y, 30, true, INK);
    draw_confirmed_switch(c, y, &s->va_block);
}

static void hotspot_detail(cairo_t *c, int y, const char *title, const char *value) {
    label(c, title, 188, y, 21, false, SECONDARY);
    // The preceding label selected the same typeface and size. Fit even
    // a 64-character value without ellipsis or a formatted password copy.
    cairo_text_extents_t ext;
    cairo_text_extents(c, value, &ext);
    double width = ext.x_bearing + ext.width;
    double room = PAGE_W - MARGIN - 40 - 300;
    cairo_save(c);
    cairo_translate(c, 300, y);
    if (width > room) cairo_scale(c, room / width, 1);
    label(c, value, 0, 0, 21, false, INK);
    cairo_restore(c);
}

static void draw_sim_share(cairo_t *c, const AllPlaySettings *s, int y) {
    begin_advanced_icon(c, y);
    cairo_move_to(c, -14, -18);
    cairo_line_to(c, 4, -18);
    cairo_line_to(c, 14, -8);
    cairo_line_to(c, 14, 18);
    cairo_line_to(c, -14, 18);
    cairo_close_path(c);
    cairo_stroke(c);
    carplay_rounded(c, 0, 4, 15, 14, 3);
    cairo_move_to(c, 0, -3);
    cairo_line_to(c, 0, 11);
    cairo_stroke(c);
    cairo_restore(c);
    label(c, "热点共享 SIM 流量", 188, y-15, 28, true, INK);
    label(c, "连接热点的设备上网时会消耗车载流量", 188, y+18, 21, false, SECONDARY);
    if (hotspot_info_height(s)) {
        hotspot_detail(c, y+51, "热点名称", s->hotspot_info.value.ssid);
        hotspot_detail(c, y+82, "热点密码", s->reveal ? s->hotspot_info.value.password : "••••••••    轻触显示");
    }
    draw_confirmed_switch(c, y, &s->sim_share);
    if (s->sim_share.wait_until || s->sim_share.error) return;
    const char *status;
    unsigned tint = PENDING;
    switch (s->sim_share.state) {
    case SIM_SHARE_WAIT_AP: status = "等待热点"; break;
    case SIM_SHARE_WAIT_CELL: status = "等待蜂窝网络"; break;
    case SIM_SHARE_ACTIVE: status = "共享中"; tint = CONNECTED; break;
    case SIM_SHARE_ERROR: status = "配置异常"; tint = FAILED; break;
    default: return;
    }
    disc(c, SWITCH_X - 222, y, 5, tint);
    label(c, status, SWITCH_X - 206, y, 22, false, tint == FAILED ? FAILED : SECONDARY);
}

static void draw_geofence(cairo_t *c, const AllPlaySettings *s, int y) {
    begin_advanced_icon(c, y);
    cairo_arc(c, 0, -5, 12, 0, tau);
    cairo_stroke(c);
    cairo_arc(c, 0, -5, 4, 0, tau);
    cairo_stroke(c);
    cairo_move_to(c, -9, 4);
    cairo_line_to(c, 0, 18);
    cairo_line_to(c, 9, 4);
    cairo_stroke(c);
    cairo_restore(c);
    label(c, "解除服务模式地理围栏", 188, y, 30, true, INK);
    if (s->geofence_error)
        label(c, s->geofence_error, SWITCH_X - 310, y, 21, false, FAILED);
    draw_switch(c, y, s->geofence && s->geofence_hook != ALLPLAY_HOOK_FAILED);
}

static void draw_fixed_size(cairo_t *c, const AllPlaySettings *s, int y) {
    begin_advanced_icon(c, y);
    carplay_rounded(c, 0, 0, 40, 34, 5);
    cairo_stroke(c);
    cairo_arc(c, 0, -3, 5, tau/2, tau);
    cairo_line_to(c, 5, 0);
    cairo_line_to(c, -5, 0);
    cairo_close_path(c);
    cairo_stroke(c);
    carplay_rounded(c, 0, 5, 17, 11, 2);
    cairo_fill(c);
    cairo_restore(c);
    label(c, "固定窗口大小", 188, y - 13, 30, true, INK);
    label(c, "关闭自适应缩放窗口缩放，保持手动选择", 188, y + 18, 21, false, SECONDARY);
    draw_switch(c, y, s->fixed_size);
}

static void draw_auto_restore(cairo_t *c, const AllPlaySettings *s, int y) {
    begin_advanced_icon(c, y);
    carplay_rounded(c, 0, 0, 38, 30, 5);
    cairo_stroke(c);
    cairo_move_to(c, -4, -8);
    cairo_line_to(c, 8, 0);
    cairo_line_to(c, -4, 8);
    cairo_close_path(c);
    cairo_fill(c);
    cairo_restore(c);
    label(c, "上车自动恢复窗口", 188, y, 30, true, INK);
    draw_switch(c, y, s->auto_restore);
}

static void delay_button(cairo_t *c, int x, int y, bool plus, bool enabled) {
    disc(c, x, y, 32, enabled ? 0xe5f5eb : SUBTLE);
    color(c, enabled ? 0x117440 : MUTED);
    cairo_set_line_width(c, 3.5);
    cairo_move_to(c, x-12, y);
    cairo_line_to(c, x+12, y);
    if (plus) {
        cairo_move_to(c, x, y-12);
        cairo_line_to(c, x, y+12);
    }
    cairo_stroke(c);
}

static void draw_restore_delay(cairo_t *c, const AllPlaySettings *s, int y) {
    begin_advanced_icon(c, y);
    cairo_arc(c, 0, 0, 18, 0, tau);
    cairo_stroke(c);
    cairo_move_to(c, 0, -10);
    cairo_line_to(c, 0, 0);
    cairo_line_to(c, 8, 5);
    cairo_stroke(c);
    cairo_restore(c);
    label(c, "恢复全屏延时", 188, y, 30, true, INK);
    delay_button(c, DELAY_X-DELAY_STEP, y, false, s->restore_seconds > ALLPLAY_RESTORE_MIN_SECONDS);
    delay_button(c, DELAY_X+DELAY_STEP, y, true, s->restore_seconds < ALLPLAY_RESTORE_MAX_SECONDS);
    char seconds[24];
    snprintf(seconds, sizeof seconds, "%u 秒", s->restore_seconds);
    color(c, INK);
    carplay_label(c, seconds, DELAY_X, y, 28, true);
}

static void advanced_settings(cairo_t *c, const AllPlaySettings *s) {
    int top = advanced_top(s), height = advanced_height(s);
    label(c, "高级功能", MARGIN, top - ADVANCED_HEADER_H/2, 26, true, SECTION);
    color(c, SURFACE);
    carplay_rounded(c, PAGE_W/2, top + height/2, PAGE_W - 2*MARGIN, height, 28);
    cairo_fill(c);
    draw_va_block(c, s, top + ADVANCED_ROW_H/2);
    top += ADVANCED_ROW_H;
    divider(c, top);
    draw_sim_share(c, s, top + ADVANCED_ROW_H/2);
    if (!s->native) return;
    top += ADVANCED_ROW_H + hotspot_info_height(s);
    divider(c, top);
    draw_fixed_size(c, s, top + ADVANCED_ROW_H/2);
    top += ADVANCED_ROW_H;
    divider(c, top);
    draw_auto_restore(c, s, top + ADVANCED_ROW_H/2);
    top += ADVANCED_ROW_H;
    divider(c, top);
    draw_restore_delay(c, s, top + ADVANCED_ROW_H/2);
    top += ADVANCED_ROW_H;
    divider(c, top);
    draw_geofence(c, s, top + ADVANCED_ROW_H/2);
}

static void devices(cairo_t *c, const AllPlaySettings *s) {
    const PairedDevices *list = visible_devices(s);
    bool scan = searching(s);
    bool failed = scan && !s->search.wait_until && !list->ready && !list->count;
    bool waiting = scan && !failed && (s->search.requested[0] || (!list->ready && list->count));
    label(c, scan ? "搜索新手机" : "已配对的设备", MARGIN, DEVICES_Y, 26, true, SECTION);
    const char *hint = s->notice;
    if (scan) {
        if (!hint) hint = waiting ? "等待 iPhone 确认" : failed ? "请返回后重试" : "搜索最长约 90 秒";
        button(c, SEARCH_X, DEVICES_Y, SEARCH_W, 60, waiting || failed ? "返回列表" : "取消搜索",
               SUBTLE, INK, true);
        color(c, SECONDARY);
        carplay_label(c, waiting ? "请在 iPhone 上确认配对并允许使用车载投屏。返回列表不会取消已发起的配对。" :
                      "让 iPhone 停留在「设置 → 蓝牙」页面。在车机上点「配对」，不要在手机上点车机。",
                      PAGE_W/2, PAGE_H-40, 22, false);
    } else {
        if (can_discover(s))
            button(c, SEARCH_X, DEVICES_Y, SEARCH_W, 60, "配对新手机", 0x117440, SURFACE, true);
        if (!hint && list->count && (!s->bluetooth.on || !s->hotspot.on))
            hint = "请打开蓝牙和热点后连接";
        else if (!hint && list->count && !list->ready)
            hint = "当前无法发起新连接";
    }
    if (hint) label(c, hint, 258, DEVICES_Y, 22, false, SECONDARY);
    if (pages(s) > 1) {
        char index[48];
        snprintf(index, sizeof index, "%zu / %zu", s->page + 1, pages(s));
        arrow(c, PREVIOUS_X, DEVICES_Y, -12, s->page > 0);
        arrow(c, NEXT_X, DEVICES_Y, 12, s->page + 1 < pages(s));
        color(c, SECONDARY);
        carplay_label(c, index, (PREVIOUS_X + NEXT_X)/2, DEVICES_Y, 22, false);
    }
    size_t first = s->page * SETTINGS_ROWS;
    int rows = device_rows(s);
    int center = PAGE_W/2, y = LIST_Y + rows * DEVICE_ROW_H/2;
    color(c, SURFACE);
    carplay_rounded(c, center, y, PAGE_W - 2*MARGIN, rows * DEVICE_ROW_H, 28);
    cairo_fill(c);
    if (!list->count) {
        disc(c, center, y-34, 58, PAGE_BG);
        phone(c, center, y-34, 1.5);
        color(c, SECTION);
        const char *title = s->devices_available ? "暂无已配对设备" : "暂时无法读取设备列表";
        const char *detail = can_discover(s) ? "点击「配对新手机」开始搜索" :
                             "请确认 投屏蓝牙已开启，稍后重试";
        if (scan) {
            title = failed ? (s->search.requested[0] ? "配对未成功" : "无法开始搜索") :
                    s->search.wait_until ? "正在启动搜索" : "正在搜索附近的手机";
            detail = failed ? "请返回列表后重新搜索" : "找到手机后，请核对设备名称和地址尾号";
        }
        carplay_label(c, title, center, y+53, 27, false);
        color(c, SECONDARY);
        carplay_label(c, detail, center, y+101, 22, false);
        return;
    }
    for (int i = 0; i < rows; ++i) {
        int top = LIST_Y + i * DEVICE_ROW_H;
        if (i) divider(c, top);
        device_row(c, s, &list->items[first + i], top + DEVICE_ROW_H/2);
    }
}

#include "projection_style.h"
#include "drive_panel.h"

// A one-shot, local response to contact. The rest of the page, including
// its glass and shadows, stays cached. Never sample the projected video.
bool settings_press_light(cairo_t *c, const AllPlaySettings *s, int w, int h, SettingsAction a, int x, int y) {
    if (!settings_home_visible(s) && !(s->open && s->quick && !s->qr && !s->confirm_id[0]))
        return false;
    double scale=page_scale(w,h);
    cairo_translate(c,(w-PAGE_W*scale)/2,(h-PAGE_H*scale)/2);
    cairo_scale(c,scale,scale);
    if (settings_home_visible(s) && (a==SETTINGS_PHONES || a==SETTINGS_RESUME)) {
        carplay_rounded(c,HOME_CENTER,HOME_ACTION_Y,home_button_width(home_state(s)),92,46);
    } else {
        Dock d=dock_layout(w,h);
        double px=x, py=y;
        cairo_device_to_user(c,&px,&py);
        // Other controls may share the same action as a dock icon.
        if (px<d.x-54 || px>=d.x+54 || a==SETTINGS_DISABLED) return false;
        int slot=DOCK_SIZE;
        while (slot<=DOCK_EXIT && dock_action(s,slot)!=a) ++slot;
        if (slot>DOCK_EXIT) return false;
        cairo_arc(c,d.x,dock_y(d,slot),41,0,tau);
    }
    bool light=s->dark;
    cairo_clip(c);
    cairo_identity_matrix(c);
    light_pool(c,x,y,210,light?0xe3efff:0x132e4e,light?.36:.23);
    return true;
}

void settings_draw(cairo_t *c, const AllPlaySettings *s, int w, int h) {
    dark_palette=s->dark && (s->open || s->status_page);
    cairo_set_line_cap(c, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(c, CAIRO_LINE_JOIN_ROUND);
    if (!s->open && !settings_home_visible(s)) {
        cairo_set_operator(c, CAIRO_OPERATOR_CLEAR);
        cairo_paint(c);
        cairo_set_operator(c, CAIRO_OPERATOR_OVER);
        if (s->status_page) {
            toolbar(c, s);
            return;
        }
        // The dock is part of the phone image. Shadow only the glyphs
        // so the video stays visible through the rest of each touch area.
        cairo_push_group(c);
        toolbar(c, s);
        cairo_pattern_t *glyphs = cairo_pop_group(c);
        cairo_save(c);
        cairo_translate(c, 0, 1.5);
        cairo_set_source_rgba(c, 0, 0, 0, .48);
        cairo_mask(c, glyphs);
        cairo_restore(c);
        cairo_set_source(c, glyphs);
        cairo_paint(c);
        cairo_pattern_destroy(glyphs);
        return;
    }
    // The dock and its page paint an opaque backdrop over the full viewport.
    if (s->qr || (!s->quick && !settings_home_visible(s))) {
        color(c, PAGE_BG);
        cairo_paint(c);
    }
    double scale = page_scale(w, h);
    cairo_translate(c, (w - PAGE_W*scale)/2, (h - PAGE_H*scale)/2);
    cairo_scale(c, scale, scale);
    if (s->qr) { draw_wifi_code(c,&s->hotspot_info.value); return; }
    if (s->quick || settings_home_visible(s)) {
        panel_draw(c,s,w,h);
        const PairedDevice *d=confirmation(s);
        if (d) confirm_forget(c,d);
        return;
    }
    disc(c, BACK_X, BACK_Y, 36, SURFACE);
    arrow(c, BACK_X - 1, BACK_Y, -12, true);
    if (s->drive>=0 && !searching(s))
        button(c,715,BACK_Y,176,62,"快捷控制",SUBTLE,INK,true);
    label(c, BM_CARPLAY_NAME " 设置", 146, BACK_Y, 34, true, INK);
    label(c, "版本 " ALLPLAY_VERSION, 485, BACK_Y, 20, false, MUTED);
    if (s->native) {
        label(c, "调试信息", STATS_X, BACK_Y, 26, true, SECTION);
        draw_switch(c, BACK_Y, s->show_stats);
    }
    // Keep navigation and confirmation fixed while the list moves beneath.
    double body = (h / scale + PAGE_H) / 2 - HEADER_H;
    cairo_save(c);
    cairo_rectangle(c, 0, HEADER_H, PAGE_W, body);
    cairo_clip(c);
    cairo_translate(c, 0, -s->scroll_y / scale);
    label(c, "无线连接", MARGIN, 143, 26, true, SECTION);
    if (s->mfi_missing)
        label(c, "缺少 MFi 认证，请将 identity.pk8 和 certificate.p7b 放入 identity/ 目录",
              204, 143, 22, false, FAILED);
    color(c, SURFACE);
    carplay_rounded(c, PAGE_W/2, FIRST_Y + ROW_H, PAGE_W - 2*MARGIN, 3*ROW_H, 28);
    cairo_fill(c);
    divider(c, FIRST_Y + ROW_H/2);
    divider(c, FIRST_Y + 3*ROW_H/2);
    wireless_row(c, true, s);
    wireless_row(c, false, s);
    car_audio_row(c, s);
    devices(c, s);
    if (!searching(s)) advanced_settings(c, s);
    cairo_restore(c);
    int limit = scroll_limit(s, w, h);
    if (limit) {
        double track = body - 32;
        double thumb = track * body / (body + limit / scale);
        double top = HEADER_H + 16 + (track - thumb) * s->scroll_y / limit;
        color(c, 0xc7c9cd);
        carplay_rounded(c, PAGE_W - MARGIN/2, top + thumb/2, 6, thumb, 3);
        cairo_fill(c);
    }
    const PairedDevice *d = confirmation(s);
    if (d) confirm_forget(c, d);
}
