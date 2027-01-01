#include "media_route.h"
#include "assist_display.h"
#include <dbus/dbus.h>
#include <cstdio>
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
thread_local Reader reader;
}

int allplay::readAssistLabel() {
    std::string steering,cruise;
    if (!reader.get("DAS_autopilotState",steering) ||
        !reader.get("VAPI_cruiseState",cruise)) return 0;
    return assistLabel(steering,cruise);
}

// While the phone has no PCM open, the factory player may start on its
// own. Its GUI status covers both web players and the selected native radio.
// This observation only routes buttons. It never grants audio output.
bool nativePlayerRunning() {
    std::string gui;
    return reader.get("GUI_mediaPlaybackStatus", gui) && !strcasecmp(gui.c_str(), "playing");
}

MediaRoute::Playback nativePlayback() {
    using Playback = MediaRoute::Playback;
    std::string source, music, gui;
    const auto begin = std::chrono::steady_clock::now();
    auto unknown = [&](const char *field) {
        static thread_local std::chrono::steady_clock::time_point nextLog{};
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextLog) {
            std::fprintf(stderr, "native media unavailable field=%s elapsed_ms=%lld mono_ms=%lld\n",
                field, (long long)std::chrono::duration_cast<std::chrono::milliseconds>(now-begin).count(),
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
            nextLog = now + std::chrono::seconds(3);
        }
        return Playback::unknown;
    };
    if (!reader.get("AUDIO_audioSource", source)) return unknown("source-read");
    if (source == "1") return Playback::otherSource;
    if (source != "0") return unknown("source-state");
    if (!reader.get("MUSIC_playbackState", music)) return unknown("music-read");
    if (!reader.get("GUI_mediaPlaybackStatus", gui)) return unknown("gui-read");
    const bool mediaPlaying = !strcasecmp(music.c_str(), "playing");
    const bool guiPlaying = !strcasecmp(gui.c_str(), "playing");
    if (mediaPlaying && guiPlaying) return Playback::playing;
    if (mediaPlaying || guiPlaying) return Playback::transitioning;
    auto idle = [](const std::string& s) {
        return !strcasecmp(s.c_str(), "paused") || !strcasecmp(s.c_str(), "stopped");
    };
    if (!idle(music)) return unknown("music-state");
    return idle(gui) ? Playback::paused : unknown("gui-state");
}

// Only called after a matching player snapshot on this worker. Use the
// factory player's explicit pause action. Never toggle or auto-start it.
bool pauseNativePlayback() {
    if (!reader.bus || !dbus_connection_get_is_connected(reader.bus)) return false;
    const char* service = "com.tesla.CarAssistMedia";
    DBusMessage* msg = dbus_message_new_method_call(service, "/CarAssistMedia", service, "mediaControl");
    if (!msg) return false;
    dbus_message_set_auto_start(msg, FALSE);
    const char *context = "{}", *key = "action", *action = "pause";
    DBusMessageIter args, dict, entry, variant;
    dbus_message_iter_init_append(msg, &args);
    const bool built =
        dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &context) &&
        dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &dict) &&
        dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry) &&
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key) &&
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &variant) &&
        dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &action) &&
        dbus_message_iter_close_container(&entry, &variant) &&
        dbus_message_iter_close_container(&dict, &entry) &&
        dbus_message_iter_close_container(&args, &dict);
    DBusMessage* reply = built ? dbus_connection_send_with_reply_and_block(reader.bus, msg, 180, nullptr) : nullptr;
    dbus_message_unref(msg);
    if (!reply) return false;
    dbus_int32_t result = -1;
    const bool ok = dbus_message_has_signature(reply, "i") &&
        dbus_message_get_args(reply, nullptr, DBUS_TYPE_INT32, &result, DBUS_TYPE_INVALID) && result == 0;
    dbus_message_unref(reply);
    return ok;
}
