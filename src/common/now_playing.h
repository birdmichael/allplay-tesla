#pragma once
#include "location.h"
#include "iap2/wire.h"
#include <map>
#include <algorithm>

namespace allplay {
// Shared by wired and wireless sessions. File transfer adapted from
// taylorosie13/allplay-tesla 6819bbc, bounded to one dashboard image.
class NowPlayingDecoder {
// iAP2 File Transfer packet types (session kSessionFile)
static constexpr uint8_t kFtData      = 0x00;
static constexpr uint8_t kFtStart     = 0x01;
static constexpr uint8_t kFtCancel    = 0x02;
static constexpr uint8_t kFtSetup     = 0x04;
static constexpr uint8_t kFtSuccess   = 0x05;
static constexpr uint8_t kFtFailure   = 0x06;
static constexpr uint8_t kFtLast      = 0x40;
static constexpr uint8_t kFtFirst     = 0x80;
static constexpr uint8_t kFtFirstLast = 0xC0;
static constexpr uint64_t kMaxArtworkBytes = 256u * 1024u;

uint16_t readU16Be(const uint8_t* p) {
    return uint16_t((uint16_t(p[0]) << 8) | p[1]);
}

uint64_t readU64Be(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}


    NowPlayingInfo np_;
    int expectedArtId_ = -1;
    bool artActive_ = false;
    uint8_t artId_ = 0;
    uint64_t artExpectedSize_ = 0;
    bool artFirst_ = false;
    std::vector<uint8_t> artBuf_;
    std::map<uint8_t, std::vector<uint8_t>> pendingArtSetups_;
public:
    ProjectionServices services;
    std::function<void(const std::vector<uint8_t>&)> reply;

    void onNowPlaying(const std::vector<uint8_t>& body) {
        using namespace core::iap2;
        std::vector<Param> groups, item, playback;
        if (body.size() > 8192 || !parseParams(body.data(),body.size(),&groups)) return;
        auto group = [&](int id, auto &fields) {
            auto p = findParam(groups,id);
            return !p || parseParams(p->payload.data(),p->payload.size(),&fields);
        };
        if (!group(0,item) || !group(1,playback)) return;
        auto str = [](const Param *p, std::string &dst) {
            if (!p || p->payload.size()>513) return false;
            bool ok = false;
            auto text = paramString(*p,&ok);
            if (!ok || std::any_of(text.begin(),text.end(),[](unsigned char c){return c<32 || c==127;})) return false;
            dst = std::move(text);
            return true;
        };
        auto &n = np_;
        auto id = findParam(item,0);
        uint64_t key = id && id->payload.size()==8 ? readU64Be(id->payload.data()) : n.trackId;
        std::string title;
        bool titled = str(findParam(item,1),title);
        // An ID can arrive as a delta after the rest of the first item.
        // If the sender changes title without an explicit stable ID, do
        // not associate the previous image or duration with the new item.
        const bool explicitId = id && id->payload.size()==8 && key;
        const bool newTitle = titled && !n.title.empty() && title != n.title;
        const bool changed = (key != n.trackId && n.trackId) ||
                             (newTitle && !(explicitId && key==n.trackId));
        if (newTitle && !explicitId) key = 0;
        if (changed) {
            auto state = n.playbackStatus;
            n = {};
            n.playbackStatus = state;
            ftExpect(-1);
        }
        n.trackId = key;
        if (titled) n.title = std::move(title);
        str(findParam(item,12),n.artist);
        str(findParam(item,6),n.album);
        str(findParam(playback,7),n.appName);
        auto number = [](const Param *p, uint32_t &out) {
            if (!p || p->payload.size()!=4) return false;
            out = paramU32(*p);
            return true;
        };
        number(findParam(item,4),n.durationMs);
        n.hasElapsed = number(findParam(playback,1),n.elapsedMs);
        if (auto p=findParam(playback,0); p && p->payload.size()==1 && p->payload[0]<=2)
            n.playbackStatus = p->payload[0];
        if (services.nowPlaying && (!item.empty() || !playback.empty())) services.nowPlaying(n);
        if (auto p=findParam(item,26); p && p->payload.size()==1 && p->payload[0]>=128)
            ftExpect(p->payload[0]);
    }

    void onFileTransfer(const std::vector<uint8_t>& pkt) {
        if (pkt.size() < 2) return;
        const uint8_t id = pkt[0];
        const uint8_t kind = pkt[1];

        if (kind == kFtCancel || kind == kFtFailure) {
            if (artActive_ && artId_ == id) {
                artActive_ = false;
                artBuf_.clear();
            }
            pendingArtSetups_.erase(id);
            return;
        }

        if (kind == kFtSetup) {
            if ((pkt.size() != 10 && pkt.size() != 12) || id < 128) {
                ftReply(id, kFtCancel);
                return;
            }
            const uint64_t sz = readU64Be(pkt.data() + 2);
            const bool isArt = (pkt.size() == 10) || (readU16Be(pkt.data() + 10) == 2);
            if (sz == 0 || sz > kMaxArtworkBytes || !isArt) {
                ftReply(id, kFtCancel);
                return;
            }
            if (int(id) != expectedArtId_) {
                if (pendingArtSetups_.size() < 4) pendingArtSetups_[id] = pkt;
                else ftReply(id, kFtCancel);
                return;
            }
            artActive_ = true;
            artId_ = id;
            artExpectedSize_ = sz;
            artFirst_ = true;
            artBuf_.clear();
            artBuf_.reserve(size_t(sz));
            ftReply(id, kFtStart);
            return;
        }

        if (!artActive_ || artId_ != id) {
            ftReply(id, kFtCancel);
            return;
        }
        const bool isFirst = (kind == kFtFirst || kind == kFtFirstLast);
        const bool isLast = (kind == kFtLast || kind == kFtFirstLast);
        if ((kind != kFtData && !isFirst && !isLast) || isFirst != artFirst_ ||
            artBuf_.size() + (pkt.size() - 2) > artExpectedSize_) {
            artActive_ = false;
            artBuf_.clear();
            ftReply(id, kFtCancel);
            return;
        }
        artFirst_ = false;
        artBuf_.insert(artBuf_.end(), pkt.begin() + 2, pkt.end());
        if (isLast) {
            artActive_ = false;
            const bool validJpeg = (artBuf_.size() == artExpectedSize_ &&
                                    artBuf_.size() >= 3 && artBuf_[0] == 0xff && artBuf_[1] == 0xd8);
            if (validJpeg) {

                ftReply(id, kFtSuccess);
                if (services.artwork) services.artwork(artBuf_);
            } else {
                ftReply(id, kFtFailure);
            }
            artBuf_.clear();
        }
    }

private:
    void ftReply(uint8_t id, uint8_t kind) {
        if (reply) reply({id, kind});
    }

    void ftExpect(int id) {
        if (id == expectedArtId_) return;
        if (artActive_) {
            ftReply(artId_, kFtCancel);
            artActive_ = false;
            artBuf_.clear();
        }
        expectedArtId_ = id;
        if (id < 0) return;
        auto it = pendingArtSetups_.find(uint8_t(id));
        std::vector<uint8_t> saved;
        if (it != pendingArtSetups_.end()) {
            saved = std::move(it->second);
            pendingArtSetups_.erase(it);
        }
        for (const auto& kv : pendingArtSetups_) ftReply(kv.first, kFtCancel);
        pendingArtSetups_.clear();
        if (!saved.empty()) onFileTransfer(saved);
    }

};
} // namespace allplay
