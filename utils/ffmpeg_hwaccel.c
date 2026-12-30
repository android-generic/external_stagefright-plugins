#define DEBUG_HWACCEL 0
#define LOG_TAG "HWACCEL"
#include <cutils/log.h>
#include <cutils/properties.h>

#include "config.h"
#include "ffmpeg_hwaccel.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#if CONFIG_VAAPI
#include "libavutil/hwcontext_vaapi.h"
#include <va/va.h>
#endif

#if CONFIG_VAAPI
static int vaapi_profile_matches_codec(VAProfile profile, enum AVCodecID codec_id) {
    switch (codec_id) {
        case AV_CODEC_ID_MPEG2VIDEO:
            return profile == VAProfileMPEG2Simple || profile == VAProfileMPEG2Main;
        case AV_CODEC_ID_H263:
            return profile == VAProfileH263Baseline;
        case AV_CODEC_ID_MPEG4:
            return profile == VAProfileMPEG4Simple ||
                   profile == VAProfileMPEG4AdvancedSimple ||
                   profile == VAProfileMPEG4Main;
        case AV_CODEC_ID_H264:
            return profile == VAProfileH264ConstrainedBaseline ||
                   profile == VAProfileH264Main ||
                   profile == VAProfileH264High
#if VA_CHECK_VERSION(1, 18, 0)
                   || profile == VAProfileH264High10
#endif
                   ;
        case AV_CODEC_ID_HEVC:
#if VA_CHECK_VERSION(0, 37, 0)
            if (profile == VAProfileHEVCMain || profile == VAProfileHEVCMain10)
                return 1;
#endif
#if VA_CHECK_VERSION(1, 2, 0)
            if (profile == VAProfileHEVCMain12 ||
                profile == VAProfileHEVCMain422_10 ||
                profile == VAProfileHEVCMain422_12 ||
                profile == VAProfileHEVCMain444 ||
                profile == VAProfileHEVCMain444_10 ||
                profile == VAProfileHEVCMain444_12 ||
                profile == VAProfileHEVCSccMain ||
                profile == VAProfileHEVCSccMain10 ||
                profile == VAProfileHEVCSccMain444)
                return 1;
#endif
            return 0;
        case AV_CODEC_ID_MJPEG:
            return profile == VAProfileJPEGBaseline;
        case AV_CODEC_ID_WMV3:
        case AV_CODEC_ID_VC1:
            return profile == VAProfileVC1Simple ||
                   profile == VAProfileVC1Main ||
                   profile == VAProfileVC1Advanced;
        case AV_CODEC_ID_VP8:
            return profile == VAProfileVP8Version0_3;
        case AV_CODEC_ID_VP9:
#if VA_CHECK_VERSION(0, 38, 0)
            if (profile == VAProfileVP9Profile0)
                return 1;
#endif
#if VA_CHECK_VERSION(0, 39, 0)
            if (profile == VAProfileVP9Profile1 ||
                profile == VAProfileVP9Profile2 ||
                profile == VAProfileVP9Profile3)
                return 1;
#endif
            return 0;
        case AV_CODEC_ID_AV1:
#if VA_CHECK_VERSION(1, 8, 0)
            return profile == VAProfileAV1Profile0 || profile == VAProfileAV1Profile1;
#else
            return 0;
#endif
        default:
            return 1;
    }
}

static int vaapi_codec_supported(AVBufferRef *hw_device_ctx, enum AVCodecID codec_id) {
    AVHWDeviceContext *device_ctx = (AVHWDeviceContext *)hw_device_ctx->data;
    AVVAAPIDeviceContext *hwctx = (AVVAAPIDeviceContext *)device_ctx->hwctx;
    VADisplay display = hwctx->display;
    int max_profiles = vaMaxNumProfiles(display);
    int max_entrypoints = vaMaxNumEntrypoints(display);
    if (max_profiles <= 0 || max_entrypoints <= 0) {
        return 0;
    }

    VAProfile *profiles = av_malloc_array(max_profiles, sizeof(*profiles));
    VAEntrypoint *entrypoints = av_malloc_array(max_entrypoints, sizeof(*entrypoints));
    if (!profiles || !entrypoints) {
        av_free(profiles);
        av_free(entrypoints);
        return 0;
    }

    int num_profiles = 0;
    int supported = 0;
    if (vaQueryConfigProfiles(display, profiles, &num_profiles) == VA_STATUS_SUCCESS) {
        for (int i = 0; i < num_profiles && !supported; i++) {
            if (!vaapi_profile_matches_codec(profiles[i], codec_id)) {
                continue;
            }
            int num_entrypoints = 0;
            if (vaQueryConfigEntrypoints(display, profiles[i], entrypoints, &num_entrypoints) == VA_STATUS_SUCCESS) {
                for (int j = 0; j < num_entrypoints; j++) {
                    if (entrypoints[j] == VAEntrypointVLD) {
                        supported = 1;
                        break;
                    }
                }
            }
        }
    }

    av_free(profiles);
    av_free(entrypoints);
    return supported;
}
#endif

int ffmpeg_hwaccel_init(AVCodecContext *avctx) {
    if (!property_get_bool("media.sf.hwaccel", 0))
        return 0;

    // Find codec information. At this point, AVCodecContext.codec may not be
    // set yet, so retrieve our own version using AVCodecContext.codec_id.
    // FFmpeg prefers libdav1d for the AV1 encoder/decoder, force "av1" instead
    const AVCodec* codec = avctx->codec_id == AV_CODEC_ID_AV1 ? avcodec_find_decoder_by_name("av1") : avcodec_find_decoder(avctx->codec_id);
    if (!codec) {
        ALOGE("ffmpeg_hwaccel_init: codec not found = %d", avctx->codec_id);
        return 0;
    }

    // Find a working HW configuration for this codec.
    for (int i = 0;; i++) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i);
        if (!config) {
            // No more HW configs available.
            break;
        }

        // Try to initialize HW device.
        if (av_hwdevice_ctx_create(&avctx->hw_device_ctx, config->device_type, "android", NULL, 0) < 0) {
            // Initialization failed, skip this HW config.
            ALOGD_IF(DEBUG_HWACCEL, "ffmpeg_hwaccel_init: failed to initialize HW device %s",
                     av_hwdevice_get_type_name(config->device_type));
            continue;
        }

#if CONFIG_VAAPI
        if (config->device_type == AV_HWDEVICE_TYPE_VAAPI &&
            !vaapi_codec_supported(avctx->hw_device_ctx, avctx->codec_id)) {
            ALOGD("ffmpeg_hwaccel_init: VA-API has no VLD decode support for %s, using software",
                  codec->name);
            av_buffer_unref(&avctx->hw_device_ctx);
            continue;
        }
#endif

        // Don't use multithreading.
        avctx->thread_count = 1;

        // HW device created, stop here.
        ALOGD("ffmpeg_hwaccel_init: %p [%s], hw device = %s", avctx, codec->name,
              av_hwdevice_get_type_name(config->device_type));
        break;
    }

    if (!avctx->hw_device_ctx) {
        ALOGD("ffmpeg_hwaccel_init: no HW accel found for codec = %s", codec->name);
        return 1;
    }

    // Update decoder again in case avctx->codec_id == AV_CODEC_ID_AV1 and VA-API is working
    avctx->codec = codec;
    return 0;
}

void ffmpeg_hwaccel_deinit(AVCodecContext *avctx __unused) {
}

int ffmpeg_hwaccel_get_frame(AVCodecContext *avctx __unused, AVFrame *frame) {
    if (!frame->hw_frames_ctx) {
        // Frame is not hw-accel
        return 0;
    }

    AVFrame* output;
    int err;

    output = av_frame_alloc();
    if (!output) {
        return AVERROR(ENOMEM);
    }

    // The frame transfer from GPU uses 2 different methods:
    // 1. Map hw-frame to YV12
    //    This method maps the GPU buffer into a linear buffer in system
    //    memory. Because the Intel GPU uses Y-tiled for decoding, this
    //    requires internal conversion (detiling), which slows down the
    //    process. However the mapped system memory is not copied, which
    //    makes it faster than next method.
    // 2. Transfer hw-frame to YV12
    //    This method does the same as the previous one, but also copy the
    //    mapped memory into FFMPEG-owned buffers. This additional copy makes
    //    it the slowest. This would typically not be used, as method 2
    //    would be successful (and if it fails, then method 3 will also
    //    likely fail).

    // Try YUV420P first, then fall back to native hardware sw_format (e.g. NV12/P010)
    // so 10-bit surfaces and drivers without YUV420P vaGetImage conversion still work.
    const enum AVPixelFormat fmts[] = { AV_PIX_FMT_YUV420P, AV_PIX_FMT_NONE };

    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
        output->format = fmts[i];
        err = av_hwframe_map(output, frame, AV_HWFRAME_MAP_READ);
        if (err == 0) {
            goto finish;
        }
        av_frame_unref(output);
    }

    // HW frame download (slowest)
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
        output->format = fmts[i];
        err = av_hwframe_transfer_data(output, frame, 0);
        if (err == 0) {
            goto finish;
        }
        av_frame_unref(output);
    }

    ALOGE("ffmpeg_hwaccel_get_frame failed to transfer data: %s (%08x)",
          av_err2str(err), err);
    goto fail;

finish:
    err = av_frame_copy_props(output, frame);
    if (err < 0) {
        ALOGE("ffmpeg_hwaccel_get_frame failed to copy frame properties: %s (%08x)",
              av_err2str(err), err);
        goto fail;
    }

    av_frame_unref(frame);
    av_frame_move_ref(frame, output);
    av_frame_free(&output);

    return 0;

fail:
    av_frame_free(&output);
    return err;
}
