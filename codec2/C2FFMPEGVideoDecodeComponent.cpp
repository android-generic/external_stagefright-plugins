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

#define LOG_TAG "C2FFMPEGVideoDecodeComponent"
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <android/hardware/graphics/common/1.2/types.h>
#include <inttypes.h>
#include <log/log.h>
#include <unistd.h>
#include <algorithm>

#include <SimpleC2Interface.h>
#include "C2FFMPEGVideoDecodeComponent.h"
#include "ffmpeg_hwaccel.h"
extern "C" {
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}
#include <cros_gralloc/cros_gralloc_handle.h>
#if CONFIG_VAAPI
#include <C2AllocatorGralloc.h>
extern "C" {
#include <libavutil/hwcontext_internal.h>
#include <libavutil/hwcontext_vaapi.h>
}
#include <va/va_drmcommon.h>
#endif

#define DEBUG_FRAMES 0
#define DEBUG_WORKQUEUE 0
#define DEBUG_EXTRADATA 0

#define ALIGN(A, B) (((A) + (B)-1) & ~(( B)-1))

#define DEINTERLACE_MODE_NONE 0
#define DEINTERLACE_MODE_SOFTWARE 1
#define DEINTERLACE_MODE_AUTO 2

using android::hardware::graphics::common::V1_2::BufferUsage;

typedef struct {
    int width;
    int height;
    int format;
} FilterSettings;

namespace android {

static C2Color::range_t convertFFMPEGColorRange(enum AVColorRange range) {
    switch (range) {
        case AVCOL_RANGE_JPEG:
            return C2Color::RANGE_FULL;
        case AVCOL_RANGE_MPEG:
        case AVCOL_RANGE_UNSPECIFIED:
        default:
            return C2Color::RANGE_LIMITED;
    }
}

static C2Color::primaries_t convertFFMPEGColorPrimaries(enum AVColorPrimaries primaries) {
    switch (primaries) {
        case AVCOL_PRI_BT709:
            return C2Color::PRIMARIES_BT709;
        case AVCOL_PRI_BT470M:
            return C2Color::PRIMARIES_BT470_M;
        case AVCOL_PRI_BT470BG:
            return C2Color::PRIMARIES_BT601_625;
        case AVCOL_PRI_SMPTE170M:
        case AVCOL_PRI_SMPTE240M:
            return C2Color::PRIMARIES_BT601_525;
        case AVCOL_PRI_FILM:
            return C2Color::PRIMARIES_GENERIC_FILM;
        case AVCOL_PRI_BT2020:
            return C2Color::PRIMARIES_BT2020;
        case AVCOL_PRI_SMPTE431:
            return C2Color::PRIMARIES_RP431;
        case AVCOL_PRI_SMPTE432:
            return C2Color::PRIMARIES_EG432;
        case AVCOL_PRI_UNSPECIFIED:
        default:
            return C2Color::PRIMARIES_UNSPECIFIED;
    }
}

static C2Color::transfer_t convertFFMPEGColorTransfer(enum AVColorTransferCharacteristic transfer) {
    switch (transfer) {
        case AVCOL_TRC_BT709:
        case AVCOL_TRC_SMPTE170M:
        case AVCOL_TRC_BT2020_10:
        case AVCOL_TRC_BT2020_12:
            return C2Color::TRANSFER_170M;
        case AVCOL_TRC_GAMMA22:
            return C2Color::TRANSFER_GAMMA22;
        case AVCOL_TRC_GAMMA28:
            return C2Color::TRANSFER_GAMMA28;
        case AVCOL_TRC_LINEAR:
            return C2Color::TRANSFER_LINEAR;
        case AVCOL_TRC_SMPTE240M:
            return C2Color::TRANSFER_240M;
        case AVCOL_TRC_IEC61966_2_4:
            return C2Color::TRANSFER_XVYCC;
        case AVCOL_TRC_BT1361_ECG:
            return C2Color::TRANSFER_BT1361;
        case AVCOL_TRC_IEC61966_2_1:
            return C2Color::TRANSFER_SRGB;
        case AVCOL_TRC_SMPTE2084:
            return C2Color::TRANSFER_ST2084;
        case AVCOL_TRC_SMPTE428:
            return C2Color::TRANSFER_ST428;
        case AVCOL_TRC_ARIB_STD_B67:
            return C2Color::TRANSFER_HLG;
        case AVCOL_TRC_UNSPECIFIED:
        default:
            return C2Color::TRANSFER_UNSPECIFIED;
    }
}

static C2Color::matrix_t convertFFMPEGColorMatrix(enum AVColorSpace colorspace) {
    switch (colorspace) {
        case AVCOL_SPC_BT709:
            return C2Color::MATRIX_BT709;
        case AVCOL_SPC_FCC:
            return C2Color::MATRIX_FCC47_73_682;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
            return C2Color::MATRIX_BT601;
        case AVCOL_SPC_SMPTE240M:
            return C2Color::MATRIX_240M;
        case AVCOL_SPC_BT2020_NCL:
            return C2Color::MATRIX_BT2020;
        case AVCOL_SPC_BT2020_CL:
            return C2Color::MATRIX_BT2020_CONSTANT;
        case AVCOL_SPC_RGB:
            return C2Color::MATRIX_OTHER;
        case AVCOL_SPC_UNSPECIFIED:
        default:
            return C2Color::MATRIX_UNSPECIFIED;
    }
}

static int getDeinterlaceMode() {
    std::string prop = base::GetProperty("debug.ffmpeg-codec2.deinterlace", "auto");

    if (prop == "auto") {
        return DEINTERLACE_MODE_AUTO;
    } else if (prop == "software") {
        return DEINTERLACE_MODE_SOFTWARE;
    } else if (prop != "none") {
        ALOGE("unsupported deinterlace mode: %s", prop.c_str());
    }
    return DEINTERLACE_MODE_NONE;
}

C2FFMPEGVideoDecodeComponent::C2FFMPEGVideoDecodeComponent(
        const C2FFMPEGComponentInfo* componentInfo,
        const std::shared_ptr<C2FFMPEGVideoDecodeInterface>& intf)
    : SimpleC2Component(std::make_shared<SimpleInterface<C2FFMPEGVideoDecodeInterface>>(componentInfo->name, 0, intf)),
      mInfo(componentInfo),
      mIntf(intf),
      mCodecID(componentInfo->codecID),
      mCtx(NULL),
      mFilterGraph(NULL),
      mFilterSrcCtx(NULL),
      mFilterSinkCtx(NULL),
      mImgConvertCtx(NULL),
      mFrame(NULL),
      mPacket(NULL),
      mCodecAlreadyOpened(false),
      mExtradataReady(false),
      mEOSSignalled(false),
      mFrameColorAspects(C2Color::RANGE_UNSPECIFIED,
                         C2Color::PRIMARIES_UNSPECIFIED,
                         C2Color::TRANSFER_UNSPECIFIED,
                         C2Color::MATRIX_UNSPECIFIED),
      mUtils(std::make_unique<C2FFMPEGVideoUtils>()) {
    ALOGD("C2FFMPEGVideoDecodeComponent: mediaType = %s", componentInfo->mediaType);
#if CONFIG_VAAPI
    mVppConfigId = VA_INVALID_ID;
    mVppContextId = VA_INVALID_ID;
    mVppWidth = 0;
    mVppHeight = 0;
#endif
}

C2FFMPEGVideoDecodeComponent::~C2FFMPEGVideoDecodeComponent() {
    ALOGD("~C2FFMPEGVideoDecodeComponent: mCtx = %p", mCtx);
    onRelease();
}

c2_status_t C2FFMPEGVideoDecodeComponent::initDecoder() {
    mCtx = avcodec_alloc_context3(NULL);
    if (! mCtx) {
        ALOGE("initDecoder: avcodec_alloc_context failed.");
        return C2_NO_MEMORY;
    }

    C2StreamPictureSizeInfo::output size(0u, 320, 240);
    c2_status_t err = mIntf->query({ &size }, {}, C2_DONT_BLOCK, nullptr);
    if (err != C2_OK) {
        ALOGE("initDecoder: cannot query picture size, err = %d", err);
    }

#if CONFIG_VAAPI
    // Android and libva seem to have different alignment requirements for YV12,
    // which result in scrambled output at specific resolutions
    //
    // As a workaround, align output dimensions to 64 when using YV12 in DRM prime mode
    if (mUtils->mUseDrmPrime && mUtils->getPixelFormatType() == PixelFormatType::YUV_420_PLANER) {
        size.width = ALIGN(size.width, 64);
        size.height = ALIGN(size.height, 64);
        mIntf->config({ &size }, C2_MAY_BLOCK, nullptr);
    }
#endif

    mCtx->codec_type = AVMEDIA_TYPE_VIDEO;
    mCtx->codec_id = mCodecID;
    mCtx->extradata_size = 0;
    mCtx->extradata = NULL;
    mCtx->width = size.width;
    mCtx->height = size.height;

    const C2FFMPEGVideoCodecInfo* codecInfo = mIntf->getCodecInfo();

    if (codecInfo) {
        ALOGD("initDecoder: use codec info from extractor");
        mCtx->codec_id = (enum AVCodecID)codecInfo->codec_id;
    }

    mDeinterlaceMode = getDeinterlaceMode();
    mDeinterlaceIndicator = 0;

    ALOGD("initDecoder: %p [%s], %d x %d, %s, usage = %#" PRIx64 ", use-drm-prime = %d, deinterlace = %d",
          mCtx, avcodec_get_name(mCtx->codec_id), size.width, size.height, mInfo->mediaType,
          mIntf->getConsumerUsage(), mUtils->mUseDrmPrime, mDeinterlaceMode);

    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::openDecoder() {
    if (mCodecAlreadyOpened) {
        return C2_OK;
    }

    // Can't change extradata after opening the decoder.
#if DEBUG_EXTRADATA
    ALOGD("openDecoder: extradata_size = %d", mCtx->extradata_size);
#endif
    mExtradataReady = true;

    // Find decoder again as codec_id may have changed.
#if CONFIG_VAAPI == 0
    if (base::GetBoolProperty("media.sf.hwaccel", true)) {
        switch (mCtx->codec_id) {
            case AV_CODEC_ID_MPEG2VIDEO:
                mCtx->codec = avcodec_find_decoder_by_name(mUtils->shouldEnableCodec("mpeg2.decoder", true) ? "mpeg2_v4l2m2m" : "mpeg2video");
                break;
            case AV_CODEC_ID_MPEG4:
                mCtx->codec = avcodec_find_decoder_by_name(mUtils->shouldEnableCodec("mpeg4.decoder", true) ? "mpeg4_v4l2m2m" : "mpeg4");
                break;
            case AV_CODEC_ID_H263:
                mCtx->codec = avcodec_find_decoder_by_name(mUtils->shouldEnableCodec("h263.decoder", true) ? "h263_v4l2m2m" : "h263");
                break;
            case AV_CODEC_ID_H264:
                mCtx->codec = avcodec_find_decoder_by_name(mUtils->shouldEnableCodec("h264.decoder", true) ? "h264_v4l2m2m" : "h264");
                break;
            case AV_CODEC_ID_HEVC:
                mCtx->codec = avcodec_find_decoder_by_name(mUtils->shouldEnableCodec("hevc.decoder", true) ? "hevc_v4l2m2m" : "hevc");
                break;
            case AV_CODEC_ID_VP8:
                mCtx->codec = avcodec_find_decoder_by_name(mUtils->shouldEnableCodec("vp8.decoder", true) ? "vp8_v4l2m2m" : "vp8");
                break;
            case AV_CODEC_ID_VP9:
                mCtx->codec = avcodec_find_decoder_by_name(mUtils->shouldEnableCodec("vp9.decoder", true) ? "vp9_v4l2m2m" : "vp9");
                break;
            default:
                mCtx->codec = avcodec_find_decoder(mCtx->codec_id);
        }
    } else {
        mCtx->codec = avcodec_find_decoder(mCtx->codec_id);
    }
#else
    mCtx->codec = avcodec_find_decoder(mCtx->codec_id);
#endif
    if (! mCtx->codec) {
        ALOGE("openDecoder: ffmpeg video decoder failed to find codec %d", mCtx->codec_id);
        return C2_NOT_FOUND;
    }

    // Configure decoder.
    mCtx->workaround_bugs   = 1;
    mCtx->idct_algo         = 0;
    mCtx->skip_frame        = AVDISCARD_DEFAULT;
    mCtx->skip_idct         = AVDISCARD_DEFAULT;
    mCtx->skip_loop_filter  = AVDISCARD_DEFAULT;
    mCtx->error_concealment = 3;
    mCtx->thread_count      = base::GetIntProperty("debug.ffmpeg-codec2.threads", 0);

    if (base::GetBoolProperty("debug.ffmpeg-codec2.fast", false)) {
        mCtx->flags2 |= AV_CODEC_FLAG2_FAST;
    }

    if (mCtx->codec_id != AV_CODEC_ID_AV1 || C2FFMPEGVideoDecodeComponent::mAV1CanUseHwaccel) {
        ffmpeg_hwaccel_init(mCtx);
    }

#if CONFIG_VAAPI
    if (mCtx->hw_device_ctx
            && ((AVHWDeviceContext*)mCtx->hw_device_ctx->data)->type == AV_HWDEVICE_TYPE_VAAPI
            && mUtils->mUseDrmPrime) {
        openDecoderVAAPI();
    } else {
        mUtils->mUseDrmPrime = false;
    }
#endif

    ALOGD("openDecoder: opening ffmpeg decoder(%s): threads = %d, hw = %s",
          avcodec_get_name(mCtx->codec_id), mCtx->thread_count, mCtx->hw_device_ctx ? "yes" : "no");

    int err = avcodec_open2(mCtx, mCtx->codec, NULL);
    if (err < 0) {
        ALOGE("openDecoder: ffmpeg video decoder failed to initialize. (%s)", av_err2str(err));
        return C2_NO_INIT;
    }
    mCodecAlreadyOpened = true;

    ALOGD("openDecoder: open ffmpeg video decoder(%s) success, caps = %08x",
          avcodec_get_name(mCtx->codec_id), mCtx->codec->capabilities);

    mFrame = av_frame_alloc();
    if (! mFrame) {
        ALOGE("openDecoder: oom for video frame");
        return C2_NO_MEMORY;
    }

    return C2_OK;
}

void C2FFMPEGVideoDecodeComponent::deInitDecoder() {
    ALOGD("%p deInitDecoder: %p", this, mCtx);
    if (mFilterGraph) {
        av_freep(&mFilterGraph->opaque);
        avfilter_graph_free(&mFilterGraph);
        mFilterSrcCtx = mFilterSinkCtx = NULL;
    }
    if (mCtx) {
        if (avcodec_is_open(mCtx)) {
            avcodec_flush_buffers(mCtx);
        }
#if CONFIG_VAAPI
        if (mCtx->hw_frames_ctx
                && mCtx->pix_fmt == AV_PIX_FMT_VAAPI
                && mUtils->mUseDrmPrime) {
            if (mUtils->isVPPMode()) {
                destroyVppContext();
            }

            deInitDecoderVAAPI();
        }
#endif
        ffmpeg_hwaccel_deinit(mCtx);
        avcodec_free_context(&mCtx);
        mCodecAlreadyOpened = false;
    }
    if (mFrame) {
        av_frame_free(&mFrame);
        mFrame = NULL;
    }
    if (mPacket) {
        av_packet_free(&mPacket);
        mPacket = NULL;
    }
    if (mImgConvertCtx) {
        sws_freeContext(mImgConvertCtx);
        mImgConvertCtx = NULL;
    }
    mEOSSignalled = false;
    mExtradataReady = false;
    mFilterInitialized = false;
    mPendingWorkQueue.clear();
#if CONFIG_VAAPI
    mBlockPool.reset();
    mSurfaceWidth = -1;
    mSurfaceHeight = -1;
#endif
}

c2_status_t C2FFMPEGVideoDecodeComponent::processCodecConfig(C2ReadView* inBuffer) {
    int orig_extradata_size = mCtx->extradata_size;
    int add_extradata_size = inBuffer->capacity();

#if DEBUG_EXTRADATA
    ALOGD("processCodecConfig: add = %u, current = %d", add_extradata_size, orig_extradata_size);
#endif
    if (! mExtradataReady) {
        mCtx->extradata_size += add_extradata_size;
        mCtx->extradata = (uint8_t *) realloc(mCtx->extradata, mCtx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (! mCtx->extradata) {
            ALOGE("processCodecConfig: ffmpeg video decoder failed to alloc extradata memory.");
            return C2_NO_MEMORY;
        }
        memcpy(mCtx->extradata + orig_extradata_size, inBuffer->data(), add_extradata_size);
        memset(mCtx->extradata + mCtx->extradata_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    }
    else {
        ALOGW("processCodecConfig: decoder is already opened, ignoring...");
    }

    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::sendInputBuffer(
        C2ReadView *inBuffer, int64_t timestamp) {
#if DEBUG_FRAMES
    ALOGD("sendInputBuffer: size=%d, ts=%" PRId64, inBuffer->capacity(), timestamp);
#endif
    if (!mPacket) {
        mPacket = av_packet_alloc();
        if (!mPacket) {
            ALOGE("sendInputBuffer: oom for video packet");
            return C2_NO_MEMORY;
        }
    }

    mPacket->data = inBuffer ? const_cast<uint8_t *>(inBuffer->data()) : NULL;
    mPacket->size = inBuffer ? inBuffer->capacity() : 0;
    mPacket->pts = timestamp;
    mPacket->dts = AV_NOPTS_VALUE;

    int err = avcodec_send_packet(mCtx, mPacket);
    av_packet_unref(mPacket);

    if (err < 0) {
        int packetSize = inBuffer ? inBuffer->capacity() : 0;
        ALOGE("sendInputBuffer: failed to send data (%d) to decoder: %s (%08x)",
              packetSize, av_err2str(err), err);
        if (err == AVERROR(EAGAIN)) {
            // Frames must be read first, notify main decoding loop.
            ALOGD("sendInputBuffer: decoder needs output drain before accepting more input");
            return C2_BAD_STATE;
        } else if (err == AVERROR(ENOSYS) && mCtx->codec_id == AV_CODEC_ID_AV1) {
            // AV1 HW decoding not supported, re-initialize decoder without VA-API
            ALOGW("sendInputBuffer: AV1 hardware decoding not supported, re-initializing now");
            C2FFMPEGVideoDecodeComponent::mAV1CanUseHwaccel = false;
            onReset();
            return C2_OMITTED;
        }
        // Otherwise don't send error to client.
    }

    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::deinterlaceFrame(bool* hasPicture) {
    int err = 0;

    // Check filter graph
    if (mFilterGraph && mFilterInitialized) {
        FilterSettings *settings = (FilterSettings*)mFilterGraph->opaque;

        if (settings->width != mFrame->width
                || settings->height != mFrame->height
                || settings->format != mFrame->format) {
            av_freep(&mFilterGraph->opaque);
            avfilter_graph_free(&mFilterGraph);
            mFilterSrcCtx = mFilterSinkCtx = NULL;
            mFilterInitialized = false;
        }
    }

    // Setup filter graph.
    if (!mFilterGraph) {
        const AVFilter *buffersrc = avfilter_get_by_name("buffer");
        const AVFilter *buffersink = avfilter_get_by_name("buffersink");
        AVFilterInOut *inputs = NULL;
        AVFilterInOut *outputs = NULL;
        enum AVPixelFormat pix_fmts[] = { (enum AVPixelFormat)mFrame->format, AV_PIX_FMT_NONE };
        std::string args;
        FilterSettings *settings;

        // If time_base is not known, assume MPEG-like codec.
        // A valid time_base is required to setup the filter.
        if (mCtx->time_base.num == 0) {
            mCtx->time_base.num = 1;
            mCtx->time_base.den = 90000;
        }

        // Allocate temporary I/O data structures.
        inputs = avfilter_inout_alloc();
        outputs = avfilter_inout_alloc();
        if (!inputs || !outputs) {
            ALOGE("deinterlaceFrame: oom in filter generation (i/o)");
            err = -ENOMEM;
            goto filterend;
        }

        // Allocate filter graph.
        mFilterGraph = avfilter_graph_alloc();
        if (!mFilterGraph) {
            ALOGE("deinterlaceFrame: oom in filter generation (graph)");
            err = -ENOMEM;
            goto filterend;
        }

        // Store filter settings
        mFilterGraph->opaque = settings = (FilterSettings*)av_mallocz(sizeof(FilterSettings));
        if (!settings) {
            ALOGE("deinterlaceFrame: oom in filter generation (settings)");
            err = -ENOMEM;
            goto filterend;
        }
        settings->width = mFrame->width;
        settings->height = mFrame->height;
        settings->format = mFrame->format;

        // Create filter input source.
        args = base::StringPrintf(
                 "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d",
                 mFrame->width, mFrame->height, mFrame->format,
                 mCtx->time_base.num, mCtx->time_base.den,
                 mCtx->sample_aspect_ratio.num, mCtx->sample_aspect_ratio.den);
        ALOGI("deinterlaceFrame: filter source = %s", args.c_str());
        err = avfilter_graph_create_filter(&mFilterSrcCtx, buffersrc, "in",
                                           args.c_str(), NULL, mFilterGraph);
        if (err < 0) {
            ALOGE("deinterlaceFrame: failed to generate filter (source): %s (%08x)",
                  av_err2str(err), err);
            goto filterend;
        } else {
            AVBufferSrcParameters params = {
                .format = AV_PIX_FMT_NONE, // Don't change pixel format set above
                .hw_frames_ctx = mCtx->hw_frames_ctx
            };

            err = av_buffersrc_parameters_set(mFilterSrcCtx, &params);
            if (err < 0) {
                ALOGE("deinterlaceFrame: failed to generate filter (source params): %s (%08x)",
                      av_err2str(err), err);
                goto filterend;
            }
        }

        // Create filter output sink.
        err = avfilter_graph_create_filter(&mFilterSinkCtx, buffersink, "out",
                                           NULL, NULL, mFilterGraph);
        if (err < 0) {
            ALOGE("deinterlaceFrame: failed to generate filter (sink): %s (%08x)",
                  av_err2str(err), err);
            goto filterend;
        }
        err = av_opt_set_int_list(mFilterSinkCtx, "pix_fmts", pix_fmts,
                                  AV_PIX_FMT_NONE, AV_OPT_SEARCH_CHILDREN);
        if (err < 0) {
            ALOGE("deinterlaceFrame: failed to generate filter (sink format): %s (%08x)",
                  av_err2str(err), err);
            goto filterend;
        }

        // Connect source to filter (our output is the filter's input).
        outputs->name = av_strdup("in");
        outputs->filter_ctx = mFilterSrcCtx;
        outputs->pad_idx = 0;
        outputs->next = NULL;

        // Connect sink to filter (the filter's output is our input).
        inputs->name = av_strdup("out");
        inputs->filter_ctx = mFilterSinkCtx;
        inputs->pad_idx = 0;
        inputs->next = NULL;

        // Create deinterlace filter.
        args.clear();
#if CONFIG_VAAPI
        if (args.empty() && mFrame->format == AV_PIX_FMT_VAAPI) {
            args = base::StringPrintf(
                    "deinterlace_vaapi=mode=%s",
                    base::GetProperty("debug.ffmpeg-codec2.deinterlace.vaapi", "default").c_str());
        }
#endif
        if (args.empty()) {
            args = base::StringPrintf(
                    "yadif=deint=interlaced:parity=auto");
        }
        ALOGI("deinterlaceFrame: filter graph = %s", args.c_str());
        err = avfilter_graph_parse_ptr(mFilterGraph, args.c_str(),
                                       &inputs, &outputs, NULL);
        if (err < 0) {
            ALOGE("deinterlaceFrame: failed to generate filter (graph): %s (%08x)",
                  av_err2str(err), err);
            goto filterend;
        }
        err = avfilter_graph_config(mFilterGraph, NULL);
        if (err < 0) {
            ALOGE("deinterlaceFrame: failed to generate filter (config): %s (%08x)",
                  av_err2str(err), err);
            goto filterend;
        }

        mFilterInitialized = true;

filterend:
        avfilter_inout_free(&inputs);
        avfilter_inout_free(&outputs);
    }

    // Process/Filter frame.
    if (mFilterInitialized) {
        // Feed frame to the filter graph.
        err = av_buffersrc_add_frame_flags(mFilterSrcCtx, mFrame, AV_BUFFERSRC_FLAG_KEEP_REF);
        av_frame_unref(mFrame);
        if (err == 0) {
            // Read from from filter graph.
            err = av_buffersink_get_frame(mFilterSinkCtx, mFrame);
            if (err == 0) {
                *hasPicture = true;
            } else if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) {
                *hasPicture = false;
            } else {
                // Don't send error to client, skip frame!
                ALOGE("deinterlaceFrame: failed to filter frame (output): %s, (%08x)",
                      av_err2str(err), err);
            }
        } else {
            // Don't send error to client, skip frame!
            ALOGE("deinterlaceFrame: failed to filter frame (input): %s (%08x)",
                  av_err2str(err), err);
        }
    } else {
        // Don't send error to client, don't deinterlace
        *hasPicture = true;
    }

    return C2_OK;
}

#if CONFIG_VAAPI
int C2FFMPEGVideoDecodeComponent::vaapi_vpp_convert(AVFrame *src, AVFrame *dst) {
    if (src->format != AV_PIX_FMT_VAAPI || dst->format != AV_PIX_FMT_VAAPI)
        return AVERROR(EINVAL);

    AVHWFramesContext *hwfc = (AVHWFramesContext *)mCtx->hw_frames_ctx->data;
    AVVAAPIDeviceContext *hwctx = (AVVAAPIDeviceContext *)hwfc->device_ctx->hwctx;
    VADisplay display = hwctx->display;
    VAStatus vas;

    if (mVppWidth != dst->width || mVppHeight != dst->height || mVppContextId == VA_INVALID_ID) {
        ALOGD("VPP: Init/Re-init context. Old: %dx%d, New: %dx%d",
              mVppWidth, mVppHeight, dst->width, dst->height);

        // Destroy old context if it exists (handles resolution switches)
        destroyVppContext();

        // 1. Create Config
        vas = vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &mVppConfigId);
        if (vas != VA_STATUS_SUCCESS) {
            ALOGE("VPP: vaCreateConfig failed: %x", vas);
            return AVERROR_EXTERNAL;
        }

        // 2. Create Context (Targeting the DESTINATION resolution)
        vas = vaCreateContext(display, mVppConfigId, dst->width, dst->height,
                              VA_PROGRESSIVE, NULL, 0, &mVppContextId);
        if (vas != VA_STATUS_SUCCESS) {
            ALOGE("VPP: vaCreateContext failed: %x", vas);
            destroyVppContext();
            return AVERROR_EXTERNAL;
        }

        // Update cached state
        mVppWidth = dst->width;
        mVppHeight = dst->height;
    }

    // 3. Prepare Surfaces
    VASurfaceID src_surface = (VASurfaceID)(uintptr_t)src->data[3];
    VASurfaceID dst_surface = (VASurfaceID)(uintptr_t)dst->data[3];

    VARectangle src_rect = {0, 0, (uint16_t)src->width, (uint16_t)src->height};
    VARectangle dst_rect = {0, 0, (uint16_t)dst->width, (uint16_t)dst->height};

    // 4. Setup Pipeline Parameters
    VAProcPipelineParameterBuffer params = {};
    params.surface = src_surface;
    params.surface_region = &src_rect;
    params.output_region = &dst_rect;
    params.output_background_color = 0xFF000000;
    params.filter_flags = VA_FILTER_SCALING_DEFAULT;
    // You can set this to VAProcColorStandardNone if colors look wrong
    params.surface_color_standard = VAProcColorStandardBT709;
    params.output_color_standard = VAProcColorStandardNone;

    VABufferID pipeline_buf = VA_INVALID_ID;
    vas = vaCreateBuffer(display, mVppContextId, VAProcPipelineParameterBufferType,
                         sizeof(params), 1, &params, &pipeline_buf);

    if (vas != VA_STATUS_SUCCESS) {
        ALOGE("VPP: vaCreateBuffer failed: %x", vas);
        return AVERROR_EXTERNAL;
    }

    // 5. Execute Blit
    vas = vaBeginPicture(display, mVppContextId, dst_surface);
    if (vas == VA_STATUS_SUCCESS) {
        vaRenderPicture(display, mVppContextId, &pipeline_buf, 1);
        vas = vaEndPicture(display, mVppContextId);
    }

    // 6. Cleanup Per-Frame Resources
    vaDestroyBuffer(display, pipeline_buf);

    if (vas != VA_STATUS_SUCCESS) {
        ALOGE("VPP: Blit execution failed: %x", vas);
        return AVERROR_EXTERNAL;
    }

    return 0;
}

void C2FFMPEGVideoDecodeComponent::destroyVppContext() {
    if (!mCtx || !mCtx->hw_frames_ctx) return;

    AVHWFramesContext *hwfc = (AVHWFramesContext *)mCtx->hw_frames_ctx->data;
    AVVAAPIDeviceContext *hwctx = (AVVAAPIDeviceContext *)hwfc->device_ctx->hwctx;
    VADisplay display = hwctx->display;

    if (mVppContextId != VA_INVALID_ID) {
        vaDestroyContext(display, mVppContextId);
        mVppContextId = VA_INVALID_ID;
    }
    if (mVppConfigId != VA_INVALID_ID) {
        vaDestroyConfig(display, mVppConfigId);
        mVppConfigId = VA_INVALID_ID;
    }
    mVppWidth = 0;
    mVppHeight = 0;
}
#endif

c2_status_t C2FFMPEGVideoDecodeComponent::receiveFrame(bool* hasPicture) {
    c2_status_t c2err;

    *hasPicture = false;
#if CONFIG_VAAPI
    if (mCtx->hw_frames_ctx && mUtils->isVPPMode()) {
        AVFrame* tempFrame = av_frame_alloc();
        int err = avcodec_receive_frame(mCtx, tempFrame);
            if (err == 0) {
                bool isHW = (tempFrame->format == AV_PIX_FMT_VAAPI);
                if (isHW) {
                    // --- TRUE HARDWARE VPP PATH ---

                    // Prepare the Output RGB/YV12 Frame (mFrame)
                    // We reuse mFrame to hold the RGB/YV12 Gralloc buffer
                    av_frame_unref(mFrame);

                    // Manually allocate the RGB/YV12 Buffer using our Gralloc Logic
                    // We pass the decoder's hw_frames_ctx just to satisfy the API,
                    // but our getBufferVAAPI implementation ignores the format check
                    // and uses mUtils (RGB/YV12) anyway.
                    AVHWFramesContext* frames_ctx = (AVHWFramesContext*)mCtx->hw_frames_ctx->data;
                    int ret = getBufferVAAPI(frames_ctx, mFrame, true);

                    if (ret >= 0) {
                        // Manually attach the hardware frames context.
                        // This is required for getOutputBufferVAAPI to work later.
                        mFrame->hw_frames_ctx = av_buffer_ref(mCtx->hw_frames_ctx);

                        // Perform GPU VPP Blit (NV12 Surface -> RGB/YV12 Surface)
                        // This calls the custom VA-API function we just wrote
                        ret = vaapi_vpp_convert(tempFrame, mFrame);

                        if (ret < 0) {
                            ALOGE("VPP: GPU Blit failed: %d", ret);
                            // If VPP fails, we can't really fallback easily without downloading.
                            // For now, just mark no picture.
                            *hasPicture = false;
                        } else {
                            // Success: Copy timestamps/metadata
                            av_frame_copy_props(mFrame, tempFrame);
                            *hasPicture = true;
                        }
                    } else {
                        ALOGE("VPP: Failed to allocate RGB/YV12 Gralloc buffer");
                        *hasPicture = false;
                    }

                    // Clean up the internal NV12 frame, we don't need it anymore
                    av_frame_free(&tempFrame);
                } else {
                    // Move tempFrame to mFrame efficiently
                    av_frame_move_ref(mFrame, tempFrame);
                    av_frame_free(&tempFrame);

                    //All comments are stripped, scroll down to see the details
                    if (mCtx->frame_num <= 30) {
                        mDeinterlaceIndicator += ((mFrame->flags & AV_FRAME_FLAG_INTERLACED) != 0 ? 1 : -1);
#if DEBUG_FRAMES
                        ALOGD("receiveFrame: deinterlace indicator = %d", mDeinterlaceIndicator);
#endif
                    } else if (mFilterGraph && mDeinterlaceIndicator < 0) {
                        ALOGW("receiveFrame: releasing deinterlace filter, as content is not interlaced");
                        av_freep(&mFilterGraph->opaque);
                        avfilter_graph_free(&mFilterGraph);
                        mFilterSrcCtx = mFilterSinkCtx = NULL;
                        mFilterInitialized = false;
                    }
                    if (mDeinterlaceMode != DEINTERLACE_MODE_NONE && mDeinterlaceIndicator > 0) {
                        bool canDeinterlaceInHW = false;
                        if (mDeinterlaceMode == DEINTERLACE_MODE_AUTO && canDeinterlaceInHW) {
                            c2err = deinterlaceFrame(hasPicture);
                            if (c2err == C2_OK && *hasPicture) {
                                c2err = downloadFrame(false);
                                if (c2err != C2_OK) {
                                    *hasPicture = false;
                                }
                            } else if (c2err != C2_OK) {
                                *hasPicture = false;
                            }
                        } else {
                            c2err = downloadFrame(true);
                            if (c2err == C2_OK) {
                                c2err = deinterlaceFrame(hasPicture);
                                if (c2err != C2_OK) {
                                    *hasPicture = false;
                                }
                            } else {
                                *hasPicture = false;
                            }
                        }
                    } else {
                        c2err = downloadFrame(false);
                        if (c2err == C2_OK) {
                            *hasPicture = true;
                        } else {
                            *hasPicture = false;
                        }
                    }
                }
            } else {
                // We must free the frame here!
                av_frame_free(&tempFrame);

                if (err != AVERROR(EAGAIN) && err != AVERROR_EOF) {
                    ALOGE("receiveFrame: failed to receive frame: %s (%08x)", av_err2str(err), err);
                }}
    } else {
#endif //CONFIG_VAAPI
        int err = avcodec_receive_frame(mCtx, mFrame);
        if (err == 0) {
#if DEBUG_FRAMES && CONFIG_VAAPI
            if (mFrame->format == AV_PIX_FMT_VAAPI) {
                ALOGD("receiveFrame: VASurfaceID = %p", mFrame->data[3]);
            }
#endif
            // Update deinterlace indicator during the first 30 frames. We don't expect
            // interlace status to change mid-stream, but there has been instances of progressive
            // streams with sporadic interlaced frames. After the initial period, the interlace
            // status is frozen.
            if (mCtx->frame_num <= 30) {
                mDeinterlaceIndicator += ((mFrame->flags & AV_FRAME_FLAG_INTERLACED) != 0 ? 1 : -1);
#if DEBUG_FRAMES
                ALOGD("receiveFrame: deinterlace indicator = %d", mDeinterlaceIndicator);
#endif
            } else if (mFilterGraph && mDeinterlaceIndicator < 0) {
                // Deinterlace filter was incorrectly initialized.
                ALOGW("receiveFrame: releasing deinterlace filter, as content is not interlaced");
                av_freep(&mFilterGraph->opaque);
                avfilter_graph_free(&mFilterGraph);
                mFilterSrcCtx = mFilterSinkCtx = NULL;
                mFilterInitialized = false;
            }
            // Handle deinterlace and HW frame download
            // - if use HW deinterlace: deinterlace => download
            // - else if use SW deinterlace: download => deinterlace
            // - else: download
            if (mDeinterlaceMode != DEINTERLACE_MODE_NONE && mDeinterlaceIndicator > 0) {
                bool canDeinterlaceInHW =
#if CONFIG_VAAPI
                    mFrame->format == AV_PIX_FMT_VAAPI ||
#endif
                    false;
                // Check whether deinterlacing should be done in HW context
                if (mDeinterlaceMode == DEINTERLACE_MODE_AUTO && canDeinterlaceInHW) {
                    c2err = deinterlaceFrame(hasPicture);
                    if (c2err == C2_OK && *hasPicture) {
                        c2err = downloadFrame(false);
                        if (c2err != C2_OK) {
                            // Don't send error to client, skip frame!
                            *hasPicture = false;
                        }
                    } else if (c2err != C2_OK) {
                        // Don't send error to client, skip frame!
                        *hasPicture = false;
                    }
                }
                // Otherwise handle deinterlacing in SW context
                // NOTE: Not sure whether sw-deinterlacer would handle y-tiled correctly, so don't use it.
                else {
                    c2err = downloadFrame(true);
                    if (c2err == C2_OK) {
                        c2err = deinterlaceFrame(hasPicture);
                        if (c2err != C2_OK) {
                            // Don't send error to client, skip frame!
                            *hasPicture = false;
                        }
                    } else {
                        // Don't send error to client, skip frame!
                        *hasPicture = false;
                    }
                }
            } else {
                c2err = downloadFrame(false);
                if (c2err == C2_OK) {
                    *hasPicture = true;
                } else {
                    // Don't send error to client, skip frame!
                    *hasPicture = false;
                }
            }
        } else if (err != AVERROR(EAGAIN) && err != AVERROR_EOF) {
            ALOGE("receiveFrame: failed to receive frame from decoder: %s (%08x)",
                av_err2str(err), err);
            // Don't report error to client.
        }
#if CONFIG_VAAPI
    }
#endif

    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::downloadFrame(bool forceSw) {
    // Don't do anything if the frame is no HW accel.
    if (!mFrame->hw_frames_ctx) {
        return C2_OK;
    }

#if CONFIG_VAAPI
    if (!forceSw
            && mFrame->format == AV_PIX_FMT_VAAPI
            && mUtils->mUseDrmPrime) {
        return C2_OK;
    }
#endif

    int err = ffmpeg_hwaccel_get_frame(mCtx, mFrame);
    if (err < 0) {
        ALOGE("downloadFrame: failed to receive frame from HW decoder: %s (%08x)",
              av_err2str(err), err);
        return C2_CORRUPTED;
    }

    return C2_OK;
}

bool C2FFMPEGVideoDecodeComponent::updateColorAspects(
        std::vector<std::unique_ptr<C2Param>>& configUpdate) {
    if (!mFrame) {
        return false;
    }

    C2StreamColorAspectsInfo::input codedAspects(0u);
    codedAspects.range = convertFFMPEGColorRange(mFrame->color_range);
    codedAspects.primaries = convertFFMPEGColorPrimaries(mFrame->color_primaries);
    codedAspects.transfer = convertFFMPEGColorTransfer(mFrame->color_trc);
    codedAspects.matrix = convertFFMPEGColorMatrix(mFrame->colorspace);

    const bool changed = codedAspects.range != mFrameColorAspects.range
            || codedAspects.primaries != mFrameColorAspects.primaries
            || codedAspects.transfer != mFrameColorAspects.transfer
            || codedAspects.matrix != mFrameColorAspects.matrix;
    if (!changed) {
        return false;
    }

    std::vector<std::unique_ptr<C2SettingResult>> failures;
    c2_status_t err = mIntf->config({ &codedAspects }, C2_MAY_BLOCK, &failures);
    if (err != C2_OK) {
        ALOGW("updateColorAspects: config update failed err = %d", err);
        return false;
    }

    mFrameColorAspects = codedAspects;
    configUpdate.push_back(C2Param::Copy(codedAspects));
    configUpdate.push_back(C2Param::Copy(*mIntf->getColorAspectsInfo()));

    ALOGD("updateColorAspects: range=%u primaries=%u transfer=%u matrix=%u "
          "from ffmpeg range=%d primaries=%d trc=%d colorspace=%d",
          codedAspects.range, codedAspects.primaries, codedAspects.transfer, codedAspects.matrix,
          mFrame->color_range, mFrame->color_primaries, mFrame->color_trc, mFrame->colorspace);

    return true;
}

bool C2FFMPEGVideoDecodeComponent::shouldUseP010Output(const AVHWFramesContext* hwfc) const {
#if CONFIG_VAAPI
    if (hwfc && hwfc->sw_format == AV_PIX_FMT_P010) {
        return true;
    }
#else
    (void)hwfc;
#endif
    return mUtils->getPixelFormatType() == PixelFormatType::YUV_420_P010;
}

uint32_t C2FFMPEGVideoDecodeComponent::getActivePixelFormat(bool flexible, const AVHWFramesContext* hwfc) const {
    if (shouldUseP010Output(hwfc)) {
        return HAL_PIXEL_FORMAT_YCBCR_P010;
    }
    return mUtils->getPixelFormat(flexible);
}

#if CONFIG_VAAPI
uint32_t C2FFMPEGVideoDecodeComponent::getActiveVAFormat(const AVHWFramesContext* hwfc) const {
    if (shouldUseP010Output(hwfc)) {
        return VA_RT_FORMAT_YUV420_10BPP;
    }
    return mUtils->getVAFormat();
}

uint32_t C2FFMPEGVideoDecodeComponent::getActiveVAFOURCCFormat(const AVHWFramesContext* hwfc) const {
    if (shouldUseP010Output(hwfc)) {
        return VA_FOURCC_P010;
    }
    return mUtils->getVAFOURCCFormat();
}
#endif

uint32_t C2FFMPEGVideoDecodeComponent::getActiveDRMFOURCCFormat(const AVHWFramesContext* hwfc) const {
    if (shouldUseP010Output(hwfc)) {
        return DRM_FORMAT_P010;
    }
    return mUtils->getDRMFOURCCFormat();
}

enum AVPixelFormat C2FFMPEGVideoDecodeComponent::getActiveAVFormat(const AVHWFramesContext* hwfc) const {
    if (shouldUseP010Output(hwfc)) {
        return AV_PIX_FMT_P010;
    }
    return mUtils->getAVFormat();
}

std::shared_ptr<C2Buffer> C2FFMPEGVideoDecodeComponent::getOutputBuffer(const std::shared_ptr<C2BlockPool>& pool) {
#if CONFIG_VAAPI
    if (mFrame->format == AV_PIX_FMT_VAAPI) {
        return getOutputBufferVAAPI();
    }
#endif

    std::shared_ptr<C2GraphicBlock> block;
    c2_status_t err;

    err = pool->fetchGraphicBlock(ALIGN(mFrame->width, 16), ALIGN(mFrame->height, 2), getActivePixelFormat(false),
                                  { C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE }, &block);
    if (err != C2_OK) {
        ALOGE("getOutputBuffer: failed to fetch graphic block %d x %d (%#x) err = %d",
              mFrame->width, mFrame->height, getActivePixelFormat(false), err);
        return NULL;
    }

    C2GraphicView wView = block->map().get();

    err = wView.error();
    if (err != C2_OK) {
        ALOGE("getOutputBuffer: graphic view map failed err = %d", err);
        return NULL;
    }

    uint8_t* data[4];
    int linesize[4];
    C2PlanarLayout layout = wView.layout();
    struct SwsContext* currentImgConvertCtx = mImgConvertCtx;

    if (getActivePixelFormat(false) == HAL_PIXEL_FORMAT_YCBCR_P010) {
        data[0] = wView.data()[C2PlanarLayout::PLANE_Y];
        data[1] = wView.data()[C2PlanarLayout::PLANE_U];
        data[2] = data[3] = nullptr;
        linesize[0] = layout.planes[C2PlanarLayout::PLANE_Y].rowInc;
        linesize[1] = layout.planes[C2PlanarLayout::PLANE_U].rowInc;
        linesize[2] = linesize[3] = 0;
    } else if (mUtils->getPixelFormat(false) == HAL_PIXEL_FORMAT_YV12) {
        data[0] = wView.data()[C2PlanarLayout::PLANE_Y];
        data[1] = wView.data()[C2PlanarLayout::PLANE_U];
        data[2] = wView.data()[C2PlanarLayout::PLANE_V];
        linesize[0] = layout.planes[C2PlanarLayout::PLANE_Y].rowInc;
        linesize[1] = layout.planes[C2PlanarLayout::PLANE_U].rowInc;
        linesize[2] = layout.planes[C2PlanarLayout::PLANE_V].rowInc;
    } else if (mUtils->getPixelFormat(false) == HAL_PIXEL_FORMAT_BGRA_8888) {
        data[0] = wView.data()[C2PlanarLayout::PLANE_B];
        linesize[0] = layout.planes[C2PlanarLayout::PLANE_B].rowInc;
        data[1] = data[2] = data[3] = nullptr;
        linesize[1] = linesize[2] = linesize[3] = 0;
    } else {
        data[0] = wView.data()[C2PlanarLayout::PLANE_R];
        linesize[0] = layout.planes[C2PlanarLayout::PLANE_R].rowInc;
        data[1] = data[2] = data[3] = nullptr;
        linesize[1] = linesize[2] = linesize[3] = 0;
    }

    mImgConvertCtx = sws_getCachedContext(currentImgConvertCtx,
           mFrame->width, mFrame->height, (AVPixelFormat)mFrame->format,
           mFrame->width, mFrame->height, getActiveAVFormat(),
           SWS_BICUBIC, NULL, NULL, NULL);
    if (mImgConvertCtx && mImgConvertCtx != currentImgConvertCtx) {
        ALOGD("getOutputBuffer: created video converter - %s => %s",
              av_get_pix_fmt_name((AVPixelFormat)mFrame->format), av_get_pix_fmt_name(getActiveAVFormat()));
    } else if (! mImgConvertCtx) {
        ALOGE("getOutputBuffer: cannot initialize the conversion context");
        return NULL;
    }

    sws_scale(mImgConvertCtx, mFrame->data, mFrame->linesize,
              0, mFrame->height, data, linesize);

    return createGraphicBuffer(std::move(block), C2Rect(mFrame->width, mFrame->height));
}

c2_status_t C2FFMPEGVideoDecodeComponent::reconfigureOutputDelay(std::vector<std::unique_ptr<C2Param>>& configUpdate) {
    uint32_t outputDelay = mIntf->getOutputDelay();
    uint32_t newOutputDelay = outputDelay;
    c2_status_t err = C2_OK;

    switch (mCtx->codec_id) {
        case AV_CODEC_ID_HEVC:
        case AV_CODEC_ID_H264:
            // Increase output delay step-wise.
            if (outputDelay >= 18u) {
                newOutputDelay = 34u;
            } else if (outputDelay >= 8u) {
                newOutputDelay = 18u;
            } else {
                newOutputDelay = 8u;
            }
            break;
        default:
            // Other codecs use constant output delay.
            break;
    }

    if (newOutputDelay != outputDelay) {
        C2PortActualDelayTuning::output delay(newOutputDelay);
        std::vector<std::unique_ptr<C2SettingResult>> failures;

        err = mIntf->config({ &delay }, C2_MAY_BLOCK, &failures);
        if (err == C2_OK) {
            ALOGD("reconfigureOutputDelay: output delay set to %u", newOutputDelay);
            configUpdate.push_back(C2Param::Copy(delay));
        } else {
            ALOGE("reconfigureOutputDelay: output delay update to %u failed err = %d",
                  newOutputDelay, err);
        }
    }

    return err;
}

static void fillEmptyWork(const std::unique_ptr<C2Work>& work) {
    work->worklets.front()->output.flags =
        (C2FrameData::flags_t)(work->input.flags & C2FrameData::FLAG_END_OF_STREAM);
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;
    work->workletsProcessed = 1u;
    work->result = C2_OK;
#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: drop idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
#endif
}

static bool comparePendingWork(const PendingWork& w1, const PendingWork& w2) {
    return w1.second < w2.second;
}

void C2FFMPEGVideoDecodeComponent::pushPendingWork(const std::unique_ptr<C2Work>& work) {
    if (mPendingWorkQueue.size() >= mIntf->getOutputDelay()) {
        std::vector<std::unique_ptr<C2Param>> configUpdate;
        auto fillEmptyWorkWithConfigUpdate = [&configUpdate](const std::unique_ptr<C2Work>& work) {
            fillEmptyWork(work);
            work->worklets.front()->output.configUpdate = std::move(configUpdate);
        };

        reconfigureOutputDelay(configUpdate);
        finish(mPendingWorkQueue.front().first, fillEmptyWorkWithConfigUpdate);
        mPendingWorkQueue.pop_front();
    }
#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: push idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
#endif
    mPendingWorkQueue.push_back(PendingWork(work->input.ordinal.frameIndex.peeku(),
                                            work->input.ordinal.timestamp.peeku()));
    std::sort(mPendingWorkQueue.begin(), mPendingWorkQueue.end(), comparePendingWork);
}

void C2FFMPEGVideoDecodeComponent::popPendingWork(const std::unique_ptr<C2Work>& work) {
    uint64_t index = work->input.ordinal.frameIndex.peeku();
    auto it = std::find_if(mPendingWorkQueue.begin(), mPendingWorkQueue.end(),
                           [index](const PendingWork& pWork) { return index == pWork.first; });

#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: pop idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
#endif

    if (it != mPendingWorkQueue.end()) {
        mPendingWorkQueue.erase(it);
    }
#if DEBUG_WORKQUEUE
    else {
        ALOGD("WorkQueue: pop work not found idx=%" PRIu64 ", ts=%" PRIu64,
              work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
    }
#endif
    prunePendingWorksUntil(work);
}

void C2FFMPEGVideoDecodeComponent::prunePendingWorksUntil(const std::unique_ptr<C2Work>& work) {
#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: prune until idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
#endif
    // Drop all works with a PTS earlier than provided argument.
    while (mPendingWorkQueue.size() > 0 &&
           mPendingWorkQueue.front().second < work->input.ordinal.timestamp.peeku()) {
        finish(mPendingWorkQueue.front().first, fillEmptyWork);
        mPendingWorkQueue.pop_front();
    }
}

c2_status_t C2FFMPEGVideoDecodeComponent::onInit() {
    ALOGD("onInit");
    return initDecoder();
}

c2_status_t C2FFMPEGVideoDecodeComponent::onStop() {
    ALOGD("onStop");
    return C2_OK;
}

void C2FFMPEGVideoDecodeComponent::onReset() {
    ALOGD("onReset");
    deInitDecoder();
    initDecoder();
}

void C2FFMPEGVideoDecodeComponent::onRelease() {
    ALOGD("onRelease");
    deInitDecoder();
}

c2_status_t C2FFMPEGVideoDecodeComponent::onFlush_sm() {
    ALOGD("onFlush_sm");
    if (mCtx && avcodec_is_open(mCtx)) {
        // Make sure that the next buffer output does not still
        // depend on fragments from the last one decoded.
        avcodec_flush_buffers(mCtx);
        mEOSSignalled = false;
    }
    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::outputFrame(
    const std::unique_ptr<C2Work>& work,
    const std::shared_ptr<C2BlockPool> &pool
) {
    c2_status_t err;
    std::vector<std::unique_ptr<C2Param>> configUpdate;

#if DEBUG_FRAMES
#if CONFIG_VAAPI
    if (mFrame->format == AV_PIX_FMT_VAAPI) {
        ALOGD("outputFrame: VASurfaceID = %p", mFrame->data[3]);
    }
#endif
    ALOGD("outputFrame: pts=%" PRId64 " dts=%" PRId64 " ts=%" PRId64 " - %d x %d (%#x)",
          mFrame->pts, mFrame->pkt_dts, mFrame->best_effort_timestamp, mFrame->width, mFrame->height, mFrame->format);
#endif

    if (mFrame->width != mIntf->getWidth() || mFrame->height != mIntf->getHeight()) {
        ALOGD("outputFrame: video params changed - %d x %d (%#x)", mFrame->width, mFrame->height, mFrame->format);

        C2StreamPictureSizeInfo::output size(0u, mFrame->width, mFrame->height);
        std::vector<std::unique_ptr<C2SettingResult>> failures;

        err = mIntf->config({ &size }, C2_MAY_BLOCK, &failures);
        if (err == OK) {
            configUpdate.push_back(C2Param::Copy(size));
            mCtx->width = mFrame->width;
            mCtx->height = mFrame->height;
        } else {
            ALOGE("outputFrame: config update failed err = %d", err);
            return C2_CORRUPTED;
        }
    }

    updateColorAspects(configUpdate);

#if CONFIG_VAAPI
    AVHWFramesContext* hwfc = mFrame->hw_frames_ctx ? (AVHWFramesContext*)mFrame->hw_frames_ctx->data : nullptr;
    if (mFrame->format == AV_PIX_FMT_VAAPI && mIntf->getPixelFormat() != getActivePixelFormat(true, hwfc)) {
        ALOGD("outputFrame: pixel format changed - %#x", getActivePixelFormat(true, hwfc));

        C2StreamPixelFormatInfo::output format(0u, getActivePixelFormat(true, hwfc));
        std::vector<std::unique_ptr<C2SettingResult>> failures;

        err = mIntf->config({ &format }, C2_MAY_BLOCK, &failures);
        if (err == C2_OK) {
            configUpdate.push_back(C2Param::Copy(format));
            // C2_PARAMKEY_CODED_COLOR_INFO is exposed as a const value by the
            // component interface, so it cannot be reconfigured after the
            // stream starts. The active output pixel format is enough for the
            // graphic buffer allocation path to switch to P010.
        } else {
            ALOGE("outputFrame: config update failed err = %d", err);
            return C2_CORRUPTED;
        }
    }

    if (mHeldSurfaces.size() >= mIntf->getOutputDelay()) {
        err = reconfigureOutputDelay(configUpdate);
        if (err != C2_OK) {
            return C2_CORRUPTED;
        }
    }
#endif

    std::shared_ptr<C2Buffer> buffer = getOutputBuffer(pool);
    if (buffer) {
        buffer->setInfo(mIntf->getPixelFormatInfo());
        buffer->setInfo(mIntf->getColorAspectsInfo());
    }

    if (work && c2_cntr64_t(mFrame->best_effort_timestamp) == work->input.ordinal.frameIndex) {
        prunePendingWorksUntil(work);
        work->worklets.front()->output.configUpdate = std::move(configUpdate);
        work->worklets.front()->output.buffers.clear();
        if (buffer) {
            work->worklets.front()->output.buffers.push_back(buffer);
        }
        work->worklets.front()->output.ordinal = work->input.ordinal;
        work->workletsProcessed = 1u;
        work->result = C2_OK;
    } else {
        auto fillWork = [buffer, &configUpdate, this](const std::unique_ptr<C2Work>& work) {
            popPendingWork(work);
            work->worklets.front()->output.configUpdate = std::move(configUpdate);
            work->worklets.front()->output.flags = (C2FrameData::flags_t)0;
            work->worklets.front()->output.buffers.clear();
            if(buffer) {
                work->worklets.front()->output.buffers.push_back(buffer);
            }
            work->worklets.front()->output.ordinal = work->input.ordinal;
            work->workletsProcessed = 1u;
            work->result = C2_OK;
#if DEBUG_FRAMES
            ALOGD("outputFrame: work(finish) idx=%" PRIu64 ", processed=%u, result=%d",
                  work->input.ordinal.frameIndex.peeku(), work->workletsProcessed, work->result);
#endif
        };

        finish(mFrame->best_effort_timestamp, fillWork);
    }

    return C2_OK;
}

void C2FFMPEGVideoDecodeComponent::process(
    const std::unique_ptr<C2Work> &work,
    const std::shared_ptr<C2BlockPool> &pool
) {
    size_t inSize = 0u;
    bool eos = (work->input.flags & C2FrameData::FLAG_END_OF_STREAM);
    C2ReadView rView = mDummyReadView;
    bool hasInputBuffer = false;

    if (! work->input.buffers.empty()) {
        rView = work->input.buffers[0]->data().linearBlocks().front().map().get();
        inSize = rView.capacity();
        hasInputBuffer = true;
    }

#if DEBUG_FRAMES
    ALOGD("process: input flags=%08x ts=%lu idx=%lu #buf=%lu[%lu] #conf=%lu #info=%lu",
          work->input.flags, work->input.ordinal.timestamp.peeku(), work->input.ordinal.frameIndex.peeku(),
          work->input.buffers.size(), inSize, work->input.configUpdate.size(), work->input.infoBuffers.size());
#endif

    if (mEOSSignalled) {
        ALOGE("process: ignoring work while EOS reached");
        work->workletsProcessed = 0u;
        work->result = C2_BAD_VALUE;
        return;
    }

    if (hasInputBuffer && rView.error()) {
        ALOGE("process: read view map failed err = %d", rView.error());
        work->workletsProcessed = 0u;
        work->result = rView.error();
        return;
    }

#if CONFIG_VAAPI
    if (!mBlockPool) {
        mBlockPool = pool;
    }
#endif

    // In all cases the work is marked as completed.
    //
    // There is not always a 1:1 mapping between input and output frames, in particular for
    // interlaced content. Keeping the corresponding worklets in the queue quickly fills it
    // in and stalls the decoder. But there's no obvious mechanism to determine, from
    // FFMPEG API, whether a given packet will produce an output frame and the worklet should
    // be kept around so it can be completed when the frame is produced.
    //
    // NOTE: This has an impact on the drain operation.

    work->result = C2_OK;
    work->worklets.front()->output.flags = (C2FrameData::flags_t)0;
    work->workletsProcessed = 0u;

    if (inSize || (eos && mCodecAlreadyOpened)) {
        c2_status_t err = C2_OK;

        if (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) {
            work->workletsProcessed = 1u;
            work->result = processCodecConfig(&rView);
            return;
        }

        if (! mCodecAlreadyOpened) {
            err = openDecoder();
            if (err != C2_OK) {
                work->workletsProcessed = 1u;
                work->result = err;
                return;
            }
        }

        bool inputConsumed = false;
        bool outputAvailable = true;
        bool hasPicture = false;
#if DEBUG_FRAMES
        int outputFrameCount = 0;
#endif

        while (!inputConsumed || outputAvailable) {
            if (!inputConsumed) {
                err = sendInputBuffer(&rView, work->input.ordinal.frameIndex.peekll());
                if (err == C2_OK) {
                    inputConsumed = true;
                    outputAvailable = true;
                    work->input.buffers.clear();
                } else if (err == C2_BAD_STATE) {
                    // avcodec_send_packet() returned EAGAIN. The decoder still owns the
                    // input-side backpressure, so receive pending frames before retrying
                    // this same input buffer. Without this, one EAGAIN after outputAvailable
                    // became false spins on avcodec_send_packet() and playback stalls.
                    outputAvailable = true;
                } else {
                    work->workletsProcessed = 1u;
                    work->result = err;
                    return;
                }
            }

            if (outputAvailable) {
                hasPicture = false;
                err = receiveFrame(&hasPicture);
                if (err != C2_OK) {
                    work->workletsProcessed = 1u;
                    work->result = err;
                    return;
                }

                if (hasPicture) {
                    err = outputFrame(work, pool);
                    if (err != C2_OK) {
                        work->workletsProcessed = 1u;
                        work->result = err;
                        return;
                    }
#if DEBUG_FRAMES
                    else {
                        outputFrameCount++;
                    }
#endif
                }
                else {
#if DEBUG_FRAMES
                    if (!outputFrameCount) {
                        ALOGD("process: no frame");
                    }
#endif
                    outputAvailable = false;
                }
            }
        }
    }
#if DEBUG_FRAMES
    else {
        ALOGD("process: empty work");
    }
#endif

    if (eos) {
        mEOSSignalled = true;
        work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
        work->workletsProcessed = 1u;
    }

    if (work->workletsProcessed == 0u) {
        pushPendingWork(work);
    }

#if DEBUG_FRAMES
    ALOGD("process: work(end) idx=%" PRIu64 ", processed=%u, result=%d",
          work->input.ordinal.frameIndex.peeku(), work->workletsProcessed, work->result);
#endif
}

c2_status_t C2FFMPEGVideoDecodeComponent::drain(
    uint32_t drainMode,
    const std::shared_ptr<C2BlockPool>& pool
) {
    ALOGD("drain: mode = %u", drainMode);

    if (drainMode == NO_DRAIN) {
        ALOGW("drain: NO_DRAIN is no-op");
        return C2_OK;
    }
    if (drainMode == DRAIN_CHAIN) {
        ALOGW("drain: DRAIN_CHAIN not supported");
        return C2_OMITTED;
    }
    if (! mCodecAlreadyOpened) {
        ALOGW("drain: codec not opened yet");
        return C2_OK;
    }

    bool hasPicture = false;
    c2_status_t err = C2_OK;

    err = sendInputBuffer(NULL, 0);
    while (err == C2_OK) {
        hasPicture = false;
        err = receiveFrame(&hasPicture);
        if (hasPicture) {
            // Ignore errors at this point, just drain the decoder.
            outputFrame(nullptr, pool);
        } else {
            err = C2_NOT_FOUND;
        }
    }

    return C2_OK;
}

#if CONFIG_VAAPI

// Implement a buffer pool for FFMPEG backed by an Android IGraphicBufferProducer (IGBP).
// Buffers are requested on-demand from C2BlockPool and mapped to VA surfaces using their
// DRM prime handle. Decoded frame data can then be returned directly to framework.
//
// Because FFMPEG buffer/surface management is different than IGBP, some bookkeeping is
// required in order to maintain consistency between FFMPEG and Android. When a buffer is
// needed, C2BlockPool::fetchGraphicBlock is used to generated a buffer from gralloc. The
// buffer is identified by its IGBP slot number. If the buffer is unknown, a VA surface is
// created from its DRM prime handle, otherwise the existing VA surface is reused. If the
// buffer and VA surface size do not match, the VA surface is destroyed and recreated.
// This can happen for instance during adaptive playback.
//
// When FFMPEG returns a decoded VA surface, the corresponding C2GraphicBlock is returned
// to framework. However the surface is held in memory until FFMPEG actually releases it.
// If the same IGBP slot is returned by fetchGraphicBlock before FFMPEG has released the
// surface, the new block cannot be used right away and is stored into a pool of pending
// blocks, until FFMPEG releases the corresponding VA surface. The pending block is then
// marked as available and used on the next buffer request.
//
// In order to use VA-API also for filtering (deinterlacing), the FFMPEG HW device is
// hot-patched to inject custom frame management methods (there is not equivalent to
// AVCodecContext.get_buffer2 in libavfilter). As we don't have any control on which IGBP
// slot is returned in specific contexts (decoding or filtering), we must make sure all
// VA surfaces are interchangeable and usabled in both contexts. Hence all surfaces must
// have the same dimension and use coded_width/coded_height fields from AVCodecContext.
//
// When the number of held VA surfaces reaches the codec current output delay, the tuning
// parameter is increased to increase the size of the underlying IGBP. The codec2 framework
// uses a margin of 7~8 buffers on top of configured output delay, so it's unlikely the
// codec will stall.

void C2FFMPEGVideoDecodeComponent::SurfaceDescriptor::set(const std::shared_ptr<C2GraphicBlock>& block) {
    generation = 0;
    igbpId = 0;
    igbpSlot = 0;
    uniqueId = 0;
    android::_UnwrapNativeCodec2GrallocMetadata(block->handle(),
            &width, &height, &format, &usage, &stride, &generation, &igbpId, &igbpSlot);

    // BufferQueue-backed blocks carry a real IGBP identity after migration.
    // Local / AHardwareBuffer pools often leave (id, gen, slot) all zero, which
    // previously made every buffer collide on getId()==0 and busy-spin.
    if (igbpId != 0 || (igbpSlot != 0 && igbpSlot != ~0u)) {
        uniqueId = igbpId ^ (static_cast<uint64_t>(generation) << 32)
                ^ static_cast<uint64_t>(igbpSlot);
        return;
    }

    // Fall back to a stable per-allocation id from the wrapped native handle.
    // C2Handle keeps native fds/ints at the front (ExtraData is appended), so the
    // existing minigbm cast used for DRM-prime metadata is safe for cros->id.
    const C2Handle* handle = block->handle();
    if (handle != nullptr && handle->numFds > 0) {
        auto* cros = reinterpret_cast<cros_gralloc_handle_t>(handle);
        uniqueId = (static_cast<uint64_t>(cros->id) << 32)
                ^ static_cast<uint32_t>(handle->data[0]);
    } else {
        uniqueId = reinterpret_cast<uintptr_t>(handle);
    }
}

int C2FFMPEGVideoDecodeComponent::getBufferVAAPI(AVHWFramesContext* hwfc, AVFrame* frame, bool forceAllocator) {
    if (!mBlockPool) {
        ALOGE("getBufferVAAPIi[%p]: block pool does not exist.", hwfc);
        return AVERROR(ENOSYS);
    }

    // If we are in VPP mode, and the decoder asks for other formats,
    // we MUST return ENOSYS to let FFmpeg use its internal YUV pool for decoding.
    // getActiveAVFormat() covers dynamic P010 (YUV_420_P010 / VAAPI sw_format)
    // and minigbm RGB_565 remapped to P010 via C2FFMPEGVideoUtils.
    if (!(forceAllocator || getActiveAVFormat(hwfc) == hwfc->sw_format)) {
        ALOGV("getBufferVAAPI: Rejecting request with non-matching pixel format in VPP mode.");
        return AVERROR(ENOSYS);
    }

    AVVAAPIDeviceContext* hwctx = (AVVAAPIDeviceContext*)hwfc->device_ctx->hwctx;

    int newWidth, newHeight;

    if (forceAllocator && mUtils->getPixelFormatType() == PixelFormatType::YUV_420_PLANER) {
        newWidth = ALIGN(mCtx->coded_width, 64);
        newHeight = ALIGN(mCtx->coded_height, 64);
    } else {
        newWidth = mCtx->coded_width;
        newHeight = mCtx->coded_height;
    }

    if (newWidth != mSurfaceWidth || newHeight != mSurfaceHeight) {
        ALOGD("getBufferVAAPI[%p]: set surface dimension to %d x %d, surfaces = %zd, held = %zd, pending = %zd, available = %zd",
              hwfc, newWidth, newHeight, mSurfaces.size(), mHeldSurfaces.size(), mPendingSurfaces.size(), mAvailableSurfaces.size());
        mPendingSurfaces.clear();
        mAvailableSurfaces.clear();
        mSurfaceWidth = newWidth;
        mSurfaceHeight = newHeight;
    }

    c2_status_t err;
    std::shared_ptr<C2GraphicBlock> block;
    SurfaceDescriptor desc;
    int busyRetries = 0;

    while (!block) {
        if (mAvailableSurfaces.empty()) {
            err = mBlockPool->fetchGraphicBlock(mSurfaceWidth, mSurfaceHeight, getActivePixelFormat(true, hwfc),
                                                { mIntf->getConsumerUsage(), (uint64_t)BufferUsage::VIDEO_DECODER }, &block);
            if (err != C2_OK) {
                ALOGE("getBufferVAAPI[%p]: failed to fetch graphic block %d x %d (%#x) err = %d",
                      hwfc, mSurfaceWidth, mSurfaceHeight, getActivePixelFormat(true, hwfc), err);
                return AVERROR(ENOMEM);
            }
            desc.set(block);

            auto s_it = mSurfaces.find(desc.getId());
            if (s_it != mSurfaces.end()) {
                auto h_it = mHeldSurfaces.find(s_it->second.surfaceId);
                if (h_it != mHeldSurfaces.end()) {
                    // Held entry with a live block means this VA surface is still
                    // owned by an in-flight ffmpeg frame. Never destroy that block
                    // (older "clearing stale block" path caused AHwb dealloc storms).
                    // Held entry with an empty block means getOutputBufferVAAPI already
                    // handed the gralloc buffer to the framework; queue the new fetch
                    // until ffmpeg releases the surface.
                    if (h_it->second
                            || mPendingSurfaces.find(h_it->first) != mPendingSurfaces.end()) {
                        if (++busyRetries > 64) {
                            ALOGE("getBufferVAAPI[%p]: surface %#x busy too long "
                                  "(id=%#" PRIx64 "); giving up this fetch.",
                                  hwfc, h_it->first, desc.getId());
                            return AVERROR(EAGAIN);
                        }
                        if ((busyRetries & 0xf) == 1) {
                            ALOGW("getBufferVAAPI[%p]: surface %#x still busy "
                                  "(live_block=%d pending=%d id=%#" PRIx64 "); retry fetch.",
                                  hwfc, h_it->first,
                                  h_it->second != nullptr,
                                  mPendingSurfaces.count(h_it->first) != 0,
                                  desc.getId());
                        }
                        block.reset();
                        usleep(500);
                        continue;
                    }
#if DEBUG_FRAMES
                    ALOGD("getBufferVAAPI[%p]: saving pending block for surface %#x.",
                          hwfc, h_it->first);
#endif
                    mPendingSurfaces.emplace(h_it->first, std::move(block));
                }
            }
        } else {
            auto a_it = mAvailableSurfaces.begin();
#if DEBUG_FRAMES
            ALOGD("getBufferVAAPI[%p]: using available block for surface %#x.", hwfc, a_it->first);
#endif
            block = std::move(a_it->second);
            mAvailableSurfaces.erase(a_it);
            desc.set(block);
        }
    }

    VASurfaceID surfaceId;
    VAStatus vas;

    auto s_it = mSurfaces.find(desc.getId());
    if (s_it != mSurfaces.end()) {
        if (s_it->second.width != mSurfaceWidth || s_it->second.height != mSurfaceHeight) {
#if DEBUG_FRAMES
            ALOGD("getBufferVAAPI[%p]: destroying incompatible surface %#x (%d x %d) for buffer %#" PRIx64 " (%d x %d).",
                  hwfc, s_it->second.surfaceId, s_it->second.width, s_it->second.height,
                  desc.getId(), desc.width, desc.height);
#endif
            vas = vaDestroySurfaces(hwctx->display, &s_it->second.surfaceId, 1);
            if (vas != VA_STATUS_SUCCESS) {
                ALOGE("getBufferVAAPI[%p]: failed to destroy surface %#x: %s (%d).",
                      hwfc, s_it->second.surfaceId, vaErrorStr(vas), vas);
            }
            mSurfaces.erase(s_it);
            s_it = mSurfaces.end();
        }
    }

    if (s_it == mSurfaces.end()) {
        int bufferPrimeFd = static_cast<int>(block->handle()->data[0]);

        VADRMPRIMESurfaceDescriptor descriptor;
        VASurfaceAttrib attributes[2] = {
            {
                .type = VASurfaceAttribMemoryType,
                .flags = VA_SURFACE_ATTRIB_SETTABLE,
                .value.type = VAGenericValueTypeInteger,
                .value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
            },
            {
                .type = VASurfaceAttribExternalBufferDescriptor,
                .flags = VA_SURFACE_ATTRIB_SETTABLE,
                .value.type = VAGenericValueTypePointer,
                .value.value.p = &descriptor
            }
        };

        descriptor.fourcc = getActiveVAFOURCCFormat(hwfc);
        descriptor.width = mSurfaceWidth;
        descriptor.height = mSurfaceHeight;
        descriptor.num_objects = 1;
        descriptor.num_layers = 1;

        descriptor.objects[0].fd = bufferPrimeFd;

        if (mUtils->isGrallocMinigbm()) {
            cros_gralloc_handle_t crosHandle = reinterpret_cast<cros_gralloc_handle_t>(block->handle());

            descriptor.objects[0].fd = bufferPrimeFd;
            descriptor.objects[0].size = crosHandle->total_size;
            descriptor.objects[0].drm_format_modifier = crosHandle->format_modifier;

            descriptor.layers[0].drm_format = crosHandle->format;
            descriptor.layers[0].num_planes = crosHandle->num_planes;

            memcpy(descriptor.layers[0].offset, crosHandle->offsets, sizeof(descriptor.layers[0].offset));
            memcpy(descriptor.layers[0].pitch, crosHandle->strides, sizeof(descriptor.layers[0].pitch));
        } else {
            // Determine Bytes Per Pixel (BPP)
            int bpp = 1;
            uint32_t currentPixelFormat = getActivePixelFormat(false, hwfc);

            if (currentPixelFormat == HAL_PIXEL_FORMAT_RGBX_8888 ||
                currentPixelFormat == HAL_PIXEL_FORMAT_BGRA_8888) {
                bpp = 4;
            } else if (currentPixelFormat == HAL_PIXEL_FORMAT_RGB_565) {
                bpp = 2;
            }

            bool isYUV = mUtils->isPixelFormatYUV420();

            // gbm does not support YUV, so always assume linear buffer
            descriptor.objects[0].drm_format_modifier = 0;
            descriptor.objects[0].fd = bufferPrimeFd;
            descriptor.objects[0].size = isYUV ?
                descriptor.layers[0].offset[1] + desc.stride * ALIGN(desc.height / 2, 32) :
                desc.stride * desc.height * bpp; // Multiply by bpp

            descriptor.layers[0].drm_format = getActiveDRMFOURCCFormat(hwfc);
            descriptor.layers[0].num_planes = isYUV ? 2 : 1;

            descriptor.layers[0].pitch[0] = desc.stride * bpp;
            descriptor.layers[0].pitch[1] = isYUV ? desc.stride : 0;
            descriptor.layers[0].pitch[2] = 0;
            descriptor.layers[0].pitch[3] = 0;
            descriptor.layers[0].offset[0] = 0;
            descriptor.layers[0].offset[1] = isYUV ? desc.stride * ALIGN(desc.height, 32) : 0;
            descriptor.layers[0].offset[2] = 0;
            descriptor.layers[0].offset[3] = 0;
        }

        vas = vaCreateSurfaces(hwctx->display, getActiveVAFormat(hwfc),
                               mSurfaceWidth, mSurfaceHeight, &surfaceId, 1, attributes, 2);

        if (vas != VA_STATUS_SUCCESS) {
            ALOGE("getBufferVAAPI[%p]: failed to allocate VA surface (%d x %d): %s (%d).",
                  hwfc, mSurfaceWidth, mSurfaceHeight, vaErrorStr(vas), vas);
            return AVERROR(ENOMEM);
        }

#if DEBUG_FRAMES
        ALOGD("getBufferVAAPI[%p]: created surface %#x (%d x %d) for buffer %#" PRIx64,
              hwfc, surfaceId, mSurfaceWidth, mSurfaceHeight, desc.getId());
#endif

        desc.surfaceId = surfaceId;
        mSurfaces.emplace(desc.getId(), desc);
    } else {
        surfaceId = s_it->second.surfaceId;
    }

    frame->buf[0] = av_buffer_create((uint8_t*)(uintptr_t)surfaceId, 0,
                                     framesReleaseBufferVAAPI, this, 0);
    if (!frame->buf[0]) {
        ALOGE("getBufferVAAPI[%p]: failed to allocate FFMPEG buffer.", hwfc);
        return AVERROR(ENOMEM);
    }

    frame->data[3] = frame->buf[0]->data;
    frame->format = AV_PIX_FMT_VAAPI;
    frame->width = mSurfaceWidth;
    frame->height = mSurfaceHeight;

    mHeldSurfaces.insert_or_assign(surfaceId, std::move(block));

#if DEBUG_FRAMES
    ALOGD("getBufferVAAPI[%p]: using surface %#x (%d x %d) for buffer %#" PRIx64 ", held = %zd",
          hwfc, surfaceId, mSurfaceWidth, mSurfaceHeight, desc.getId(), mHeldSurfaces.size());
#endif

    return 0;
}

void C2FFMPEGVideoDecodeComponent::releaseBufferVAAPI(VASurfaceID surfaceId) {
    if (mHeldSurfaces.size() == 0) return;

    auto it = mHeldSurfaces.find(surfaceId);

    if (it == mHeldSurfaces.end()) {
        ALOGE("releaseBufferVAAPI: surface %#x not found (already released?)", surfaceId);
        return;
    }
    mHeldSurfaces.erase(it);

#if DEBUG_FRAMES
    ALOGD("releaseBufferVAAPI: released surface %#x.", surfaceId);
#endif

    auto p_it = mPendingSurfaces.find(surfaceId);

    if (p_it != mPendingSurfaces.end()) {
#if DEBUG_FRAMES
    ALOGD("releaseBufferVAAPI: pending block for surface %#x is now available.", surfaceId);
#endif
        mAvailableSurfaces.emplace(surfaceId, std::move(p_it->second));
        mPendingSurfaces.erase(p_it);
    }
}

std::shared_ptr<C2Buffer> C2FFMPEGVideoDecodeComponent::getOutputBufferVAAPI() {
    AVHWFramesContext* hwfc = (AVHWFramesContext*)mFrame->hw_frames_ctx->data;
    AVVAAPIDeviceContext* hwctx = (AVVAAPIDeviceContext*)hwfc->device_ctx->hwctx;
    VASurfaceID surfaceId = (uintptr_t)mFrame->data[3];
    std::shared_ptr<C2GraphicBlock> block;

    auto it = mHeldSurfaces.find(surfaceId);
    if (it == mHeldSurfaces.end()) {
        LOG_ALWAYS_FATAL("getOutputBufferVAAPI: invalid surface %#x.", surfaceId);
    } else if (!it->second) {
        LOG_ALWAYS_FATAL("getOutputBufferVAAPI: surface %#x does not have a graphic block.", surfaceId);
    }

    vaSyncSurface(hwctx->display, surfaceId);
    block = std::move(it->second);

    return createGraphicBuffer(std::move(block), C2Rect(mFrame->width, mFrame->height));
}

void C2FFMPEGVideoDecodeComponent::deInitDecoderVAAPI() {
    AVHWFramesContext* hwfc = (AVHWFramesContext*)mCtx->hw_frames_ctx->data;
    AVVAAPIDeviceContext* hwctx = (AVVAAPIDeviceContext*)hwfc->device_ctx->hwctx;
    VAStatus vas;

    mHeldSurfaces.clear();
    mPendingSurfaces.clear();
    mAvailableSurfaces.clear();
    for (auto& entry : mSurfaces) {
        vas = vaDestroySurfaces(hwctx->display, &entry.second.surfaceId, 1);
        if (vas != VA_STATUS_SUCCESS) {
            ALOGE("deInitDecoderVAAPI: failed to destroy surface %#x: %s (%d).",
                  entry.second.surfaceId, vaErrorStr(vas), vas);
        }
#if DEBUG_FRAMES
        else {
            ALOGD("deInitDecoderVAAPI: destroyed surface %#x.", entry.second.surfaceId);
        }
#endif
    }
    mSurfaces.clear();
}

extern "C" struct VAAPIHWContextType {
    HWContextType hw_type;
    const HWContextType* parent_hw_type;
    void(*parent_free)(AVHWDeviceContext* ctx);
    C2FFMPEGVideoDecodeComponent* component;
};

static void freeVAAPIHWContextType(AVHWDeviceContext* ctx) {
    FFHWDeviceContext* ctx_internal = (FFHWDeviceContext*)ctx;
    const VAAPIHWContextType* type = (VAAPIHWContextType*)ctx_internal->hw_type;

    ctx_internal->hw_type = type->parent_hw_type;
    ctx->free = type->parent_free;
    ctx->free(ctx);
    av_freep(&type);
}

static int framesInitYUV(AVHWFramesContext* ctx) {
    ctx->initial_pool_size = 0;
    ctx->pool = (AVBufferPool*)1;
    return 0;
}

static int framesInit(AVHWFramesContext* ctx) {
    const FFHWDeviceContext* device_ctx_internal = (FFHWDeviceContext*)ctx->device_ctx;
    const VAAPIHWContextType* type = (VAAPIHWContextType*)device_ctx_internal->hw_type;

    // Call the original FFmpeg VAAPI frames_init.
    // This creates the real AVBufferPool required for the decoder
    // to allocate its own YUV surfaces when our get_buffer returns ENOSYS.
    if (type->parent_hw_type && type->parent_hw_type->frames_init) {
        return type->parent_hw_type->frames_init(ctx);
    }

    ctx->initial_pool_size = 0;
    ctx->pool = (AVBufferPool*)1;
    return 0;
}

static void framesUninit(AVHWFramesContext* ctx) {
    const FFHWDeviceContext* device_ctx_internal = (FFHWDeviceContext*)ctx->device_ctx;
    const VAAPIHWContextType* type = (VAAPIHWContextType*)device_ctx_internal->hw_type;

    // Clean up the internal pool we allowed to be created
    if (type->parent_hw_type && type->parent_hw_type->frames_uninit) {
        type->parent_hw_type->frames_uninit(ctx);
    }
}

void C2FFMPEGVideoDecodeComponent::openDecoderVAAPI() {
    AVHWDeviceContext* device_ctx = (AVHWDeviceContext*)mCtx->hw_device_ctx->data;
    FFHWDeviceContext* device_ctx_internal = (FFHWDeviceContext*)device_ctx;
    VAAPIHWContextType* type = (VAAPIHWContextType*)av_mallocz(sizeof(VAAPIHWContextType));

    type->hw_type = *device_ctx_internal->hw_type;
    type->hw_type.frames_get_buffer = framesGetBufferVAAPI;
    if (mUtils->isVPPMode()) {
        type->hw_type.frames_init = framesInit;
        type->hw_type.frames_uninit = framesUninit;
    } else {
        type->hw_type.frames_init = framesInitYUV;
        type->hw_type.frames_uninit = NULL;
    }
    type->parent_hw_type = device_ctx_internal->hw_type;
    type->parent_free = device_ctx->free;
    type->component = this;

    device_ctx_internal->hw_type = &type->hw_type;
    device_ctx->free = freeVAAPIHWContextType;
}

int C2FFMPEGVideoDecodeComponent::framesGetBufferVAAPI(AVHWFramesContext* ctx, AVFrame* frame) {
    const FFHWDeviceContext* device_ctx_internal = (FFHWDeviceContext*)ctx->device_ctx;
    const VAAPIHWContextType* type = (VAAPIHWContextType*)device_ctx_internal->hw_type;

    // Try to allocate using our custom logic (Gralloc)
    int err = type->component->getBufferVAAPI(ctx, frame, false);

    // If our component says "I don't handle this format" (ENOSYS),
    // fall back to the default FFmpeg VAAPI allocator.
    if (err == AVERROR(ENOSYS) && type->component->mUtils->isVPPMode()) {
        return type->parent_hw_type->frames_get_buffer(ctx, frame);
    }

    return err;
}

void C2FFMPEGVideoDecodeComponent::framesReleaseBufferVAAPI(void* opaque, uint8_t* data) {
    C2FFMPEGVideoDecodeComponent* component = (C2FFMPEGVideoDecodeComponent*)opaque;
    component->releaseBufferVAAPI((uintptr_t)data);
}

#endif

} // namespace android
