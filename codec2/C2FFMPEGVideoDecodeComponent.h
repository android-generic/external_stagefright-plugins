/*
 * Copyright 2022 Michael Goffioul <michael.goffioul@gmail.com>
 * Copyright 2025 BlissLabs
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

#ifndef C2_FFMPEG_VIDEO_DECODE_COMPONENT_H
#define C2_FFMPEG_VIDEO_DECODE_COMPONENT_H

#include <deque>
#include <unordered_map>
#include <utility>
#include <SimpleC2Component.h>
#include "C2FFMPEGCommon.h"
#include "C2FFMPEGVideoDecodeInterface.h"
#include "C2FFMPEGVideoUtils.h"
#if CONFIG_VAAPI
#include <va/va.h>
#include <va/va_vpp.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libswscale/swscale.h>
}

namespace android {

typedef std::pair<uint64_t, uint64_t> PendingWork;

class C2FFMPEGVideoDecodeComponent : public SimpleC2Component {
public:
    inline static bool mAV1CanUseHwaccel = true;
    explicit C2FFMPEGVideoDecodeComponent(
        const C2FFMPEGComponentInfo* componentInfo,
        const std::shared_ptr<C2FFMPEGVideoDecodeInterface>& intf);
    virtual ~C2FFMPEGVideoDecodeComponent();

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
    c2_status_t initDecoder();
    c2_status_t openDecoder();
    void deInitDecoder();
    c2_status_t processCodecConfig(C2ReadView* inBuffer);
    c2_status_t sendInputBuffer(C2ReadView* inBuffer, int64_t timestamp);
    c2_status_t receiveFrame(bool* hasPicture);
    c2_status_t deinterlaceFrame(bool* hasPicture);
    std::shared_ptr<C2Buffer> getOutputBuffer(const std::shared_ptr<C2BlockPool> &pool);
    c2_status_t outputFrame(
        const std::unique_ptr<C2Work> &work,
        const std::shared_ptr<C2BlockPool> &pool);
    c2_status_t downloadFrame(bool forceSw);
    bool updateColorAspects(std::vector<std::unique_ptr<C2Param>>& configUpdate);
    c2_status_t reconfigureOutputDelay(std::vector<std::unique_ptr<C2Param>>& configUpdate);
    bool shouldUseP010Output(const AVHWFramesContext* hwfc = nullptr) const;
    uint32_t getActivePixelFormat(bool flexible, const AVHWFramesContext* hwfc = nullptr) const;
#if CONFIG_VAAPI
    uint32_t getActiveVAFormat(const AVHWFramesContext* hwfc = nullptr) const;
    uint32_t getActiveVAFOURCCFormat(const AVHWFramesContext* hwfc = nullptr) const;
#endif
    uint32_t getActiveDRMFOURCCFormat(const AVHWFramesContext* hwfc = nullptr) const;
    enum AVPixelFormat getActiveAVFormat(const AVHWFramesContext* hwfc = nullptr) const;

    void pushPendingWork(const std::unique_ptr<C2Work>& work);
    void popPendingWork(const std::unique_ptr<C2Work>& work);
    void prunePendingWorksUntil(const std::unique_ptr<C2Work>& work);

#if CONFIG_VAAPI
    void openDecoderVAAPI();
    void deInitDecoderVAAPI();
    int getBufferVAAPI(AVHWFramesContext* ctx, AVFrame* frame, bool forceAllocator = false);
    void releaseBufferVAAPI(VASurfaceID surfaceId);
    std::shared_ptr<C2Buffer> getOutputBufferVAAPI();
    static int framesGetBufferVAAPI(AVHWFramesContext* ctx, AVFrame* frame);
    static void framesReleaseBufferVAAPI(void* opaque, uint8_t* data);

    VAConfigID mVppConfigId = VA_INVALID_ID;
    VAContextID mVppContextId = VA_INVALID_ID;
    int32_t mVppWidth = 0;
    int32_t mVppHeight = 0;
    // Helper to clean up VPP resources
    void destroyVppContext();    
    // The optimized converter function
    int vaapi_vpp_convert(AVFrame *src, AVFrame *dst);
#endif

private:
    const C2FFMPEGComponentInfo* mInfo;
    std::shared_ptr<C2FFMPEGVideoDecodeInterface> mIntf;
    enum AVCodecID mCodecID;
    AVCodecContext* mCtx;
    AVFilterGraph *mFilterGraph;
    AVFilterContext *mFilterSrcCtx;
    AVFilterContext *mFilterSinkCtx;
    struct SwsContext *mImgConvertCtx;
    AVFrame* mFrame;
    AVPacket* mPacket;
    bool mCodecAlreadyOpened;
    bool mExtradataReady;
    bool mEOSSignalled;
    bool mFilterInitialized;
    C2ColorAspectsStruct mFrameColorAspects;
    int mDeinterlaceMode;
    int mDeinterlaceIndicator;
    std::deque<PendingWork> mPendingWorkQueue;
    std::unique_ptr<C2FFMPEGVideoUtils> mUtils;

#if CONFIG_VAAPI
    struct SurfaceDescriptor {
        uint32_t width;
        uint32_t height;
        uint32_t stride;
        uint32_t format;
        uint64_t usage;
        uint32_t generation;
        uint32_t igbpSlot;
        uint64_t igbpId;
        // Stable key for mSurfaces. Prefer IGBP (id/gen/slot); fall back to
        // native gralloc id/fd when the pool leaves IGBP fields unset (all 0).
        uint64_t uniqueId;
        VASurfaceID surfaceId;

        uint64_t getId() const { return uniqueId; }
        void set(const std::shared_ptr<C2GraphicBlock>& block);
    };

    std::shared_ptr<C2BlockPool> mBlockPool;
    std::unordered_map<uint64_t, SurfaceDescriptor> mSurfaces;
    std::unordered_map<VASurfaceID, std::shared_ptr<C2GraphicBlock>> mHeldSurfaces;
    std::unordered_map<VASurfaceID, std::shared_ptr<C2GraphicBlock>> mPendingSurfaces;
    std::unordered_map<VASurfaceID, std::shared_ptr<C2GraphicBlock>> mAvailableSurfaces;
    int mSurfaceWidth;
    int mSurfaceHeight;
#endif
};

} // namespace android

#endif // C2_FFMPEG_VIDEO_DECODE_COMPONENT_H
