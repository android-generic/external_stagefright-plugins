/*
 * Copyright 2012 Michael Chen <omxcodec@gmail.com>
 * Copyright 2015 The CyanogenMod Project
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
#define LOG_TAG "SoftFFmpegAudio"
#include <utils/Log.h>

#include "SoftFFmpegAudio.h"
#include "FFmpegComponents.h"

#include "ffmpeg_utils.h"

extern "C" {
#include <libavutil/mem.h>
}

#include <media/stagefright/foundation/ADebug.h>
#include <media/stagefright/foundation/hexdump.h>
#include <media/stagefright/MediaDefs.h>

#include <OMX_Audio.h>
#include <OMX_AudioExt.h>
#include <OMX_IndexExt.h>

#define DEBUG_PKT 0
#define DEBUG_FRM 0
#define DEBUG_EXTRADATA 0

namespace android {

template<class T>
static void InitOMXParams(T *params) {
    memset(params, 0, sizeof(T));
    params->nSize = sizeof(T);
    params->nVersion.s.nVersionMajor = 1;
    params->nVersion.s.nVersionMinor = 0;
    params->nVersion.s.nRevision = 0;
    params->nVersion.s.nStep = 0;
}

SoftFFmpegAudio::SoftFFmpegAudio(
        const char *name,
        const char *componentRole,
        OMX_AUDIO_CODINGTYPE codingType,
        enum AVCodecID codecID,
        const OMX_CALLBACKTYPE *callbacks,
        OMX_PTR appData,
        OMX_COMPONENTTYPE **component)
    : SimpleSoftOMXComponent(name, callbacks, appData, component),
      mRole(componentRole),
      mCodingType(codingType),
      mCodecAlreadyOpened(false),
      mExtradataReady(false),
      mIgnoreExtradata(false),
      mCtx(NULL),
      mSwrCtx(NULL),
      mFrame(NULL),
      mPacket(NULL),
      mEOSStatus(INPUT_DATA_AVAILABLE),
      mSignalledError(false),
      mInputBufferSize(0),
      mResampledData(NULL),
      mResampledDataSize(0),
      mOutputPortSettingsChange(NONE),
      mReconfiguring(false),
      mAudioClock(0) {

    setAudioClock(0);

    ALOGD("SoftFFmpegAudio component: %s mCodingType: %d",
            name, mCodingType);

    initPorts();
    CHECK_EQ(initDecoder(codecID), (status_t)OK);
}

SoftFFmpegAudio::~SoftFFmpegAudio() {
    ALOGV("~SoftFFmpegAudio");
    deInitDecoder();
}

void SoftFFmpegAudio::initPorts() {
    OMX_PARAM_PORTDEFINITIONTYPE def;
    InitOMXParams(&def);

    def.nPortIndex = 0;
    def.eDir = OMX_DirInput;
    def.nBufferCountMin = kNumInputBuffers;
    def.nBufferCountActual = def.nBufferCountMin;

    if (mCodingType == (OMX_AUDIO_CODINGTYPE)OMX_AUDIO_CodingAPE) {
        def.nBufferSize = 1000000; // ape!
    } else if (mCodingType == (OMX_AUDIO_CODINGTYPE)OMX_AUDIO_CodingDTS) {
        def.nBufferSize = 1000000; // dts!
    } else {
        // max aggregated buffer size from nuplayer
        def.nBufferSize = 32 * 1024;
    }

    def.bEnabled = OMX_TRUE;
    def.bPopulated = OMX_FALSE;
    def.eDomain = OMX_PortDomainAudio;
    def.bBuffersContiguous = OMX_FALSE;
    def.nBufferAlignment = 1;

    //def.format.audio.cMIMEType = const_cast<char *>("audio/raw");
    def.format.audio.pNativeRender = NULL;
    def.format.audio.bFlagErrorConcealment = OMX_FALSE;
    def.format.audio.eEncoding = mCodingType;

    addPort(def);

    def.nPortIndex = 1;
    def.eDir = OMX_DirOutput;
    def.nBufferCountMin = kNumOutputBuffers;
    def.nBufferCountActual = def.nBufferCountMin;
    def.nBufferSize = kOutputBufferSize;
    def.bEnabled = OMX_TRUE;
    def.bPopulated = OMX_FALSE;
    def.eDomain = OMX_PortDomainAudio;
    def.bBuffersContiguous = OMX_FALSE;
    def.nBufferAlignment = 2;

    def.format.audio.cMIMEType = const_cast<char *>("audio/raw");
    def.format.audio.pNativeRender = NULL;
    def.format.audio.bFlagErrorConcealment = OMX_FALSE;
    def.format.audio.eEncoding = OMX_AUDIO_CodingPCM;

    addPort(def);
}

void SoftFFmpegAudio::setDefaultCtx(AVCodecContext *avctx, const AVCodec *codec __unused) {
    int fast = 0;

    avctx->workaround_bugs   = 1;
    avctx->idct_algo         = 0;
    avctx->skip_frame        = AVDISCARD_DEFAULT;
    avctx->skip_idct         = AVDISCARD_DEFAULT;
    avctx->skip_loop_filter  = AVDISCARD_DEFAULT;
    avctx->error_concealment = 3;

    avctx->flags |= AV_CODEC_FLAG_BITEXACT;

    if (fast) avctx->flags2 |= AV_CODEC_FLAG2_FAST;
#ifdef CODEC_FLAG_EMU_EDGE
    if (codec->capabilities & AV_CODEC_CAP_DR1)
        avctx->flags |= CODEC_FLAG_EMU_EDGE;
#endif
}

bool SoftFFmpegAudio::isConfigured() {
    return mAudioTgtFmt != AV_SAMPLE_FMT_NONE;
}

void SoftFFmpegAudio::resetCtx() {
    av_channel_layout_uninit(&mCtx->ch_layout);
    mCtx->sample_rate = 0;
    mCtx->bit_rate = 0;
    mCtx->sample_fmt = AV_SAMPLE_FMT_NONE;

    mAudioSrcChannels = mAudioTgtChannels = 2;
    mAudioSrcFreq = mAudioTgtFreq = 44100;
    mAudioSrcFmt = mAudioTgtFmt = AV_SAMPLE_FMT_NONE;
}

void SoftFFmpegAudio::initVorbisHdr() {
    int32_t i = 0;
    for (i = 0; i < 3; i++) {
        mVorbisHeaderStart[i] = NULL;
        mVorbisHeaderLen[i] = 0;
    }
}

void SoftFFmpegAudio::deinitVorbisHdr() {
    int32_t i = 0;
    for (i = 0; i < 3; i++) {
        if (mVorbisHeaderLen[i] > 0) {
            av_free(mVorbisHeaderStart[i]);
            mVorbisHeaderStart[i] = NULL;
            mVorbisHeaderLen[i] = 0;
        }
    }
}

status_t SoftFFmpegAudio::initDecoder(enum AVCodecID codecID) {
    mCtx = avcodec_alloc_context3(NULL);
    if (!mCtx) {
        ALOGE("avcodec_alloc_context failed.");
        return NO_MEMORY;
    }

    mCtx->codec_type = AVMEDIA_TYPE_AUDIO;
    mCtx->codec_id = codecID;

    //invalid ctx
    resetCtx();

    mCtx->extradata = NULL;
    mCtx->extradata_size = 0;

    initVorbisHdr();

    memset(mSilenceBuffer, 0, kOutputBufferSize);

    return OK;
}

void SoftFFmpegAudio::deInitDecoder() {
    deinitVorbisHdr();
    if (mCtx) {
        if (avcodec_is_open(mCtx)) {
            avcodec_flush_buffers(mCtx);
        }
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
#ifdef LIBAV_CONFIG_H
#else
    if (mSwrCtx) {
        swr_free(&mSwrCtx);
        mSwrCtx = NULL;
    }
#endif
}

OMX_ERRORTYPE SoftFFmpegAudio::internalGetParameter(
        OMX_INDEXTYPE index, OMX_PTR params) {
    ALOGV("internalGetParameter index:0x%x", index);
    switch ((int)index) {
        case OMX_IndexParamAudioPcm:
        {
            OMX_AUDIO_PARAM_PCMMODETYPE *profile =
                (OMX_AUDIO_PARAM_PCMMODETYPE *)params;

            if (profile->nPortIndex > kOutputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->eNumData = OMX_NumericalDataSigned;
            profile->eEndian = OMX_EndianBig;
            profile->bInterleaved = OMX_TRUE;
            profile->ePCMMode = OMX_AUDIO_PCMModeLinear;
			profile->nBitPerSample = 32;
            profile->eNumData = OMX_NumericalDataFloat;

            if (isConfigured()) {
                switch (av_get_packed_sample_fmt(mAudioTgtFmt)) {
                    case AV_SAMPLE_FMT_U8:
                        profile->nBitPerSample = 8;
                        profile->eNumData = OMX_NumericalDataUnsigned;
                        break;
                    case AV_SAMPLE_FMT_S16:
                        profile->nBitPerSample = 16;
                        profile->eNumData = OMX_NumericalDataSigned;
                        break;
                    case AV_SAMPLE_FMT_S32:
                        profile->nBitPerSample = 32;
                        profile->eNumData = OMX_NumericalDataSigned;
                        break;
                    default:
                        profile->nBitPerSample = 32;
                        profile->eNumData = OMX_NumericalDataFloat;
                        break;
                }
            }

            profile->nChannels = mAudioTgtChannels;
            profile->nSamplingRate = mAudioTgtFreq;

            if (CustomGetOMXChannelMapping(mAudioTgtChannels, profile->eChannelMapping) != OK) {
                return OMX_ErrorNone;
            }

            //mCtx has been updated(adjustAudioParams)!
            ALOGV("get pcm params, nChannels:%u, nSamplingRate:%u, nBitPerSample:%u",
                   profile->nChannels, profile->nSamplingRate, profile->nBitPerSample);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioAac:
        {
            OMX_AUDIO_PARAM_AACPROFILETYPE *profile =
                (OMX_AUDIO_PARAM_AACPROFILETYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nBitRate = 0;
            profile->nAudioBandWidth = 0;
            profile->nAACtools = 0;
            profile->nAACERtools = 0;
            profile->eAACProfile = OMX_AUDIO_AACObjectMain;
            profile->eAACStreamFormat = OMX_AUDIO_AACStreamFormatMP4FF;
            profile->eChannelMode = OMX_AUDIO_ChannelModeStereo;

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSampleRate = mCtx->sample_rate;

            ALOGV("get OMX_IndexParamAudioAac params, nChannels:%u, nSampleRate:%u",
                   profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioAndroidAacDrcPresentation:
        {
            OMX_AUDIO_PARAM_ANDROID_AACDRCPRESENTATIONTYPE *aacPresParams =
                 (OMX_AUDIO_PARAM_ANDROID_AACDRCPRESENTATIONTYPE *)params;

            if (!isValidOMXParam(aacPresParams)) {
                return OMX_ErrorBadParameter;
            }

            // Return unspecified values (see frameworks/native/headers/media_plugin/media/openmax/OMX_AudioExt.h)
            // Android 11 requires AAC codec to support getting DRC information.

            aacPresParams->nDrcEffectType = -2;
            aacPresParams->nDrcAlbumMode = -1;
            aacPresParams->nDrcBoost = -1;
            aacPresParams->nDrcCut = -1;
            aacPresParams->nHeavyCompression = -1;
            aacPresParams->nTargetReferenceLevel = -1;
            aacPresParams->nEncodedTargetLevel = -1;
            aacPresParams ->nDrcOutputLoudness = -2;

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioMp3:
        {
            OMX_AUDIO_PARAM_MP3TYPE *profile =
                (OMX_AUDIO_PARAM_MP3TYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nBitRate = 0;
            profile->nAudioBandWidth = 0;
            profile->eChannelMode = OMX_AUDIO_ChannelModeStereo;
            profile->eFormat = OMX_AUDIO_MP3StreamFormatMP1Layer3;

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSampleRate = mCtx->sample_rate;

            ALOGV("get OMX_IndexParamAudioMp3 params, nChannels:%u, nSampleRate:%u",
                   profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }
        case OMX_IndexParamAudioVorbis:
        {
            OMX_AUDIO_PARAM_VORBISTYPE *profile =
                (OMX_AUDIO_PARAM_VORBISTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nBitRate = 0;
            profile->nMinBitRate = 0;
            profile->nMaxBitRate = 0;
            profile->nAudioBandWidth = 0;
            profile->nQuality = 3;
            profile->bManaged = OMX_FALSE;
            profile->bDownmix = OMX_FALSE;

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSampleRate = mCtx->sample_rate;

            ALOGV("get OMX_IndexParamAudioVorbis params, nChannels:%u, nSampleRate:%u",
                   profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioWma:
        {
            OMX_AUDIO_PARAM_WMATYPE *profile =
                (OMX_AUDIO_PARAM_WMATYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->eFormat = OMX_AUDIO_WMAFormatUnused;

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSamplingRate = mCtx->sample_rate;

            profile->nBlockAlign = mCtx->block_align;
            profile->nBitRate = mCtx->bit_rate;

            ALOGV("get OMX_IndexParamAudioWma params, nChannels:%u, nSamplingRate:%u",
                   profile->nChannels, profile->nSamplingRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioRa:
        {
            OMX_AUDIO_PARAM_RATYPE *profile =
                (OMX_AUDIO_PARAM_RATYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->eFormat = OMX_AUDIO_RAFormatUnused;

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSamplingRate = mCtx->sample_rate;

            profile->nNumRegions = mCtx->block_align;

            ALOGV("get OMX_IndexParamAudioRa params, nChannels:%u, nSamplingRate:%u",
                   profile->nChannels, profile->nSamplingRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioFlac:
        {
            OMX_AUDIO_PARAM_FLACTYPE *profile =
                (OMX_AUDIO_PARAM_FLACTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSampleRate = mCtx->sample_rate;
            profile->nCompressionLevel = mCtx->bits_per_raw_sample;

            ALOGV("get OMX_IndexParamAudioFlac params, nChannels:%u, nSampleRate:%u",
                   profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioMp2:
        {
            OMX_AUDIO_PARAM_MP2TYPE *profile =
                (OMX_AUDIO_PARAM_MP2TYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSampleRate = mCtx->sample_rate;

            ALOGV("get OMX_IndexParamAudioMp2 params, nChannels:%u, nSampleRate:%u",
                   profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioAndroidAc3:
        {
            OMX_AUDIO_PARAM_ANDROID_AC3TYPE *profile =
                (OMX_AUDIO_PARAM_ANDROID_AC3TYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSampleRate = mCtx->sample_rate;

            ALOGV("get OMX_IndexParamAudioAndroidAc3 params, nChannels:%u, nSampleRate:%u",
                   profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }


        case OMX_IndexParamAudioAc3:
        {
            OMX_AUDIO_PARAM_AC3TYPE *profile =
                (OMX_AUDIO_PARAM_AC3TYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSamplingRate = mCtx->sample_rate;

            ALOGV("get OMX_IndexParamAudioAc3 params, nChannels:%u, nSamplingRate:%u",
                   profile->nChannels, profile->nSamplingRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioAlac:
        {
            OMX_AUDIO_PARAM_ALACTYPE *profile =
                (OMX_AUDIO_PARAM_ALACTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSamplingRate = mCtx->sample_rate;

            profile->nBitsPerSample = mCtx->bits_per_coded_sample;

            ALOGV("get OMX_IndexParamAudioAlac params, nChannels:%u, nSamplingRate:%u",
                   profile->nChannels, profile->nSamplingRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioApe:
        {
            OMX_AUDIO_PARAM_APETYPE *profile =
                (OMX_AUDIO_PARAM_APETYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSamplingRate = mCtx->sample_rate;

            profile->nBitsPerSample = mCtx->bits_per_coded_sample;

            ALOGV("get OMX_IndexParamAudioApe params, nChannels:%u, nSamplingRate:%u",
                   profile->nChannels, profile->nSamplingRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioDts:
        {
            OMX_AUDIO_PARAM_DTSTYPE *profile =
                (OMX_AUDIO_PARAM_DTSTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSamplingRate = mCtx->sample_rate;

            ALOGV("get OMX_IndexParamAudioDts params, nChannels:%u, nSamplingRate:%u",
                   profile->nChannels, profile->nSamplingRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioFFmpeg:
        {
            OMX_AUDIO_PARAM_FFMPEGTYPE *profile =
                (OMX_AUDIO_PARAM_FFMPEGTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            profile->eCodecId = mCtx->codec_id;
            profile->nBitRate = mCtx->bit_rate;
            profile->nBlockAlign = mCtx->block_align;

            profile->nBitsPerSample = mCtx->bits_per_raw_sample;
            profile->eSampleFormat = mCtx->sample_fmt;

            profile->nChannels = mCtx->ch_layout.nb_channels;
            profile->nSampleRate = mCtx->sample_rate;

            ALOGV("get OMX_IndexParamAudioFFmpeg params, nChannels:%u, nSampleRate:%u",
                   profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        default:

            return SimpleSoftOMXComponent::internalGetParameter(index, params);
    }
}

OMX_ERRORTYPE SoftFFmpegAudio::isRoleSupported(
        const OMX_PARAM_COMPONENTROLETYPE *roleParams) {
    for (size_t i = 0; i < kNumAudioComponents; i++) {
        if (mCodingType == kAudioComponents[i].mAudioCodingType &&
            strncmp((const char *)roleParams->cRole,
                kAudioComponents[i].mRole, OMX_MAX_STRINGNAME_SIZE - 1) == 0) {
            return OMX_ErrorNone;
        }
    }
    ALOGE("unsupported role: %s", (const char *)roleParams->cRole);
    return OMX_ErrorUndefined;
}

void SoftFFmpegAudio::adjustAudioParams() {

    mReconfiguring = isConfigured();

    // let android audio mixer to downmix if there is no multichannel output
    // and use number of channels from the source file, useful for HDMI/offload output
    if (mCtx->ch_layout.nb_channels > 0) {
        mAudioTgtChannels = mCtx->ch_layout.nb_channels;
    }

    if (mCtx->sample_rate > 0) {
        mAudioTgtFreq = FFMIN(192000, FFMAX(8000, mCtx->sample_rate));
    }

    ALOGV("adjustAudioParams: [channels=%d freq=%d fmt=%s]",
            mCtx->ch_layout.nb_channels, mCtx->sample_rate, av_get_sample_fmt_name(mAudioTgtFmt));
}

OMX_ERRORTYPE SoftFFmpegAudio::internalSetParameter(
        OMX_INDEXTYPE index, const OMX_PTR params) {
    ALOGV("internalSetParameter index:0x%x", index);
    switch ((int)index) {
        case OMX_IndexParamStandardComponentRole:
        {
            const OMX_PARAM_COMPONENTROLETYPE *roleParams =
                (const OMX_PARAM_COMPONENTROLETYPE *)params;
            return isRoleSupported(roleParams);
        }

        case OMX_IndexParamAudioPcm:
        {
            const OMX_AUDIO_PARAM_PCMMODETYPE *profile =
                (const OMX_AUDIO_PARAM_PCMMODETYPE *)params;

            if (profile->nPortIndex != kOutputPortIndex) {
                return OMX_ErrorUndefined;
            }

            switch (profile->nBitPerSample) {
                case 8:
                    mAudioTgtFmt = AV_SAMPLE_FMT_U8;
                    break;
                case 16:
                    mAudioTgtFmt = AV_SAMPLE_FMT_S16;
                    break;
                case 24:
                    mAudioTgtFmt = AV_SAMPLE_FMT_S32;
                    break;
                case 32:
                    if (profile->eNumData == OMX_NumericalDataFloat) {
                        mAudioTgtFmt = AV_SAMPLE_FMT_FLT;
                        break;
                    }
                    mAudioTgtFmt = AV_SAMPLE_FMT_S32;
                    break;
                default:
                    ALOGE("Unknown PCM encoding, assuming floating point");
                    mAudioTgtFmt = AV_SAMPLE_FMT_FLT;
            }

            mAudioTgtFreq = profile->nSamplingRate;
            mAudioTgtChannels = profile->nChannels;

            ALOGV("set OMX_IndexParamAudioPcm, nChannels:%u, "
                    "nSampleRate:%u, nBitPerSample:%u",
                profile->nChannels, profile->nSamplingRate,
                profile->nBitPerSample);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioAac:
        {
            const OMX_AUDIO_PARAM_AACPROFILETYPE *profile =
                (const OMX_AUDIO_PARAM_AACPROFILETYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSampleRate;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioAac, nChannels:%u, nSampleRate:%u",
                profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioMp3:
        {
            const OMX_AUDIO_PARAM_MP3TYPE *profile =
                (const OMX_AUDIO_PARAM_MP3TYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSampleRate;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioMp3, nChannels:%u, nSampleRate:%u",
                profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioVorbis:
        {
            const OMX_AUDIO_PARAM_VORBISTYPE *profile =
                (const OMX_AUDIO_PARAM_VORBISTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSampleRate;

            adjustAudioParams();

            ALOGD("set OMX_IndexParamAudioVorbis, "
                    "nChannels=%u, nSampleRate=%u, nBitRate=%u, "
                    "nMinBitRate=%u, nMaxBitRate=%u",
                profile->nChannels, profile->nSampleRate,
                profile->nBitRate, profile->nMinBitRate,
                profile->nMaxBitRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioWma:
        {
            OMX_AUDIO_PARAM_WMATYPE *profile =
                (OMX_AUDIO_PARAM_WMATYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            if (profile->eFormat == OMX_AUDIO_WMAFormat7) {
               mCtx->codec_id = AV_CODEC_ID_WMAV2;
            } else if (profile->eFormat == OMX_AUDIO_WMAFormat8) {
               mCtx->codec_id = AV_CODEC_ID_WMAPRO;
            } else if (profile->eFormat == OMX_AUDIO_WMAFormat9) {
               mCtx->codec_id = AV_CODEC_ID_WMALOSSLESS;
            } else {
                ALOGE("unsupported wma codec: 0x%x", profile->eFormat);
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSamplingRate;

            // wmadec needs bitrate, block_align
            mCtx->bit_rate = profile->nBitRate;
            mCtx->block_align = profile->nBlockAlign;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioWma, nChannels:%u, "
                    "nSampleRate:%u, nBitRate:%u, nBlockAlign:%u",
                profile->nChannels, profile->nSamplingRate,
                profile->nBitRate, profile->nBlockAlign);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioRa:
        {
            OMX_AUDIO_PARAM_RATYPE *profile =
                (OMX_AUDIO_PARAM_RATYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSamplingRate;

            // FIXME, HACK!!!, I use the nNumRegions parameter pass blockAlign!!!
            // the cook audio codec need blockAlign!
            mCtx->block_align = profile->nNumRegions;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioRa, nChannels:%u, "
                    "nSampleRate:%u, nBlockAlign:%d",
                profile->nChannels, profile->nSamplingRate, mCtx->block_align);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioFlac:
        {
            OMX_AUDIO_PARAM_FLACTYPE *profile =
                (OMX_AUDIO_PARAM_FLACTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSampleRate;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioFlac, nChannels:%u, nSampleRate:%u ",
                profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioMp2:
        {
            OMX_AUDIO_PARAM_MP2TYPE *profile =
                (OMX_AUDIO_PARAM_MP2TYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSampleRate;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioMp2, nChannels:%u, nSampleRate:%u",
                profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioAc3:
        {
            OMX_AUDIO_PARAM_AC3TYPE *profile =
                (OMX_AUDIO_PARAM_AC3TYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSamplingRate;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioAc3, nChannels:%u, nSampleRate:%u",
                profile->nChannels, profile->nSamplingRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioAndroidAc3:
        {
            OMX_AUDIO_PARAM_ANDROID_AC3TYPE *profile =
                (OMX_AUDIO_PARAM_ANDROID_AC3TYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSampleRate;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioAndroidAc3, nChannels:%u, nSampleRate:%u",
                profile->nChannels, profile->nSampleRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioAlac:
        {
            OMX_AUDIO_PARAM_ALACTYPE *profile =
                (OMX_AUDIO_PARAM_ALACTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSamplingRate;
            mCtx->bits_per_coded_sample = profile->nBitsPerSample;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioAlac, nChannels:%u, "
                    "nSampleRate:%u, nBitsPerSample:%u",
                profile->nChannels, profile->nSamplingRate,
                profile->nBitsPerSample);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioApe:
        {
            OMX_AUDIO_PARAM_APETYPE *profile =
                (OMX_AUDIO_PARAM_APETYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSamplingRate;
            mCtx->bits_per_coded_sample = profile->nBitsPerSample;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioApe, nChannels:%u, "
                    "nSampleRate:%u, nBitsPerSample:%u",
                profile->nChannels, profile->nSamplingRate,
                profile->nBitsPerSample);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioDts:
        {
            OMX_AUDIO_PARAM_DTSTYPE *profile =
                (OMX_AUDIO_PARAM_DTSTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->sample_rate = profile->nSamplingRate;

            adjustAudioParams();

            ALOGV("set OMX_IndexParamAudioDts, nChannels:%u, nSampleRate:%u",
                profile->nChannels, profile->nSamplingRate);

            return OMX_ErrorNone;
        }

        case OMX_IndexParamAudioFFmpeg:
        {
            OMX_AUDIO_PARAM_FFMPEGTYPE *profile =
                (OMX_AUDIO_PARAM_FFMPEGTYPE *)params;

            if (profile->nPortIndex != kInputPortIndex) {
                return OMX_ErrorUndefined;
            }

            mCtx->codec_id = (enum AVCodecID)profile->eCodecId;
            av_channel_layout_default(&mCtx->ch_layout, profile->nChannels);
            mCtx->bit_rate = profile->nBitRate;
            mCtx->sample_rate = profile->nSampleRate;
            mCtx->block_align = profile->nBlockAlign;
            mCtx->bits_per_coded_sample = profile->nBitsPerSample;
            mCtx->sample_fmt = (AVSampleFormat)profile->eSampleFormat;

            adjustAudioParams();

            ALOGD("set OMX_IndexParamAudioFFmpeg, "
                "eCodecId:%d(%s), nChannels:%u, nBitRate:%u, "
                "nBitsPerSample:%u, nSampleRate:%u, "
                "nBlockAlign:%u, eSampleFormat:%u(%s)",
                profile->eCodecId, avcodec_get_name(mCtx->codec_id),
                profile->nChannels, profile->nBitRate,
                profile->nBitsPerSample, profile->nSampleRate,
                profile->nBlockAlign, profile->eSampleFormat,
                av_get_sample_fmt_name(mCtx->sample_fmt));
            return OMX_ErrorNone;
        }

        default:

            return SimpleSoftOMXComponent::internalSetParameter(index, params);
    }
}

int32_t SoftFFmpegAudio::handleVorbisExtradata(OMX_BUFFERHEADERTYPE *inHeader)
{
    uint8_t *p = inHeader->pBuffer + inHeader->nOffset;
    int len = inHeader->nFilledLen;
    int index = 0;

    if (!p || len <= 0) {
        ALOGE("empty vorbis codec config");
        return ERR_INVALID_PARAM;
    }

    if (p[0] == 1) {
        index = 0;
    } else if (p[0] == 3) {
        index = 1;
    } else if (p[0] == 5) {
        index = 2;
    } else {
        ALOGE("error vorbis codec config");
        return ERR_INVALID_PARAM;
    }

    if (mVorbisHeaderStart[index]) {
        av_free(mVorbisHeaderStart[index]);
        mVorbisHeaderStart[index] = NULL;
        mVorbisHeaderLen[index] = 0;
    }

    mVorbisHeaderStart[index] = (uint8_t *)av_mallocz(len);
    if (!mVorbisHeaderStart[index]) {
        ALOGE("oom for vorbis extradata");
        return ERR_OOM;
    }
    memcpy(mVorbisHeaderStart[index], p, len);
    mVorbisHeaderLen[index] = inHeader->nFilledLen;

    return ERR_OK;
}

int32_t SoftFFmpegAudio::handleExtradata() {
    List<BufferInfo *> &inQueue = getPortQueue(kInputPortIndex);
    BufferInfo *inInfo = *inQueue.begin();
    OMX_BUFFERHEADERTYPE *inHeader = inInfo->mHeader;

#if DEBUG_EXTRADATA
    ALOGI("got extradata, ignore: %d, size: %u",
            mIgnoreExtradata, inHeader->nFilledLen);
    hexdump(inHeader->pBuffer + inHeader->nOffset, inHeader->nFilledLen);
#endif

    if (mIgnoreExtradata) {
        ALOGI("got extradata, size: %u, but ignore it", inHeader->nFilledLen);
    } else {
        if (!mExtradataReady) {
            uint32_t ret = ERR_OK;
            if (mCtx->codec_id == AV_CODEC_ID_VORBIS) {
                if ((ret = handleVorbisExtradata(inHeader)) != ERR_OK) {
                    ALOGE("ffmpeg audio decoder failed to alloc vorbis extradata memory.");
                    return ret;
                }
            } else if (inHeader->nFilledLen > 0) {
                int orig_extradata_size = mCtx->extradata_size;
                int new_extradata_size = orig_extradata_size + inHeader->nFilledLen;
                uint8_t *new_extradata = (uint8_t *)av_realloc(mCtx->extradata,
                    new_extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
                if (!new_extradata) {
                    ALOGE("ffmpeg audio decoder failed to alloc extradata memory.");
                    return ERR_OOM;
                }
                mCtx->extradata = new_extradata;
                mCtx->extradata_size = new_extradata_size;

                memcpy(mCtx->extradata + orig_extradata_size,
                    inHeader->pBuffer + inHeader->nOffset, inHeader->nFilledLen);
                memset(mCtx->extradata + mCtx->extradata_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
            }
        }
    }

    inInfo->mOwnedByUs = false;
    inQueue.erase(inQueue.begin());
    inInfo = NULL;
    notifyEmptyBufferDone(inHeader);
    inHeader = NULL;

    return ERR_OK;
}

int32_t SoftFFmpegAudio::openDecoder() {
    if (mCodecAlreadyOpened) {
        return ERR_OK;
    }

    if (!mExtradataReady && !mIgnoreExtradata) {
        if (mCtx->codec_id == AV_CODEC_ID_VORBIS) {
            if (!setup_vorbis_extradata(&mCtx->extradata,
                        &mCtx->extradata_size,
                        (const uint8_t **)mVorbisHeaderStart,
                        mVorbisHeaderLen)) {
                return ERR_OOM;
            }
            deinitVorbisHdr();
        }
#if DEBUG_EXTRADATA
        ALOGI("extradata is ready, size: %d", mCtx->extradata_size);
        hexdump(mCtx->extradata, mCtx->extradata_size);
#endif
        mExtradataReady = true;
    }

    //find decoder
    mCtx->codec = avcodec_find_decoder(mCtx->codec_id);
    if (!mCtx->codec) {
        ALOGE("ffmpeg audio decoder failed to find codec");
        return ERR_CODEC_NOT_FOUND;
    }

    setDefaultCtx(mCtx, mCtx->codec);

    ALOGD("begin to open ffmpeg audio decoder(%s), mCtx sample_rate: %d, channels: %d",
           avcodec_get_name(mCtx->codec_id),
           mCtx->sample_rate, mCtx->ch_layout.nb_channels);

    int err = avcodec_open2(mCtx, mCtx->codec, NULL);
    if (err < 0) {
        ALOGE("ffmpeg audio decoder failed to initialize.(%s)", av_err2str(err));
        return ERR_DECODER_OPEN_FAILED;
    }
    mCodecAlreadyOpened = true;

    ALOGD("open ffmpeg audio decoder(%s) success, mCtx sample_rate: %d, "
            "channels: %d, sample_fmt: %s, bits_per_coded_sample: %d, bits_per_raw_sample: %d",
            avcodec_get_name(mCtx->codec_id),
            mCtx->sample_rate, mCtx->ch_layout.nb_channels,
            av_get_sample_fmt_name(mCtx->sample_fmt),
            mCtx->bits_per_coded_sample, mCtx->bits_per_raw_sample);

    mFrame = av_frame_alloc();
    if (!mFrame) {
        ALOGE("oom for video frame");
        return ERR_OOM;
    }

    mAudioSrcFmt = mCtx->sample_fmt;
    mAudioSrcChannels = mCtx->ch_layout.nb_channels;
    mAudioSrcFreq = mCtx->sample_rate;

    return ERR_OK;
}

void SoftFFmpegAudio::updateTimeStamp(OMX_BUFFERHEADERTYPE *inHeader) {
    CHECK_EQ(mInputBufferSize, 0);

    //XXX reset to AV_NOPTS_VALUE if the pts is invalid
    if (inHeader->nTimeStamp == SF_NOPTS_VALUE) {
        inHeader->nTimeStamp = AV_NOPTS_VALUE;
    }

    //update the audio clock if the pts is valid
    if (inHeader->nTimeStamp != AV_NOPTS_VALUE) {
        setAudioClock(inHeader->nTimeStamp);
    }
}

void SoftFFmpegAudio::initPacket(AVPacket *pkt,
        OMX_BUFFERHEADERTYPE *inHeader) {
    if (inHeader) {
        pkt->data = (uint8_t *)inHeader->pBuffer + inHeader->nOffset;
        pkt->size = inHeader->nFilledLen;
        pkt->pts = inHeader->nTimeStamp; //ingore it, we will compute it
    } else {
        pkt->data = NULL;
        pkt->size = 0;
        pkt->pts = AV_NOPTS_VALUE;
    }

#if DEBUG_PKT
    if (pkt->pts != AV_NOPTS_VALUE)
    {
        ALOGV("pkt size:%d, pts:%lld", pkt->size, pkt->pts);
    } else {
        ALOGV("pkt size:%d, pts:N/A", pkt->size);
    }
#endif
}

int32_t SoftFFmpegAudio::decodeAudio() {
    int sendErr = 0;
    int recvErr = 0;
    int32_t ret = ERR_OK;
    bool is_flush = (mEOSStatus == INPUT_EOS_SEEN);
    List<BufferInfo *> &inQueue = getPortQueue(kInputPortIndex);
    BufferInfo *inInfo = NULL;
    OMX_BUFFERHEADERTYPE *inHeader = NULL;

    CHECK_EQ(mResampledDataSize, 0);

    if (!inQueue.empty()) {
        inInfo = *inQueue.begin();
        if (inInfo != NULL)  {
            inHeader = inInfo->mHeader;
            if (is_flush && inHeader && inHeader->nFilledLen == 0) {
                // Return the empty EOS input buffer and send a NULL flush packet.
                inQueue.erase(inQueue.begin());
                inInfo->mOwnedByUs = false;
                notifyEmptyBufferDone(inHeader);
                inInfo = NULL;
                inHeader = NULL;
            } else if (inHeader && mInputBufferSize == 0) {
                updateTimeStamp(inHeader);
                mInputBufferSize = inHeader->nFilledLen;
            }
        }
    }

    if (is_flush && (!inHeader || inHeader->nFilledLen == 0)
        && !(mCtx->codec->capabilities & AV_CODEC_CAP_DELAY)) {
        return ERR_FLUSHED;
    }

    if (!mPacket) {
        mPacket = av_packet_alloc();
        if (!mPacket) {
            ALOGE("oom for audio packet");
            return ERR_OOM;
        }
    }

    initPacket(mPacket, inHeader);
    sendErr = avcodec_send_packet(mCtx, mPacket);
    av_packet_unref(mPacket);

    bool packetConsumed = (sendErr != AVERROR(EAGAIN));
    if (sendErr < 0 && sendErr != AVERROR(EAGAIN) && !(sendErr == AVERROR_EOF && !inHeader)) {
        ALOGE("ffmpeg audio decoder failed to send packet. (%d)", sendErr);
        // don't send error to OMXCodec, skip packet!
    }

    recvErr = avcodec_receive_frame(mCtx, mFrame);

    if (recvErr == 0) {
        ret = resampleAudio();
    } else if (recvErr == AVERROR_EOF) {
        ALOGI("ffmpeg audio decoder reached EOF during flush.");
        ret = ERR_FLUSHED;
    } else if (recvErr == AVERROR(EAGAIN)) {
        if (is_flush && !inHeader) {
            ALOGI("ffmpeg audio decoder failed to get more frames when flush.");
            ret = ERR_FLUSHED;
        } else {
            ret = ERR_NO_FRM;
        }
    } else {
        ALOGW("ffmpeg audio decoder err (%d), we skip the frame and play silence instead", recvErr);
        mResampledData = mSilenceBuffer;
        mResampledDataSize = kOutputBufferSize;
        ret = ERR_OK;
    }

    if (inHeader != NULL && packetConsumed) {
        uint32_t inputBufferUsedLength = mInputBufferSize;
        mInputBufferSize -= inputBufferUsedLength;

        CHECK_GE(inHeader->nFilledLen, inputBufferUsedLength);
        inHeader->nOffset += inputBufferUsedLength;
        inHeader->nFilledLen -= inputBufferUsedLength;

        if (inHeader->nFilledLen == 0) {
            CHECK_EQ(mInputBufferSize, 0);
            inQueue.erase(inQueue.begin());
            inInfo->mOwnedByUs = false;
            notifyEmptyBufferDone(inHeader);
        }
    }

    return ret;
}

#ifdef LIBAV_CONFIG_H
#define av_frame_get_channels(f) av_get_channel_layout_nb_channels(f->channel_layout)
#endif

int32_t SoftFFmpegAudio::resampleAudio() {
    if (mAudioTgtFmt == AV_SAMPLE_FMT_NONE) {
        mAudioTgtFmt = AV_SAMPLE_FMT_FLT;
    }
    if (mAudioTgtChannels == 0 && mFrame->ch_layout.nb_channels > 0) {
        mAudioTgtChannels = mFrame->ch_layout.nb_channels;
    }
    if (mAudioTgtFreq == 0 && mFrame->sample_rate > 0) {
        mAudioTgtFreq = mFrame->sample_rate;
    }
    if (mFrame->nb_samples <= 0 || mFrame->ch_layout.nb_channels <= 0 ||
        mAudioTgtChannels == 0 || mAudioTgtFreq == 0) {
        ALOGE("Invalid audio parameters (samples=%d, src_ch=%d, tgt_ch=%u, tgt_freq=%u)",
              mFrame->nb_samples, mFrame->ch_layout.nb_channels, mAudioTgtChannels, mAudioTgtFreq);
        return ERR_INVALID_PARAM;
    }

    int dataSize = av_samples_get_buffer_size(NULL, mFrame->ch_layout.nb_channels,
            mFrame->nb_samples, (enum AVSampleFormat)mFrame->format, 1);
    if (dataSize < 0) {
        ALOGE("av_samples_get_buffer_size() failed (%d)", dataSize);
        return ERR_INVALID_PARAM;
    }

#if DEBUG_FRM
    ALOGV("ffmpeg audio decoder, nb_samples:%d, get buffer size:%d",
            mFrame->nb_samples, dataSize);
#endif

    bool srcChanged = (mFrame->format != mAudioSrcFmt
            || (uint32_t)mFrame->ch_layout.nb_channels != mAudioSrcChannels
            || (uint32_t)mFrame->sample_rate != mAudioSrcFreq);
    bool needResample = (mFrame->format != mAudioTgtFmt
            || (uint32_t)mFrame->ch_layout.nb_channels != mAudioTgtChannels
            || (uint32_t)mFrame->sample_rate != mAudioTgtFreq
            || av_sample_fmt_is_planar((enum AVSampleFormat)mFrame->format)
            || mFrame->ch_layout.order != AV_CHANNEL_ORDER_NATIVE);

    // Create or recreate swr context if reconfiguring, if input parameters changed
    // mid-stream, or if conversion is needed and we don't have one yet.
    if ((mReconfiguring || srcChanged) || (!mSwrCtx && needResample)) {
#ifdef LIBAV_CONFIG_H
        if (!mSwrCtx) {
#else
        if (mSwrCtx) {
            swr_free(&mSwrCtx);
        }

        if (needResample) {
            AVChannelLayout channelLayout;

            av_channel_layout_default(&channelLayout, mAudioTgtChannels);
            swr_alloc_set_opts2(&mSwrCtx,
                    &channelLayout, mAudioTgtFmt, mAudioTgtFreq,
                    &mFrame->ch_layout, (enum AVSampleFormat)mFrame->format, mFrame->sample_rate,
                    0, NULL);
            if (!mSwrCtx || swr_init(mSwrCtx) < 0) {
                av_channel_layout_uninit(&channelLayout);
                if (mSwrCtx) {
                    swr_free(&mSwrCtx);
                }
                ALOGE("Cannot create sample rate converter for conversion "
                        "of %d Hz %s %d channels to %d Hz %s %d channels!",
                        mFrame->sample_rate,
                        av_get_sample_fmt_name((enum AVSampleFormat)mFrame->format),
                        mFrame->ch_layout.nb_channels,
                        mAudioTgtFreq,
                        av_get_sample_fmt_name(mAudioTgtFmt),
                        mAudioTgtChannels);
                return ERR_SWR_INIT_FAILED;
            }

            char src_layout_name[1024] = {0};
            char tgt_layout_name[1024] = {0};
            av_channel_layout_describe(&mFrame->ch_layout,
                    src_layout_name, sizeof(src_layout_name));
            av_channel_layout_describe(&channelLayout,
                    tgt_layout_name, sizeof(tgt_layout_name));
            av_channel_layout_uninit(&channelLayout);
            ALOGI("Create sample rate converter for conversion "
                    "of %d Hz %s %d channels(%s) "
                    "to %d Hz %s %d channels(%s)!",
                    mFrame->sample_rate,
                    av_get_sample_fmt_name((enum AVSampleFormat)mFrame->format),
                    mFrame->ch_layout.nb_channels,
                    src_layout_name,
                    mAudioTgtFreq,
                    av_get_sample_fmt_name(mAudioTgtFmt),
                    mAudioTgtChannels,
                    tgt_layout_name);
        }
#endif

        mAudioSrcChannels = mFrame->ch_layout.nb_channels;
        mAudioSrcFreq = mFrame->sample_rate;
        mAudioSrcFmt = (enum AVSampleFormat)mFrame->format;
        mReconfiguring = false;
    }

    if (mSwrCtx) {
#ifdef LIBAV_CONFIG_H
#else
        const uint8_t **in = (const uint8_t **)mFrame->extended_data;
        uint8_t *out[] = {mAudioBuffer};
        int bytesPerSample = av_get_bytes_per_sample(mAudioTgtFmt);
        if (bytesPerSample <= 0) {
            ALOGE("Invalid target sample format %d", mAudioTgtFmt);
            return ERR_INVALID_PARAM;
        }
        int out_count = sizeof(mAudioBuffer) / mAudioTgtChannels / bytesPerSample;
        int out_size  = av_samples_get_buffer_size(NULL, mAudioTgtChannels, out_count, mAudioTgtFmt, 1);
        int len2 = 0;
        if (out_size < 0) {
            ALOGE("av_samples_get_buffer_size() failed");
            return ERR_INVALID_PARAM;
        }

        len2 = swr_convert(mSwrCtx, out, out_count, in, mFrame->nb_samples);
        if (len2 < 0) {
            ALOGE("audio_resample() failed");
            return ERR_RESAMPLE_FAILED;
        }
        if (len2 == out_count) {
            ALOGE("warning: audio buffer is probably too small");
            swr_init(mSwrCtx);
        }
        mResampledData = mAudioBuffer;
        mResampledDataSize = len2 * mAudioTgtChannels * bytesPerSample;

#if DEBUG_FRM
        ALOGV("ffmpeg audio decoder(resample), mFrame->nb_samples:%d, len2:%d, mResampledDataSize:%d, "
                "src channel:%u, src fmt:%s, tgt channel:%u, tgt fmt:%s",
                mFrame->nb_samples, len2, mResampledDataSize,
                mFrame->ch_layout.nb_channels,
                av_get_sample_fmt_name((enum AVSampleFormat)mFrame->format),
                mAudioTgtChannels,
                av_get_sample_fmt_name(mAudioTgtFmt));
#endif
#endif
    } else {
        mResampledData = mFrame->data[0];
        mResampledDataSize = dataSize;

#if DEBUG_FRM
    ALOGV("ffmpeg audio decoder(no resample),"
            "nb_samples(before resample):%d, mResampledDataSize:%d",
            mFrame->nb_samples, mResampledDataSize);
#endif
    }

    return ERR_OK;
}

void SoftFFmpegAudio::drainOneOutputBuffer() {
    List<BufferInfo *> &outQueue = getPortQueue(kOutputPortIndex);
    BufferInfo *outInfo = *outQueue.begin();
    CHECK(outInfo != NULL);
    OMX_BUFFERHEADERTYPE *outHeader = outInfo->mHeader;

    CHECK_GT(mResampledDataSize, 0);

    size_t copy = mResampledDataSize;
    if (mResampledDataSize > kOutputBufferSize) {
        copy = kOutputBufferSize;
    }

    outHeader->nOffset = 0;
    outHeader->nFilledLen = copy;
    outHeader->nTimeStamp = getAudioClock();
    memcpy(outHeader->pBuffer, mResampledData, copy);
    outHeader->nFlags = 0;

    //update mResampledSize
    mResampledData += copy;
    mResampledDataSize -= copy;

    //update audio pts
    int bytesPerSample = av_get_bytes_per_sample(mAudioTgtFmt);
    if (bytesPerSample > 0 && mAudioTgtChannels > 0 && mAudioTgtFreq > 0) {
        size_t frames = copy / (bytesPerSample * mAudioTgtChannels);
        setAudioClock(getAudioClock() + ((frames * 1000000ll) / mAudioTgtFreq));
    }

#if DEBUG_FRM
    ALOGV("ffmpeg audio decoder, fill out buffer, copy:%u, pts: %lld, clock: %lld",
            copy, outHeader->nTimeStamp, getAudioClock());
#endif

    outQueue.erase(outQueue.begin());
    outInfo->mOwnedByUs = false;
    notifyFillBufferDone(outHeader);
}

void SoftFFmpegAudio::drainEOSOutputBuffer() {
    List<BufferInfo *> &outQueue = getPortQueue(kOutputPortIndex);
    BufferInfo *outInfo = *outQueue.begin();
    CHECK(outInfo != NULL);
    OMX_BUFFERHEADERTYPE *outHeader = outInfo->mHeader;

    // CHECK_EQ(mResampledDataSize, 0);

    ALOGD("ffmpeg audio decoder fill eos outbuf");

    outHeader->nTimeStamp = getAudioClock();
    outHeader->nFilledLen = 0;
    outHeader->nFlags = OMX_BUFFERFLAG_EOS;

    outQueue.erase(outQueue.begin());
    outInfo->mOwnedByUs = false;
    notifyFillBufferDone(outHeader);

    mEOSStatus = OUTPUT_FRAMES_FLUSHED;
}

void SoftFFmpegAudio::drainAllOutputBuffers() {
    List<BufferInfo *> &outQueue = getPortQueue(kOutputPortIndex);

    if (!mCodecAlreadyOpened) {
        drainEOSOutputBuffer();
        mEOSStatus = OUTPUT_FRAMES_FLUSHED;
        return;
    }

    while (!outQueue.empty()) {
        if (mResampledDataSize == 0) {
            int32_t err = decodeAudio();
            if (err < ERR_OK) {
                notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                mSignalledError = true;
                return;
            } else if (err == ERR_FLUSHED) {
                drainEOSOutputBuffer();
                return;
            } else if (err == ERR_NO_FRM) {
                continue;
            } else {
                CHECK_EQ(err, (int32_t)ERR_OK);
            }
        }

        if (mResampledDataSize > 0) {
            drainOneOutputBuffer();
        }
    }
}

void SoftFFmpegAudio::onQueueFilled(OMX_U32 /* portIndex */) {
    BufferInfo *inInfo = NULL;
    OMX_BUFFERHEADERTYPE *inHeader = NULL;

    if (mSignalledError || mOutputPortSettingsChange != NONE) {
        return;
    }

    if (mEOSStatus == OUTPUT_FRAMES_FLUSHED) {
        return;
    }

    List<BufferInfo *> &inQueue = getPortQueue(kInputPortIndex);
    List<BufferInfo *> &outQueue = getPortQueue(kOutputPortIndex);

    while (((mEOSStatus != INPUT_DATA_AVAILABLE) || !inQueue.empty())
            && !outQueue.empty()) {

        if (mEOSStatus == INPUT_EOS_SEEN) {
            drainAllOutputBuffers();
            return;
        }

        inInfo   = *inQueue.begin();
        inHeader = inInfo->mHeader;

        if (inHeader->nFlags & OMX_BUFFERFLAG_EOS) {
            ALOGD("ffmpeg audio decoder eos");
            mEOSStatus = INPUT_EOS_SEEN;
            continue;
        }

        if (inHeader->nFlags & OMX_BUFFERFLAG_CODECCONFIG) {
            if (handleExtradata() != ERR_OK) {
                notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                mSignalledError = true;
                return;
            }
            continue;
        }

        if (!mCodecAlreadyOpened) {
            if (openDecoder() != ERR_OK) {
                notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                mSignalledError = true;
                return;
            }
        }

        if (mResampledDataSize == 0) {
            int32_t err = decodeAudio();
            if (err < ERR_OK) {
                notify(OMX_EventError, OMX_ErrorUndefined, 0, NULL);
                mSignalledError = true;
                return;
            } else if (err == ERR_NO_FRM) {
                CHECK_EQ(mResampledDataSize, 0);
                continue;
            } else {
                CHECK_EQ(err, (int32_t)ERR_OK);
            }
        }

        if (mResampledDataSize > 0) {
            drainOneOutputBuffer();
        }
    }
}

void SoftFFmpegAudio::onPortFlushCompleted(OMX_U32 portIndex) {
    ALOGV("ffmpeg audio decoder flush port(%u)", portIndex);
    if (portIndex == kInputPortIndex) {
        if (mFrame) {
            av_frame_unref(mFrame);
        }
#ifndef LIBAV_CONFIG_H
        if (mSwrCtx) {
            swr_free(&mSwrCtx);
        }
#endif
        if (mCtx && avcodec_is_open(mCtx)) {
            //Make sure that the next buffer output does not still
            //depend on fragments from the last one decoded.
            avcodec_flush_buffers(mCtx);
        }

        setAudioClock(0);
        mInputBufferSize = 0;
        mResampledDataSize = 0;
        mResampledData = NULL;
        mEOSStatus = INPUT_DATA_AVAILABLE;
    }
}

void SoftFFmpegAudio::onPortEnableCompleted(OMX_U32 portIndex, bool enabled) {
    if (portIndex != kOutputPortIndex) {
        return;
    }

    switch (mOutputPortSettingsChange) {
        case NONE:
            break;

        case AWAITING_DISABLED:
        {
            CHECK(!enabled);
            mOutputPortSettingsChange = AWAITING_ENABLED;
            break;
        }

        default:
        {
            CHECK_EQ((int)mOutputPortSettingsChange, (int)AWAITING_ENABLED);
            CHECK(enabled);
            mOutputPortSettingsChange = NONE;
            break;
        }
    }
}

// Clone from frameworks/av/media/libstagefright/ACodec.cpp
status_t SoftFFmpegAudio::CustomGetOMXChannelMapping(size_t numChannels, OMX_AUDIO_CHANNELTYPE map[]) {
    switch (numChannels) {
        case 1:
            map[0] = OMX_AUDIO_ChannelCF;
            break;
        case 2:
            map[0] = OMX_AUDIO_ChannelLF;
            map[1] = OMX_AUDIO_ChannelRF;
            break;
        case 3:
            map[0] = OMX_AUDIO_ChannelLF;
            map[1] = OMX_AUDIO_ChannelRF;
            map[2] = OMX_AUDIO_ChannelCF;
            break;
        case 4:
            map[0] = OMX_AUDIO_ChannelLF;
            map[1] = OMX_AUDIO_ChannelRF;
            map[2] = OMX_AUDIO_ChannelLR;
            map[3] = OMX_AUDIO_ChannelRR;
            break;
        case 5:
            map[0] = OMX_AUDIO_ChannelLF;
            map[1] = OMX_AUDIO_ChannelRF;
            map[2] = OMX_AUDIO_ChannelCF;
            map[3] = OMX_AUDIO_ChannelLR;
            map[4] = OMX_AUDIO_ChannelRR;
            break;
        case 6:
            map[0] = OMX_AUDIO_ChannelLF;
            map[1] = OMX_AUDIO_ChannelRF;
            map[2] = OMX_AUDIO_ChannelCF;
            map[3] = OMX_AUDIO_ChannelLFE;
            map[4] = OMX_AUDIO_ChannelLR;
            map[5] = OMX_AUDIO_ChannelRR;
            break;
        case 7:
            map[0] = OMX_AUDIO_ChannelLF;
            map[1] = OMX_AUDIO_ChannelRF;
            map[2] = OMX_AUDIO_ChannelCF;
            map[3] = OMX_AUDIO_ChannelLFE;
            map[4] = OMX_AUDIO_ChannelLR;
            map[5] = OMX_AUDIO_ChannelRR;
            map[6] = OMX_AUDIO_ChannelCS;
            break;
        case 8:
            map[0] = OMX_AUDIO_ChannelLF;
            map[1] = OMX_AUDIO_ChannelRF;
            map[2] = OMX_AUDIO_ChannelCF;
            map[3] = OMX_AUDIO_ChannelLFE;
            map[4] = OMX_AUDIO_ChannelLR;
            map[5] = OMX_AUDIO_ChannelRR;
            map[6] = OMX_AUDIO_ChannelLS;
            map[7] = OMX_AUDIO_ChannelRS;
            break;
        default:
            return -EINVAL;
    }

    return OK;
}

int64_t SoftFFmpegAudio::getAudioClock() const {
#if DEBUG_FRM
    ALOGV("getAudioClock: %" PRId64, mAudioClock);
#endif
    return mAudioClock;
}

void SoftFFmpegAudio::setAudioClock(int64_t ticks) {
    mAudioClock = ticks;
}

void SoftFFmpegAudio::onReset() {
    enum AVCodecID codecID = mCtx ? mCtx->codec_id : AV_CODEC_ID_NONE;
    deInitDecoder();
    initDecoder(codecID);
    mSignalledError = false;
    mExtradataReady = false;
    mReconfiguring = false;
    mInputBufferSize = 0;
    mResampledDataSize = 0;
    mResampledData = NULL;
    mAudioClock = 0;
    mOutputPortSettingsChange = NONE;
    mEOSStatus = INPUT_DATA_AVAILABLE;
}

SoftOMXComponent* SoftFFmpegAudio::createSoftOMXComponent(
        const char *name, const OMX_CALLBACKTYPE *callbacks,
        OMX_PTR appData, OMX_COMPONENTTYPE **component) {

    OMX_AUDIO_CODINGTYPE codingType = OMX_AUDIO_CodingAutoDetect;
    const char *componentRole = NULL;
    enum AVCodecID codecID = AV_CODEC_ID_NONE;

    for (size_t i = 0; i < kNumAudioComponents; ++i) {
        if (!strcasecmp(name, kAudioComponents[i].mName)) {
            componentRole = kAudioComponents[i].mRole;
            codingType = kAudioComponents[i].mAudioCodingType;
            codecID = kAudioComponents[i].mCodecID;
            break;
         }
     }

    return new SoftFFmpegAudio(name, componentRole, codingType, codecID,
            callbacks, appData, component);
}

}  // namespace android
