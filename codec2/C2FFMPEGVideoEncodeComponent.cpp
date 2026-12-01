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

//#define LOG_NDEBUG 0
#define LOG_TAG "C2FFMPEGVideoEncodeComponent"
#include <android-base/properties.h>
#include <log/log.h>
#include <unistd.h>

#include <cstring>
#include <vector>

extern "C" {
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

#include "C2FFMPEGVideoEncodeComponent.h"
#include "config.h"

namespace android {

namespace {

// Bytes of leading SPS/PPS NALs in an Annex B packet, stopping at the first slice.
size_t annexbCodecConfigSize(const uint8_t *p, size_t n) {
    size_t i = 0;
    while (i + 3 < n) {
        size_t hdr = n;
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            hdr = i + 3;
        } else if (i + 4 < n && p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 0 && p[i + 3] == 1) {
            hdr = i + 4;
        }
        if (hdr >= n) {
            i++;
            continue;
        }
        uint8_t nal = p[hdr] & 0x1f;
        if (nal == 1 || nal == 5) {
            return i;
        }
        i = hdr + 1;
    }
    return 0;
}

}  // namespace

C2FFMPEGVideoEncodeComponent::C2FFMPEGVideoEncodeComponent(
        const C2FFMPEGComponentInfo* componentInfo,
        const std::shared_ptr<C2FFMPEGVideoEncodeInterface>& intf)
    : SimpleC2Component(std::make_shared<SimpleInterface<C2FFMPEGVideoEncodeInterface>>(
            componentInfo->name, 0, intf)),
      mIntf(intf),
      mCtx(nullptr),
      mHwDevice(nullptr),
      mSwFrame(nullptr),
      mPacket(nullptr),
      mSws(nullptr),
      mSwsSrcFmt(-1),
      mUseVaapi(false),
      mSentCsd(false),
      mLastSync(false),
      mFrames(0) {
}

C2FFMPEGVideoEncodeComponent::~C2FFMPEGVideoEncodeComponent() {
    onRelease();
}

c2_status_t C2FFMPEGVideoEncodeComponent::onInit() {
    return C2_OK;
}

c2_status_t C2FFMPEGVideoEncodeComponent::onStop() {
    return C2_OK;
}

void C2FFMPEGVideoEncodeComponent::onReset() {
    closeEncoder();
}

void C2FFMPEGVideoEncodeComponent::onRelease() {
    closeEncoder();
}

c2_status_t C2FFMPEGVideoEncodeComponent::onFlush_sm() {
    if (mCtx) {
        avcodec_flush_buffers(mCtx);
    }
    return C2_OK;
}

void C2FFMPEGVideoEncodeComponent::applyEncodeParams(uint32_t width, uint32_t height) {
    float fps = mIntf->getFrameRate();
    if (fps < 1.f) {
        fps = 30.f;
    }
    int fpsInt = (int)(fps + 0.5f);
    if (fpsInt < 1) {
        fpsInt = 30;
    }
    mCtx->width = width;
    mCtx->height = height;
    mCtx->framerate = av_make_q(fpsInt, 1);
    mCtx->time_base = av_make_q(1, fpsInt);
    mCtx->bit_rate = mIntf->getBitrate();
    mCtx->max_b_frames = 0;
    mCtx->color_range = AVCOL_RANGE_MPEG;
    int64_t periodUs = mIntf->getSyncFramePeriod();
    int gop = fpsInt;
    if (periodUs > 0) {
        gop = (int)((periodUs / 1000000.0) * fpsInt);
        if (gop < 1) {
            gop = 1;
        }
    }
    mCtx->gop_size = gop;
    // Soft encoders only. h264_vaapi rejects x264-style preset/profile strings.
    // openVaapi() calls this before mUseVaapi flips, so key off pix_fmt.
    if (mCtx->pix_fmt != AV_PIX_FMT_VAAPI && mCtx->priv_data) {
        av_opt_set(mCtx->priv_data, "preset", "veryfast", 0);
        av_opt_set(mCtx->priv_data, "tune", "zerolatency", 0);
        av_opt_set(mCtx->priv_data, "profile", "baseline", 0);
    }
}

static bool isHardwareH264Name(const char *name) {
    return name && (strstr(name, "vaapi") || strstr(name, "nvenc")
            || strstr(name, "qsv") || strstr(name, "amf")
            || strstr(name, "mediacodec") || strstr(name, "v4l2"));
}

static const AVCodec *findSoftwareH264Encoder() {
    const AVCodec *codec = avcodec_find_encoder_by_name("libx264");
    if (codec) {
        return codec;
    }
    codec = avcodec_find_encoder_by_name("libopenh264");
    if (codec) {
        return codec;
    }
    void *opaque = nullptr;
    while ((codec = av_codec_iterate(&opaque)) != nullptr) {
        if (!av_codec_is_encoder(codec) || codec->id != AV_CODEC_ID_H264) {
            continue;
        }
        if (isHardwareH264Name(codec->name)) {
            continue;
        }
        return codec;
    }
    return nullptr;
}

static bool vaapiEncodeDevicePresent() {
#if CONFIG_VAAPI
    static int cached = 0;
    if (cached == 1) {
        return true;
    }
    if (!avcodec_find_encoder_by_name("h264_vaapi")) {
        return false;
    }
    std::vector<std::string> nodes;
    const char *preferred[] = {
        "/dev/dri/renderD128", "/dev/dri/renderD129",
        "/dev/dri/card0", "/dev/dri/card1",
    };
    for (const char *node : preferred) {
        nodes.push_back(node);
    }
    std::string gbm = android::base::GetProperty("gralloc.gbm.device", "");
    if (!gbm.empty()) {
        nodes.push_back(gbm);
    }
    for (const std::string &node : nodes) {
        if (access(node.c_str(), F_OK) != 0) {
            continue;
        }
        AVBufferRef *dev = nullptr;
        int err = av_hwdevice_ctx_create(
                &dev, AV_HWDEVICE_TYPE_VAAPI, node.c_str(), nullptr, 0);
        if (err < 0) {
            continue;
        }
        av_buffer_unref(&dev);
        cached = 1;
        return true;
    }
    return false;
#else
    return false;
#endif
}

bool C2FFMPEGVideoEncodeComponent::isAvailable() {
    std::string mode = android::base::GetProperty("debug.ffmpeg-codec2.encoder", "software");
    if (mode == "vaapi" && vaapiEncodeDevicePresent()) {
        return true;
    }
    if (findSoftwareH264Encoder()) {
        return true;
    }
    // This ffmpeg build ships h264_vaapi and not libx264. When the prop is
    // software, or VA-API cannot be opened, c2.android.avc.encoder does the work.
    ALOGI("c2.ffmpeg.avc.encoder omitted (encoder=%s)", mode.c_str());
    return false;
}

c2_status_t C2FFMPEGVideoEncodeComponent::openSoftware(uint32_t width, uint32_t height) {
    const AVCodec *codec = findSoftwareH264Encoder();
    if (!codec) {
        ALOGE("no software H264 encoder in libavcodec");
        return C2_OMITTED;
    }
    mCtx = avcodec_alloc_context3(codec);
    if (!mCtx) {
        return C2_NO_MEMORY;
    }
    mCtx->pix_fmt = AV_PIX_FMT_YUV420P;
    applyEncodeParams(width, height);
    int err = avcodec_open2(mCtx, codec, nullptr);
    if (err < 0) {
        ALOGE("avcodec_open2(%s) failed: %d", codec->name, err);
        avcodec_free_context(&mCtx);
        return C2_CORRUPTED;
    }
    mUseVaapi = false;
    ALOGI("H264 encoder %s %ux%u", codec->name, width, height);
    return C2_OK;
}

c2_status_t C2FFMPEGVideoEncodeComponent::openVaapi(uint32_t width, uint32_t height) {
#if CONFIG_VAAPI
    // Prefer render nodes for encode; card nodes often open but then fail uploads.
    std::vector<std::string> nodes;
    const char *preferred[] = {
        "/dev/dri/renderD128",
        "/dev/dri/renderD129",
        "/dev/dri/card0",
        "/dev/dri/card1",
    };
    for (const char *node : preferred) {
        nodes.push_back(node);
    }
    std::string gbm = android::base::GetProperty("gralloc.gbm.device", "");
    if (!gbm.empty()) {
        nodes.push_back(gbm);
    }
    for (const std::string &node : nodes) {
        if (access(node.c_str(), F_OK) != 0) {
            continue;
        }
        AVBufferRef *dev = nullptr;
        int err = av_hwdevice_ctx_create(
                &dev, AV_HWDEVICE_TYPE_VAAPI, node.c_str(), nullptr, 0);
        if (err < 0) {
            ALOGW("VA-API device %s failed: %d", node.c_str(), err);
            continue;
        }
        mHwDevice = dev;
        ALOGI("VA-API encode device %s", node.c_str());
        break;
    }
    if (!mHwDevice) {
        return C2_OMITTED;
    }
    const AVCodec *codec = avcodec_find_encoder_by_name("h264_vaapi");
    if (!codec) {
        ALOGE("h264_vaapi encoder is not built");
        av_buffer_unref(&mHwDevice);
        return C2_OMITTED;
    }
    mCtx = avcodec_alloc_context3(codec);
    if (!mCtx) {
        av_buffer_unref(&mHwDevice);
        return C2_NO_MEMORY;
    }
    mCtx->pix_fmt = AV_PIX_FMT_VAAPI;
    applyEncodeParams(width, height);
    AVBufferRef *frames = av_hwframe_ctx_alloc(mHwDevice);
    if (!frames) {
        avcodec_free_context(&mCtx);
        av_buffer_unref(&mHwDevice);
        return C2_NO_MEMORY;
    }
    AVHWFramesContext *fctx = (AVHWFramesContext *)frames->data;
    fctx->format = AV_PIX_FMT_VAAPI;
    fctx->sw_format = AV_PIX_FMT_NV12;
    fctx->width = width;
    fctx->height = height;
    fctx->initial_pool_size = 8;
    int err = av_hwframe_ctx_init(frames);
    if (err < 0) {
        ALOGE("av_hwframe_ctx_init failed: %d", err);
        av_buffer_unref(&frames);
        avcodec_free_context(&mCtx);
        av_buffer_unref(&mHwDevice);
        return C2_CORRUPTED;
    }
    mCtx->hw_frames_ctx = av_buffer_ref(frames);
    av_buffer_unref(&frames);
    err = avcodec_open2(mCtx, codec, nullptr);
    if (err < 0) {
        ALOGE("avcodec_open2(h264_vaapi) failed: %d", err);
        avcodec_free_context(&mCtx);
        av_buffer_unref(&mHwDevice);
        return C2_CORRUPTED;
    }
    mUseVaapi = true;
    ALOGI("H264 encoder h264_vaapi %ux%u", width, height);
    return C2_OK;
#else
    (void)width;
    (void)height;
    return C2_OMITTED;
#endif
}

c2_status_t C2FFMPEGVideoEncodeComponent::openEncoder(uint32_t width, uint32_t height) {
    std::string mode = android::base::GetProperty("debug.ffmpeg-codec2.encoder", "software");
    if (mode == "vaapi") {
        c2_status_t err = openVaapi(width, height);
        if (err == C2_OK) {
            return C2_OK;
        }
        ALOGW("VA-API H264 encode unavailable (%d), using software", err);
        closeEncoder();
    }
    return openSoftware(width, height);
}

void C2FFMPEGVideoEncodeComponent::closeEncoder() {
    if (mSws) {
        sws_freeContext(mSws);
        mSws = nullptr;
    }
    mSwsSrcFmt = -1;
    av_packet_free(&mPacket);
    av_frame_free(&mSwFrame);
    avcodec_free_context(&mCtx);
    av_buffer_unref(&mHwDevice);
    mUseVaapi = false;
    mSentCsd = false;
    mFrames = 0;
    mLastSync = false;
}

bool C2FFMPEGVideoEncodeComponent::fillFrame(const C2GraphicView &view, AVFrame *frame) {
    const C2PlanarLayout &layout = view.layout();
    const uint8_t *srcData[4] = {};
    int srcStride[4] = {};
    AVPixelFormat srcFmt = AV_PIX_FMT_NONE;

    if ((layout.type == C2PlanarLayout::TYPE_RGBA || layout.type == C2PlanarLayout::TYPE_RGB)
            && layout.numPlanes >= 1) {
        int col = layout.planes[0].colInc;
        if (col == 4) {
            srcFmt = AV_PIX_FMT_RGBA;
        } else if (col == 3) {
            srcFmt = AV_PIX_FMT_RGB24;
        } else if (col == 2) {
            srcFmt = AV_PIX_FMT_RGB565LE;
        }
        srcData[0] = view.data()[0];
        srcStride[0] = layout.planes[0].rowInc;
    } else if (layout.type == C2PlanarLayout::TYPE_YUV && layout.numPlanes >= 3
            && layout.planes[C2PlanarLayout::PLANE_U].colInc == 1) {
        srcFmt = AV_PIX_FMT_YUV420P;
        srcData[0] = view.data()[C2PlanarLayout::PLANE_Y];
        srcData[1] = view.data()[C2PlanarLayout::PLANE_U];
        srcData[2] = view.data()[C2PlanarLayout::PLANE_V];
        srcStride[0] = layout.planes[C2PlanarLayout::PLANE_Y].rowInc;
        srcStride[1] = layout.planes[C2PlanarLayout::PLANE_U].rowInc;
        srcStride[2] = layout.planes[C2PlanarLayout::PLANE_V].rowInc;
    } else if (layout.type == C2PlanarLayout::TYPE_YUV && layout.numPlanes >= 2
            && layout.planes[1].colInc == 2) {
        srcFmt = AV_PIX_FMT_NV12;
        srcData[0] = view.data()[0];
        srcData[1] = view.data()[1];
        srcStride[0] = layout.planes[0].rowInc;
        srcStride[1] = layout.planes[1].rowInc;
    }
    if (srcFmt == AV_PIX_FMT_NONE) {
        ALOGE("unsupported encoder input layout type=%u planes=%u",
                layout.type, layout.numPlanes);
        return false;
    }

    AVPixelFormat dstFmt = mUseVaapi ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
    if (!mSws || mSwsSrcFmt != (int)srcFmt) {
        if (mSws) {
            sws_freeContext(mSws);
        }
        mSws = sws_getContext(
                frame->width, frame->height, srcFmt,
                frame->width, frame->height, dstFmt,
                SWS_BILINEAR, nullptr, nullptr, nullptr);
        mSwsSrcFmt = (int)srcFmt;
    }
    if (!mSws) {
        ALOGE("sws_getContext failed");
        return false;
    }
    sws_scale(mSws, srcData, srcStride, 0, frame->height, frame->data, frame->linesize);
    return true;
}

bool C2FFMPEGVideoEncodeComponent::pullPackets(std::vector<uint8_t> *out, bool *syncFrame) {
    if (!mPacket) {
        mPacket = av_packet_alloc();
    }
    for (;;) {
        int err = avcodec_receive_packet(mCtx, mPacket);
        if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) {
            break;
        }
        if (err < 0) {
            ALOGE("avcodec_receive_packet failed: %d", err);
            return false;
        }
        if (mPacket->flags & AV_PKT_FLAG_KEY) {
            *syncFrame = true;
        }
        out->insert(out->end(), mPacket->data, mPacket->data + mPacket->size);
        av_packet_unref(mPacket);
    }
    return true;
}

void C2FFMPEGVideoEncodeComponent::finishWork(
        const std::unique_ptr<C2Work> &work,
        const std::shared_ptr<C2BlockPool> &pool,
        const std::vector<uint8_t> &bitstream,
        bool syncFrame) {
    (void)syncFrame;
    work->result = C2_OK;
    work->workletsProcessed = 1u;
    work->worklets.front()->output.flags = work->input.flags;
    work->worklets.front()->output.ordinal = work->input.ordinal;
    work->worklets.front()->output.buffers.clear();

    if (bitstream.empty()) {
        work->worklets.front()->output.flags = C2FrameData::FLAG_DROP_FRAME;
        return;
    }

    if (!mSentCsd) {
        const uint8_t *csd = nullptr;
        size_t csdSize = 0;
        if (mCtx && mCtx->extradata && mCtx->extradata_size > 0) {
            csd = mCtx->extradata;
            csdSize = mCtx->extradata_size;
        } else {
            csdSize = annexbCodecConfigSize(bitstream.data(), bitstream.size());
            csd = bitstream.data();
        }
        if (csdSize > 0) {
            std::unique_ptr<C2StreamInitDataInfo::output> info =
                    C2StreamInitDataInfo::output::AllocUnique(csdSize, 0u);
            if (info) {
                memcpy(info->m.value, csd, csdSize);
                work->worklets.front()->output.configUpdate.push_back(std::move(info));
                mSentCsd = true;
            }
        }
    }

    std::shared_ptr<C2LinearBlock> block;
    C2MemoryUsage usage = { C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE };
    c2_status_t err = pool->fetchLinearBlock(bitstream.size(), usage, &block);
    if (err != C2_OK) {
        work->result = err;
        return;
    }
    C2WriteView wView = block->map().get();
    if (wView.error() != C2_OK) {
        work->result = wView.error();
        return;
    }
    memcpy(wView.data(), bitstream.data(), bitstream.size());
    work->worklets.front()->output.buffers.push_back(
            createLinearBuffer(block, 0, bitstream.size()));
}

void C2FFMPEGVideoEncodeComponent::process(
        const std::unique_ptr<C2Work> &work,
        const std::shared_ptr<C2BlockPool> &pool) {
    work->result = C2_OK;
    work->workletsProcessed = 0u;
    work->worklets.front()->output.flags = work->input.flags;

    if (work->input.buffers.empty()) {
        std::vector<uint8_t> bitstream;
        bool syncFrame = false;
        if ((work->input.flags & C2FrameData::FLAG_END_OF_STREAM) && mCtx) {
            avcodec_send_frame(mCtx, nullptr);
            pullPackets(&bitstream, &syncFrame);
        }
        finishWork(work, pool, bitstream, syncFrame);
        if (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) {
            work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
        }
        return;
    }

    std::shared_ptr<C2Buffer> inputBuffer = work->input.buffers[0];
    if (inputBuffer->data().graphicBlocks().empty()) {
        ALOGE("encoder input is not a graphic buffer");
        work->result = C2_BAD_VALUE;
        work->workletsProcessed = 1u;
        return;
    }
    std::shared_ptr<C2GraphicView> view = std::make_shared<C2GraphicView>(
            inputBuffer->data().graphicBlocks().front().map().get());
    if (view->error() != C2_OK) {
        ALOGE("graphic view map err = %d", view->error());
        work->result = C2_CORRUPTED;
        work->workletsProcessed = 1u;
        return;
    }

    uint32_t width = mIntf->getWidth();
    uint32_t height = mIntf->getHeight();
    if (width < 2 || height < 2) {
        width = 16;
        height = 16;
    }
    view->setCrop_be(C2Rect(width, height));

    if (!mCtx) {
        c2_status_t err = openEncoder(width, height);
        if (err != C2_OK) {
            ALOGE("openEncoder failed: %d", err);
            work->result = err;
            work->workletsProcessed = 1u;
            return;
        }
        mSwFrame = av_frame_alloc();
        mSwFrame->format = mUseVaapi ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        mSwFrame->width = width;
        mSwFrame->height = height;
        if (av_frame_get_buffer(mSwFrame, 32) < 0) {
            ALOGE("av_frame_get_buffer failed");
            closeEncoder();
            work->result = C2_NO_MEMORY;
            work->workletsProcessed = 1u;
            return;
        }
    }

    if (av_frame_make_writable(mSwFrame) < 0) {
        work->result = C2_CORRUPTED;
        work->workletsProcessed = 1u;
        return;
    }
    if (!fillFrame(*view, mSwFrame)) {
        work->result = C2_CORRUPTED;
        work->workletsProcessed = 1u;
        return;
    }

    bool requestSync = mIntf->requestSync();
    bool forceI = (mFrames == 0) || (requestSync && !mLastSync);
    mLastSync = requestSync;
    mSwFrame->pts = mFrames++;
    mSwFrame->pict_type = forceI ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

    int err = 0;
    AVFrame *hwFrame = nullptr;
    if (mUseVaapi) {
        hwFrame = av_frame_alloc();
        if (!hwFrame
                || av_hwframe_get_buffer(mCtx->hw_frames_ctx, hwFrame, 0) < 0
                || av_hwframe_transfer_data(hwFrame, mSwFrame, 0) < 0) {
            ALOGE("VA-API frame upload failed");
            av_frame_free(&hwFrame);
            work->result = C2_CORRUPTED;
            work->workletsProcessed = 1u;
            return;
        }
        hwFrame->pts = mSwFrame->pts;
        hwFrame->pict_type = mSwFrame->pict_type;
        err = avcodec_send_frame(mCtx, hwFrame);
        av_frame_free(&hwFrame);
    } else {
        err = avcodec_send_frame(mCtx, mSwFrame);
    }
    if (err < 0) {
        ALOGE("avcodec_send_frame failed: %d", err);
        work->result = C2_CORRUPTED;
        work->workletsProcessed = 1u;
        return;
    }
    if (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) {
        avcodec_send_frame(mCtx, nullptr);
    }

    std::vector<uint8_t> bitstream;
    bool syncFrame = forceI;
    if (!pullPackets(&bitstream, &syncFrame)) {
        work->result = C2_CORRUPTED;
        work->workletsProcessed = 1u;
        return;
    }
    finishWork(work, pool, bitstream, syncFrame);
}

c2_status_t C2FFMPEGVideoEncodeComponent::drain(
        uint32_t drainMode, const std::shared_ptr<C2BlockPool> &pool) {
    (void)pool;
    if (drainMode == C2Component::DRAIN_CHAIN) {
        return C2_OMITTED;
    }
    if (mCtx) {
        avcodec_send_frame(mCtx, nullptr);
        std::vector<uint8_t> discarded;
        bool syncFrame = false;
        pullPackets(&discarded, &syncFrame);
    }
    return C2_OK;
}

}  // namespace android
