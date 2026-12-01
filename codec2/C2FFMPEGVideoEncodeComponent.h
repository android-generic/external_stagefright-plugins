/*
 * Copyright 2026 BlissLabs
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef C2_FFMPEG_VIDEO_ENCODE_COMPONENT_H
#define C2_FFMPEG_VIDEO_ENCODE_COMPONENT_H

#include <vector>

#include <SimpleC2Component.h>
#include "C2FFMPEGCommon.h"
#include "C2FFMPEGVideoEncodeInterface.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
}

namespace android {

// H264 encoder selected by debug.ffmpeg-codec2.encoder:
//   vaapi    — h264_vaapi on Intel iHD / AMD radeonsi, software if that fails
//   software — libx264 / libopenh264 / libavcodec H264
class C2FFMPEGVideoEncodeComponent : public SimpleC2Component {
public:
    explicit C2FFMPEGVideoEncodeComponent(
            const C2FFMPEGComponentInfo* componentInfo,
            const std::shared_ptr<C2FFMPEGVideoEncodeInterface>& intf);
    virtual ~C2FFMPEGVideoEncodeComponent();

    // False when this ffmpeg build cannot honor debug.ffmpeg-codec2.encoder
    // (no h264_vaapi device, and no software H264 encoder such as libx264).
    static bool isAvailable();

protected:
    c2_status_t onInit() override;
    c2_status_t onStop() override;
    void onReset() override;
    void onRelease() override;
    c2_status_t onFlush_sm() override;
    void process(
            const std::unique_ptr<C2Work> &work,
            const std::shared_ptr<C2BlockPool> &pool) override;
    c2_status_t drain(
            uint32_t drainMode,
            const std::shared_ptr<C2BlockPool> &pool) override;

private:
    c2_status_t openEncoder(uint32_t width, uint32_t height);
    c2_status_t openSoftware(uint32_t width, uint32_t height);
    c2_status_t openVaapi(uint32_t width, uint32_t height);
    void applyEncodeParams(uint32_t width, uint32_t height);
    void closeEncoder();
    bool fillFrame(const C2GraphicView &view, AVFrame *frame);
    bool pullPackets(std::vector<uint8_t> *out, bool *syncFrame);
    void finishWork(const std::unique_ptr<C2Work> &work,
            const std::shared_ptr<C2BlockPool> &pool,
            const std::vector<uint8_t> &bitstream,
            bool syncFrame);

    std::shared_ptr<C2FFMPEGVideoEncodeInterface> mIntf;
    AVCodecContext* mCtx;
    AVBufferRef* mHwDevice;
    AVFrame* mSwFrame;
    AVPacket* mPacket;
    SwsContext* mSws;
    int mSwsSrcFmt;
    bool mUseVaapi;
    bool mSentCsd;
    bool mLastSync;
    uint64_t mFrames;
};

}  // namespace android

#endif  // C2_FFMPEG_VIDEO_ENCODE_COMPONENT_H
