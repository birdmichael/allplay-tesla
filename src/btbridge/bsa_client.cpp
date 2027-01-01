#include "bsa_client.h"
#include "log.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace carplay::wireless {

namespace {
constexpr const char* kTag = "bsa";
constexpr int kManagementLost = 0;
// Observed on synchronous gateway requests after the Atom server restarted.
// The same number in a phone's asynchronous result is not a transport error.
constexpr int kStaleGateway = 105;

BsaClient* g_active_client = nullptr;
std::mutex g_active_mu;

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string safe_cstr(const uint8_t* p, size_t max_len) {
    size_t n = 0;
    while (n < max_len && p[n] != 0) ++n;
    return std::string(reinterpret_cast<const char*>(p), n);
}

void ensure_parent_dir(const std::string& path) {
    auto pos = path.find_last_of('/');
    if (pos == std::string::npos || pos == 0) return;
    std::string dir = path.substr(0, pos);
    for (size_t i = 1; i <= dir.size(); ++i) {
        if (i == dir.size() || dir[i] == '/') {
            std::string sub = dir.substr(0, i);
            ::mkdir(sub.c_str(), 0700);
        }
    }
}

bool write_file_atomic(const std::string& path, const std::string& data) {
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = ::write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size());
    if (::close(fd)) ok = false;
    if (ok) ok = ::rename(tmp.c_str(), path.c_str()) == 0;
    if (!ok) ::unlink(tmp.c_str());
    return ok;
}

template <typename Pred>
bool wait_or_cancel(std::condition_variable& cv, std::unique_lock<std::mutex>& lk, int timeout_ms,
                    const BsaClient::CancelFn& cancelled, Pred done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline || (cancelled && cancelled())) return false;
        cv.wait_for(lk, std::chrono::milliseconds(100), done);
    }
    return true;
}
} // namespace

std::string format_bd_addr(const BdAddr& addr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
                  addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
    return buf;
}

std::optional<BdAddr> parse_bd_addr(const std::string& text) {
    std::string hex;
    hex.reserve(12);
    for (char c : text) {
        if (c == ':' || c == '-' || std::isspace(static_cast<unsigned char>(c))) continue;
        if (!std::isxdigit(static_cast<unsigned char>(c))) return std::nullopt;
        hex.push_back(c);
    }
    if (hex.size() != 12) return std::nullopt;
    Bytes raw = hex_decode(hex);
    if (raw.size() != 6) return std::nullopt;
    BdAddr out{};
    std::memcpy(out.data(), raw.data(), 6);
    return out;
}

// --- WirelessBtStore ---

bool WirelessBtStore::load(const std::string& path) {
    devices_.clear();
    std::ifstream f(path);
    if (!f.is_open()) return false;

    std::string line;
    std::map<std::string, std::string> kv;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }

    // Format:
    //   dev.<MAC_NO_COLONS>.mac=AA:BB:CC:DD:EE:FF
    //   dev.<MAC_NO_COLONS>.name=iPhone
    //   dev.<MAC_NO_COLONS>.link_key=<32 hex>
    //   dev.<MAC_NO_COLONS>.key_type=4
    // Also supports flat single-device keys (mac/name/link_key/key_type).
    if (kv.count("mac")) {
        if (auto mac = parse_bd_addr(kv["mac"])) {
            PairedBtDevice d;
            d.addr = *mac;
            d.name = kv["name"];
            if (kv.count("link_key")) {
                Bytes lk = hex_decode(kv["link_key"]);
                if (lk.size() == 16) {
                    std::memcpy(d.link_key.data(), lk.data(), 16);
                    d.has_link_key = true;
                }
            }
            if (kv.count("key_type")) {
                d.key_type = static_cast<uint8_t>(std::atoi(kv["key_type"].c_str()));
            }
            upsert(d);
        }
    }

    std::map<std::string, PairedBtDevice> by_tag;
    for (const auto& [k, v] : kv) {
        if (k.rfind("dev.", 0) != 0) continue;
        auto dot = k.find('.', 4);
        if (dot == std::string::npos) continue;
        std::string tag = k.substr(4, dot - 4);
        std::string field = k.substr(dot + 1);
        auto& d = by_tag[tag];
        if (field == "mac") {
            if (auto m = parse_bd_addr(v)) d.addr = *m;
        } else if (field == "name") {
            d.name = v;
        } else if (field == "link_key") {
            Bytes lk = hex_decode(v);
            if (lk.size() == 16) {
                std::memcpy(d.link_key.data(), lk.data(), 16);
                d.has_link_key = true;
            }
        } else if (field == "key_type") {
            d.key_type = static_cast<uint8_t>(std::atoi(v.c_str()));
        } else if (field == "forgotten") {
            d.forgotten = v == "1";
        }
    }
    for (const auto& [tag, d] : by_tag) {
        bool zero = std::all_of(d.addr.begin(), d.addr.end(), [](uint8_t b) { return b == 0; });
        if (!zero) upsert(d);
    }
    return true;
}

bool WirelessBtStore::save(const std::string& path) const {
    ensure_parent_dir(path);
    std::ostringstream f;
    f << "# CarPlay Wireless private Bluetooth pairing store\n";
    f << "# Isolated from factory btd bt_devices.xml / BTDevices.db\n";
    for (const auto& [mac_str, d] : devices_) {
        std::string tag;
        for (char c : mac_str) {
            if (c != ':') tag.push_back(c);
        }
        f << "dev." << tag << ".mac=" << mac_str << "\n";
        f << "dev." << tag << ".name=" << d.name << "\n";
        if (d.has_link_key) {
            f << "dev." << tag << ".link_key="
              << hex_encode(d.link_key.data(), d.link_key.size()) << "\n";
        }
        f << "dev." << tag << ".key_type=" << static_cast<int>(d.key_type) << "\n";
        if (d.forgotten) f << "dev." << tag << ".forgotten=1\n";
    }
    return write_file_atomic(path, f.str()); // 0600: Link Keys are secrets
}

void WirelessBtStore::upsert(const PairedBtDevice& dev) {
    devices_[format_bd_addr(dev.addr)] = dev;
}

std::optional<PairedBtDevice> WirelessBtStore::find(const BdAddr& addr) const {
    auto it = devices_.find(format_bd_addr(addr));
    if (it == devices_.end()) return std::nullopt;
    return it->second;
}

bool WirelessBtStore::remove(const BdAddr& addr) {
    return devices_.erase(format_bd_addr(addr)) > 0;
}

std::vector<PairedBtDevice> WirelessBtStore::list() const {
    std::vector<PairedBtDevice> out;
    out.reserve(devices_.size());
    for (const auto& kv : devices_) out.push_back(kv.second);
    return out;
}

// --- BsaClient dynamic symbols ---

struct BsaClient::Symbols {
    int (*BSA_MgtOpenInit)(bsa_abi::MgtOpen*) = nullptr;
    int (*BSA_MgtOpen)(bsa_abi::MgtOpen*) = nullptr;
    int (*BSA_MgtCloseInit)(bsa_abi::MgtClose*) = nullptr;
    int (*BSA_MgtClose)(bsa_abi::MgtClose*) = nullptr;

    int (*BSA_DmGetConfigInit)(bsa_abi::DmGetConfig*) = nullptr;
    int (*BSA_DmGetConfig)(bsa_abi::DmGetConfig*) = nullptr;
    int (*BSA_DmSetConfigInit)(bsa_abi::DmGetConfig*) = nullptr;
    int (*BSA_DmSetConfig)(bsa_abi::DmGetConfig*) = nullptr;

    int (*BSA_DiscStartInit)(bsa_abi::DiscStart*) = nullptr;
    int (*BSA_DiscStart)(bsa_abi::DiscStart*) = nullptr;
    int (*BSA_DiscAbortInit)(bsa_abi::DiscAbort*) = nullptr;
    int (*BSA_DiscAbort)(bsa_abi::DiscAbort*) = nullptr;

    int (*BSA_SecSetSecurityInit)(bsa_abi::SecSetSecurity*) = nullptr;
    int (*BSA_SecSetSecurity)(bsa_abi::SecSetSecurity*) = nullptr;
    int (*BSA_SecBondInit)(bsa_abi::SecBond*) = nullptr;
    int (*BSA_SecBond)(bsa_abi::SecBond*) = nullptr;
    int (*BSA_SecRemoveDeviceInit)(bsa_abi::SecBond*) = nullptr;
    int (*BSA_SecRemoveDevice)(bsa_abi::SecBond*) = nullptr;
    int (*BSA_SecSpCfmReplyInit)(bsa_abi::SecSpCfmReply*) = nullptr;
    int (*BSA_SecSpCfmReply)(bsa_abi::SecSpCfmReply*) = nullptr;
    int (*BSA_SecAddDeviceInit)(bsa_abi::SecAddDevice*) = nullptr;
    int (*BSA_SecAddDevice)(bsa_abi::SecAddDevice*) = nullptr;
    int (*BSA_SecCloseACLInit)(bsa_abi::SecCloseAcl*) = nullptr;
    int (*BSA_SecCloseACL)(bsa_abi::SecCloseAcl*) = nullptr;

    int (*BSA_DgEnableInit)(bsa_abi::DgEnable*) = nullptr;
    int (*BSA_DgEnable)(bsa_abi::DgEnable*) = nullptr;
    int (*BSA_DgDisableInit)(bsa_abi::DgDisable*) = nullptr;
    int (*BSA_DgDisable)(bsa_abi::DgDisable*) = nullptr;
    int (*BSA_DgOpenInit)(bsa_abi::DgOpen*) = nullptr;
    int (*BSA_DgOpen)(bsa_abi::DgOpen*) = nullptr;
    int (*BSA_DgCloseInit)(bsa_abi::DgClose*) = nullptr;
    int (*BSA_DgClose)(bsa_abi::DgClose*) = nullptr;

    uint8_t (*UIPC_Open)(uint8_t ch, void (*cback)(bsa_abi::BtHdr*)) = nullptr;
    void (*UIPC_Close)(uint8_t ch) = nullptr;
    uint8_t (*UIPC_SendBuf)(uint8_t ch, bsa_abi::BtHdr* p_msg) = nullptr;
    uint32_t (*UIPC_Read)(uint8_t ch, uint16_t* p_msg_evt, uint8_t* p_buf, uint32_t len) = nullptr;
    uint8_t (*UIPC_Ioctl)(uint8_t ch, uint32_t req, void* param) = nullptr;
    void* (*GKI_getbuf)(uint16_t size) = nullptr;
    void (*GKI_freebuf)(void* p_buf) = nullptr;
};

BsaClient::BsaClient() : sym_(new Symbols()) {}

BsaClient::~BsaClient() {
    disconnect();
    delete sym_;
    sym_ = nullptr;
}

bool BsaClient::load_symbols() {
    // dlopen can succeed with an incompatible firmware library. The
    // handle alone says nothing about the completeness of our ABI table.
    if (dl_bsa_) return symbols_ready_;

    // libbsa.so is linked with BIND_NOW and references ALSA + FDK-AAC without DT_NEEDED.
    dl_asound_ = ::dlopen("libasound.so.2", RTLD_LAZY | RTLD_GLOBAL);
    dl_aac_ = ::dlopen("libfdk-aac.so.2", RTLD_LAZY | RTLD_GLOBAL);
    if (!dl_aac_) dl_aac_ = ::dlopen("/usr/lib64/libfdk-aac.so.2", RTLD_LAZY | RTLD_GLOBAL);

    dl_bsa_ = ::dlopen("/usr/lib64/libbsa.so", RTLD_NOW);
    if (!dl_bsa_) dl_bsa_ = ::dlopen("libbsa.so", RTLD_NOW);
    if (!dl_bsa_) {
        LOGE(kTag, "dlopen(libbsa.so) failed: %s", ::dlerror());
        return false;
    }

#define LOAD_SYM(name) \
    do { \
        sym_->name = reinterpret_cast<decltype(sym_->name)>(::dlsym(dl_bsa_, #name)); \
        if (!sym_->name) { \
            LOGE(kTag, "dlsym(%s) failed: %s", #name, ::dlerror()); \
            return false; \
        } \
    } while (0)

    LOAD_SYM(BSA_MgtOpenInit);
    LOAD_SYM(BSA_MgtOpen);
    LOAD_SYM(BSA_MgtCloseInit);
    LOAD_SYM(BSA_MgtClose);
    LOAD_SYM(BSA_DmGetConfigInit);
    LOAD_SYM(BSA_DmGetConfig);
    LOAD_SYM(BSA_DmSetConfigInit);
    LOAD_SYM(BSA_DmSetConfig);
    LOAD_SYM(BSA_DiscStartInit);
    LOAD_SYM(BSA_DiscStart);
    LOAD_SYM(BSA_DiscAbortInit);
    LOAD_SYM(BSA_DiscAbort);
    LOAD_SYM(BSA_SecSetSecurityInit);
    LOAD_SYM(BSA_SecSetSecurity);
    LOAD_SYM(BSA_SecBondInit);
    LOAD_SYM(BSA_SecBond);
    LOAD_SYM(BSA_SecRemoveDeviceInit);
    LOAD_SYM(BSA_SecRemoveDevice);
    LOAD_SYM(BSA_SecSpCfmReplyInit);
    LOAD_SYM(BSA_SecSpCfmReply);
    LOAD_SYM(BSA_SecAddDeviceInit);
    LOAD_SYM(BSA_SecAddDevice);
    LOAD_SYM(BSA_SecCloseACLInit);
    LOAD_SYM(BSA_SecCloseACL);
    LOAD_SYM(BSA_DgEnableInit);
    LOAD_SYM(BSA_DgEnable);
    LOAD_SYM(BSA_DgDisableInit);
    LOAD_SYM(BSA_DgDisable);
    LOAD_SYM(BSA_DgOpenInit);
    LOAD_SYM(BSA_DgOpen);
    LOAD_SYM(BSA_DgCloseInit);
    LOAD_SYM(BSA_DgClose);
    LOAD_SYM(UIPC_Open);
    LOAD_SYM(UIPC_Close);
    LOAD_SYM(UIPC_SendBuf);
    LOAD_SYM(UIPC_Read);
    LOAD_SYM(UIPC_Ioctl);
    LOAD_SYM(GKI_getbuf);
    LOAD_SYM(GKI_freebuf);
#undef LOAD_SYM

    symbols_ready_ = true;
    return true;
}

bool BsaClient::connect(const std::string& uipc_path) {
    if (connected_.load()) return true;
    if (!load_symbols()) return false;

    {
        std::lock_guard<std::mutex> lk(g_active_mu);
        g_active_client = this;
    }

    bsa_abi::MgtOpen open_param{};
    sym_->BSA_MgtOpenInit(&open_param);
    std::strncpy(open_param.uipc_path, uipc_path.c_str(), sizeof(open_param.uipc_path) - 1);
    open_param.callback = &BsaClient::mgt_cback_trampoline;

    int st = sym_->BSA_MgtOpen(&open_param);
    if (st != 0) {
        LOGE(kTag, "BSA_MgtOpen(%s) failed: status=%d", uipc_path.c_str(), st);
        std::lock_guard<std::mutex> lk(g_active_mu);
        if (g_active_client == this) g_active_client = nullptr;
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(g_active_mu);
        // A disconnect can be delivered inside MgtOpen itself.
        if (g_active_client != this) return false;
        std::lock_guard<std::mutex> dg(dg_mu_);
        dg_close_pending_ = false;
        connected_.store(true);
    }
    LOGI(kTag, "Connected to bsa_server at %s", uipc_path.c_str());
    return true;
}

void BsaClient::serverReplaced() {
    // The old server may have vanished before dispatching MGT_DISCONNECT.
    // Do not close an old DG handle against a freshly started server.
    mgt_cback_trampoline(kManagementLost, nullptr);
}

void BsaClient::disconnect() {
    close_rfcomm();
    drop_late_open();
    disable_dg();
    if (connected_.exchange(false) && sym_ && sym_->BSA_MgtClose) {
        bsa_abi::MgtClose p{};
        sym_->BSA_MgtCloseInit(&p);
        int st = sym_->BSA_MgtClose(&p);
        LOGI(kTag, "BSA_MgtClose status=%d", st);
    }
    {
        std::lock_guard<std::mutex> lk(g_active_mu);
        if (g_active_client == this) g_active_client = nullptr;
    }
}

bool BsaClient::get_local_config(BdAddr& out_addr, std::string* out_name) {
    if (!connected_.load()) return false;
    bsa_abi::DmGetConfig cfg{};
    sym_->BSA_DmGetConfigInit(&cfg);
    int st = sym_->BSA_DmGetConfig(&cfg);
    if (st != 0) {
        LOGE(kTag, "BSA_DmGetConfig failed: status=%d", st);
        return false;
    }
    std::memcpy(out_addr.data(), cfg.raw + bsa_abi::DmGetConfig::kOffsetBdAddr, 6);
    if (out_name) {
        *out_name = safe_cstr(cfg.raw + bsa_abi::DmGetConfig::kOffsetName, 248);
    }
    LOGI(kTag, "Local BT adapter: disc=%u conn=%u",
         cfg.raw[bsa_abi::DmGetConfig::kOffsetDiscoverable],
         cfg.raw[bsa_abi::DmGetConfig::kOffsetConnectable]);
    return true;
}

bool BsaClient::set_visibility(bool discoverable, bool connectable) {
    if (!connected_.load()) return false;
    bsa_abi::DmGetConfig cfg{};
    sym_->BSA_DmSetConfigInit(&cfg);
    // Verified in app_mgr_set_discoverable (0x62f00):
    // offset 0x00 = config_mask (bit 0 = visibility), 0x05 = discoverable, 0x06 = connectable.
    uint32_t mask = 0x01;
    std::memcpy(cfg.raw, &mask, 4);
    cfg.raw[bsa_abi::DmGetConfig::kOffsetDiscoverable] = discoverable ? 1 : 0;
    cfg.raw[bsa_abi::DmGetConfig::kOffsetConnectable] = connectable ? 1 : 0;
    int st = sym_->BSA_DmSetConfig(&cfg);
    LOGI(kTag, "BSA_DmSetConfig(disc=%d, conn=%d) -> status=%d",
         discoverable ? 1 : 0, connectable ? 1 : 0, st);
    return st == 0;
}

std::vector<DiscoveredBtDevice> BsaClient::scan(int duration_units, int timeout_ms) {
    std::vector<DiscoveredBtDevice> result;
    if (!connected_.load()) return result;

    {
        std::lock_guard<std::mutex> lk(disc_mu_);
        disc_devices_.clear();
        disc_done_ = false;
    }

    bsa_abi::DiscStart p{};
    sym_->BSA_DiscStartInit(&p);
    p.duration = static_cast<uint16_t>(std::max(1, duration_units));
    p.cback = &BsaClient::disc_cback_trampoline;
    p.services = 0;
    p.mode = 0x11; // Regular BR/EDR inquiry (verified in app_disc_start_regular)

    int st = sym_->BSA_DiscStart(&p);
    if (st != 0) {
        LOGE(kTag, "BSA_DiscStart failed: status=%d", st);
        return result;
    }
    LOGI(kTag, "BT discovery started (duration=%u units)...", p.duration);

    std::unique_lock<std::mutex> lk(disc_mu_);
    bool finished = disc_cv_.wait_for(
        lk, std::chrono::milliseconds(timeout_ms), [this] { return disc_done_; });
    if (!finished) {
        lk.unlock();
        bsa_abi::DiscAbort ap{};
        sym_->BSA_DiscAbortInit(&ap);
        sym_->BSA_DiscAbort(&ap);
        lk.lock();
    }
    for (const auto& kv : disc_devices_) result.push_back(kv.second);
    return result;
}

void BsaClient::abort_scan() {
    if (!connected_.load() || !sym_ || !sym_->BSA_DiscAbort) return;
    bsa_abi::DiscAbort ap{};
    sym_->BSA_DiscAbortInit(&ap);
    sym_->BSA_DiscAbort(&ap);
    std::lock_guard<std::mutex> lk(disc_mu_);
    disc_done_ = true;
    disc_cv_.notify_all();
}

std::optional<PairedBtDevice> BsaClient::pair_device(const BdAddr& target, int timeout_ms) {
    if (!connected_.load()) return std::nullopt;

    {
        std::lock_guard<std::mutex> lk(pair_mu_);
        pair_target_ = target;
        pair_any_target_ = false;
        pair_done_ = false;
        pair_open_ = true;
        pair_asking_.clear();
        pair_result_.reset();
    }

    bsa_abi::SecSetSecurity sec{};
    sym_->BSA_SecSetSecurityInit(&sec);
    sec.simple_pairing_io_cap = 1; // DisplayYesNo (standard iOS numeric comparison popup)
    sec.sec_auth_req = 3;          // Matches bt_config.xml <auth>3</auth>
    sec.sec_cback = &BsaClient::sec_cback_trampoline;
    int st = sym_->BSA_SecSetSecurity(&sec);
    if (st != 0) {
        LOGE(kTag, "BSA_SecSetSecurity failed: status=%d", st);
        return std::nullopt;
    }

    // Clear any stale Link Key in bsa_server RAM so SSP pairing triggers cleanly
    // (does NOT touch btd's bt_devices.xml on disk).
    remove_device(target);

    bsa_abi::SecBond bond{};
    sym_->BSA_SecBondInit(&bond);
    std::memcpy(bond.bd_addr, target.data(), 6);
    st = sym_->BSA_SecBond(&bond);
    if (st != 0) {
        LOGE(kTag, "BSA_SecBond failed: status=%d", st);
        return std::nullopt;
    }
    LOGI(kTag, "BSA_SecBond initiated — confirm pairing popup on iPhone...");

    std::unique_lock<std::mutex> lk(pair_mu_);
    pair_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this] { return pair_done_; });
    pair_open_ = false;
    return pair_result_;
}

std::optional<PairedBtDevice> BsaClient::listen_for_pair(const std::optional<BdAddr>& clear_mac,
                                                         int timeout_ms, const CancelFn& cancelled,
                                                         PasskeyCb on_passkey) {
    if (!connected_.load()) return std::nullopt;

    {
        std::lock_guard<std::mutex> lk(pair_mu_);
        on_passkey_ = std::move(on_passkey);
        pair_target_ = clear_mac.value_or(BdAddr{});
        pair_any_target_ = !clear_mac.has_value();
        pair_done_ = false;
        pair_open_ = true;
        pair_asking_.clear();
        pair_result_.reset();
    }

    bsa_abi::SecSetSecurity sec{};
    sym_->BSA_SecSetSecurityInit(&sec);
    sec.simple_pairing_io_cap = 1; // DisplayYesNo
    sec.sec_auth_req = 3;
    sec.sec_cback = &BsaClient::sec_cback_trampoline;
    int st = sym_->BSA_SecSetSecurity(&sec);
    if (st != 0) {
        LOGE(kTag, "BSA_SecSetSecurity failed: status=%d", st);
        return std::nullopt;
    }

    if (clear_mac) remove_device(*clear_mac);

    set_visibility(true, true);
    LOGI(kTag, "Adapter is now discoverable in iPhone Bluetooth settings");

    std::optional<PairedBtDevice> res;
    {
        std::unique_lock<std::mutex> lk(pair_mu_);
        wait_or_cancel(pair_cv_, lk, timeout_ms, cancelled, [this] { return pair_done_; });
        pair_open_ = false;
        on_passkey_ = nullptr;
        res = pair_result_;
    }

    set_visibility(false, true);
    return res;
}

void BsaClient::remove_device(const BdAddr& addr) {
    if (!connected_.load()) return;
    bsa_abi::SecBond rm{};
    sym_->BSA_SecRemoveDeviceInit(&rm);
    std::memcpy(rm.bd_addr, addr.data(), 6);
    int st = sym_->BSA_SecRemoveDevice(&rm);
    LOGI(kTag, "BSA_SecRemoveDevice -> status=%d", st);
}

bool BsaClient::add_device_link_key(const PairedBtDevice& dev) {
    if (!connected_.load()) return false;
    if (!dev.has_link_key) {
        LOGW(kTag, "add_device_link_key: no link key stored");
        return false;
    }

    bsa_abi::SecAddDevice p{};
    sym_->BSA_SecAddDeviceInit(&p);
    std::memcpy(p.bd_addr, dev.addr.data(), 6);
    std::memcpy(p.link_key, dev.link_key.data(), 16);
    p.link_key_present = 1;
    p.trusted_services = 0xffffffffu;
    p.is_trusted = 1;
    p.key_type = dev.key_type;
    p.io_cap = 1;
    p.device_type = 1; // BR/EDR

    int st = sym_->BSA_SecAddDevice(&p);
    LOGI(kTag, "BSA_SecAddDevice(key_type=%u) -> status=%d",
         dev.key_type, st);
    return st == 0;
}

bool BsaClient::enable_dg() {
    if (!connected_.load()) return false;
    if (dg_enabled_.load()) return true;

    bsa_abi::DgEnable p{};
    sym_->BSA_DgEnableInit(&p);
    p.cback = &BsaClient::dg_cback_trampoline;
    int st = sym_->BSA_DgEnable(&p);
    if (st != 0) {
        LOGE(kTag, "BSA_DgEnable failed: status=%d", st);
        if (st == kStaleGateway) disconnect();
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_active_mu);
        if (!connected_.load()) return false;
        dg_enabled_.store(true);
    }
    LOGI(kTag, "BSA_DgEnable OK");
    return true;
}

void BsaClient::disable_dg() {
    if (!dg_enabled_.exchange(false)) return;
    if (sym_ && sym_->BSA_DgDisable) {
        bsa_abi::DgDisable p{};
        sym_->BSA_DgDisableInit(&p);
        int st = sym_->BSA_DgDisable(&p);
        LOGI(kTag, "BSA_DgDisable status=%d", st);
    }
}

bool BsaClient::open_rfcomm(const BdAddr& target, const std::array<uint8_t, 16>& uuid128,
                            int timeout_ms, const CancelFn& cancelled) {
    last_open_status_ = 0xffff;
    if (!enable_dg()) return false;
    close_rfcomm();
    drop_late_open();

    {
        std::unique_lock<std::mutex> lk(dg_mu_);
        // DgClose returns before the asynchronous close event. Do not
        // overlap it with a new open on the same gateway.
        if (dg_close_pending_ && !wait_or_cancel(dg_cv_, lk, 1200, cancelled,
                [this] { return !dg_close_pending_ || !connected_.load(); })) {
            if (cancelled && cancelled()) return false;
            lk.unlock();
            LOGW(kTag, "Gateway close not acknowledged, retiring stale session");
            disconnect();
            return false;
        }
        if (!connected_.load()) return false;
        dg_open_done_ = false;
        dg_target_ = target;
        dg_match_ = false;
        dg_open_status_ = 0xffff;
        dg_handle_ = 0;
        uipc_channel_ = 0;
    }
    {
        std::lock_guard<std::mutex> lk(rx_mu_);
        rx_queue_.clear();
        uipc_tx_blocked_ = false;
    }
    bsa_abi::DgOpen p{};
    sym_->BSA_DgOpenInit(&p);
    std::memcpy(p.bd_addr, target.data(), 6);
    p.service = 1;  // BSA_SPP_SERVICE_ID (RFCOMM with custom 128-bit UUID)
    p.sec_mask = 0; // Let peer / link manager negotiate link-key auth & encryption
    // IMPORTANT: leave p.service_name empty ("")! Broadcom BTA SDP filters remote
    // SDP records by ServiceName when non-empty (matching lgbt_pm_spp_open).
    p.uuid.len = 16;
    std::memcpy(p.uuid.uu128, uuid128.data(), 16);

    int st = sym_->BSA_DgOpen(&p);
    if (st != 0) {
        last_open_status_ = static_cast<unsigned>(st);
        LOGE(kTag, "BSA_DgOpen failed synchronously: status=%d", st);
        if (st == kStaleGateway) disconnect();
        return false;
    }
    LOGI(kTag, "BSA_DgOpen(iAP2 UUID) pending...");

    bool matches = false;
    uint16_t open_status = 0xffff;
    uint16_t handle = 0;
    uint8_t ch = 0;
    {
        std::unique_lock<std::mutex> lk(dg_mu_);
        if (!wait_or_cancel(dg_cv_, lk, timeout_ms, cancelled,
                            [this] { return dg_open_done_ || !connected_.load(); })) {
            dg_abandoned_ = true;
            LOGI(kTag, "BSA_DgOpen given up (%s)", cancelled && cancelled() ? "cancelled" : "no answer");
            return false;
        }
        if (!connected_.load() || (dg_open_status_ == 0 && rfcomm_eof_.load())) return false;
        open_status = dg_open_status_;
        matches = dg_match_;
        handle = dg_handle_;
        ch = uipc_channel_;
    }

    last_open_status_ = open_status;
    if (open_status != 0) {
        LOGW(kTag, "BSA_DG_OPEN_EVT failed: status=%u", open_status);
        return false;
    }

    if (!matches || (cancelled && cancelled())) {
        LOGW(kTag, "Discarding stale gateway result");
        close_dg(handle);
        return false;
    }
    uint8_t uok = sym_->UIPC_Open(ch, &BsaClient::uipc_cback_trampoline);
    if (!uok) {
        LOGE(kTag, "UIPC_Open(ch=%u) failed!", ch);
        close_dg(handle);
        return false;
    }
    // Kick RX ready immediately so queued RFCOMM bytes flow right away.
    sym_->UIPC_Ioctl(ch, bsa_abi::kUipcReqRxReady, nullptr);

    {
        std::lock_guard<std::mutex> lk(g_active_mu);
        std::lock_guard<std::mutex> dg(dg_mu_);
        if (!connected_.load() || rfcomm_eof_.load()) return false;
        rfcomm_open_.store(true);
    }
    LOGI(kTag, "RFCOMM connected! handle=%u uipc_channel=%u", handle, ch);
    return true;
}

void BsaClient::close_rfcomm() {
    if (!rfcomm_open_.exchange(false)) return;
    rfcomm_eof_.store(true);
    rx_cv_.notify_all();

    uint16_t handle = 0;
    uint8_t ch = 0;
    {
        std::lock_guard<std::mutex> lk(dg_mu_);
        handle = dg_handle_;
        ch = uipc_channel_;
        dg_handle_ = 0;
        uipc_channel_ = 0;
    }
    if (sym_ && ch != 0 && sym_->UIPC_Close) {
        sym_->UIPC_Close(ch);
    }
    close_dg(handle);
}

void BsaClient::close_dg(uint16_t handle) {
    if (!sym_ || handle == 0 || !sym_->BSA_DgClose) return;
    bsa_abi::DgClose cp{};
    sym_->BSA_DgCloseInit(&cp);
    cp.handle = handle;
    {
        std::lock_guard<std::mutex> lk(dg_mu_);
        if (!connected_.load()) return;
        dg_close_pending_ = true;
    }
    int st = sym_->BSA_DgClose(&cp);
    LOGI(kTag, "BSA_DgClose(handle=%u) status=%d", handle, st);
}

// The phone may accept a connection just after we stopped waiting for it: nobody uses that one.
void BsaClient::drop_late_open() {
    uint16_t handle = 0;
    {
        std::lock_guard<std::mutex> lk(dg_mu_);
        if (!std::exchange(dg_abandoned_, false) || !dg_open_done_ || dg_open_status_ != 0) return;
        handle = std::exchange(dg_handle_, 0);
        uipc_channel_ = 0;
    }
    close_dg(handle);
}

int BsaClient::rfcomm_read(uint8_t* dst, size_t max_len, int timeout_ms) {
    if (!dst || max_len == 0) return 0;
    std::unique_lock<std::mutex> lk(rx_mu_);
    if (rx_queue_.empty() && !rfcomm_eof_.load()) {
        rx_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                        [this] { return !rx_queue_.empty() || rfcomm_eof_.load(); });
    }
    if (rx_queue_.empty()) {
        return rfcomm_eof_.load() ? -1 : 0;
    }
    size_t n = std::min(max_len, rx_queue_.size());
    for (size_t i = 0; i < n; ++i) {
        dst[i] = rx_queue_.front();
        rx_queue_.pop_front();
    }
    return static_cast<int>(n);
}

bool BsaClient::rfcomm_write(const uint8_t* data, size_t len) {
    if (!rfcomm_open_.load() || !sym_) return false;
    uint8_t ch = 0;
    {
        std::lock_guard<std::mutex> lk(dg_mu_);
        ch = uipc_channel_;
    }
    if (ch == 0) return false;

    constexpr size_t kMaxChunk = 1024;
    size_t off = 0;
    while (off < len) {
        if (!rfcomm_open_.load() || rfcomm_eof_.load()) return false;
        size_t chunk = std::min(kMaxChunk, len - off);
        auto* hdr = static_cast<bsa_abi::BtHdr*>(
            sym_->GKI_getbuf(static_cast<uint16_t>(sizeof(bsa_abi::BtHdr) + chunk)));
        if (!hdr) {
            LOGE(kTag, "GKI_getbuf(%zu) returned null", sizeof(bsa_abi::BtHdr) + chunk);
            return false;
        }
        *hdr = bsa_abi::BtHdr{};
        hdr->len = static_cast<uint16_t>(chunk);
        std::memcpy(reinterpret_cast<uint8_t*>(hdr) + sizeof(bsa_abi::BtHdr), data + off, chunk);

        bool sent = false;
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (sym_->UIPC_SendBuf(ch, hdr) != 0) {
                sent = true;
                break;
            }
            // Backpressure: wait briefly for UIPC_TX_DATA_READY_EVT before retrying.
            std::unique_lock<std::mutex> lk(rx_mu_);
            uipc_tx_blocked_ = true;
            rx_cv_.wait_for(lk, std::chrono::milliseconds(50),
                            [this] { return !uipc_tx_blocked_ || rfcomm_eof_.load(); });
            if (rfcomm_eof_.load()) break;
        }
        if (!sent) {
            sym_->GKI_freebuf(hdr);
            LOGE(kTag, "UIPC_SendBuf(ch=%u, len=%zu) failed", ch, chunk);
            return false;
        }
        off += chunk;
    }
    return true;
}

bool BsaClient::close_acl(const BdAddr& target) {
    if (!connected_.load() || !sym_) return false;
    bsa_abi::SecCloseAcl p{};
    sym_->BSA_SecCloseACLInit(&p);
    std::memcpy(p.bd_addr, target.data(), 6);
    p.transport = 1; // BR/EDR
    int st = sym_->BSA_SecCloseACL(&p);
    LOGI(kTag, "BSA_SecCloseACL -> status=%d", st);
    return st == 0;
}

// --- Static BSA callback trampolines ---

void BsaClient::mgt_cback_trampoline(int evt, void* /*data*/) {
    LOGI(kTag, "BSA MGT event=%d", evt);
    if (evt != kManagementLost) return;
    // A suspend can restart the server without restarting the bridge. Do
    // not call into BSA from its callback or close old handles on a new
    // server. The next ordinary dial will open a fresh management session.
    std::lock_guard<std::mutex> active(g_active_mu);
    auto* self = std::exchange(g_active_client, nullptr);
    if (!self) return;
    self->connected_.store(false);
    self->dg_enabled_.store(false);
    self->rfcomm_open_.store(false);
    self->rfcomm_eof_.store(true);
    {
        std::lock_guard<std::mutex> lk(self->dg_mu_);
        self->dg_abandoned_ = self->dg_open_done_ = false;
        self->dg_handle_ = self->uipc_channel_ = 0;
    }
    self->dg_cv_.notify_all();
    self->rx_cv_.notify_all();
}

void BsaClient::disc_cback_trampoline(int evt, void* data) {
    BsaClient* self = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_active_mu);
        self = g_active_client;
    }
    if (self) self->on_disc_evt(evt, data);
}

void BsaClient::sec_cback_trampoline(int evt, void* data) {
    BsaClient* self = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_active_mu);
        self = g_active_client;
    }
    if (self) self->on_sec_evt(evt, data);
}

void BsaClient::dg_cback_trampoline(int evt, void* data) {
    BsaClient* self = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_active_mu);
        self = g_active_client;
    }
    if (self) self->on_dg_evt(evt, data);
}

void BsaClient::uipc_cback_trampoline(bsa_abi::BtHdr* p_msg) {
    BsaClient* self = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_active_mu);
        self = g_active_client;
    }
    if (self) self->on_uipc_evt(p_msg);
}

void BsaClient::on_disc_evt(int evt, void* data) {
    if (evt == bsa_abi::kDiscNewEvt && data) {
        const auto* raw = static_cast<const uint8_t*>(data);
        DiscoveredBtDevice dev;
        std::memcpy(dev.addr.data(), raw + bsa_abi::kDiscNewBdAddrOff, 6);
        std::memcpy(dev.cod.data(), raw + bsa_abi::kDiscNewCodOff, 3);
        dev.name = safe_cstr(raw + bsa_abi::kDiscNewNameOff, bsa_abi::kDiscNewNameMax);
        dev.rssi = static_cast<int8_t>(raw[bsa_abi::kDiscNewRssiOff]);

        std::string mac = format_bd_addr(dev.addr);
        std::lock_guard<std::mutex> lk(disc_mu_);
        auto it = disc_devices_.find(mac);
        if (it == disc_devices_.end()) {
            disc_devices_[mac] = dev;
            LOGI(kTag, "  found a device rssi=%d  cod=%02X%02X%02X",
                 dev.rssi, dev.cod[0], dev.cod[1], dev.cod[2]);
        } else {
            if (!dev.name.empty() && it->second.name.empty()) {
                it->second.name = dev.name;
            }
            it->second.rssi = dev.rssi;
        }
    } else if (evt == bsa_abi::kDiscCmplEvt) {
        std::lock_guard<std::mutex> lk(disc_mu_);
        disc_done_ = true;
        disc_cv_.notify_all();
    }
}

void BsaClient::on_sec_evt(int evt, void* data) {
    if (!data) return;
    const auto* raw = static_cast<const uint8_t*>(data);

    if (evt == bsa_abi::kSecSpCfmReqEvt) {
        BdAddr addr{};
        std::memcpy(addr.data(), raw + bsa_abi::kSecCfmBdAddrOff, 6);
        uint32_t num_val = 0;
        std::memcpy(&num_val, raw + bsa_abi::kSecCfmNumValOff, 4);
        uint8_t is_ble = raw[bsa_abi::kSecCfmIsBleOff];
        std::string name = safe_cstr(raw + bsa_abi::kSecCfmNameOff, 248);

        const std::string mac = format_bd_addr(addr);
        {
            // Pairing belongs to the car's own Bluetooth screen unless the user asked us for it. Then
            // the first phone to ask is served, and its user confirms the code we show.
            std::lock_guard<std::mutex> lk(pair_mu_);
            if (!pair_open_ || (!pair_any_target_ && addr != pair_target_)) {
                LOGI(kTag, "pairing request is not for us");
                return;
            }
            if (!pair_asking_.empty() && pair_asking_ != mac) {
                LOGW(kTag, "pairing request ignored: busy with another phone");
                return;
            }
            pair_asking_ = mac;
            if (on_passkey_) {
                char code[16];
                std::snprintf(code, sizeof(code), "%06u", num_val);
                on_passkey_(name, code);
            }
        }
        LOGI(kTag, "SSP Confirm Request: is_ble=%u -> accepting", is_ble);

        bsa_abi::SecSpCfmReply rep{};
        sym_->BSA_SecSpCfmReplyInit(&rep);
        std::memcpy(rep.bd_addr, addr.data(), 6);
        rep.accept = 1;
        rep.is_ble = is_ble;
        int st = sym_->BSA_SecSpCfmReply(&rep);
        LOGI(kTag, "BSA_SecSpCfmReply -> status=%d", st);
    } else if (evt == bsa_abi::kSecAuthCmplEvt) {
        BdAddr addr{};
        std::memcpy(addr.data(), raw + bsa_abi::kSecAuthBdAddrOff, 6);
        std::string name = safe_cstr(raw + bsa_abi::kSecAuthNameOff, 248);
        uint8_t key_present = raw[bsa_abi::kSecAuthKeyPresentOff];
        uint8_t key_type = raw[bsa_abi::kSecAuthKeyTypeOff];
        uint8_t success = raw[bsa_abi::kSecAuthSuccessOff];
        uint8_t fail_reason = raw[bsa_abi::kSecAuthFailReasonOff];

        LOGI(kTag, "AUTH_CMPL: success=%u fail_reason=%u key_present=%u key_type=%u",
             success, fail_reason, key_present, key_type);

        std::lock_guard<std::mutex> lk(pair_mu_);
        // While anybody may pair, a phone the car already knows can authenticate too: not the answer.
        const bool ours = pair_any_target_ ? pair_asking_ == format_bd_addr(addr) : addr == pair_target_;
        if (pair_open_ && ours) {
            if (success != 0 && key_present != 0) {
                PairedBtDevice dev;
                dev.addr = addr;
                dev.name = name;
                std::memcpy(dev.link_key.data(), raw + bsa_abi::kSecAuthKeyOff, 16);
                dev.has_link_key = true;
                dev.key_type = key_type;
                pair_result_ = dev;
            }
            pair_done_ = true;
            pair_cv_.notify_all();
        }
    } else {
        LOGD(kTag, "BSA SEC event=%d", evt);
    }
}

void BsaClient::on_dg_evt(int evt, void* data) {
    if (evt == bsa_abi::kDgOpenEvt && data) {
        const auto* msg = static_cast<const bsa_abi::DgOpenMsg*>(data);
        LOGI(kTag, "BSA_DG_OPEN_EVT: status=%u handle=%u uipc_ch=%u",
             msg->status, msg->handle, msg->uipc_channel);
        std::lock_guard<std::mutex> lk(dg_mu_);
        if (!connected_.load()) return;
        // A successful OPEN starts a new channel lifetime. Any CLOSE
        // received before this point belonged to the preceding connection.
        if (msg->status == 0) rfcomm_eof_.store(false);
        dg_match_ = msg->service == 1 && msg->uipc_channel>=11 && msg->uipc_channel<=30 &&
                    !std::memcmp(msg->bd_addr,dg_target_.data(),dg_target_.size());
        dg_open_status_ = msg->status;
        dg_handle_ = msg->handle;
        uipc_channel_ = msg->uipc_channel;
        dg_open_done_ = true;
        dg_cv_.notify_all();
    } else if (evt == bsa_abi::kDgCloseEvt) {
        LOGI(kTag, "BSA_DG_CLOSE_EVT");
        std::lock_guard<std::mutex> lk(dg_mu_);
        dg_close_pending_ = false;
        dg_cv_.notify_all();
        rfcomm_open_.store(false);
        rfcomm_eof_.store(true);
        rx_cv_.notify_all();
    }
}

void BsaClient::on_uipc_evt(bsa_abi::BtHdr* p_msg) {
    if (!p_msg) return;
    uint16_t evt = p_msg->event;
    uint8_t ch = static_cast<uint8_t>(p_msg->layer_specific & 0xffu);

    if (evt == bsa_abi::kUipcRxDataReadyEvt) {
        {
            std::lock_guard<std::mutex> lk(dg_mu_);
            if (!connected_.load() || ch!=uipc_channel_ || !ch) return;
        }
        uint8_t tmp[1024];
        uint16_t dummy_evt = 0;
        size_t total = 0;
        for (;;) {
            uint32_t n = sym_->UIPC_Read(ch, &dummy_evt, tmp, sizeof(tmp));
            if (n == 0) break;
            total += n;
            std::lock_guard<std::mutex> lk(rx_mu_);
            if (n>sizeof tmp || rx_queue_.size()+n > 128*1024) {
                // RFCOMM is a byte stream. Never drop a fragment and then
                // feed the remainder into a desynchronised iAP2 parser.
                rx_queue_.clear();
                rfcomm_eof_.store(true);
                rx_cv_.notify_all();
                LOGW(kTag, "BSA receive backlog exceeded, closing this stream");
                return;
            }
            rx_queue_.insert(rx_queue_.end(), tmp, tmp + n);
        }
        if (total > 0) rx_cv_.notify_all();
        sym_->UIPC_Ioctl(ch, bsa_abi::kUipcReqRxReady, nullptr);
    } else if (evt == bsa_abi::kUipcTxDataReadyEvt) {
        std::lock_guard<std::mutex> lk(rx_mu_);
        uipc_tx_blocked_ = false;
        rx_cv_.notify_all();
    } else if (evt == bsa_abi::kUipcCloseEvt) {
        LOGI(kTag, "UIPC_CLOSE_EVT on ch=%u", ch);
        std::lock_guard<std::mutex> lk(dg_mu_);
        if (ch == uipc_channel_) {
            rfcomm_open_.store(false);
            rfcomm_eof_.store(true);
            rx_cv_.notify_all();
        }
    }

    // Verified in app_dg_uipc_cback (0xc4068): callback MUST free p_msg.
    sym_->GKI_freebuf(p_msg);
}

} // namespace carplay::wireless
