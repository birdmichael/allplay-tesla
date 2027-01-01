#include "airplay/audio_stream.h"
#include "audio_reorder.h"

#include "common/log.h"
#include "crypto/chacha20poly1305.h"
#include "crypto/hkdf.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace core::airplay {

namespace {
constexpr size_t kRtpHeader  = 12;
constexpr size_t kNonceTail  = 8;
constexpr size_t kMaxDatagram = 4096;
constexpr int    kTimeoutMs  = 50;  // bound TEARDOWN latency even when RTP is idle
}  // namespace

AudioStream::AudioStream(core::IAudioOutput::Role role,
                         std::function<std::unique_ptr<core::IUdpSocket>()> makeUdp,
                         const std::vector<uint8_t>& sharedSecret,
                         const std::string& streamConnectionIdDecimal,
                         AudioCodec codec, int sampleRate, int channels,
                         core::IAudioOutput* output)
    : mainMusic_(role == core::IAudioOutput::Role::Main && codec == AudioCodec::AAC_LC),
      codec_(codec), sampleRate_(sampleRate), channels_(channels), output_(output)
{
    const auto key = crypto::hkdfSha512(sharedSecret,
                                        "DataStream-Salt" + streamConnectionIdDecimal,
                                        "DataStream-Output-Encryption-Key", 32);
    std::copy(key.begin(), key.end(), key_.begin());

    std::string err;
    dataSock_ = makeUdp();
    if (!dataSock_ || !dataSock_->bind(0, &err)) {
        LOG_WARN("Audio data UDP bind failed: %s", err.c_str());
        return;
    }
    dataPort_ = dataSock_->port();

    controlSock_ = makeUdp();
    if (controlSock_) controlSock_->bind(0, &err);
    controlPort_ = controlSock_ ? controlSock_->port() : 0;

    if (output_) {
        ownedOutput_ = output_->makeStream(role);
        if (ownedOutput_) output_ = ownedOutput_.get();
        output_->configure(codec_, sampleRate_, channels_);
    }
    stop_.store(false);
    thread_ = std::thread([this] { run(); });
    LOG_INFO("Audio stream ready dataPort=%u controlPort=%u (codec=%d %dHz %dch)",
             dataPort_, controlPort_, int(codec_), sampleRate_, channels_);
}

AudioStream::~AudioStream() { stop(); }

void AudioStream::stop()
{
    if (stop_.exchange(true)) return;
    stopInput();
    if (thread_.joinable()) thread_.join();
    if (ownedOutput_) ownedOutput_->reset();
    if (dataSock_) dataSock_->close();
    if (controlSock_) controlSock_->close();
}

void AudioStream::run()
{
    uint8_t buf[kMaxDatagram];
    AudioReorder reorder(mainMusic_);
    auto emit = [&](const uint8_t* data, size_t size, uint32_t stamp) {
        if (output_) output_->feed(data, size, stamp);
        std::lock_guard<std::mutex> lock(timingMutex_);
        timing_ = {stamp, std::chrono::system_clock::now()};
        if (mainMusic_ && size > 6) lastMusic_ = std::chrono::steady_clock::now();
    };
    // A batch gap alone does not imply loss. Keep reporting abnormal gaps
    // after the first 40 batches, without logging every packet on a bad link.
    auto nextIncident = std::chrono::steady_clock::time_point{};
    auto lastRx = std::chrono::steady_clock::now();
    uint16_t lastSeq = 0;
    bool haveLast = false;
    int gapLogs = 0;
    uint64_t audioPkts = 0;

    while (!stop_.load()) {
        const int timeout = reorder.receiveTimeout(std::chrono::steady_clock::now(), kTimeoutMs);
        const int n = timeout ? dataSock_->recv(buf, sizeof buf, timeout) : 0;
        if (n <= 0) {
            if (n == 0 && mainMusic_ && !stop_.load())
                reorder.drain(std::chrono::steady_clock::now(), emit);
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        const auto gapMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastRx).count();
        lastRx = now;

        // wire = [12B RTP header][ciphertext][16B tag][8B nonce]
        if (size_t(n) < kRtpHeader + 16 + kNonceTail) continue;

        std::array<uint8_t, 12> nonce{};
        std::memcpy(nonce.data() + 4, buf + n - kNonceTail, kNonceTail);   // 4 zero + trailing 8B

        const size_t ctLen = size_t(n) - kRtpHeader - kNonceTail;          // ciphertext + tag
        std::vector<uint8_t> pt;
        if (!crypto::chachaOpen(key_.data(), nonce,
                                buf + 4, 8,             // AAD = header[4..12] (timestamp+SSRC)
                                buf + kRtpHeader, ctLen,
                                &pt))
            continue;   // authentication failed (drop packet, non-fatal)

        const uint32_t sample = (uint32_t(buf[4]) << 24) | (uint32_t(buf[5]) << 16) |
                                (uint32_t(buf[6]) << 8) | uint32_t(buf[7]);
        const uint16_t seq = uint16_t((buf[2] << 8) | buf[3]);   // RTP sequence number (for reordering)
        if (mainMusic_ && haveLast && (gapMs > 500 || uint16_t(seq - lastSeq) != 1) && now >= nextIncident) {
            LOG_WARN("AAC arrival mono_ms=%lld gap_ms=%lld seq_delta=%d",
                     (long long)std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count(),
                     (long long)gapMs, int(int16_t(uint16_t(seq - lastSeq))));
            nextIncident = now + std::chrono::seconds(1);
        }
        if (gapMs > 80 && gapLogs < 40) {
            ++gapLogs;
            LOG_WARN("Audio receive gap %lldms (seq %u->%u, dropped %d)", (long long)gapMs,
                     unsigned(haveLast ? lastSeq : seq), unsigned(seq),
                     haveLast ? int(int16_t(uint16_t(seq - lastSeq)) - 1) : 0);
        }
        lastSeq = seq;
        haveLast = true;

        if (pt.size() > 0) {
            if (++audioPkts == 1) {
                LOG_INFO("Audio packet #1 payload=%zuB", pt.size());
            } else if (audioPkts % 500 == 0) {
                LOG_INFO("Audio packet #%llu payload=%zuB sample=%u", (unsigned long long)audioPkts,
                         pt.size(), sample);
            }
        }
        reorder.push(pt.data(), pt.size(), sample, seq, now, emit);
    }
}

}  // namespace core::airplay
