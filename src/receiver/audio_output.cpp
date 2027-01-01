#include "audio_output.h"
#ifdef ALLPLAY_ATOM_VOICE
#include "atom_voice.h"
#endif
#include "park_audio.h"
#include "media_route.h"
#include "music_onset.h"
#include "music_buffer.h"
#include "car_audio.h"
#include "drive_status.h"

#include <alsa/asoundlib.h>
#include <opus/opus.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
// The Atom configuration routes chromium_app through ALSA's shared mixer.
// Use mediaserver only when no factory web mixer is present.
const bool atomMixer = nativeMixerAvailable();
MediaRoute cabinRoute("/var/run/audiod/audiod.sock", atomMixer ? nativePlayback : nullptr, atomMixer,
                      atomMixer ? pauseNativePlayback : nullptr, atomMixer ? nativePlayerRunning : nullptr);
std::atomic<uint64_t> controlGeneration{0};
std::atomic<int64_t> musicControlsUntil{0};
std::atomic<uint64_t> audibleStream{0};
std::atomic<int64_t> lastOutput{0}, lastInput{0};
int64_t audioNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::atomic<int> mixBits{100 << 8 | 100 << 16};
std::atomic<unsigned> audioRevision{0};
allplay::AudioMix currentMix() {
    const int bits = mixBits.load();
    return {bits & 255, (bits >> 8) & 255, bits >> 16};
}
}
void updateAudioMix(allplay::AudioMix mix, bool reset) {
    mixBits.store(mix.mode | mix.media << 8 | mix.prompt << 16);
    if (reset) {
        ++audioRevision;
        cabinRoute.repair();
    }
}
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Codec = core::AudioCodec;
constexpr int rate = 48000;
constexpr int queueChannels = 2;
using Block = std::vector<int16_t>;

// Settings page switch "蓝牙连接时，音频在车机播放". Off keeps the CarPlay
// connection and video but releases the audiod route and drops audio.
bool carAudioEnabled() {
    static std::mutex mutex;
    static bool enabled = false;
    static bool logged = false;
    static Clock::time_point next{};
    auto now = Clock::now();
    std::lock_guard<std::mutex> lock(mutex);
    if (now < next) return enabled;
    next = now + 250ms;
    bool current = false;
    if (!car_audio_read(NULL, &current)) current = false;
    bool changed = !logged || current != enabled;
    enabled = current;
    logged = true;
    if (changed)
        std::fprintf(stderr, "car audio output %s\n", current ? "enabled" : "disabled");
    return enabled;
}

struct Sink {
    std::string name;
    int channels;
    MediaRoute* route;
};
struct Outputs {
    Sink media, prompt;
    PromptActivity* activity;
};

// Owned by a single writer thread. ALSA's PipeWire plugin routes the named
// PCM to the car's mixer. Never fall back to a raw device or change its gain.
class Pcm {
    snd_pcm_t* handle = nullptr;
    const Sink* active = nullptr;
public:
    Pcm() = default;
    Pcm(const Pcm&) = delete;
    ~Pcm() { close(); }

    bool valid() const {
        return !active || !active->route || (carAudioEnabled() && active->route->valid());
    }

    void close() {
        if (!handle) return;
        snd_pcm_drop(handle);
        snd_pcm_close(handle);
        handle = nullptr;
        if (active && active->route) active->route->release();
        active = nullptr;
    }
    bool open(const Sink& sink, const MediaRoute::MusicStart& start = {}, bool* retryStart = nullptr) {
        if (handle) return active == &sink && valid();
        const char* device = sink.name.c_str();
        // Enable the audiod route before attaching the ALSA client. Opening
        // the media PCM while its stream is not enabled makes audiod report
        // "awe_in_media: Broken pipe" and repump the audio graph, which can
        // stop the A2B clock and hang the UI.
        if (sink.route && (!carAudioEnabled() || !sink.route->acquire(&device, start, retryStart))) return false;
        int rc = snd_pcm_open(&handle, device, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
        if (rc >= 0 && !std::strcmp(device, "chromium_app") &&
            snd_pcm_type(handle) != SND_PCM_TYPE_DMIX) rc = -ENODEV;
        if (rc >= 0)
            rc = snd_pcm_set_params(handle, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                    sink.channels, rate, 1, 120000);
        if (rc < 0) {
            std::fprintf(stderr, "playback open %s failed: %s\n", device, snd_strerror(rc));
            if (handle) {
                snd_pcm_close(handle);
                handle = nullptr;
            }
            if (sink.route) {
                sink.route->fail();
                sink.route->release();
            }
            return false;
        }
        // The reference audio graph uses a 2048-frame quantum. Allow two full cycles
        // plus scheduling jitter, even for 20 ms mono Opus packets.
        snd_pcm_uframes_t buffer = 0, period = 0;
        snd_pcm_get_params(handle, &buffer, &period);
        active = &sink;
        std::fprintf(stderr, "playback opened device=%s rate=%d channels=%d S16_LE buffer=%lu period=%lu\n",
                     device, rate, sink.channels, buffer, period);
        return true;
    }

    // Partial writes and back pressure are normal. Limit every wait so the
    // RTSP thread can stop a paused stream even if the server stops draining.
    int write(const Block& block, const std::atomic<bool>& stop,
              const std::atomic<uint64_t>* permit = nullptr) {
        const int channels = active->channels;
        size_t offset = 0;
        bool prepared = false;
        auto deadline = Clock::now() + 500ms;
        while (offset < block.size() && !stop.load()) {
            if (active->route && !active->route->waitWritable(stop)) return -ECANCELED;
            if (permit && uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now().time_since_epoch()).count()) >= permit->load()) break;
            if (!valid()) return -ECANCELED;
            if (Clock::now() >= deadline) {
                if (active->route) active->route->fail();
                return -ETIMEDOUT;
            }
            auto rc = snd_pcm_writei(handle, block.data() + offset, (block.size() - offset) / channels);
            if (rc > 0) {
#ifdef ALLPLAY_ATOM_VOICE
                if (channels==2 && active->route)
                    allplay::AtomVoice::played(block.data()+offset,size_t(rc));
#endif
                offset += size_t(rc) * channels;
                prepared = false;
                continue;
            }
            if (rc == 0 || rc == -EAGAIN) {
                rc = snd_pcm_wait(handle, 20);
                if (rc >= 0) continue;
            }
            if (rc == -EINTR) continue;
            // A second xrun without any successful write is a broken path,
            // not a short starvation. Do not spin on prepare for 500 ms.
            if (rc != -EPIPE || prepared || snd_pcm_prepare(handle) < 0) {
                if (active->route) active->route->fail();
                return int(rc);
            }
            prepared = true;
            ++underruns;
            if (beforeRestart && !beforeRestart()) return -ECANCELED;
        }
        return int(offset / channels);
    }
    unsigned underruns = 0;
    std::function<bool()> beforeRestart;
};

class Player {
    const Outputs& outputs;
    const bool alternate;
    std::deque<Block> queue;
    size_t queued = 0;
    std::mutex mutex;
    std::condition_variable ready;
    std::atomic<bool> stopping{false};
    std::thread worker;
    uint64_t dropped = 0, overflow = 0, policyDrop = 0, routeDrop = 0, unknownDrop = 0;
    bool music = false;
    MusicOnset onset;
    MusicBuffer buffer; // protected by mutex
    uint64_t missing = 0, extended = 0;
    bool pendingStart = false;
    std::atomic<int64_t> intentUntil{0};
    std::atomic<uint64_t> stream{0};
    bool mainMusic() const { return music && !alternate && outputs.media.route; }

    // Loopback tests have no rootd. Both real sinks share the same switch.
    bool enabled() const { return !outputs.media.route || carAudioEnabled(); }

    void run() {
        const Sink* sink = alternate && !outputs.prompt.name.empty() ? &outputs.prompt : &outputs.media;
        Pcm pcm;
        uint64_t written = 0;
        int peak = 0;
        auto report = Clock::time_point{};
        bool prebuffer = true;
        unsigned revision = audioRevision.load();
        const bool buffered = music && !alternate;
        if (buffered) {
            // Refill BEFORE the first write to a prepared device. Waiting
            // after writing a single block risks another immediate xrun.
            pcm.beforeRestart = [&] {
                const auto at = audioNowMs();
                std::unique_lock<std::mutex> lock(mutex);
                const auto queuedMs = queued / queueChannels / 48;
                buffer.underrun();
                ready.wait_for(lock, std::chrono::milliseconds(MusicBuffer::refillMs(queuedMs)), [&]{
                    return stopping.load() || pendingStart || queued >= 24000 * queueChannels;
                });
                const bool superseded = pendingStart;
                lock.unlock();
                std::fprintf(stderr, "audio underrun mono_ms=%lld stream=aac total=%u queued_ms=%zu wait_ms=%lld\n",
                             (long long)at, pcm.underruns, queuedMs, (long long)(audioNowMs()-at));
                return !superseded && !stopping.load() && revision == audioRevision.load() && enabled() &&
                       currentMix().gain(false, true, false);
            };
        }
        int level = 100;
        // SETUP may start this worker before the event channel is ready.
        // Bind the first usable generation once, never follow a replacement.
        auto session = controlGeneration.load();

        while (!stopping.load()) {
            Block block;
            bool starting = false;
            uint64_t blockStream = 0;
            {
                std::unique_lock<std::mutex> lock(mutex);
                // Wake periodically so a settings change can release the route
                // even when no new audio arrives.
                ready.wait_for(lock, 250ms, [&]{ return stopping.load() || !queue.empty(); });
                if (stopping.load()) break;
                const auto mix = currentMix();
                const unsigned wanted = audioRevision.load();
                if (revision != wanted || !enabled() || !mix.gain(alternate, music, false)) {
                    if (revision != wanted && mainMusic()) {
                        onset.repair();
                        session = controlGeneration.load();
                    }
                    revision = wanted;
                    pendingStart = false;
                    intentUntil = 0;
                    buffer.reset();
                    if (mainMusic()) sink->route->endMusic(stream.exchange(0));
                    dropped += queued / queueChannels;
                    policyDrop += queued / queueChannels;
                    queue.clear();
                    queued = 0;
                    prebuffer = true;
                } else if (queue.empty()) {
                    lock.unlock();
                    if (!pcm.valid()) {
                        pcm.close();
                        prebuffer = true;
                    }
                    continue;
                } else {
                    // iPhone AAC arrives in bursts of 18 packets (~384 ms). Leave
                    // headroom for network jitter before consuming the first burst.
                    if (prebuffer) {
                        const auto begin = Clock::now();
                        const auto delay = buffered ? std::chrono::milliseconds(MusicBuffer::initialMs) :
                                           (music ? 75ms : 80ms);
                        const auto readyToStart = [&]{
                            return stopping.load() || (!music && queued >= 3840 * queueChannels) ||
                                   (buffered && (queued >= 36 * 1024 * queueChannels ||
                                                 revision != audioRevision.load()));
                        };
                        // A fresh burst after a route or policy reset needs the
                        // same headroom as the first one, even on the same SETUP.
                        if (!ready.wait_until(lock, begin + delay, readyToStart) && buffered &&
                            MusicBuffer::burst(queued / queueChannels)) {
                            ready.wait_until(lock, begin + std::chrono::milliseconds(MusicBuffer::burstMs),
                                             readyToStart);
                        }
                        prebuffer = false;
                        if (buffered && (revision != audioRevision.load() || !enabled() ||
                            !currentMix().gain(alternate, music, false))) continue;
                    }
                    if (stopping.load()) break;
                    starting = pendingStart;
                    pendingStart = false;
                    blockStream = stream.load();
                    block = std::move(queue.front());
                    queue.pop_front();
                    queued -= block.size();
                }
            }
            if (block.empty()) {
                pcm.close();
                continue;
            }
            const size_t frames = block.size() / queueChannels;
            MediaRoute::MusicStart start;
            if (mainMusic() && !session) session = controlGeneration.load();
            if (starting && intentUntil.load() > audioNowMs()) {
                if (!pcm.valid()) pcm.close();
                start = [&] {
                    bool on = false;
                    return intentUntil.load() > audioNowMs() && session &&
                           session == controlGeneration.load() && !stopping.load() &&
                           blockStream && blockStream == stream.load() && revision == audioRevision.load() &&
                           musicControlsUntil.load() > audioNowMs() && currentMix().gain(false, true, false) &&
                           !(outputs.activity && outputs.activity->active()) && car_audio_read(nullptr, &on) && on;
                };
            }
            bool retryStart = false;
            bool opened = pcm.open(*sink, start, &retryStart);
            if (!opened && sink == &outputs.prompt) {
                if (outputs.activity) outputs.activity->clear();
                // Keep this prompt audible on systems missing the navigation PCM.
                // A new SETUP gets a fresh attempt at the dedicated output.
                sink = &outputs.media;
                std::fprintf(stderr, "alternate audio fallback device=%s\n", sink->name.c_str());
                opened = pcm.open(*sink);
            }
            // Keep stereo in the queue until the device is known. Fold both
            // channels into the mono navigation node without clipping.
            if (opened && sink->channels == 1) {
                for (size_t i = 0; i < frames; ++i)
                    block[i] = int16_t((int(block[2*i]) + int(block[2*i+1])) / 2);
                block.resize(frames);
            }
            // Attenuate this stream only. Ramp over a short interval so the
            // prompt and settings transitions don't step the master volume.
            const int gain = currentMix().gain(alternate, music, outputs.activity && outputs.activity->active());
            if (gain != 100 || level != gain) {
                for (size_t i = 0; i < block.size(); ++i) {
                    if (i % (sink->channels * 10) == 0) level += (gain > level) - (gain < level);
                    block[i] = int16_t(int(block[i]) * level / 100);
                }
            }
            auto previousUnderruns = pcm.underruns;
            const int n = opened ? pcm.write(block, stopping) : -ENODEV;
            if (sink == &outputs.prompt && outputs.activity) {
                if (n < 0) outputs.activity->clear();
                else if (n > 0 && !stopping.load()) outputs.activity->written();
            }
            if (n < 0) {
                if (opened && n != -ECANCELED) std::fprintf(stderr, "playback write %s failed: %s\n",
                                         sink->name.c_str(), snd_strerror(n));
                const bool transient = mainMusic() && sink->route->transientLoss();
                const bool unavailable = mainMusic() && sink->route->playerUnavailable();
                pcm.close();
                // Only transient contention retries. A failed cabin PCM stays
                // disarmed across new streams until explicit audio repair.
                std::unique_lock<std::mutex> lock(mutex);
                dropped += frames;
                auto &discard = unavailable ? unknownDrop : routeDrop;
                discard += frames;
                buffer.reset();
                const auto canRetryStart = [&] {
                    return retryStart && !pendingStart && blockStream && blockStream == stream.load() &&
                           (!session || session == controlGeneration.load()) &&
                           revision == audioRevision.load() && intentUntil.load() > audioNowMs();
                };
                if ((transient || unavailable || canRetryStart()) && !pendingStart) {
                    // PCM is already closed. Discard stale data now, keep new
                    // arrivals and retry once through the full acquire checks.
                    discard += queued / queueChannels;
                    dropped += queued / queueChannels;
                    queue.clear();
                    queued = 0;
                    ready.wait_for(lock, transient ? 120ms : (unavailable ? 350ms : 300ms),
                                   [&]{ return stopping.load() || pendingStart; });
                    if (canRetryStart()) pendingStart = true;
                    prebuffer = true;
                    continue;
                }
                ready.wait_for(lock, 1s, [&]{ return stopping.load() || pendingStart; });
                if (!pendingStart) {
                    discard += queued / queueChannels;
                    dropped += queued / queueChannels;
                    queue.clear();
                    queued = 0;
                }
                prebuffer = true;
                continue;
            }
            written += n;
            if (!buffered && previousUnderruns != pcm.underruns) {
                prebuffer = true;
                std::fprintf(stderr, "audio underrun mono_ms=%lld stream=%s total=%u\n",
                             (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                 Clock::now().time_since_epoch()).count(),
                             alternate ? "alternate" : (music ? "aac" : "voice/pcm"), pcm.underruns);
            }
            int blockPeak = 0;
            for (int i = 0; i < n * sink->channels; ++i)
                blockPeak = std::max(blockPeak, std::abs(int(block[i])));
            peak = std::max(peak, blockPeak);
            if (music && !alternate && sink->route && blockPeak > 8) {
                lastOutput = audioNowMs();
                if (session && session == controlGeneration.load()) {
                    sink->route->musicWritten(blockStream, session);
                    audibleStream.store(blockStream);
                }
            }
            if (n && Clock::now() >= report) {
                std::fprintf(stderr, "playback device=%s frames_written=%llu underruns=%u stream=%s peak=%d\n",
                             sink->name.c_str(), (unsigned long long)written, pcm.underruns,
                             alternate ? "alternate" : (music ? "aac" : "voice/pcm"), peak);
                if (buffered) {
                    uint64_t holes, added, discarded;
                    size_t queueMs;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        queueMs = queued / queueChannels / 48;
                        holes = missing;
                        added = extended;
                        discarded = dropped;
                    }
                    std::fprintf(stderr, "AAC buffer mono_ms=%lld queued_ms=%zu missing_frames=%llu extended_samples=%llu dropped_samples=%llu\n",
                                 (long long)audioNowMs(), queueMs, (unsigned long long)holes,
                                 (unsigned long long)added, (unsigned long long)discarded);
                }
                peak = 0;
                report = Clock::now() + 10s;
            }
        }
        pcm.close();
        std::lock_guard<std::mutex> lock(mutex);
        if (buffered)
            std::fprintf(stderr, "Music discard frames overflow=%llu settings_or_resume=%llu route=%llu player_unknown=%llu mono_ms=%lld\n",
                        (unsigned long long)overflow,(unsigned long long)policyDrop,
                        (unsigned long long)routeDrop,(unsigned long long)unknownDrop,(long long)audioNowMs());
        std::fprintf(stderr, "playback stopped device=%s frames_written=%llu dropped=%llu underruns=%u\n",
                     sink->name.c_str(), (unsigned long long)written, (unsigned long long)dropped, pcm.underruns);
    }
public:
    Player(const Outputs& devices, bool prompt) : outputs(devices), alternate(prompt) {}
    ~Player() { stop(); }
    void start(bool aac) {
        if (outputs.media.name.empty()) return;
        music = aac;
        onset = {};
        intentUntil = 0;
        pendingStart = false;
        stopping = false;
        worker = std::thread([this] { run(); });
    }
    void enqueue(Block block, bool emptyAac, uint32_t stamp, int count, int inputRate) {
        if (block.empty() || !worker.joinable()) return;
        if (mainMusic()) lastInput = audioNowMs();
        if (!enabled() || !currentMix().gain(alternate, music, false)) {
            std::lock_guard<std::mutex> lock(mutex);
            onset.mute();
            intentUntil = 0;
            buffer.reset();
            return;
        }
        // Two AAC bursts fit even if the playback thread is descheduled.
        const size_t limit = queueChannels * (music ? MusicBuffer::ceiling : rate / 4);
        std::lock_guard<std::mutex> lock(mutex);
        if (mainMusic()) {
            if (atomMixer) {
                const bool audible = std::any_of(block.begin(), block.end(),
                    [](int16_t v) { return v > 8 || v < -8; });
                const auto action = onset.observe(audible, emptyAac, outputs.media.route->blocked());
                if (action == MusicOnset::Action::prime) {
                    intentUntil = 0;
                    pendingStart = false;
                    return;
                }
                if (action == MusicOnset::Action::play) {
                    // Discard any buffered tail from before the phone resumed.
                    policyDrop += queued / queueChannels;
                    dropped += queued / queueChannels;
                    queue.clear();
                    queued = 0;
                    buffer.reset();
                    stream = outputs.media.route->beginMusic();
                    intentUntil = audioNowMs() + 2000;
                    pendingStart = true;
                }
            }
            if (!stream.load()) stream = outputs.media.route->beginMusic();
        }
        if (music && !alternate) {
            const auto change = buffer.process(block, queue.empty() ? nullptr : &queue.back(),
                                               stamp, count, inputRate, queued / queueChannels);
            missing += change.missing;
            extended += change.extended;
        }
        while (!queue.empty() && queued + block.size() > limit) {
            overflow += queue.front().size() / queueChannels;
            dropped += queue.front().size() / queueChannels;
            queued -= queue.front().size();
            queue.pop_front();
        }
        queued += block.size();
        queue.push_back(std::move(block));
        ready.notify_one();
    }
    void stop() {
        if (!worker.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            if (mainMusic()) outputs.media.route->endMusic(stream.exchange(0));
        }
        ready.notify_one();
        worker.join();
        queue.clear();
        queued = dropped = missing = extended = 0;
        overflow = policyDrop = routeDrop = unknownDrop = 0;
        buffer.reset();
    }
};

// Each stream owns its decoder and PCM handle. Only the RTP thread calls
// feed(), and AudioStream joins that thread before reset() releases resources.
class Audio final : public core::IAudioOutput {
    const Outputs outputs;
    Player player;
    const bool mediaPcm;
    Codec codec = Codec::AAC_LC;
    int inputRate = 0, inputChannels = 0;
    AVCodecContext* aac = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    OpusDecoder* opus = nullptr;
    SwrContext* converter = nullptr;
    AVSampleFormat format = AV_SAMPLE_FMT_NONE;
    uint64_t packets = 0, frames = 0, samples = 0;
    bool configured = false, reportedError = false;

    bool openAac() {
        if (inputRate != 44100 && inputRate != rate) return false;
        const auto* decoder = avcodec_find_decoder(AV_CODEC_ID_AAC);
        if (!decoder || !(aac = avcodec_alloc_context3(decoder)) ||
            !(frame = av_frame_alloc()) || !(packet = av_packet_alloc())) return false;
        // Raw RTP AAC-LC has no ADTS header. Supply AudioSpecificConfig.
        const int asc = (2 << 11) | ((inputRate == rate ? 3 : 4) << 7) | (inputChannels << 3);
        aac->extradata = static_cast<uint8_t*>(av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!aac->extradata) return false;
        aac->extradata_size = 2;
        aac->extradata[0] = uint8_t(asc >> 8);
        aac->extradata[1] = uint8_t(asc);
        return avcodec_open2(aac, decoder, nullptr) == 0;
    }

    void error(const char* message) {
        if (!reportedError) std::fprintf(stderr, "audio %s (codec=%d rate=%d channels=%d)\n",
                                         message, int(codec), inputRate, inputChannels);
        reportedError = true;
    }

    void submit(const uint8_t** input, int count, AVSampleFormat fmt, bool emptyAac = false, uint32_t stamp = 0) {
        ++frames;
        samples += count;
        if (outputs.media.name.empty()) return;
        if (!converter || fmt != format) {
            swr_free(&converter);
            AVChannelLayout from = {}, to = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_default(&from, inputChannels);
            int rc = swr_alloc_set_opts2(&converter, &to, AV_SAMPLE_FMT_S16, rate,
                                         &from, fmt, inputRate, 0, nullptr);
            av_channel_layout_uninit(&from);
            if (rc < 0 || swr_init(converter) < 0) {
                swr_free(&converter);
                error("resampler initialization failed");
                return;
            }
            format = fmt;
        }
        const int capacity = swr_get_out_samples(converter, count);
        if (capacity <= 0) { error("invalid conversion size"); return; }
        Block block(size_t(capacity) * queueChannels);
        uint8_t* dest = reinterpret_cast<uint8_t*>(block.data());
        const int n = swr_convert(converter, &dest, capacity, input, count);
        if (n < 0) { error("sample conversion failed"); return; }
        block.resize(size_t(n) * queueChannels);
        player.enqueue(std::move(block), emptyAac, stamp, count, inputRate);
    }

public:
    explicit Audio(const Outputs& devices, Role role = Role::Main)
        : outputs(devices), player(outputs, role == Role::Alternate), mediaPcm(role == Role::MediaPCM) {}
    ~Audio() override { reset(); }
    std::unique_ptr<core::IAudioOutput> makeStream(Role role) override {
        return std::make_unique<Audio>(outputs, role);
    }

    void configure(Codec next, int hz, int ch) override {
        reset();
        codec = next;
        inputRate = hz;
        inputChannels = ch;
        if ((ch != 1 && ch != 2) || hz < 8000 || hz > 48000) {
            error("unsupported stream format");
            return;
        }
        if (codec == Codec::AAC_LC) configured = openAac();
        else if (codec == Codec::OPUS) {
            int status = 0;
            opus = opus_decoder_create(hz, ch, &status);
            configured = opus && status == OPUS_OK;
        } else if (codec == Codec::LPCM) configured = true;
        if (!configured) { error("decoder unavailable"); return; }
        player.start(codec == Codec::AAC_LC || (mediaPcm && codec==Codec::LPCM));
    }

    // As in DooperJ/MCU2-CarPlay 53bba5b, decode the following packet
    // twice. libopus uses PLC when that packet has no in-band FEC.
    void concealOpusBefore(const uint8_t* next, size_t length) override {
        if (!configured || !opus || !next || !length || length > 65535) return;
        int previous = 0;
        // Avoid generating a long tail across a format change or stream reset.
        if (opus_decoder_ctl(opus, OPUS_GET_LAST_PACKET_DURATION(&previous)) != OPUS_OK ||
            previous <= 0 || previous > inputRate / 50 ||
            opus_packet_get_nb_samples(next, int(length), inputRate) != previous) return;
        Block decoded(size_t(previous) * inputChannels);
        const int n = opus_decode(opus, next, int(length), decoded.data(), previous, 1);
        if (n <= 0) return;
        const uint8_t* plane = reinterpret_cast<const uint8_t*>(decoded.data());
        submit(&plane, n, AV_SAMPLE_FMT_S16);
    }

    void feed(const uint8_t* data, size_t length, uint32_t stamp) override {
        if (!length) return;
        ++packets;
        if (!configured || length > 65535) return;
        if (aac) {
            if (av_new_packet(packet, int(length)) < 0) return;
            std::memcpy(packet->data, data, length);
            int rc = avcodec_send_packet(aac, packet);
            av_packet_unref(packet);
            if (rc < 0) { error("AAC packet rejected"); return; }
            while (avcodec_receive_frame(aac, frame) == 0) {
                if (frame->ch_layout.nb_channels == inputChannels && frame->sample_rate == inputRate) {
                    const uint8_t* planes[] = {frame->data[0], frame->data[1]};
                    submit(planes, frame->nb_samples, AVSampleFormat(frame->format), length == 6, stamp);
                    stamp += frame->nb_samples;
                } else error("AAC format differs from SETUP");
                av_frame_unref(frame);
            }
            return;
        }

        Block decoded;
        int count;
        if (opus) {
            const int maxSamples = inputRate * 120 / 1000;
            decoded.resize(size_t(maxSamples) * inputChannels);
            count = opus_decode(opus, data, int(length), decoded.data(), maxSamples, 0);
            if (count < 0) { error("Opus packet rejected"); return; }
        } else {
            // AirPlay linear PCM uses network byte order.
            if (length % (2 * inputChannels)) return;
            decoded.resize(length / 2);
            for (size_t i = 0; i < decoded.size(); ++i)
                decoded[i] = int16_t((uint16_t(data[2*i]) << 8) | data[2*i+1]);
            count = int(decoded.size()) / inputChannels;
            if (mediaPcm && inputRate==rate && inputChannels==queueChannels) {
                ++frames;
                samples += count;
                if (!outputs.media.name.empty())
                    player.enqueue(std::move(decoded),false,stamp,count,inputRate);
                return;
            }
        }
        const uint8_t* plane = reinterpret_cast<const uint8_t*>(decoded.data());
        submit(&plane, count, AV_SAMPLE_FMT_S16,false,stamp);
    }

    void reset() override {
        player.stop();
        if (packets) std::fprintf(stderr, "audio packets=%llu pcm_frames=%llu samples_per_channel=%llu\n",
                                  (unsigned long long)packets, (unsigned long long)frames,
                                  (unsigned long long)samples);
        packets = frames = samples = 0;
        configured = reportedError = false;
        avcodec_free_context(&aac);
        av_frame_free(&frame);
        av_packet_free(&packet);
        if (opus) opus_decoder_destroy(opus);
        opus = nullptr;
        swr_free(&converter);
    }
};
} // namespace

bool takeMusicPause(uint64_t generation, bool controlsReady) {
    if (controlGeneration.load() != generation) {
        controlGeneration = generation;
        lastOutput = lastInput = 0;
        audibleStream.store(0);
    }
    musicControlsUntil = controlsReady && generation ? audioNowMs() + 250 : 0;
    if (!cabinRoute.takePause(generation)) return false;
    const bool allowed = controlsReady && carAudioEnabled() && currentMix().gain(false, true, false);
    if (!allowed) std::fputs("media source takeover: controls busy or output disabled\n", stderr);
    return allowed;
}

bool nativeMusicKeys(uint64_t generation) {
    const bool native = cabinRoute.nativeWheel(generation);
    if (!generation) return false;
    return native || cabinRoute.failed() || (atomMixer &&
        (!carAudioEnabled() || !currentMix().gain(false, true, false)));
}

uint64_t lastAudibleStream() { return audibleStream.load(); }

int musicOutputState() {
    if (!carAudioEnabled() || !currentMix().gain(false, true, false)) return DRIVE_MUSIC_MUTED;
    if (cabinRoute.failed()) return DRIVE_MUSIC_ERROR;
    const auto now = audioNowMs();
    const auto output = lastOutput.load(), input = lastInput.load();
    if (cabinRoute.valid() && output && now - output < 1250) return DRIVE_MUSIC_PLAYING;
    if (cabinRoute.blocked() && input && now - input < 1250) {
        if (cabinRoute.playerUnavailable()) return DRIVE_MUSIC_UNAVAILABLE;
        return cabinRoute.waitingForPlayer() ? DRIVE_MUSIC_WAITING : DRIVE_MUSIC_HELD;
    }
    return DRIVE_MUSIC_IDLE;
}

// A separate writer uses the normal cabin PCM. Its deadline is independent
// of network I/O, demuxing and presentation. Only this worker touches ALSA.
struct allplay::ParkAudio::State {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Block> queue;
    size_t queued = 0;
    std::atomic<uint64_t> until{0};
    bool quit = false, flush = false, failed = false;
    std::atomic<bool> interrupt{false};
    std::thread worker;

    static uint64_t now() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count();
    }
    void cancel() {
        interrupt = true;
        flush = true;
        queue.clear();
        queued = 0;
        failed = false;
        ready.notify_one();
    }
    void run() {
        const Sink media{"mediaserver", 2, &cabinRoute};
        Pcm pcm;
        std::unique_lock<std::mutex> guard(mutex);
        bool open = false;
        while (!quit) {
            const bool muted = !carAudioEnabled();
            if (flush || muted || until <= now()) {
                if (muted || until <= now()) {
                    queue.clear();
                    queued = 0;
                }
                flush = false;
                if (open) {
                    guard.unlock();
                    pcm.close();
                    guard.lock();
                    open = false;
                    continue;
                }
            }
            if (queue.empty()) {
                if (open) {
                    guard.unlock();
                    if (!pcm.valid()) {
                        pcm.close();
                        open = false;
                    }
                    guard.lock();
                    if (!quit && !flush && queue.empty()) ready.wait_for(guard, 20ms);
                }
                else ready.wait(guard);
                continue;
            }
            Block block = std::move(queue.front());
            queue.pop_front();
            queued -= block.size();
            interrupt = false;
            guard.unlock();
            open = pcm.open(media);
            if (!open) pcm.close();
            guard.lock();
            if (quit || flush || until <= now()) continue;
            guard.unlock();
            const int n = open ? pcm.write(block, interrupt, &until) : -ENODEV;
            guard.lock();
            if (n < 0 && !flush) {
                cancel();
                failed = open && n != -ECANCELED;
                if (failed) std::fprintf(stderr, "[ParkVideo] audio=failed rc=%d\n", n);
            }
        }
    }
};

allplay::ParkAudio::ParkAudio() : state(new State) {}
allplay::ParkAudio::~ParkAudio() {
    {
        std::lock_guard<std::mutex> guard(state->mutex);
        state->quit = true;
        state->cancel();
    }
    if (state->worker.joinable()) state->worker.join();
}
void allplay::ParkAudio::permitUntil(uint64_t stamp) {
    std::lock_guard<std::mutex> guard(state->mutex);
    if (state->until && (!stamp || state->until <= State::now())) state->cancel();
    state->until = stamp;
}
void allplay::ParkAudio::clear() {
    std::lock_guard<std::mutex> guard(state->mutex);
    state->cancel();
}
bool allplay::ParkAudio::write(const int16_t* data, size_t frames) {
    if (!data || !frames || frames > 24000 || !carAudioEnabled()) return false;
    std::lock_guard<std::mutex> guard(state->mutex);
    if (state->failed || state->until <= State::now()) return false;
    if (!state->worker.joinable()) state->worker = std::thread(&State::run, state.get());
    // The movie runs on its own clock, so discard old samples after a stall.
    while (!state->queue.empty() && state->queued + frames * 2 > 24000) {
        state->queued -= state->queue.front().size();
        state->queue.pop_front();
    }
    state->queue.emplace_back(data, data + frames * 2);
    state->queued += frames * 2;
    state->ready.notify_one();
    return true;
}

std::unique_ptr<core::IAudioOutput> makeAudioOutput(const char* media, const char* prompt,
                                                   bool cabin, PromptActivity* activity) {
    // audiod owns the persistent navigation route. Only mediaserver
    // requires a ref-counted cabin request from this receiver.
    return std::make_unique<Audio>(Outputs{{media ? media : "", 2, cabin ? &cabinRoute : nullptr},
                                           {prompt ? prompt : "", 1, nullptr}, activity});
}

void recoverMediaRoute() { cabinRoute.recover(); }

int checkMediaOutput() {
    const Sink media{"mediaserver", 2, &cabinRoute};
    Pcm pcm;
    if (!pcm.open(media)) return 1;
    const Block silence(rate * media.channels / 100, 0);
    const std::atomic<bool> stop{false};
    for (int i = 0; i < 100; ++i) {
        int n = pcm.write(silence, stop);
        if (n != int(silence.size()) / media.channels) {
            std::fprintf(stderr, "mediaserver check failed: %s\n", snd_strerror(n));
            return 1;
        }
    }
    std::fputs("mediaserver check: 48000 silent stereo frames written\n", stderr);
    return 0;
}
