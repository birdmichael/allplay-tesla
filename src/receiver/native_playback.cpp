#include "media_route.h"
#include <dbus/dbus.h>
#include <strings.h>
#include <unistd.h>

bool nativeMixerAvailable() {
    return access("/usr/lib64/libbsa.so", F_OK) == 0 && access("/proc/asound/virtual", F_OK) == 0;
}

namespace {
// music_active in stream-dump describes a selected source on Atom. Read the
// two independent player states as well. Never change the factory source.
struct Reader {
    DBusConnection* bus = nullptr;
    ~Reader() {
        if (bus) {
            dbus_connection_close(bus);
            dbus_connection_unref(bus);
        }
    }
    bool get(const char* key, std::string& value) {
        if (bus && !dbus_connection_get_is_connected(bus)) {
            dbus_connection_close(bus);
            dbus_connection_unref(bus);
            bus = nullptr;
        }
        if (!bus) {
            if (!dbus_threads_init_default()) return false;
            bus = dbus_bus_get_private(DBUS_BUS_SYSTEM, nullptr);
            if (!bus) return false;
            dbus_connection_set_exit_on_disconnect(bus, FALSE);
        }
        DBusMessage* m = dbus_message_new_method_call("com.tesla.Debug", "/Debug",
                                                     "com.tesla.Debug", "get_data_value");
        if (!m) return false;
        dbus_message_set_auto_start(m, FALSE);
        DBusMessage* reply = nullptr;
        if (dbus_message_append_args(m, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID))
            reply = dbus_connection_send_with_reply_and_block(bus, m, 80, nullptr);
        dbus_message_unref(m);
        if (!reply) return false;
        const char* text = nullptr;
        dbus_bool_t valid = FALSE;
        bool ok = dbus_message_has_signature(reply, "bs") &&
                  dbus_message_get_args(reply, nullptr, DBUS_TYPE_BOOLEAN, &valid,
                                        DBUS_TYPE_STRING, &text, DBUS_TYPE_INVALID) && valid;
        if (ok) value = text;
        dbus_message_unref(reply);
        return ok;
    }
};
}

MediaRoute::Playback nativePlayback() {
    using Playback = MediaRoute::Playback;
    thread_local Reader reader;
    std::string source, music, gui;
    if (!reader.get("AUDIO_audioSource", source)) return Playback::unknown;
    if (source == "1") return Playback::otherSource;
    if (source != "0" || !reader.get("MUSIC_playbackState", music) ||
        !reader.get("GUI_mediaPlaybackStatus", gui)) return Playback::unknown;
    if (!strcasecmp(music.c_str(), "playing") || !strcasecmp(gui.c_str(), "playing"))
        return Playback::playing;
    auto idle = [](const std::string& s) {
        return !strcasecmp(s.c_str(), "paused") || !strcasecmp(s.c_str(), "stopped");
    };
    return idle(music) && idle(gui) ? Playback::paused : Playback::unknown;
}
