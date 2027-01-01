#pragma once

#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <vector>

// Main AAC only. RTP time is in input samples; queued PCM is stereo 48 kHz.
// Never synthesise an entire missing burst or change the device sample rate.
// Rebuild a small reserve over subsequent audio with sparse overlap-adds.
class MusicBuffer {
public:
    using Block = std::vector<int16_t>;
    static constexpr unsigned initialMs = 160;
    static constexpr unsigned burstMs = 240;
    // After an actual ALSA underrun, rebuild some reserve for a late batch.
    // This path never delays first play, prompts or calls.
    static constexpr unsigned refillMs(size_t queuedMs) {
        return queuedMs<160 ? 140 : queuedMs<240 ? 100 : restartMs;
    }
    static constexpr unsigned restartMs = 75;
    // 12 frames in 160 ms already exceed real-time delivery. Reserve
    // extra headroom only for batched music, never for prompt audio.
    static bool burst(size_t frames) {
        return frames >= 12 * 1024 && frames < 36 * 1024;
    }
    static constexpr unsigned recoveryMs = 280;
    static constexpr unsigned ceiling = 48000 * 900 / 1000;

    void reset() { *this = {}; }

    void underrun() {
        // Account for the bounded wait before ALSA resumes. Do not
        // extend by the entire duration of an already elapsed hole.
        debt = 48000 * (recoveryMs - restartMs) / 1000;
    }

    struct Result { unsigned missing = 0, extended = 0; };

    Result process(Block& block, Block* previous, uint32_t stamp, unsigned samples,
                   unsigned inputRate, size_t queuedFrames) {
        Result result;
        const uint32_t skipped = stamp - expected; // unsigned RTP wrap
        expected = stamp + samples;
        if (haveStamp && skipped) {
            // A seek, reset or non-AAC timestamp step must not build up debt.
            if (skipped <= 32 * 1024 && skipped % 1024 == 0) {
                result.missing = skipped / 1024;
                debt = std::min(48000u * recoveryMs / 1000, debt +
                        unsigned(uint64_t(skipped) * 48000 / inputRate));
                // A lost interval joins unrelated phases. Taper only the edges
                // still in our possession; never replay an old block.
                taper(block, true);
                if (previous) taper(*previous, false);
            } else {
                debt = 0;
            }
        }
        haveStamp = true;
        if (cooldown) --cooldown;
        if (!debt || cooldown || skipped || block.size() < 2 * 960) return result;
        // The next batch must still fit. Skip transients and silence, and
        // never evict real samples for time expansion.
        if (queuedFrames + block.size()/2 + 528 > ceiling - 18 * 1024) return result;
        result.extended = extend(block, std::min(debt, 528u));
        debt -= result.extended;
        if (debt < 192) debt = 0;
        cooldown = result.extended ? 20 : 4;
        return result;
    }

private:
    bool haveStamp = false;
    uint32_t expected = 0;
    unsigned debt = 0, cooldown = 0;

    static void taper(Block& block, bool in) {
        const size_t len = std::min<size_t>(144, block.size()/2);
        for (size_t i = 0; i < len; ++i) {
            const size_t pos = in ? i : block.size()/2 - 1 - i;
            for (int ch = 0; ch < 2; ++ch)
                block[2*pos+ch] = int(block[2*pos+ch]) * int(i) / int(len);
        }
    }

    // Match both channels with a single delay, then crossfade for 5 ms.
    // At most 11 ms per 20 blocks. Reject poorly correlated material.
    static unsigned extend(Block& b, unsigned limit) {
        constexpr unsigned cut = 600, overlap = 240;
        unsigned best = 0;
        double cost = 0.12;
        for (unsigned lag = 192; lag <= limit; ++lag) {
            int64_t diff = 0, energy = 0;
            for (unsigned i = 0; i < overlap; ++i) {
                for (unsigned c = 0; c < 2; ++c) {
                    int64_t a = b[2*(cut+i)+c], z = b[2*(cut+i-lag)+c];
                    diff += (a-z)*(a-z);
                    energy += a*a + z*z;
                }
            }
            if (energy > 480 * 64 * 64 && diff < cost * energy) {
                cost = double(diff)/energy;
                best = lag;
            }
        }
        if (!best) return 0;
        // Make room once and crossfade into the delayed waveform.
        const auto end = b.size();
        b.resize(end + 2*best);
        std::move_backward(b.begin() + 2*cut, b.begin() + end, b.end());
        // The original at cut+i now lives at cut+i+best. The delayed
        // copy before cut has not moved; beyond cut read from its new slot.
        for (unsigned i = 0; i < overlap; ++i) {
            for (unsigned c = 0; c < 2; ++c) {
                const auto j = 2*(cut+i)+c;
                const int a = b[j+2*best];
                const int z = b[i < best ? j-2*best : j];
                b[j] = (a * int(overlap-i) + z * int(i)) / int(overlap);
            }
        }
        for (unsigned i = overlap; i < best; ++i) {
            b[2*(cut+i)] = b[2*(cut+i-best)];
            b[2*(cut+i)+1] = b[2*(cut+i-best)+1];
        }
        return best;
    }
};
