// Intel Atom BlueZ compatibility bridge for allplay-rootd.
//
// The car has no kernel Bluetooth (CONFIG_BT is off) and no BlueZ. Its
// Broadcom controller is driven by the native Synergy/BSA stack. This daemon
// owns org.bluez on the system bus and exposes the controller, discovery,
// pairing and the BlueZ Profile1 NewConnection handshake backed by BSA RFCOMM,
// so the unmodified rootd settings/reconnect logic can use it on Atom cars.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../../core/common/product_name.h"
#include "bsa_client.h"
#include "log.h"

#include <dbus/dbus.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using carplay::wireless::BdAddr;
using carplay::wireless::BsaClient;
using carplay::wireless::DiscoveredBtDevice;
using carplay::wireless::PairedBtDevice;
using carplay::wireless::WirelessBtStore;
using carplay::wireless::format_bd_addr;
using carplay::wireless::parse_bd_addr;

namespace {

constexpr const char *kTag = "btbridge";
constexpr const char *kBluez = "org.bluez";
constexpr const char *kAdapterPath = "/org/bluez/hci0";
constexpr const char *kAdapterIface = "org.bluez.Adapter1";
constexpr const char *kDeviceIface = "org.bluez.Device1";
constexpr const char *kAdminStatus = "org.bluez.AdminPolicyStatus1";
constexpr const char *kAdminSet = "org.bluez.AdminPolicySet1";
constexpr const char *kProfileMgr = "org.bluez.ProfileManager1";
constexpr const char *kAgentMgr = "org.bluez.AgentManager1";
constexpr const char *kObjectMgr = "org.freedesktop.DBus.ObjectManager";
constexpr const char *kPropsIface = "org.freedesktop.DBus.Properties";
constexpr const char *kIntrospect = "org.freedesktop.DBus.Introspectable";
constexpr const char *kPhoneIapUuid = "00000000-deca-fade-deca-deafdecacafe";
constexpr const char *kWirelessIapUuid = "00000000-deca-fade-deca-deafdecacaff";
constexpr const char *kCarplayUuid = "ec884348-cd41-40a2-9727-575d50bf1fd3";
constexpr const char *kReadyMarker = "/run/allplay-btbridge.ready";
constexpr const char *kNativeXml = "/var/lib/btd/bt_devices.xml";
constexpr const char *kNativeConfigXml = "/var/lib/btd/bt_config.xml";
constexpr const char *kStorePath = "/home/thirdparty/allplay/bt/paired.properties";
constexpr const char *kStackName = "com.tesla.BluetoothStack";
constexpr const char *kStackPath = "/BluetoothStack";

// ---------------------------------------------------------------------------
// Value / D-Bus property helpers
// ---------------------------------------------------------------------------

struct Value {
    int type = DBUS_TYPE_BOOLEAN;
    bool b = false;
    uint32_t u = 0;
    std::string s;
    std::vector<std::string> arr;

    static Value Bool(bool x) { Value v; v.type = DBUS_TYPE_BOOLEAN; v.b = x; return v; }
    static Value U32(uint32_t x) { Value v; v.type = DBUS_TYPE_UINT32; v.u = x; return v; }
    static Value Str(std::string x) { Value v; v.type = DBUS_TYPE_STRING; v.s = std::move(x); return v; }
    static Value ObjPath(std::string x) { Value v; v.type = DBUS_TYPE_OBJECT_PATH; v.s = std::move(x); return v; }
    static Value StrArray(std::vector<std::string> x) {
        Value v; v.type = DBUS_TYPE_ARRAY; v.arr = std::move(x); return v;
    }
};

using Props = std::vector<std::pair<std::string, Value>>;

std::string variant_signature(const Value &v) {
    if (v.type == DBUS_TYPE_ARRAY) return "as";
    switch (v.type) {
        case DBUS_TYPE_BOOLEAN: return "b";
        case DBUS_TYPE_UINT32: return "u";
        case DBUS_TYPE_STRING: return "s";
        case DBUS_TYPE_OBJECT_PATH: return "o";
        default: return "s";
    }
}

void append_value(DBusMessageIter *it, const Value &v) {
    switch (v.type) {
        case DBUS_TYPE_BOOLEAN: {
            dbus_bool_t b = v.b ? TRUE : FALSE;
            dbus_message_iter_append_basic(it, DBUS_TYPE_BOOLEAN, &b);
            break;
        }
        case DBUS_TYPE_UINT32:
            dbus_message_iter_append_basic(it, DBUS_TYPE_UINT32, &v.u);
            break;
        case DBUS_TYPE_OBJECT_PATH: {
            const char *p = v.s.c_str();
            dbus_message_iter_append_basic(it, DBUS_TYPE_OBJECT_PATH, &p);
            break;
        }
        case DBUS_TYPE_ARRAY: {
            DBusMessageIter arr;
            dbus_message_iter_open_container(it, DBUS_TYPE_ARRAY, "s", &arr);
            for (const auto &s : v.arr) {
                const char *p = s.c_str();
                dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &p);
            }
            dbus_message_iter_close_container(it, &arr);
            break;
        }
        case DBUS_TYPE_STRING:
        default: {
            const char *p = v.s.c_str();
            dbus_message_iter_append_basic(it, DBUS_TYPE_STRING, &p);
            break;
        }
    }
}

void append_variant(DBusMessageIter *it, const Value &v) {
    DBusMessageIter var;
    std::string sig = variant_signature(v);
    dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, sig.c_str(), &var);
    append_value(&var, v);
    dbus_message_iter_close_container(it, &var);
}

void append_props_array(DBusMessageIter *parent, const Props &props) {
    DBusMessageIter arr;
    dbus_message_iter_open_container(parent, DBUS_TYPE_ARRAY, "{sv}", &arr);
    for (const auto &kv : props) {
        DBusMessageIter entry;
        dbus_message_iter_open_container(&arr, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
        const char *key = kv.first.c_str();
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
        append_variant(&entry, kv.second);
        dbus_message_iter_close_container(&arr, &entry);
    }
    dbus_message_iter_close_container(parent, &arr);
}

bool valid_utf8_name(const std::string &s) {
    if (s.empty()) return false;
    const unsigned char *p = reinterpret_cast<const unsigned char *>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        unsigned char c = p[i];
        size_t len = 0;
        if (c < 0x80) len = 1;
        else if ((c & 0xe0) == 0xc0 && c >= 0xc2) len = 2;
        else if ((c & 0xf0) == 0xe0) len = 3;
        else if ((c & 0xf8) == 0xf0 && c <= 0xf4) len = 4;
        else return false;
        if (i + len > n) return false;
        for (size_t k = 1; k < len; ++k) if ((p[i + k] & 0xc0) != 0x80) return false;
        i += len;
    }
    return true;
}

std::string clean_name(const std::string &in) {
    std::string out;
    for (unsigned char c : in) {
        if (c == 0 || c < 0x20 || c == 0x7f) continue;
        out.push_back(static_cast<char>(c));
    }
    if (!valid_utf8_name(out)) {
        out.clear();
        for (unsigned char c : in) {
            if (c >= 0x20 && c < 0x7f) out.push_back(static_cast<char>(c));
            else if (c != 0 && c != 0x7f) out.push_back('?');
        }
    }
    return out;
}

std::string normalize_mac(const std::string &text) {
    std::string hex;
    for (char c : text) {
        if (std::isxdigit(static_cast<unsigned char>(c))) {
            hex.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        } else if (c != ':' && c != '-' && !std::isspace(static_cast<unsigned char>(c))) {
            return {};
        }
    }
    if (hex.size() != 12 || hex == "000000000000") return {};
    std::string out;
    for (size_t i = 0; i < 12; i += 2) {
        if (i) out.push_back(':');
        out.append(hex, i, 2);
    }
    return out;
}

std::string mac_compact(const std::string &mac) {
    std::string out;
    for (char c : mac) if (c != ':') out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

std::string xml_text(const std::string &block, const char *tag) {
    const std::string open = std::string("<") + tag + ">";
    const std::string close = std::string("</") + tag + ">";
    size_t a = block.find(open);
    if (a == std::string::npos) return {};
    a += open.size();
    size_t b = block.find(close, a);
    if (b == std::string::npos) return {};
    return block.substr(a, b - a);
}

std::string read_text_file(const char *path) {
    std::ifstream in(path);
    if (!in) return {};
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// ---------------------------------------------------------------------------
// Global state (main thread owns devices, D-Bus and native sync)
// ---------------------------------------------------------------------------

struct Dev {
    std::string mac;      // AA:BB:CC:DD:EE:FF
    std::string id;       // AA_BB_CC_DD_EE_FF
    std::string path;     // /org/bluez/hci0/dev_AA...
    std::string name;
    bool src_store = false;
    bool src_native = false;
    bool discovered = false;
    bool keep = false;    // discovery result currently being paired
    bool has_key = false;
    bool connected = false;
    bool paired() const { return src_store || src_native; }
    std::array<uint8_t, 16> link_key{};
    uint8_t key_type = 0;
    uint32_t cod = 0x7A020C;
};

DBusConnection *g_bus = nullptr;
DBusConnection *g_native = nullptr;
int g_wake[2] = {-1, -1};
std::mutex g_ev_mu;
std::deque<struct Event> g_events;

std::map<std::string, Dev> g_devs;
WirelessBtStore g_store;
std::string g_adapter_addr;
std::string g_adapter_name = BM_CARPLAY_NAME;
bool g_adapter_ready = false;
bool g_powered = true, g_pairable = true, g_discoverable = true;
std::atomic<bool> g_discovering{false};

std::map<std::string, std::string> g_profiles;  // uuid(lower) -> path
std::string g_phone_profile;
std::map<std::string, std::string> g_agents;    // path -> capability

BsaClient g_bsa;
std::mutex g_bsa_mu;
std::atomic<bool> g_bsa_busy{false};  // scan/pair/dial owns the controller
std::atomic<bool> g_scan_wanted{false};
std::mutex g_scan_mu;
std::condition_variable g_scan_ready;
std::atomic<bool> g_shutdown{false};
std::thread g_scan_thread;
std::atomic<bool> g_pairing{false};

// Active dial / link state
bool g_dial_active = false;
DBusMessage *g_dial_call = nullptr;  // ConnectProfile request waiting for reply
std::string g_dial_sender;
std::string g_dial_mac;
std::string g_dial_path;
bool g_link_established = false;
std::string g_link_mac;
std::string g_link_path;
std::string g_link_sender;
std::atomic<bool> g_dial_cancel{false};
std::atomic<bool> g_pump_stop{false};
std::atomic<bool> g_pump_running{false};
std::atomic<int> g_pump_sock{-1};
std::mutex g_pump_mu;

struct PubState {
    bool paired = false;
    bool connected = false;
    std::string name;
};
std::map<std::string, PubState> g_last_pub;
std::vector<std::string> g_last_adapter_props;
bool g_adapter_signal_sent = false;

// ---------------------------------------------------------------------------
// Event queue
// ---------------------------------------------------------------------------

enum EvType { EV_SCAN_RESULT, EV_PAIR_DONE, EV_DIAL_DONE, EV_LINK_CLOSED };

struct Event {
    EvType type = EV_SCAN_RESULT;
    std::vector<DiscoveredBtDevice> found;
    std::string mac;
    std::string path;
    std::string sender;
    bool ok = false;
    std::string err;
    std::array<uint8_t, 16> link_key{};
    uint8_t key_type = 0;
    std::string name;
    int rootd_fd = -1, pump_fd = -1;
};

void push_event(Event ev) {
    {
        std::lock_guard<std::mutex> lk(g_ev_mu);
        g_events.push_back(std::move(ev));
    }
    if (g_wake[1] >= 0) {
        char c = 1;
        ssize_t unused = ::write(g_wake[1], &c, 1);
        (void)unused;
    }
}

// ---------------------------------------------------------------------------
// D-Bus send helpers
// ---------------------------------------------------------------------------

void send_msg(DBusMessage *m) {
    if (!m || !g_bus) {
        if (m) dbus_message_unref(m);
        return;
    }
    dbus_message_set_auto_start(m, FALSE);
    dbus_connection_send(g_bus, m, nullptr);
    dbus_message_unref(m);
    dbus_connection_flush(g_bus);
}

void reply_empty(DBusMessage *call) {
    if (!call) return;
    DBusMessage *r = dbus_message_new_method_return(call);
    send_msg(r);
}

void reply_error(DBusMessage *call, const char *name, const char *text) {
    if (!call) return;
    DBusMessage *r = dbus_message_new_error(call, name, text);
    send_msg(r);
}

Props adapter_props() {
    Props p;
    p.emplace_back("Address", Value::Str(g_adapter_addr));
    p.emplace_back("AddressType", Value::Str("public"));
    p.emplace_back("Name", Value::Str(g_adapter_name));
    p.emplace_back("Alias", Value::Str(g_adapter_name));
    p.emplace_back("Class", Value::U32(0x7A020C));
    p.emplace_back("Powered", Value::Bool(g_powered));
    p.emplace_back("Pairable", Value::Bool(g_pairable));
    p.emplace_back("Discoverable", Value::Bool(g_discoverable));
    p.emplace_back("DiscoverableTimeout", Value::U32(0));
    p.emplace_back("Discovering", Value::Bool(g_discovering.load()));
    p.emplace_back("UUIDs", Value::StrArray({kPhoneIapUuid, kWirelessIapUuid, kCarplayUuid}));
    return p;
}

Props admin_status_props() {
    Props p;
    p.emplace_back("ServiceAllowList", Value::StrArray({}));
    return p;
}

Props device_props(const Dev &d) {
    std::string name = clean_name(d.name);
    if (name.empty()) name = "Phone";
    Props p;
    p.emplace_back("Adapter", Value::ObjPath(kAdapterPath));
    p.emplace_back("Address", Value::Str(d.mac));
    p.emplace_back("AddressType", Value::Str("public"));
    p.emplace_back("Name", Value::Str(name));
    p.emplace_back("Alias", Value::Str(name));
    p.emplace_back("Class", Value::U32(d.cod));
    p.emplace_back("Icon", Value::Str("phone"));
    p.emplace_back("Paired", Value::Bool(d.paired()));
    p.emplace_back("Bonded", Value::Bool(d.paired()));
    p.emplace_back("Trusted", Value::Bool(d.paired()));
    p.emplace_back("Blocked", Value::Bool(false));
    p.emplace_back("Connected", Value::Bool(d.connected));
    p.emplace_back("ServicesResolved", Value::Bool(false));
    if (d.paired()) p.emplace_back("UUIDs", Value::StrArray({kPhoneIapUuid}));
    else p.emplace_back("UUIDs", Value::StrArray({}));
    return p;
}

void emit_properties_changed(const std::string &path, const char *iface, const Props &props) {
    DBusMessage *m = dbus_message_new_signal(path.c_str(), kPropsIface, "PropertiesChanged");
    if (!m) return;
    DBusMessageIter it, inv;
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &iface);
    append_props_array(&it, props);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &inv);
    dbus_message_iter_close_container(&it, &inv);
    send_msg(m);
}

void emit_interfaces_added(const std::string &path, const char *iface, const Props &props) {
    DBusMessage *m = dbus_message_new_signal("/", kObjectMgr, "InterfacesAdded");
    if (!m) return;
    DBusMessageIter it, ifaces, entry;
    dbus_message_iter_init_append(m, &it);
    const char *p = path.c_str();
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &p);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sa{sv}}", &ifaces);
    dbus_message_iter_open_container(&ifaces, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &iface);
    append_props_array(&entry, props);
    dbus_message_iter_close_container(&ifaces, &entry);
    dbus_message_iter_close_container(&it, &ifaces);
    send_msg(m);
}

void emit_interfaces_removed(const std::string &path, const char *iface) {
    DBusMessage *m = dbus_message_new_signal("/", kObjectMgr, "InterfacesRemoved");
    if (!m) return;
    DBusMessageIter it, arr;
    dbus_message_iter_init_append(m, &it);
    const char *p = path.c_str();
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &p);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
    dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &iface);
    dbus_message_iter_close_container(&it, &arr);
    send_msg(m);
}

void emit_adapter_changed() {
    if (!g_adapter_ready) return;
    Props p = adapter_props();
    emit_properties_changed(kAdapterPath, kAdapterIface, p);
}

// ---------------------------------------------------------------------------
// Device bookkeeping
// ---------------------------------------------------------------------------

Dev *find_dev_by_path(const std::string &path) {
    for (auto &kv : g_devs) if (kv.second.path == path) return &kv.second;
    return nullptr;
}

Dev &ensure_dev(const std::string &mac) {
    auto it = g_devs.find(mac);
    if (it != g_devs.end()) return it->second;
    Dev &d = g_devs[mac];
    d.mac = mac;
    d.id = mac;
    for (char &c : d.id) if (c == ':') c = '_';
    d.path = std::string(kAdapterPath) + "/dev_" + d.id;
    return d;
}

Props device_changes(const PubState &old, const PubState &now) {
    Props changed;
    if (old.paired != now.paired) {
        for (auto key : {"Paired", "Bonded", "Trusted"})
            changed.emplace_back(key, Value::Bool(now.paired));
        changed.emplace_back("UUIDs", now.paired ? Value::StrArray({kPhoneIapUuid}) : Value::StrArray({}));
    }
    if (old.connected != now.connected)
        changed.emplace_back("Connected", Value::Bool(now.connected));
    if (old.name != now.name) {
        auto name = Value::Str(now.name.empty() ? "Phone" : now.name);
        changed.emplace_back("Name", name);
        changed.emplace_back("Alias", name);
    }
    return changed;
}

void publish_sync() {
    if (!g_adapter_ready) return;
    std::map<std::string, Dev *> want;
    for (auto &kv : g_devs) {
        Dev &d = kv.second;
        if (d.paired() || ((g_discovering.load() || d.keep) && d.discovered)) {
            want[d.path] = &d;
        }
    }
    std::map<std::string, PubState> new_last;
    for (auto &kv : want) {
        Dev &d = *kv.second;
        PubState ns{d.paired(), d.connected, clean_name(d.name)};
        auto it = g_last_pub.find(kv.first);
        if (it == g_last_pub.end()) {
            emit_interfaces_added(kv.first, kDeviceIface, device_props(d));
        } else {
            // A full inventory on disconnect looks like a fresh pairing to
            // rootd and resets its retry timer. Signal only actual changes.
            auto delta = device_changes(it->second, ns);
            if (!delta.empty()) emit_properties_changed(kv.first, kDeviceIface, delta);
        }
        new_last[kv.first] = ns;
    }
    for (auto it = g_last_pub.begin(); it != g_last_pub.end(); ++it) {
        if (!want.count(it->first)) emit_interfaces_removed(it->first, kDeviceIface);
    }
    g_last_pub = std::move(new_last);
}

void set_discovering(bool on) {
    bool was = g_discovering.exchange(on);
    if (was != on) emit_adapter_changed();
}

void drop_unpaired_discovered() {
    for (auto it = g_devs.begin(); it != g_devs.end();) {
        Dev &d = it->second;
        if (!d.src_store && !d.src_native && !d.keep) it = g_devs.erase(it);
        else ++it;
    }
    publish_sync();
}

// ---------------------------------------------------------------------------
// Persistent store and native XML import
// ---------------------------------------------------------------------------

void save_store() {
    if (!g_store.save(kStorePath)) LOGE(kTag, "cannot save paired store %s", kStorePath);
}

void load_own_store() {
    if (!g_store.load(kStorePath)) return;
    for (const auto &dev : g_store.list()) {
        if (dev.forgotten) continue;
        Dev &d = ensure_dev(format_bd_addr(dev.addr));
        d.src_store = true;
        if (!dev.name.empty()) d.name = clean_name(dev.name);
        if (dev.has_link_key) {
            d.has_key = true;
            d.link_key = dev.link_key;
            d.key_type = dev.key_type;
        }
    }
}

std::string normalize_xml_class(const std::string &text) {
    std::string hex;
    for (char c : text) if (std::isxdigit(static_cast<unsigned char>(c))) hex.push_back(c);
    if (hex.size() != 6) return {};
    return hex;
}

void load_native_xml() {
    std::string xml = read_text_file(kNativeXml);
    if (xml.find("<bt_devices>") == std::string::npos) return;
    std::set<std::string> seen;
    for (size_t at = 0; (at = xml.find("<device", at)) != std::string::npos;) {
        size_t end = xml.find("</device>", at);
        if (end == std::string::npos) break;
        std::string block = xml.substr(at, end - at);
        at = end + 9;
        if (xml_text(block, "Link_key_present") != "1") continue;
        std::string mac = normalize_mac(xml_text(block, "bd_addr"));
        if (mac.empty()) continue;
        auto key = carplay::hex_decode(xml_text(block, "link_key"));
        if (key.size() != 16) continue;
        seen.insert(mac);
        Dev &d = ensure_dev(mac);
        d.src_native = true;
        if (!d.src_store) {
            std::string name = clean_name(xml_text(block, "device_name"));
            if (!name.empty()) d.name = name;
            if (!d.has_key) {
                d.has_key = true;
                std::memcpy(d.link_key.data(), key.data(), 16);
                int kt = std::atoi(xml_text(block, "key_type").c_str());
                d.key_type = static_cast<uint8_t>(kt);
            }
            std::string cls = normalize_xml_class(xml_text(block, "class_of_device"));
            if (!cls.empty()) d.cod = static_cast<uint32_t>(std::strtoul(cls.c_str(), nullptr, 16));
        }
    }
    // Native store entries that disappeared are no longer native paired.
    for (auto it = g_devs.begin(); it != g_devs.end();) {
        Dev &d = it->second;
        if (d.src_native && !seen.count(d.mac)) {
            d.src_native = false;
            if (!d.src_store && !d.discovered) { it = g_devs.erase(it); continue; }
        }
        ++it;
    }
    publish_sync();
}

// ---------------------------------------------------------------------------
// Native BluetoothStack queries (main thread only)
// ---------------------------------------------------------------------------

DBusMessage *native_prop_get(const char *prop, int timeout) {
    if (!g_native) return nullptr;
    DBusMessage *m = dbus_message_new_method_call(kStackName, kStackPath, kPropsIface, "Get");
    if (!m) return nullptr;
    const char *iface = kStackName;
    if (!dbus_message_append_args(m, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &prop,
                                  DBUS_TYPE_INVALID)) {
        dbus_message_unref(m);
        return nullptr;
    }
    dbus_message_set_auto_start(m, FALSE);
    DBusError err = DBUS_ERROR_INIT;
    DBusMessage *r = dbus_connection_send_with_reply_and_block(g_native, m, timeout, &err);
    dbus_message_unref(m);
    dbus_error_free(&err);
    if (r && dbus_message_get_type(r) != DBUS_MESSAGE_TYPE_METHOD_RETURN) {
        dbus_message_unref(r);
        r = nullptr;
    }
    return r;
}

bool native_get_string(const char *prop, std::string &out) {
    DBusMessage *r = native_prop_get(prop, 500);
    if (!r) return false;
    DBusMessageIter it, var;
    bool ok = false;
    if (dbus_message_iter_init(r, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
        dbus_message_iter_recurse(&it, &var);
        if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
            const char *s = nullptr;
            dbus_message_iter_get_basic(&var, &s);
            if (s) { out = s; ok = true; }
        }
    }
    dbus_message_unref(r);
    return ok;
}

bool native_bool_call(const char *method, const std::string &id, bool &out) {
    if (!g_native) return false;
    DBusMessage *m = dbus_message_new_method_call(kStackName, kStackPath, kStackName, method);
    if (!m) return false;
    if (!dbus_message_append_args(m, DBUS_TYPE_STRING, &id, DBUS_TYPE_INVALID)) {
        dbus_message_unref(m);
        return false;
    }
    dbus_message_set_auto_start(m, FALSE);
    DBusError err = DBUS_ERROR_INIT;
    DBusMessage *r = dbus_connection_send_with_reply_and_block(g_native, m, 350, &err);
    dbus_message_unref(m);
    dbus_error_free(&err);
    if (!r) return false;
    dbus_bool_t b = FALSE;
    bool ok = dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN &&
              dbus_message_has_signature(r, "b") &&
              dbus_message_get_args(r, nullptr, DBUS_TYPE_BOOLEAN, &b, DBUS_TYPE_INVALID);
    dbus_message_unref(r);
    if (ok) out = b;
    return ok;
}

bool native_call_string_arg(const char *method, const std::string &id) {
    if (!g_native) return false;
    DBusMessage *m = dbus_message_new_method_call(kStackName, kStackPath, kStackName, method);
    if (!m) return false;
    if (!dbus_message_append_args(m, DBUS_TYPE_STRING, &id, DBUS_TYPE_INVALID)) {
        dbus_message_unref(m);
        return false;
    }
    dbus_message_set_auto_start(m, FALSE);
    DBusError err = DBUS_ERROR_INIT;
    DBusMessage *r = dbus_connection_send_with_reply_and_block(g_native, m, 1200, &err);
    dbus_message_unref(m);
    dbus_error_free(&err);
    if (!r) return false;
    bool ok = dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN;
    dbus_message_unref(r);
    return ok;
}

void poll_native_adapter() {
    std::string addr, name;
    if (native_get_string("adapterAddress", addr)) {
        std::string mac = normalize_mac(addr);
        if (!mac.empty() && mac != g_adapter_addr) {
            g_adapter_addr = mac;
            if (!g_adapter_ready) {
                g_adapter_ready = true;
                g_last_adapter_props.clear();
                if (g_native) {
                    // Publish the adapter object via ObjectManager signals.
                    emit_interfaces_added(kAdapterPath, kAdapterIface, adapter_props());
                    g_adapter_signal_sent = true;
                }
                int fd = ::open(kReadyMarker, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                if (fd >= 0) {
                    ssize_t unused = ::write(fd, "ready\n", 6);
                    (void)unused;
                    ::close(fd);
                }
                LOGI(kTag, "adapter ready %s", g_adapter_addr.c_str());
                publish_sync();
            } else {
                emit_adapter_changed();
            }
        }
    }
    if (native_get_string("adapterName", name)) {
        std::string clean = clean_name(name);
        if (!clean.empty() && clean != g_adapter_name) {
            g_adapter_name = clean;
            if (g_adapter_ready) emit_adapter_changed();
        }
    }
}

void poll_native_connected() {
    bool changed = false;
    for (auto &kv : g_devs) {
        Dev &d = kv.second;
        if (!d.src_native) continue;
        if (g_link_established && d.mac == g_link_mac) continue;
        bool conn = false;
        if (native_bool_call("deviceConnected", mac_compact(d.mac), conn)) {
            if (conn != d.connected) { d.connected = conn; changed = true; }
        }
    }
    if (changed) publish_sync();
}

// ---------------------------------------------------------------------------
// BSA scan / pair / dial workers
// ---------------------------------------------------------------------------

bool ensure_bsa_connected_locked(int attempts) {
    for (int i = 0; i < attempts; ++i) {
        if (g_bsa.connect("/var/run/bsa_server/")) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return false;
}

void controller_idle() {
    {
        std::lock_guard<std::mutex> guard(g_scan_mu);
        g_bsa_busy.store(false);
    }
    g_scan_ready.notify_one();
}

void scan_loop() {
    for (;;) {
        {
            std::unique_lock<std::mutex> guard(g_scan_mu);
            g_scan_ready.wait(guard, [] {
                return g_shutdown.load() || (g_scan_wanted.load() && !g_bsa_busy.load());
            });
            if (g_shutdown.load()) return;
        }
        std::vector<DiscoveredBtDevice> found;
        {
            std::lock_guard<std::mutex> lk(g_bsa_mu);
            if (!g_scan_wanted.load() || g_bsa_busy.load() || g_shutdown.load()) continue;
            if (!ensure_bsa_connected_locked(2)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            found = g_bsa.scan(1, 2200);
        }
        if (g_scan_wanted.load() && !found.empty()) {
            Event ev;
            ev.type = EV_SCAN_RESULT;
            ev.found = std::move(found);
            push_event(std::move(ev));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    }
}

void start_scan_thread() {
    {
        std::lock_guard<std::mutex> guard(g_scan_mu);
        g_scan_wanted.store(true);
    }
    if (!g_scan_thread.joinable()) g_scan_thread = std::thread(scan_loop);
    g_scan_ready.notify_one();
}

void stop_scan_thread_flag() { g_scan_wanted.store(false); }

void pair_worker(std::string mac) {
    PairedBtDevice result;
    bool ok = false;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(g_bsa_mu);
        if (!ensure_bsa_connected_locked(6)) {
            err = "BSA unavailable";
        } else {
            auto addr = parse_bd_addr(mac);
            if (!addr) {
                err = "bad address";
            } else {
                g_bsa.remove_device(*addr);
                auto paired = g_bsa.pair_device(*addr, 28000);
                if (paired) {
                    result = *paired;
                    ok = true;
                } else {
                    err = "pairing failed";
                }
            }
        }
    }
    Event ev;
    ev.type = EV_PAIR_DONE;
    ev.mac = mac;
    ev.ok = ok;
    if (ok) {
        ev.link_key = result.link_key;
        ev.key_type = result.key_type;
        ev.name = result.name;
    } else {
        ev.err = err;
    }
    push_event(std::move(ev));
}

void pump_thread(std::string mac, std::string path, std::string sender, int sock) {
    std::vector<uint8_t> buf(2048);
    auto send_all = [&](const uint8_t *data, size_t len) -> bool {
        size_t off = 0;
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(4);
        while (off < len) {
            if (g_pump_stop.load() || std::chrono::steady_clock::now()>=deadline) return false;
            ssize_t n = ::send(sock, data + off, len - off, MSG_NOSIGNAL|MSG_DONTWAIT);
            if (n > 0) { off += static_cast<size_t>(n); continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd p{sock, POLLOUT, 0};
                if (::poll(&p, 1, 100) <= 0) continue;
                if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
                continue;
            }
            return false;
        }
        return true;
    };
    bool done = false;
    while (!g_pump_stop.load() && !done) {
        int n = g_bsa.rfcomm_read(buf.data(), buf.size(), 50);
        if (n > 0) {
            if (!send_all(buf.data(), static_cast<size_t>(n))) break;
        } else if (n < 0) {
            break;
        }
        for (int i = 0; i < 8; ++i) {
            ssize_t r = ::recv(sock, buf.data(), buf.size(), MSG_DONTWAIT);
            if (r > 0) {
                if (!g_bsa.rfcomm_write(buf.data(), static_cast<size_t>(r))) { done = true; break; }
            } else if (r == 0) {
                done = true;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                done = true;
                break;
            }
        }
        if (!g_bsa.is_rfcomm_open()) break;
    }
    {
        std::lock_guard<std::mutex> lk(g_bsa_mu);
        g_bsa.close_rfcomm();
    }
    if (sock >= 0) ::close(sock);
    int expected = sock;
    g_pump_sock.compare_exchange_strong(expected, -1);
    g_pump_running.store(false);
    Event ev;
    ev.type = EV_LINK_CLOSED;
    ev.mac = mac;
    ev.path = path;
    ev.sender = sender;
    push_event(std::move(ev));
}

void stop_old_pump() {
    if (g_pump_running.load()) {
        g_pump_stop.store(true);
        int s = g_pump_sock.load();
        if (s >= 0) ::shutdown(s, SHUT_RDWR);
        for (int i = 0; i < 200 && g_pump_running.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    g_pump_stop.store(false);
}

void start_pump_thread(std::string mac, std::string path, std::string sender, int sock) {
    g_pump_stop.store(false);
    g_pump_sock.store(sock);
    g_pump_running.store(true);
    try {
        std::thread(pump_thread, std::move(mac), std::move(path), std::move(sender), sock).detach();
    } catch (...) {
        g_pump_running.store(false);
        g_pump_sock.store(-1);
        ::close(sock);
        throw;
    }
}

bool prepare_bsa_dial(const PairedBtDevice &dev, std::string &err) {
    std::lock_guard<std::mutex> lk(g_bsa_mu);
    if (!ensure_bsa_connected_locked(6)) {
        err = "BSA unavailable";
        return false;
    }
    g_bsa.add_device_link_key(dev);
    if (!g_bsa.enable_dg()) {
        err = "BSA data gateway unavailable";
        return false;
    }
    if (!g_bsa.open_rfcomm(dev.addr, carplay::wireless::kAppleIap2PhoneServerUuid, 18000,
                           [] { return g_dial_cancel.load(); })) {
        err = g_dial_cancel.load() ? "cancelled" : "RFCOMM open failed";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Main-thread command handlers
// ---------------------------------------------------------------------------

void handle_start_discovery(DBusMessage *call) {
    if (g_pairing.load() || (g_bsa_busy.load() && !g_dial_active)) {
        reply_error(call, "org.bluez.Error.NotReady", "Controller busy");
        return;
    }
    if (g_dial_active) {
        // The user opened "pair new phone": abort the background reconnect
        // attempt so the controller is free for inquiry right away.
        g_dial_cancel.store(true);
    }
    set_discovering(true);
    start_scan_thread();
    reply_empty(call);
}

void handle_stop_discovery(DBusMessage *call) {
    stop_scan_thread_flag();
    set_discovering(false);
    drop_unpaired_discovered();
    reply_empty(call);
}

void handle_pair(const std::string &mac, DBusMessage *call) {
    if (g_bsa_busy.load() || g_pairing.load() || g_link_established) {
        reply_error(call, "org.bluez.Error.InProgress", "Another operation is in progress");
        return;
    }
    Dev *d = g_devs.count(mac) ? &g_devs[mac] : nullptr;
    if (!d) {
        reply_error(call, "org.bluez.Error.DoesNotExist", "Unknown device");
        return;
    }
    if (d->paired()) {
        reply_error(call, "org.bluez.Error.AlreadyExists", "Already paired");
        return;
    }
    g_pairing.store(true);
    g_bsa_busy.store(true);
    stop_scan_thread_flag();
    set_discovering(false);
    // Keep the selected row published while the pairing finishes; drop other
    // discovery-only rows.
    for (auto &kv : g_devs) kv.second.keep = (&kv.second == d);
    drop_unpaired_discovered();
    Dev *still = g_devs.count(mac) ? &g_devs[mac] : nullptr;
    if (still) still->discovered = true, still->keep = true;
    publish_sync();
    reply_empty(call);
    std::thread(pair_worker, mac).detach();
}

void begin_dial(const std::string &mac, const std::string &path, const std::string &sender,
                DBusMessage *call) {
    Dev *d = g_devs.count(mac) ? &g_devs[mac] : nullptr;
    if (!d || !d->paired() || !d->has_key) {
        reply_error(call, "org.bluez.Error.Failed", "No pairing key for device");
        return;
    }
    if (g_phone_profile.empty()) {
        reply_error(call, "org.bluez.Error.NotReady", "Phone profile not registered");
        return;
    }
    if (g_bsa_busy.load() || g_link_established || g_pairing.load()) {
        reply_error(call, "org.bluez.Error.InProgress", "Another operation is in progress");
        return;
    }
    PairedBtDevice pd;
    auto addr = parse_bd_addr(mac);
    if (!addr) {
        reply_error(call, "org.bluez.Error.InvalidArguments", "Bad address");
        return;
    }
    pd.addr = *addr;
    pd.name = d->name;
    pd.link_key = d->link_key;
    pd.has_link_key = true;
    pd.key_type = d->key_type;

    g_dial_active = true;
    g_dial_cancel.store(false);
    g_bsa_busy.store(true);
    g_dial_call = dbus_message_ref(call);
    g_dial_sender = sender;
    g_dial_mac = mac;
    g_dial_path = path;
    stop_scan_thread_flag();
    set_discovering(false);

    std::string dial_path = path;
    std::string dial_sender = sender;
    std::thread([mac, dial_path, dial_sender, pd]() {
        stop_old_pump();
        std::string err;
        bool ok = prepare_bsa_dial(pd, err);
        Event ev;
        ev.type = EV_DIAL_DONE;
        ev.mac = mac;
        ev.path = dial_path;
        ev.sender = dial_sender;
        ev.ok = ok;
        ev.err = err;
        if (ok) {
            int fds[2] = {-1, -1};
            if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
                {
                    std::lock_guard<std::mutex> lk(g_bsa_mu);
                    g_bsa.close_rfcomm();
                }
                ev.ok = false;
                ev.err = "socketpair failed";
            } else {
                ev.pump_fd = fds[1];
                ev.rootd_fd = fds[0];
            }
        }
        push_event(std::move(ev));
    }).detach();
}

void handle_connect_profile(const std::string &path, DBusMessage *m) {
    const char *uuid = nullptr;
    if (!dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &uuid, DBUS_TYPE_INVALID) || !uuid) {
        reply_error(m, DBUS_ERROR_INVALID_ARGS, "Expected UUID");
        return;
    }
    if (strcasecmp(uuid, kPhoneIapUuid) != 0) {
        reply_error(m, "org.bluez.Error.NotSupported", "Unsupported profile UUID");
        return;
    }
    Dev *d = find_dev_by_path(path);
    if (!d) {
        reply_error(m, "org.bluez.Error.DoesNotExist", "Unknown device");
        return;
    }
    std::string mac = d->mac;
    const char *sender = dbus_message_get_sender(m);
    if (!sender) {
        reply_error(m, "org.bluez.Error.Failed", "No caller");
        return;
    }
    begin_dial(mac, path, sender, m);
}

void handle_remove_device(DBusMessage *call, const char *path) {
    std::string p = path ? path : "";
    Dev *d = find_dev_by_path(p);
    if (!d) {
        reply_error(call, "org.bluez.Error.DoesNotExist", "Unknown device");
        return;
    }
    std::string mac = d->mac;
    bool was_native = d->src_native;
    bool link_this = g_link_established && g_link_mac == mac;
    if (link_this) g_pump_stop.store(true);
    bool native_ok = true;
    if (was_native) {
        native_ok = native_call_string_arg("removeDevice", mac_compact(mac));
    }
    if (g_store.remove(*parse_bd_addr(mac))) save_store();
    if (g_devs.count(mac)) {
        Dev &dd = g_devs[mac];
        dd.src_store = false;
        if (native_ok) dd.src_native = false;
        if (!dd.src_store && !dd.src_native && !dd.discovered) g_devs.erase(mac);
    }
    publish_sync();
    if (!native_ok) reply_error(call, "org.bluez.Error.Failed", "Native remove failed");
    else reply_empty(call);
}

void finish_dial_reply(bool ok, const char *why) {
    if (!g_dial_call) return;
    if (ok) reply_empty(g_dial_call);
    else reply_error(g_dial_call, "org.bluez.Error.Failed", why ? why : "connection failed");
    dbus_message_unref(g_dial_call);
    g_dial_call = nullptr;
    g_dial_active = false;
    g_dial_sender.clear();
    g_dial_mac.clear();
    g_dial_path.clear();
}

void handle_dial_done(Event &ev) {
    if (ev.rootd_fd < 0 || !ev.ok) {
        if (ev.rootd_fd >= 0) close(ev.rootd_fd);
        controller_idle();
        LOGE(kTag, "dial %s failed: %s", ev.mac.c_str(), ev.err.c_str());
        finish_dial_reply(false, ev.err.c_str());
        return;
    }
    int fd = ev.rootd_fd;
    // The main thread must consume DIAL_DONE before a fast hang-up can
    // enqueue LINK_CLOSED. Keep the controller busy until that event runs.
    try {
        start_pump_thread(ev.mac, ev.path, ev.sender, ev.pump_fd);
    } catch (...) {
        close(fd);
        std::lock_guard<std::mutex> lk(g_bsa_mu);
        g_bsa.close_rfcomm();
        controller_idle();
        finish_dial_reply(false, "cannot start RFCOMM pump");
        return;
    }
    const auto current=g_devs.find(ev.mac);
    if (g_dial_cancel.load() || g_phone_profile.empty() || ev.mac!=g_dial_mac ||
        ev.sender!=g_dial_sender || ev.path!=g_dial_path || current==g_devs.end() ||
        !current->second.paired() || !g_bsa.is_rfcomm_open()) {
        g_pump_stop.store(true);
        close(fd);
        finish_dial_reply(false, "connection cancelled");
        return;
    }
    DBusMessage *nc = dbus_message_new_method_call(
        ev.sender.c_str(), g_phone_profile.c_str(), "org.bluez.Profile1", "NewConnection");
    bool accepted = false;
    if (nc) {
        dbus_message_set_auto_start(nc, FALSE);
        DBusMessageIter it, props;
        const char *devpath = ev.path.c_str();
        dbus_message_iter_init_append(nc, &it);
        if (dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &devpath) &&
            dbus_message_iter_append_basic(&it, DBUS_TYPE_UNIX_FD, &fd) &&
            dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &props) &&
            dbus_message_iter_close_container(&it, &props)) {
            DBusError err = DBUS_ERROR_INIT;
            DBusMessage *r = dbus_connection_send_with_reply_and_block(g_bus, nc, 8000, &err);
            if (r && dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN &&
                dbus_message_has_signature(r, "")) {
                accepted = true;
            }
            if (r) dbus_message_unref(r);
            if (!accepted)
                LOGW(kTag, "rootd rejected NewConnection: %s", err.message ? err.message : "error");
            dbus_error_free(&err);
        }
        dbus_message_unref(nc);
    }
    close(fd);
    if (!accepted) {
        g_pump_stop.store(true);
        finish_dial_reply(false, "rootd rejected connection");
        return;
    }
    g_link_established = true;
    g_link_mac = ev.mac;
    g_link_path = ev.path;
    g_link_sender = ev.sender;
    if (g_devs.count(ev.mac)) {
        g_devs[ev.mac].connected = true;
        publish_sync();
    }
    finish_dial_reply(true, nullptr);
    LOGI(kTag, "RFCOMM link established for %s", ev.mac.c_str());
}

// ---------------------------------------------------------------------------
// Event processing
// ---------------------------------------------------------------------------

void handle_scan_result(Event &ev) {
    if (!g_discovering.load()) return;
    bool changed = false;
    for (const auto &found : ev.found) {
        std::string mac = format_bd_addr(found.addr);
        if (mac == g_adapter_addr) continue;
        unsigned major = found.cod[1] & 0x1f;
        LOGI(kTag, "scan found %s name=%s cod=%02X%02X%02X major=%u", mac.c_str(),
             clean_name(found.name).c_str(), found.cod[0], found.cod[1], found.cod[2], major);
        // Only phones (major device class 0x02) are offered to the UI.
        if (major != 0x02) continue;
        Dev &d = ensure_dev(mac);
        if (d.paired()) continue;
        std::string name = clean_name(found.name);
        if (!d.discovered) {
            d.discovered = true;
            d.cod = 0x7A020C;
            changed = true;
        }
        if (!name.empty() && d.name != name) { d.name = name; changed = true; }
    }
    if (changed) publish_sync();
}

void handle_pair_done(Event &ev) {
    g_pairing.store(false);
    controller_idle();
    Dev &d = ensure_dev(ev.mac);
    d.keep = false;
    if (ev.ok) {
        d.src_store = true;
        d.has_key = true;
        d.link_key = ev.link_key;
        d.key_type = ev.key_type;
        if (!clean_name(ev.name).empty()) d.name = clean_name(ev.name);
        PairedBtDevice pd;
        if (auto addr = parse_bd_addr(ev.mac)) {
            pd.addr = *addr;
            pd.name = d.name;
            pd.link_key = ev.link_key;
            pd.has_link_key = true;
            pd.key_type = ev.key_type;
            g_store.upsert(pd);
            save_store();
        }
        LOGI(kTag, "paired %s (%s)", ev.mac.c_str(), d.name.c_str());
        publish_sync();
    } else {
        LOGE(kTag, "pairing %s failed: %s", ev.mac.c_str(), ev.err.c_str());
        if (!d.paired()) g_devs.erase(ev.mac);
        publish_sync();
    }
}

void handle_link_closed(Event &ev) {
    if (g_devs.count(ev.mac)) g_devs[ev.mac].connected = false;
    publish_sync();
    if (g_link_established && g_link_mac == ev.mac) {
        g_link_established = false;
        std::string sender = g_link_sender.empty() ? ev.sender : g_link_sender;
        std::string path = g_link_path.empty() ? ev.path : g_link_path;
        if (!sender.empty() && !g_phone_profile.empty()) {
            DBusMessage *m = dbus_message_new_method_call(
                sender.c_str(), g_phone_profile.c_str(), "org.bluez.Profile1", "RequestDisconnection");
            if (m) {
                const char *devpath = path.c_str();
                dbus_message_append_args(m, DBUS_TYPE_OBJECT_PATH, &devpath, DBUS_TYPE_INVALID);
                dbus_message_set_no_reply(m, TRUE);
                send_msg(m);
            }
        }
    }
    controller_idle();
    LOGI(kTag, "RFCOMM link closed for %s", ev.mac.c_str());
}

void process_events() {
    std::deque<Event> local;
    {
        std::lock_guard<std::mutex> lk(g_ev_mu);
        local.swap(g_events);
    }
    for (auto &ev : local) {
        switch (ev.type) {
            case EV_SCAN_RESULT: handle_scan_result(ev); break;
            case EV_PAIR_DONE: handle_pair_done(ev); break;
            case EV_DIAL_DONE: handle_dial_done(ev); break;
            case EV_LINK_CLOSED: handle_link_closed(ev); break;
        }
    }
}

// ---------------------------------------------------------------------------
// D-Bus object/property helpers
// ---------------------------------------------------------------------------

const Props *props_for_path(const std::string &path, const char *iface, Props &storage) {
    if (path == kAdapterPath && !strcmp(iface, kAdapterIface)) {
        if (!g_adapter_ready) return nullptr;
        storage = adapter_props();
        return &storage;
    }
    if (path == kAdapterPath && !strcmp(iface, kAdminStatus)) {
        storage = admin_status_props();
        return &storage;
    }
    if (Dev *d = find_dev_by_path(path)) {
        if (!strcmp(iface, kDeviceIface) && (d->paired() || d->discovered)) {
            storage = device_props(*d);
            return &storage;
        }
    }
    return nullptr;
}

void handle_properties_get(DBusMessage *m, const std::string &path) {
    const char *iface = nullptr, *prop = nullptr;
    if (!dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &prop,
                               DBUS_TYPE_INVALID) || !iface || !prop) {
        reply_error(m, DBUS_ERROR_INVALID_ARGS, "Expected interface and property");
        return;
    }
    Props storage;
    const Props *p = props_for_path(path, iface, storage);
    if (!p) {
        reply_error(m, DBUS_ERROR_UNKNOWN_OBJECT, "Unknown object");
        return;
    }
    for (const auto &kv : *p) {
        if (kv.first == prop) {
            DBusMessage *r = dbus_message_new_method_return(m);
            DBusMessageIter it;
            dbus_message_iter_init_append(r, &it);
            append_variant(&it, kv.second);
            send_msg(r);
            return;
        }
    }
    reply_error(m, DBUS_ERROR_UNKNOWN_PROPERTY, "Unknown property");
}

void handle_properties_get_all(DBusMessage *m, const std::string &path) {
    const char *iface = nullptr;
    if (!dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID) || !iface) {
        reply_error(m, DBUS_ERROR_INVALID_ARGS, "Expected interface");
        return;
    }
    Props storage;
    const Props *p = props_for_path(path, iface, storage);
    if (!p) {
        reply_error(m, DBUS_ERROR_UNKNOWN_OBJECT, "Unknown object");
        return;
    }
    DBusMessage *r = dbus_message_new_method_return(m);
    DBusMessageIter it;
    dbus_message_iter_init_append(r, &it);
    append_props_array(&it, *p);
    send_msg(r);
}

void handle_properties_set(DBusMessage *m, const std::string &path) {
    if (path != kAdapterPath) {
        reply_error(m, DBUS_ERROR_PROPERTY_READ_ONLY, "Read only");
        return;
    }
    DBusMessageIter it, var;
    const char *iface = nullptr, *prop = nullptr;
    if (!dbus_message_iter_init(m, &it) ||
        dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) {
        reply_error(m, DBUS_ERROR_INVALID_ARGS, "Bad arguments");
        return;
    }
    dbus_message_iter_get_basic(&it, &iface);
    dbus_message_iter_next(&it);
    if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) {
        reply_error(m, DBUS_ERROR_INVALID_ARGS, "Bad arguments");
        return;
    }
    dbus_message_iter_get_basic(&it, &prop);
    dbus_message_iter_next(&it);
    if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_VARIANT) {
        reply_error(m, DBUS_ERROR_INVALID_ARGS, "Expected variant");
        return;
    }
    dbus_message_iter_recurse(&it, &var);
    if (!strcmp(iface, kAdapterIface)) {
        if (!strcmp(prop, "Powered") && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t b; dbus_message_iter_get_basic(&var, &b); g_powered = b;
        } else if (!strcmp(prop, "Pairable") && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t b; dbus_message_iter_get_basic(&var, &b); g_pairable = b;
        } else if (!strcmp(prop, "Discoverable") && dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t b; dbus_message_iter_get_basic(&var, &b); g_discoverable = b;
        } else if (!strcmp(prop, "DiscoverableTimeout") &&
                   dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_UINT32) {
            // Accept and ignore: no timeout is needed by the bridge.
        } else {
            reply_error(m, DBUS_ERROR_INVALID_ARGS, "Unsupported property");
            return;
        }
        reply_empty(m);
        return;
    }
    reply_error(m, DBUS_ERROR_UNKNOWN_PROPERTY, "Unknown property");
}

void send_get_managed_objects(DBusMessage *m) {
    DBusMessage *r = dbus_message_new_method_return(m);
    DBusMessageIter it, objs;
    dbus_message_iter_init_append(r, &it);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{oa{sa{sv}}}", &objs);
    if (g_adapter_ready) {
        DBusMessageIter entry, ifaces, ie;
        dbus_message_iter_open_container(&objs, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_OBJECT_PATH, &kAdapterPath);
        dbus_message_iter_open_container(&entry, DBUS_TYPE_ARRAY, "{sa{sv}}", &ifaces);
        dbus_message_iter_open_container(&ifaces, DBUS_TYPE_DICT_ENTRY, nullptr, &ie);
        dbus_message_iter_append_basic(&ie, DBUS_TYPE_STRING, &kAdapterIface);
        auto ap = adapter_props();
        append_props_array(&ie, ap);
        dbus_message_iter_close_container(&ifaces, &ie);
        dbus_message_iter_close_container(&entry, &ifaces);
        dbus_message_iter_close_container(&objs, &entry);
    }
    for (const auto &kv : g_devs) {
        const Dev &d = kv.second;
        if (!(d.paired() || (g_discovering.load() && d.discovered) || d.keep)) continue;
        DBusMessageIter entry, ifaces, ie;
        dbus_message_iter_open_container(&objs, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
        const char *dp = d.path.c_str();
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_OBJECT_PATH, &dp);
        dbus_message_iter_open_container(&entry, DBUS_TYPE_ARRAY, "{sa{sv}}", &ifaces);
        dbus_message_iter_open_container(&ifaces, DBUS_TYPE_DICT_ENTRY, nullptr, &ie);
        dbus_message_iter_append_basic(&ie, DBUS_TYPE_STRING, &kDeviceIface);
        append_props_array(&ie, device_props(d));
        dbus_message_iter_close_container(&ifaces, &ie);
        dbus_message_iter_close_container(&entry, &ifaces);
        dbus_message_iter_close_container(&objs, &entry);
    }
    dbus_message_iter_close_container(&it, &objs);
    send_msg(r);
}

const char *kIntrospectXml =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node>\n"
    "  <interface name=\"org.bluez.Adapter1\">\n"
    "    <method name=\"StartDiscovery\"/>\n"
    "    <method name=\"StopDiscovery\"/>\n"
    "    <method name=\"RemoveDevice\"><arg direction=\"in\" type=\"o\"/></method>\n"
    "  </interface>\n"
    "  <interface name=\"org.bluez.Device1\">\n"
    "    <method name=\"ConnectProfile\"><arg direction=\"in\" type=\"s\"/></method>\n"
    "    <method name=\"Pair\"/>\n"
    "    <method name=\"Disconnect\"/>\n"
    "  </interface>\n"
    "  <interface name=\"org.freedesktop.DBus.ObjectManager\">\n"
    "    <method name=\"GetManagedObjects\"/>\n"
    "  </interface>\n"
    "</node>\n";

void handle_method_call(DBusMessage *m) {
    const char *path_c = dbus_message_get_path(m);
    const char *iface_c = dbus_message_get_interface(m);
    const char *member_c = dbus_message_get_member(m);
    if (!path_c || !iface_c || !member_c) {
        reply_error(m, DBUS_ERROR_INVALID_ARGS, "Missing fields");
        return;
    }
    std::string path(path_c), iface(iface_c), member(member_c);

    if (!iface.compare(kIntrospect)) {
        // Introspectable.Introspect
        if (member == "Introspect") {
            DBusMessage *r = dbus_message_new_method_return(m);
            const char *xml = kIntrospectXml;
            dbus_message_append_args(r, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
            send_msg(r);
            return;
        }
    }
    if (iface == DBUS_INTERFACE_PROPERTIES) {
        if (member == "Get") handle_properties_get(m, path);
        else if (member == "GetAll") handle_properties_get_all(m, path);
        else if (member == "Set") handle_properties_set(m, path);
        else reply_error(m, DBUS_ERROR_UNKNOWN_METHOD, "Unknown property method");
        return;
    }
    if ((path == "/" || path == kAdapterPath || path == "/org/bluez") && iface == kObjectMgr) {
        if (member == "GetManagedObjects") send_get_managed_objects(m);
        else reply_error(m, DBUS_ERROR_UNKNOWN_METHOD, "Unknown object manager method");
        return;
    }
    if (path == "/org/bluez" || path == kAdapterPath || path == "/") {
        if (iface == kProfileMgr) {
            if (member == "RegisterProfile") {
                const char *ppath = nullptr, *uuid = nullptr;
                if (dbus_message_get_args(m, nullptr, DBUS_TYPE_OBJECT_PATH, &ppath,
                                          DBUS_TYPE_STRING, &uuid, DBUS_TYPE_INVALID)) {
                    std::string u = uuid;
                    std::transform(u.begin(), u.end(), u.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    g_profiles[u] = ppath;
                    if (u == kPhoneIapUuid) g_phone_profile = ppath;
                    LOGI(kTag, "profile registered %s", u.c_str());
                    reply_empty(m);
                } else {
                    reply_error(m, DBUS_ERROR_INVALID_ARGS, "Invalid arguments");
                }
                return;
            }
            if (member == "UnregisterProfile") {
                const char *ppath = nullptr;
                if (dbus_message_get_args(m, nullptr, DBUS_TYPE_OBJECT_PATH, &ppath, DBUS_TYPE_INVALID)) {
                    for (auto it = g_profiles.begin(); it != g_profiles.end();) {
                        if (it->second == ppath) it = g_profiles.erase(it); else ++it;
                    }
                    if (g_phone_profile == ppath) g_phone_profile.clear();
                    reply_empty(m);
                } else {
                    reply_error(m, DBUS_ERROR_INVALID_ARGS, "Invalid arguments");
                }
                return;
            }
            reply_error(m, DBUS_ERROR_UNKNOWN_METHOD, "Unknown profile method");
            return;
        }
        if (iface == kAgentMgr) {
            if (member == "RegisterAgent") {
                const char *apath = nullptr, *cap = nullptr;
                if (dbus_message_get_args(m, nullptr, DBUS_TYPE_OBJECT_PATH, &apath,
                                          DBUS_TYPE_STRING, &cap, DBUS_TYPE_INVALID)) {
                    g_agents[apath] = cap ? cap : "";
                    reply_empty(m);
                } else {
                    reply_error(m, DBUS_ERROR_INVALID_ARGS, "Invalid arguments");
                }
                return;
            }
            if (member == "UnregisterAgent" || member == "RequestDefaultAgent") {
                reply_empty(m);
                return;
            }
            reply_error(m, DBUS_ERROR_UNKNOWN_METHOD, "Unknown agent method");
            return;
        }
    }
    if (path == kAdapterPath && iface == kAdapterIface) {
        if (member == "StartDiscovery" || member == "startDiscovery") {
            handle_start_discovery(m);
            return;
        }
        if (member == "StopDiscovery" || member == "stopDiscovery") {
            handle_stop_discovery(m);
            return;
        }
        if (member == "RemoveDevice") {
            const char *p = nullptr;
            if (!dbus_message_get_args(m, nullptr, DBUS_TYPE_OBJECT_PATH, &p, DBUS_TYPE_INVALID) || !p) {
                reply_error(m, DBUS_ERROR_INVALID_ARGS, "Expected device path");
                return;
            }
            handle_remove_device(m, p);
            return;
        }
        if (member == "SetDiscoveryFilter") { reply_empty(m); return; }
        reply_error(m, DBUS_ERROR_UNKNOWN_METHOD, "Unknown adapter method");
        return;
    }
    if (path == kAdapterPath && iface == kAdminSet) {
        if (member == "SetServiceAllowList") { reply_empty(m); return; }
        reply_error(m, DBUS_ERROR_UNKNOWN_METHOD, "Unknown admin method");
        return;
    }
    if (Dev *d = find_dev_by_path(path)) {
        if (iface == kDeviceIface) {
            if (member == "ConnectProfile") { handle_connect_profile(path, m); return; }
            if (member == "Pair") {
                if (g_adapter_ready) handle_pair(d->mac, m);
                else reply_error(m, "org.bluez.Error.NotReady", "Adapter not ready");
                return;
            }
            if (member == "Disconnect") {
                if (g_link_established && g_link_mac == d->mac) g_pump_stop.store(true);
                reply_empty(m);
                return;
            }
            if (member == "CancelPairing") { reply_empty(m); return; }
            reply_error(m, DBUS_ERROR_UNKNOWN_METHOD, "Unknown device method");
            return;
        }
    }
    reply_error(m, DBUS_ERROR_UNKNOWN_OBJECT, "Unknown method or object");
}

void dispatch_bus() {
    dbus_connection_read_write(g_bus, 0);
    for (int i = 0; i < 64; ++i) {
        DBusMessage *m = dbus_connection_pop_message(g_bus);
        if (!m) break;
        if (dbus_message_get_type(m) == DBUS_MESSAGE_TYPE_METHOD_CALL) handle_method_call(m);
        dbus_message_unref(m);
    }
}

// ---------------------------------------------------------------------------
// Startup / main loop
// ---------------------------------------------------------------------------

bool is_atom_native_stack() {
    // Only hijack org.bluez on Intel Atom firmware that uses the Synergy/BSA
    // stack without kernel Bluetooth/BlueZ.
    if (::access("/sys/class/bluetooth", F_OK) == 0) return false;
    if (::access("/usr/lib64/libbsa.so", F_OK) != 0) return false;
    std::string out;
    FILE *f = popen("/usr/bin/bt-type 2>/dev/null", "r");
    if (!f) return false;
    char line[64] = {0};
    if (fgets(line, sizeof line, f)) out = line;
    pclose(f);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out == "bcm";
}

}  // namespace

int main() {
    setvbuf(stderr, nullptr, _IOLBF, 0);
    if (!is_atom_native_stack()) {
        LOGW(kTag, "not an Atom Synergy/BSA car; leaving org.bluez alone");
        return 0;
    }
    if (::pipe2(g_wake, O_CLOEXEC | O_NONBLOCK) != 0) {
        LOGE(kTag, "pipe failed: %s", std::strerror(errno));
        return 1;
    }
    LOGI(kTag, "init: opening system bus");
    {
        DBusError err = DBUS_ERROR_INIT;
        g_bus = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
        if (!g_bus) {
            LOGE(kTag, "system bus unavailable: %s", err.message ? err.message : "error");
            dbus_error_free(&err);
            return 1;
        }
        dbus_error_free(&err);
    }
    LOGI(kTag, "init: main connection ready");
    dbus_connection_set_exit_on_disconnect(g_bus, FALSE);
    {
        DBusError err = DBUS_ERROR_INIT;
        g_native = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
        if (!g_native) {
            LOGE(kTag, "native bus connection unavailable: %s", err.message ? err.message : "error");
            dbus_error_free(&err);
            return 1;
        }
        dbus_error_free(&err);
    }
    LOGI(kTag, "init: native connection ready");
    dbus_connection_set_exit_on_disconnect(g_native, FALSE);

    {
        LOGI(kTag, "init: requesting org.bluez");
        int name_result = -1;
        DBusMessage *m = dbus_message_new_method_call(
            DBUS_SERVICE_DBUS, DBUS_PATH_DBUS, DBUS_INTERFACE_DBUS, "RequestName");
        dbus_uint32_t flags = DBUS_NAME_FLAG_DO_NOT_QUEUE;
        const char *name = kBluez;
        if (!m || !dbus_message_append_args(m, DBUS_TYPE_STRING, &name, DBUS_TYPE_UINT32, &flags,
                                            DBUS_TYPE_INVALID)) {
            if (m) dbus_message_unref(m);
            LOGE(kTag, "cannot build RequestName call");
            return 1;
        }
        dbus_message_set_auto_start(m, FALSE);
        DBusError err = DBUS_ERROR_INIT;
        DBusMessage *reply = dbus_connection_send_with_reply_and_block(g_bus, m, 2000, &err);
        dbus_uint32_t value = 0;
        bool ok = reply && dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN &&
                  dbus_message_get_args(reply, nullptr, DBUS_TYPE_UINT32, &value, DBUS_TYPE_INVALID);
        if (reply) dbus_message_unref(reply);
        dbus_message_unref(m);
        if (!ok) {
            LOGE(kTag, "RequestName failed: %s", err.name ? err.name : "invalid reply");
        } else {
            name_result = static_cast<int>(value);
        }
        dbus_error_free(&err);
        if (name_result != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
            LOGW(kTag, "org.bluez not acquired (result=%d); bridge idle", name_result);
            return name_result < 0 ? 1 : 0;
        }
    }
    LOGI(kTag, "starting Atom BlueZ bridge");

    load_own_store();
    // Ask for a store save on first run so permissions exist.
    save_store();
    load_native_xml();

    auto start = std::chrono::steady_clock::now();
    auto next_native = start;
    auto next_xml = start + std::chrono::seconds(3);
    auto next_connected = start + std::chrono::seconds(2);
    struct stat previousServer{};
    bool seenServer = false;

    while (true) {
        // D-Bus input
        int busfd = -1;
        dbus_connection_get_unix_fd(g_bus, &busfd);
        pollfd pfds[2] = {{busfd, POLLIN, 0}, {g_wake[0], POLLIN, 0}};
        int timeout = 150;
        if (busfd >= 0) ::poll(pfds, 2, timeout);
        else std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (pfds[1].revents & POLLIN) {
            char tmp[64];
            while (::read(g_wake[0], tmp, sizeof tmp) > 0) {}
        }
        dispatch_bus();
        process_events();

        auto now = std::chrono::steady_clock::now();
        if (now >= next_native) {
            next_native = now + (g_adapter_ready ? std::chrono::seconds(3) : std::chrono::milliseconds(800));
            struct stat server{};
            if (!::stat("/var/run/bsa_server/bt-daemon-socket",&server) && S_ISSOCK(server.st_mode)) {
                if (seenServer && (previousServer.st_dev != server.st_dev ||
                    previousServer.st_ino != server.st_ino ||
                    previousServer.st_ctim.tv_sec != server.st_ctim.tv_sec ||
                    previousServer.st_ctim.tv_nsec != server.st_ctim.tv_nsec)) {
                    if (g_dial_active) g_dial_cancel.store(true);
                    g_pump_stop.store(true);
                    g_bsa.serverReplaced();
                    for (auto &entry : g_devs) entry.second.connected=false;
                    publish_sync();
                    next_connected = next_xml = now;
                    LOGI(kTag, "BSA service instance changed, retiring old link");
                }
                previousServer = server;
                seenServer = true;
            }
            poll_native_adapter();
        }
        const bool refreshDevices = now >= next_xml || now >= next_connected;
        if (now >= next_xml) {
            next_xml = now + std::chrono::seconds(5);
            load_native_xml();
        }
        if (now >= next_connected) next_connected = now + std::chrono::seconds(3);
        if (refreshDevices && g_adapter_ready && !g_discovering.load()) poll_native_connected();
        if (!dbus_connection_get_is_connected(g_bus)) {
            LOGE(kTag, "lost system bus");
            break;
        }
    }
    stop_old_pump();
    {
        std::lock_guard<std::mutex> guard(g_scan_mu);
        g_shutdown.store(true);
        stop_scan_thread_flag();
    }
    g_scan_ready.notify_one();
    if (g_scan_thread.joinable()) g_scan_thread.join();
    g_bsa.disconnect();
    ::unlink(kReadyMarker);
    return 1;
}
