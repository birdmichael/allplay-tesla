#pragma once

#include "bytes.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace carplay::wireless {

using BdAddr = std::array<uint8_t, 6>;

// Apple iAP2 Bluetooth RFCOMM UUIDs (big-endian 128-bit)
// Phone-side iAP2 server (head unit connects outbound to iPhone):
inline constexpr std::array<uint8_t, 16> kAppleIap2PhoneServerUuid = {
    0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde,
    0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xfe
};
// Accessory-side iAP2 server (optional incoming listener):
inline constexpr std::array<uint8_t, 16> kAppleIap2AccessoryUuid = {
    0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde,
    0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xff
};

std::string format_bd_addr(const BdAddr& addr);
std::optional<BdAddr> parse_bd_addr(const std::string& text);

// Persistent paired-device record stored in our private wireless_bt.properties
// (NEVER touches factory btd's bt_devices.xml or BTDevices.db).
struct PairedBtDevice {
    BdAddr addr{};
    std::string name;
    std::array<uint8_t, 16> link_key{};
    bool has_link_key = false;
    uint8_t key_type = 0;
    bool forgotten = false; // the phone does not know the key any more: not to be called (see LostKeyCheck)
};

class WirelessBtStore {
public:
    bool load(const std::string& path);
    bool save(const std::string& path) const;

    void upsert(const PairedBtDevice& dev);
    std::optional<PairedBtDevice> find(const BdAddr& addr) const;
    bool remove(const BdAddr& addr);
    std::vector<PairedBtDevice> list() const;

private:
    std::map<std::string, PairedBtDevice> devices_;
};

// --- Binary-verified Broadcom BSA ABI (Tesla MCU2 x86_64 /usr/lib64/libbsa.so) ---
namespace bsa_abi {

struct BtUuid {
    uint16_t len = 16;
    uint16_t pad = 0;
    uint8_t uu128[16]{};
};
static_assert(sizeof(BtUuid) == 20, "BtUuid size mismatch");
static_assert(offsetof(BtUuid, uu128) == 4, "BtUuid uu128 offset mismatch");

struct MgtOpen {
    char uipc_path[100]{};
    uint32_t pad = 0;
    void (*callback)(int evt, void* data) = nullptr;
};
static_assert(sizeof(MgtOpen) == 0x70, "MgtOpen size mismatch");
static_assert(offsetof(MgtOpen, callback) == 0x68, "MgtOpen callback offset mismatch");

struct MgtClose {
    uint32_t dummy = 0;
};
static_assert(sizeof(MgtClose) == 4, "MgtClose size mismatch");

struct DmGetConfig {
    uint8_t raw[0x450]{};
    // Verified in lgbt_dm_get_device_info: +0x07 bd_addr[6], +0x0d name[248]
    static constexpr size_t kOffsetDiscoverable = 0x05;
    static constexpr size_t kOffsetConnectable = 0x06;
    static constexpr size_t kOffsetBdAddr = 0x07;
    static constexpr size_t kOffsetName = 0x0d;
};
static_assert(sizeof(DmGetConfig) == 0x450, "DmGetConfig size mismatch");

struct DiscStart {
    uint16_t duration = 0;
    uint8_t pad0[6]{};
    void (*cback)(int evt, void* data) = nullptr;
    uint32_t services = 0;
    uint8_t pad1[12]{};
    uint8_t mode = 0;
    uint8_t pad2[7]{};
};
static_assert(sizeof(DiscStart) == 0x28, "DiscStart size mismatch");
static_assert(offsetof(DiscStart, cback) == 0x08, "DiscStart cback offset mismatch");
static_assert(offsetof(DiscStart, services) == 0x10, "DiscStart services offset mismatch");
static_assert(offsetof(DiscStart, mode) == 0x20, "DiscStart mode offset mismatch");

struct DiscAbort {
    uint32_t dummy = 0;
};
static_assert(sizeof(DiscAbort) == 4, "DiscAbort size mismatch");

// DISC callback event IDs (verified in app_generic_disc_cback)
constexpr int kDiscNewEvt = 0;
constexpr int kDiscCmplEvt = 1;
constexpr int kDiscDevInfoEvt = 2;
constexpr int kDiscRemoteNameEvt = 3;

// Offsets inside tBSA_DISC_NEW_MSG (verified at 0x70af0..0x70e36)
constexpr size_t kDiscNewBdAddrOff = 0x00;
constexpr size_t kDiscNewCodOff = 0x06;
constexpr size_t kDiscNewNameOff = 0x09;
constexpr size_t kDiscNewNameMax = 249;
constexpr size_t kDiscNewRssiOff = 0x102;

struct SecSetSecurity {
    uint8_t simple_pairing_io_cap = 0;
    uint8_t sec_auth_req = 0;
    uint8_t ssp_debug = 0;
    uint8_t pad0[5]{};
    void (*sec_cback)(int evt, void* data) = nullptr;
    uint8_t pad1[8]{};
};
static_assert(sizeof(SecSetSecurity) == 0x18, "SecSetSecurity size mismatch");
static_assert(offsetof(SecSetSecurity, sec_cback) == 0x08, "SecSetSecurity cback offset mismatch");

// SEC callback event IDs (verified in app_mgr_security_callback jump table 0xeb960)
constexpr int kSecLinkUpEvt = 0;
constexpr int kSecLinkDownEvt = 1;
constexpr int kSecPinReqEvt = 2;
constexpr int kSecAuthCmplEvt = 3;
constexpr int kSecBondCancelCmplEvt = 4;
constexpr int kSecAuthorizeEvt = 5;
constexpr int kSecSpCfmReqEvt = 6;

// Offsets inside tBSA_SEC_CFM_REQ_MSG (SEC evt 6, verified at 0x6a83b..0x6a900)
constexpr size_t kSecCfmBdAddrOff = 0x00;
constexpr size_t kSecCfmNameOff = 0x09;
constexpr size_t kSecCfmNumValOff = 0x104;
constexpr size_t kSecCfmIsBleOff = 0x109;

// Offsets inside tBSA_SEC_AUTH_CMPL_MSG (SEC evt 3, verified at 0x6a724..0x6b757)
constexpr size_t kSecAuthBdAddrOff = 0x00;
constexpr size_t kSecAuthNameOff = 0x06;
constexpr size_t kSecAuthKeyPresentOff = 0xff;
constexpr size_t kSecAuthKeyOff = 0x100;
constexpr size_t kSecAuthKeyTypeOff = 0x110;
constexpr size_t kSecAuthSuccessOff = 0x111;
constexpr size_t kSecAuthFailReasonOff = 0x112;

struct SecBond {
    uint8_t bd_addr[6]{};
};
static_assert(sizeof(SecBond) == 6, "SecBond size mismatch");

struct SecSpCfmReply {
    uint8_t bd_addr[6]{};
    uint8_t accept = 0;
    uint8_t is_ble = 0;
};
static_assert(sizeof(SecSpCfmReply) == 8, "SecSpCfmReply size mismatch");

struct SecAddDevice {
    uint8_t bd_addr[6]{};           // 0x00
    uint8_t class_of_device[3]{};   // 0x06
    uint8_t link_key[16]{};         // 0x09
    uint8_t link_key_present = 0;   // 0x19
    uint8_t pad0[2]{};              // 0x1a
    uint32_t trusted_services = 0;  // 0x1c
    uint8_t is_trusted = 0;         // 0x20
    uint8_t key_type = 0;           // 0x21
    uint8_t io_cap = 0;             // 0x22
    uint8_t pad1[0x102]{};          // 0x23..0x124
    uint8_t device_type = 1;        // 0x125 (1 = BR/EDR)
    uint8_t pad2[0x5a]{};           // 0x126..0x17f
};
static_assert(sizeof(SecAddDevice) == 0x180, "SecAddDevice size mismatch");
static_assert(offsetof(SecAddDevice, link_key) == 0x09, "SecAddDevice link_key offset");
static_assert(offsetof(SecAddDevice, link_key_present) == 0x19, "SecAddDevice key_present offset");
static_assert(offsetof(SecAddDevice, trusted_services) == 0x1c, "SecAddDevice trusted_services offset");
static_assert(offsetof(SecAddDevice, is_trusted) == 0x20, "SecAddDevice is_trusted offset");
static_assert(offsetof(SecAddDevice, key_type) == 0x21, "SecAddDevice key_type offset");
static_assert(offsetof(SecAddDevice, io_cap) == 0x22, "SecAddDevice io_cap offset");
static_assert(offsetof(SecAddDevice, device_type) == 0x125, "SecAddDevice device_type offset");

struct SecCloseAcl {
    uint8_t bd_addr[6]{};
    uint8_t transport = 1; // 1 = BR/EDR
};
static_assert(sizeof(SecCloseAcl) == 7, "SecCloseAcl size mismatch");

struct DgEnable {
    void (*cback)(int evt, void* data) = nullptr;
};
static_assert(sizeof(DgEnable) == 8, "DgEnable size mismatch");

struct DgDisable {
    uint8_t dummy = 0;
};
static_assert(sizeof(DgDisable) == 1, "DgDisable size mismatch");

struct DgListen {
    uint8_t service = 1; // 1 = BSA_SPP_SERVICE_ID
    uint8_t sec_mask = 0;
    char service_name[35]{};
    uint8_t pad = 0;
    uint16_t handle = 0;
    BtUuid uuid;
};
static_assert(sizeof(DgListen) == 0x3c, "DgListen size mismatch");
static_assert(offsetof(DgListen, handle) == 0x26, "DgListen handle offset");
static_assert(offsetof(DgListen, uuid) == 0x28, "DgListen uuid offset");

struct DgOpen {
    uint8_t bd_addr[6]{};
    uint8_t service = 1; // 1 = BSA_SPP_SERVICE_ID
    uint8_t sec_mask = 0;
    char service_name[35]{};
    uint8_t pad = 0;
    BtUuid uuid;
};
static_assert(sizeof(DgOpen) == 0x40, "DgOpen size mismatch");
static_assert(offsetof(DgOpen, service) == 0x06, "DgOpen service offset");
static_assert(offsetof(DgOpen, uuid) == 0x2c, "DgOpen uuid offset");

struct DgClose {
    uint16_t handle = 0;
};
static_assert(sizeof(DgClose) == 2, "DgClose size mismatch");

struct DgOpenMsg {
    uint16_t status = 0;        // 0x00
    uint8_t bd_addr[6]{};       // 0x02
    uint8_t service = 0;        // 0x08
    uint8_t pad = 0;            // 0x09
    uint16_t handle = 0;        // 0x0a
    uint8_t uipc_channel = 0;   // 0x0c
};
static_assert(offsetof(DgOpenMsg, bd_addr) == 0x02, "DgOpenMsg bd_addr offset");
static_assert(offsetof(DgOpenMsg, handle) == 0x0a, "DgOpenMsg handle offset");
static_assert(offsetof(DgOpenMsg, uipc_channel) == 0x0c, "DgOpenMsg uipc_channel offset");

constexpr int kDgOpenEvt = 0;
constexpr int kDgCloseEvt = 1;

struct BtHdr {
    uint16_t event = 0;
    uint16_t len = 0;
    uint16_t offset = 0;
    uint16_t layer_specific = 0;
};
static_assert(sizeof(BtHdr) == 8, "BtHdr size mismatch");

constexpr uint16_t kUipcCloseEvt = 0x03;
constexpr uint16_t kUipcRxDataReadyEvt = 0x04;
constexpr uint16_t kUipcTxDataReadyEvt = 0x05;
constexpr uint32_t kUipcReqRxReady = 0x08;

} // namespace bsa_abi

struct DiscoveredBtDevice {
    BdAddr addr{};
    std::string name;
    int8_t rssi = 0;
    std::array<uint8_t, 3> cod{};
};

// Dynamic client for Tesla MCU2's Broadcom BSA daemon (/usr/lib64/libbsa.so).
class BsaClient {
public:
    // Polled about ten times a second by the calls that wait for a phone; true makes them give up.
    using CancelFn = std::function<bool()>;
    // The code the phone shows as well, for the user to compare.
    using PasskeyCb = std::function<void(const std::string& device_name, const std::string& code)>;

    BsaClient();
    ~BsaClient();

    BsaClient(const BsaClient&) = delete;
    BsaClient& operator=(const BsaClient&) = delete;

    // Preloads libasound.so.2 + libfdk-aac.so.2, dlopens libbsa.so, and calls BSA_MgtOpen.
    bool connect(const std::string& uipc_path = "/var/run/bsa_server/");
    void disconnect();
    void serverReplaced();
    bool is_connected() const { return connected_.load(); }

    // Queries local Bluetooth adapter MAC + name via BSA_DmGetConfig.
    bool get_local_config(BdAddr& out_addr, std::string* out_name = nullptr);

    // Sets Classic BT visibility (discoverable / connectable) via BSA_DmSetConfig.
    bool set_visibility(bool discoverable, bool connectable);

    // Classic Bluetooth inquiry scan (duration_sec * 1.28s, default ~10s).
    std::vector<DiscoveredBtDevice> scan(int duration_units = 8, int timeout_ms = 14000);
    // Abort an in-flight scan so the controller is free for pairing/dialing.
    void abort_scan();

    // SSP pairing against target MAC: registers security callback, calls BSA_SecBond,
    // auto-confirms numeric comparison (printing 6-digit passkey), and returns captured Link Key.
    // NEVER writes to btd's bt_devices.xml or BTDevices.db.
    std::optional<PairedBtDevice> pair_device(const BdAddr& target, int timeout_ms = 35000);

    // Passive SSP pairing mode: temporarily makes adapter discoverable, waits for iPhone
    // to tap "Tesla Model 3" and initiate SSP pairing, captures Link Key privately, then
    // restores discoverable=false. Optional clear_mac clears any stale RAM key first.
    std::optional<PairedBtDevice> listen_for_pair(const std::optional<BdAddr>& clear_mac,
                                                  int timeout_ms = 60000,
                                                  const CancelFn& cancelled = nullptr,
                                                  PasskeyCb on_passkey = nullptr);
    // Makes bsa_server forget a phone's Link Key (its RAM only).
    void remove_device(const BdAddr& addr);

    // Injects an existing paired device's Link Key into bsa_server RAM via BSA_SecAddDevice.
    bool add_device_link_key(const PairedBtDevice& dev);

    // Enables BSA Data Gateway (RFCOMM/SPP) subsystem.
    bool enable_dg();
    void disable_dg();

    // Opens an outbound RFCOMM connection to the iPhone's 128-bit iAP2 UUID and attaches UIPC.
    bool open_rfcomm(const BdAddr& target, const std::array<uint8_t, 16>& uuid128,
                     int timeout_ms = 15000, const CancelFn& cancelled = nullptr);
    void close_rfcomm();
    bool is_rfcomm_open() const { return rfcomm_open_.load(); }
    // Of the last open_rfcomm: 0 = connected, 65535 = no answer in time, else what the car's stack said.
    unsigned last_open_status() const { return last_open_status_; }

    // Blocking read/write over the open UIPC RFCOMM channel.
    // read() returns >0 bytes read, 0 on timeout, -1 on EOF/closed.
    int rfcomm_read(uint8_t* dst, size_t max_len, int timeout_ms);
    bool rfcomm_write(const uint8_t* data, size_t len);

    // Actively drops BR/EDR ACL link (e.g. after Wi-Fi CarPlay handoff completes).
    bool close_acl(const BdAddr& target);

private:
    bool load_symbols();
    void close_dg(uint16_t handle);
    void drop_late_open();

    static void mgt_cback_trampoline(int evt, void* data);
    static void disc_cback_trampoline(int evt, void* data);
    static void sec_cback_trampoline(int evt, void* data);
    static void dg_cback_trampoline(int evt, void* data);
    static void uipc_cback_trampoline(bsa_abi::BtHdr* p_msg);

    void on_disc_evt(int evt, void* data);
    void on_sec_evt(int evt, void* data);
    void on_dg_evt(int evt, void* data);
    void on_uipc_evt(bsa_abi::BtHdr* p_msg);

    void* dl_asound_ = nullptr;
    void* dl_aac_ = nullptr;
    void* dl_bsa_ = nullptr;
    bool symbols_ready_ = false;

    struct Symbols;
    Symbols* sym_ = nullptr;

    std::atomic<bool> connected_{false};
    std::atomic<bool> dg_enabled_{false};
    std::atomic<bool> rfcomm_open_{false};
    std::atomic<bool> rfcomm_eof_{false};

    // Discovery state
    std::mutex disc_mu_;
    std::condition_variable disc_cv_;
    bool disc_done_ = false;
    std::map<std::string, DiscoveredBtDevice> disc_devices_;

    // Pairing state
    std::mutex pair_mu_;
    std::condition_variable pair_cv_;
    BdAddr pair_target_{};
    bool pair_any_target_ = false;
    bool pair_done_ = false;
    bool pair_open_ = false; // only then are pairing requests ours to answer
    std::string pair_asking_; // the first phone that asked; others are turned down
    PasskeyCb on_passkey_;
    std::optional<PairedBtDevice> pair_result_;

    // DG / UIPC RFCOMM state
    std::mutex dg_mu_;
    std::condition_variable dg_cv_;
    bool dg_close_pending_ = false;
    bool dg_open_done_ = false;
    BdAddr dg_target_{};
    bool dg_match_ = false;
    bool dg_abandoned_ = false; // we stopped waiting; the phone may still answer
    uint16_t dg_open_status_ = 0xffff;
    uint16_t dg_handle_ = 0;
    uint8_t uipc_channel_ = 0;
    unsigned last_open_status_ = 0; // caller's thread only

    std::mutex rx_mu_;
    std::condition_variable rx_cv_;
    std::deque<uint8_t> rx_queue_;
    bool uipc_tx_blocked_ = false;
};

} // namespace carplay::wireless
