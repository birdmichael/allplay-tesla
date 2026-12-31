#pragma once
#include "drive_status.h"
#include <vector>
#include <cstring>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

namespace allplay {
// One bounded thumbnail, decoded only when the authenticated sender changes
// the cover. Compressed bytes never cross into the viewer or enter logs.
static inline bool thumbnail(const std::vector<uint8_t>& data, uint32_t *pixels) {
    if (data.size()<8 || data.size()>256*1024) return false;
    AVCodecID id = data[0]==0xff && data[1]==0xd8 ? AV_CODEC_ID_MJPEG :
        !memcmp(data.data(),"\x89PNG\r\n\x1a\n",8) ? AV_CODEC_ID_PNG : AV_CODEC_ID_NONE;
    if (id == AV_CODEC_ID_NONE) return false;
    const auto *codec=avcodec_find_decoder(id);
    if (!codec) return false;
    auto *ctx=avcodec_alloc_context3(codec);
    auto *packet=av_packet_alloc();
    auto *frame=av_frame_alloc();
    bool ok=false;
    if (ctx && packet && frame && av_new_packet(packet,int(data.size()))==0) {
        ctx->thread_count=1;
        ctx->max_pixels=1024*1024;
        memcpy(packet->data,data.data(),data.size());
        if (avcodec_open2(ctx,codec,nullptr)==0 && avcodec_send_packet(ctx,packet)==0 &&
            avcodec_receive_frame(ctx,frame)==0 && frame->width>0 && frame->height>0 &&
            frame->width<=1024 && frame->height<=1024) {
            auto *scaler=sws_getContext(frame->width,frame->height,AVPixelFormat(frame->format),
                DRIVE_ART,DRIVE_ART,AV_PIX_FMT_BGRA,SWS_BILINEAR,nullptr,nullptr,nullptr);
            if (scaler) {
                uint8_t *out[]={reinterpret_cast<uint8_t*>(pixels),nullptr,nullptr,nullptr};
                const int stride[]={DRIVE_ART*4,0,0,0};
                ok=sws_scale(scaler,frame->data,frame->linesize,0,frame->height,out,stride)==DRIVE_ART;
                sws_freeContext(scaler);
            }
        }
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
    return ok;
}
}
