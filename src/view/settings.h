#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <cairo.h>
#include "hotspot.h"
#include "drive_status.h"
#include "hotspot_info.h"
#include "layout_protocol.h"
#include "rootd_devices.h"
#include "rootd_state.h"

typedef struct {
    int x, y, w, h;
    enum { SETTINGS_CORNER, SETTINGS_RAIL, SETTINGS_BELOW } position;
} SettingsBar;
enum { SETTINGS_ROWS = 3 };
typedef enum {
    PANEL_HOME, PANEL_PHONES, PANEL_SOUND, PANEL_DISPLAY, PANEL_HOTSPOT,
    PANEL_ADVANCED, PANEL_DIAGNOSTICS, PANEL_COUNT
} PanelPage;
typedef enum {
    SETTINGS_NONE, SETTINGS_OPEN, SETTINGS_BACK, SETTINGS_STATS, SETTINGS_BLUETOOTH,
    SETTINGS_HOTSPOT, SETTINGS_PREVIOUS, SETTINGS_NEXT,
    SETTINGS_EXPAND, SETTINGS_SHRINK, SETTINGS_DISABLED,
    SETTINGS_KEEP, SETTINGS_CONFIRM, SETTINGS_VA_BLOCK_ON, SETTINGS_VA_BLOCK_OFF,
    SETTINGS_SIM_SHARE_ON, SETTINGS_SIM_SHARE_OFF,
    SETTINGS_CAR_AUDIO_ON, SETTINGS_CAR_AUDIO_OFF,
    SETTINGS_FIXED_SIZE,
    SETTINGS_AUTO_RESTORE, SETTINGS_GEOFENCE, SETTINGS_DELAY_DECREASE, SETTINGS_DELAY_INCREASE,
    SETTINGS_SCROLL, SETTINGS_QUICK, SETTINGS_AUTO_OPEN, SETTINGS_REVEAL, SETTINGS_QR, SETTINGS_PHONES,
    SETTINGS_TAB, SETTINGS_THEME = SETTINGS_TAB + PANEL_COUNT,
    SETTINGS_PERFORMANCE = SETTINGS_THEME + 3, SETTINGS_WIDTH = SETTINGS_PERFORMANCE + 3,
    SETTINGS_MIX = SETTINGS_WIDTH + 3, SETTINGS_MEDIA_DOWN = SETTINGS_MIX + 5,
    SETTINGS_MEDIA_UP, SETTINGS_PROMPT_DOWN, SETTINGS_PROMPT_UP, SETTINGS_CARDS,
    SETTINGS_IDLE_SHARE, SETTINGS_RECONNECT, SETTINGS_PAUSE, SETTINGS_RESUME,
    SETTINGS_PREV_TRACK, SETTINGS_PLAY, SETTINGS_NEXT_TRACK, SETTINGS_REPAIR_FRAME,
    SETTINGS_REPAIR_AUDIO, SETTINGS_REPORT, SETTINGS_SHOW_QR,
    SETTINGS_SHOW_SPEED, SETTINGS_ASSIST_LABEL, SETTINGS_VOICE_RECOVERY, SETTINGS_ATOM_AEC,
    SETTINGS_UPDATE, SETTINGS_CHECK, SETTINGS_DOWNLOAD, SETTINGS_INSTALL, SETTINGS_ROLLBACK,
    SETTINGS_IGNORE, SETTINGS_CHANNEL, SETTINGS_AUTOCHECK, SETTINGS_AUTODOWNLOAD, SETTINGS_AUTOINSTALL,
    SETTINGS_WHEEL, SETTINGS_PRIMARY = SETTINGS_WHEEL + DRIVE_WHEEL_COUNT, SETTINGS_PRIMARY_END = SETTINGS_PRIMARY + SETTINGS_ROWS,
    // Each row has its own press/release target.
    SETTINGS_AUTO_LINK, SETTINGS_CONNECT = SETTINGS_AUTO_LINK + SETTINGS_ROWS, SETTINGS_FORGET = SETTINGS_CONNECT + SETTINGS_ROWS,
    SETTINGS_DISCOVER = SETTINGS_FORGET + SETTINGS_ROWS, SETTINGS_CANCEL_SEARCH, SETTINGS_PAIR
} SettingsAction;

typedef enum { TOGGLE_READY, TOGGLE_PENDING, TOGGLE_UNAVAILABLE } ToggleState;

typedef struct {
    bool on, prev_on, pending, unknown, starting;
    long long wait_until;
    const char *error;
} SettingsSwitch;

typedef struct {
    int state; // Last rootd report. Negative unavailable, zero off, positive on.
    long long wait_until;
    const char *error;
} ConfirmedSwitch;

typedef struct {
    bool open, native, show_stats, status_page;
    DriveStatus live;
    uint32_t art[DRIVE_ART*DRIVE_ART];
    bool quick, reveal, dark, qr;
    PanelPage tab;
    bool update_open;
    SettingsAction update_confirm;
    struct UpdateDisplay {
        int flags, build;
        long long checked;
        char status[160], notes[192], version[32];
    } update;
    int drive, last_display, profile, restore_width, restore_width_sent;
    unsigned pending_width_request;
    int last_fps;
    unsigned char wheel_mode;
    bool fps_known;
    long long next_devices, next_usage, no_clients, next_primary;
    unsigned long long session_bytes, last_bytes;
    int neighbors, valid_usage;
    bool sharing, launch, observed;
    long long pressed_at, next_status, reveal_until, switch_until;
    char pending_phone[DEVICE_ID_SIZE], pending_adapter[18];
    struct {
        int version, theme, cards, idle_share, auto_open;
        int month;
        unsigned long long month_bytes;
        char primary[DEVICE_ID_SIZE], adapter[18];
        struct PhoneProfile {
            char id[DEVICE_ID_SIZE], adapter[18];
            int audio, media, prompt, performance, width;
        } phones[DEVICE_LIMIT + 1];
    } prefs;
    bool fixed_size, auto_restore, geofence, options_loaded;
    bool show_speed, assist_label, voice_recovery, atom_aec;
    // Stored preferences are separate from temporary launch overrides.
    struct { bool speed, assist, retry, aec; } saved_options;
    unsigned restore_seconds;
    int geofence_hook, ota_hook;
    const char *geofence_error;
    int scroll_y;
    SettingsSwitch bluetooth, hotspot;
    ConfirmedSwitch va_block, sim_share, car_audio;
    bool mfi_missing;
    RootdRadios radios;
    Hotspot network;
    struct {
        HotspotInfo value;
        int fd;
        long long deadline, next_request;
    } hotspot_info;
    long long next_refresh;
    unsigned layout_flags;
    SettingsBar bar;
    PairedDevices devices;
    bool devices_available;
    size_t page;
    struct {
        PairedDevices phones; // A nonempty adapter identifies the active search.
        int hci;
        size_t previous_page;
        long long wait_until;
        char requested[DEVICE_ID_SIZE];
    } search;
    char confirm_id[DEVICE_ID_SIZE];
    const char *notice;
    long long notice_until;
} AllPlaySettings;

// A tagged receiver page is a frame boundary. Telemetry alone can be
// stale or arrive before video, so it must never cover an actual frame.
static inline bool settings_home_visible(const AllPlaySettings *s) {
    return s->native && s->drive >= 0 && s->status_page && !s->open;
}

void drive_init(AllPlaySettings *s);
bool drive_tick(AllPlaySettings *s, bool hidden);
void drive_save(AllPlaySettings *s);
void drive_save_options(AllPlaySettings *s);
bool settings_sync_update(AllPlaySettings *s, struct UpdateDisplay d);
void settings_sync_hooks(AllPlaySettings *s, int geofence_hook, int ota_hook);
ToggleState settings_confirmed_state(const ConfirmedSwitch *c);
const char *settings_toggle_label(ToggleState state);
void settings_place(AllPlaySettings *s, bool native, int w, int h, int video_x, int video_y, int video_h);
bool settings_scroll(AllPlaySettings *s, int w, int h, int delta_pixels);
SettingsAction settings_hit(const AllPlaySettings *s, int w, int h, long x, long y);
void settings_activate(AllPlaySettings *s, SettingsAction action);
bool settings_refresh(AllPlaySettings *s);
void settings_clear_hotspot_info(AllPlaySettings *s);
bool settings_press_light(cairo_t *c, const AllPlaySettings *s, int w, int h, SettingsAction action, int x, int y);
void settings_draw(cairo_t *c, const AllPlaySettings *s, int w, int h);
