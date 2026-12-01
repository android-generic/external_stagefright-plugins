/*
 * Copyright 2022 Michael Goffioul <michael.goffioul@gmail.com>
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
#define LOG_TAG "android.hardware.media.c2-ffmpeg-service"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <media/stagefright/foundation/MediaDefs.h>
#include <minijail.h>

#include <util/C2InterfaceHelper.h>
#include <C2Component.h>
#include <C2Config.h>

// HIDL
#include <binder/ProcessState.h>
#include <codec2/hidl/1.2/ComponentStore.h>
#include <hidl/HidlTransportSupport.h>

// AIDL
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <codec2/aidl/ComponentStore.h>
#include <codec2/aidl/ParamTypes.h>

#include "C2FFMPEGCommon.h"
#include "C2FFMPEGAudioDecodeComponent.h"
#include "C2FFMPEGAudioDecodeInterface.h"
#include "C2FFMPEGVideoDecodeComponent.h"
#include "C2FFMPEGVideoDecodeInterface.h"
#include "C2FFMPEGVideoEncodeComponent.h"
#include "C2FFMPEGVideoEncodeInterface.h"
#include "C2FFMPEGVideoUtils.h"

// This is the absolute on-device path of the prebuild_etc module
// "android.hardware.media.c2-ffmpeg-seccomp_policy" in Android.bp.
static constexpr char kBaseSeccompPolicyPath[] =
        "/vendor/etc/seccomp_policy/"
        "android.hardware.media.c2-ffmpeg.policy";

// Additional seccomp permissions can be added in this file.
// This file does not exist by default.
static constexpr char kExtSeccompPolicyPath[] =
        "/vendor/etc/seccomp_policy/"
        "android.hardware.media.c2-ffmpeg-extended.policy";

// We want multiple threads to be running so that a blocking operation
// on one codec does not block the other codecs.
// For HIDL: Extra threads may be needed to handle a stacked IPC sequence that
// contains alternating binder and hwbinder calls. (See b/35283480.)
static constexpr int kThreadCount = 8;

namespace android {

static const C2FFMPEGComponentInfo kFFMPEGVideoComponents[] = {
    { "c2.ffmpeg.divx.decoder"  , MEDIA_MIMETYPE_VIDEO_DIVX  , AV_CODEC_ID_MPEG4      },
#ifdef USE_NON_STANDARD_CODECS
    { "c2.ffmpeg.flv1.decoder"  , MEDIA_MIMETYPE_VIDEO_FLV1  , AV_CODEC_ID_FLV1       },
#endif
    { "c2.ffmpeg.av1.decoder"   , MEDIA_MIMETYPE_VIDEO_AV1   , AV_CODEC_ID_AV1        },
    { "c2.ffmpeg.h263.decoder"  , MEDIA_MIMETYPE_VIDEO_H263  , AV_CODEC_ID_H263       },
    { "c2.ffmpeg.h264.decoder"  , MEDIA_MIMETYPE_VIDEO_AVC   , AV_CODEC_ID_H264       },
    { "c2.ffmpeg.hevc.decoder"  , MEDIA_MIMETYPE_VIDEO_HEVC  , AV_CODEC_ID_HEVC       },
    { "c2.ffmpeg.mpeg2.decoder" , MEDIA_MIMETYPE_VIDEO_MPEG2 , AV_CODEC_ID_MPEG2VIDEO },
    { "c2.ffmpeg.mpeg4.decoder" , MEDIA_MIMETYPE_VIDEO_MPEG4 , AV_CODEC_ID_MPEG4      },
#ifdef USE_NON_STANDARD_CODECS
    { "c2.ffmpeg.rv.decoder"    , MEDIA_MIMETYPE_VIDEO_RV    , AV_CODEC_ID_RV40       },
    { "c2.ffmpeg.vc1.decoder"   , MEDIA_MIMETYPE_VIDEO_VC1   , AV_CODEC_ID_VC1        },
#endif
    { "c2.ffmpeg.vp8.decoder"   , MEDIA_MIMETYPE_VIDEO_VP8   , AV_CODEC_ID_VP8        },
    { "c2.ffmpeg.vp9.decoder"   , MEDIA_MIMETYPE_VIDEO_VP9   , AV_CODEC_ID_VP9        },
#ifdef USE_NON_STANDARD_CODECS
    { "c2.ffmpeg.vtrial.decoder", MEDIA_MIMETYPE_VIDEO_FFMPEG, AV_CODEC_ID_NONE       },
    { "c2.ffmpeg.wmv.decoder"   , MEDIA_MIMETYPE_VIDEO_WMV   , AV_CODEC_ID_WMV2       },
#endif
};

static const size_t kNumVideoComponents =
    (sizeof(kFFMPEGVideoComponents) / sizeof(kFFMPEGVideoComponents[0]));

static const C2FFMPEGComponentInfo kFFMPEGVideoEncoderComponents[] = {
    { "c2.ffmpeg.avc.encoder", MEDIA_MIMETYPE_VIDEO_AVC, AV_CODEC_ID_H264 },
};

static const size_t kNumVideoEncoderComponents =
    (sizeof(kFFMPEGVideoEncoderComponents) / sizeof(kFFMPEGVideoEncoderComponents[0]));

// MediaCodec prefers lower rank. c2.android.avc.encoder is rank 512 on this
// product: beat it when VA-API encode is selected, stay behind it otherwise so
// screenrecord keeps the software encoder mediaswcodec can actually run.
static uint32_t ffmpegAvcEncoderRank() {
    std::string mode = ::android::base::GetProperty("debug.ffmpeg-codec2.encoder", "software");
    if (mode == "vaapi") {
        return 0x100u;
    }
    return 0x400u;
}

static const C2FFMPEGComponentInfo kFFMPEGAudioComponents[] = {
    { "c2.ffmpeg.aac.decoder"   , MEDIA_MIMETYPE_AUDIO_AAC          , AV_CODEC_ID_AAC    },
    { "c2.ffmpeg.ac3.decoder"   , MEDIA_MIMETYPE_AUDIO_AC3          , AV_CODEC_ID_AC3    },
    { "c2.ffmpeg.alac.decoder"  , MEDIA_MIMETYPE_AUDIO_ALAC         , AV_CODEC_ID_ALAC   },
#ifdef USE_NON_STANDARD_CODECS
    { "c2.ffmpeg.ape.decoder"   , MEDIA_MIMETYPE_AUDIO_APE          , AV_CODEC_ID_APE    },
    { "c2.ffmpeg.atrial.decoder", MEDIA_MIMETYPE_AUDIO_FFMPEG       , AV_CODEC_ID_NONE   },
#endif
    { "c2.ffmpeg.dts.decoder"   , MEDIA_MIMETYPE_AUDIO_DTS          , AV_CODEC_ID_DTS    },
    { "c2.ffmpeg.flac.decoder"  , MEDIA_MIMETYPE_AUDIO_FLAC         , AV_CODEC_ID_FLAC   },
    { "c2.ffmpeg.mp2.decoder"   , MEDIA_MIMETYPE_AUDIO_MPEG_LAYER_II, AV_CODEC_ID_MP2    },
    { "c2.ffmpeg.mp3.decoder"   , MEDIA_MIMETYPE_AUDIO_MPEG         , AV_CODEC_ID_MP3    },
#ifdef USE_NON_STANDARD_CODECS
    { "c2.ffmpeg.ra.decoder"    , MEDIA_MIMETYPE_AUDIO_RA           , AV_CODEC_ID_COOK   },
#endif
    { "c2.ffmpeg.vorbis.decoder", MEDIA_MIMETYPE_AUDIO_VORBIS       , AV_CODEC_ID_VORBIS },
    { "c2.ffmpeg.wma.decoder"   , MEDIA_MIMETYPE_AUDIO_WMA          , AV_CODEC_ID_WMAV2  },
};

static const size_t kNumAudioComponents =
    (sizeof(kFFMPEGAudioComponents) / sizeof(kFFMPEGAudioComponents[0]));

static const std::string kCheckVaapiCodecs[] = {
    "c2.ffmpeg.h264.decoder",
    "c2.ffmpeg.hevc.decoder",
    "c2.ffmpeg.vp8.decoder",
    "c2.ffmpeg.vp9.decoder",
    "c2.ffmpeg.av1.decoder",
};

static bool shouldEnableCodec(const std::string codec) {
    using namespace ::android;

    const bool force_hwaccel_codec = ::android::base::GetBoolProperty("debug.ffmpeg-codec2.hwaccel.force", false),
               codec_supported_by_gpu = C2FFMPEGVideoUtils().shouldEnableCodec(codec, false);

    if (std::find(std::begin(kCheckVaapiCodecs), std::end(kCheckVaapiCodecs), codec) != std::end(kCheckVaapiCodecs) && force_hwaccel_codec) {
        return codec_supported_by_gpu;
    }

    return true;
}

class StoreImpl : public C2ComponentStore {
public:
    StoreImpl()
        : mReflectorHelper(std::make_shared<C2ReflectorHelper>()),
          mInterface(mReflectorHelper) {
    }

    virtual ~StoreImpl() override = default;

    virtual C2String getName() const override {
        return "ffmpeg";
    }

    virtual c2_status_t createComponent(
            C2String name,
            std::shared_ptr<C2Component>* const component) override {
        if (::android::base::GetProperty("ro.waydroid.codec2-impl", "c2.ffmpeg") != "c2.ffmpeg") {
            return name.starts_with("c2.ffmpeg.") ? C2_OMITTED : C2_NOT_FOUND;
        }
        ALOGD("createComponent: %s", name.c_str());
        for (int i = 0; i < kNumAudioComponents; i++) {
            auto info = &kFFMPEGAudioComponents[i];
            if (name == info->name) {
                component->reset();
                *component = std::shared_ptr<C2Component>(
                        new C2FFMPEGAudioDecodeComponent(
                                info, std::make_shared<C2FFMPEGAudioDecodeInterface>(info, mReflectorHelper)));
                return C2_OK;
            }
        }
        for (int i = 0; i < kNumVideoComponents; i++) {
            auto info = &kFFMPEGVideoComponents[i];
            if (name == info->name) {
                if (!shouldEnableCodec(name)) return C2_OMITTED;
                component->reset();
                *component = std::shared_ptr<C2Component>(
                        new C2FFMPEGVideoDecodeComponent(
                                info, std::make_shared<C2FFMPEGVideoDecodeInterface>(info, mReflectorHelper)));
                return C2_OK;
            }
        }
        for (int i = 0; i < kNumVideoEncoderComponents; i++) {
            auto info = &kFFMPEGVideoEncoderComponents[i];
            if (name == info->name) {
                if (!C2FFMPEGVideoEncodeComponent::isAvailable()) return C2_OMITTED;
                component->reset();
                *component = std::shared_ptr<C2Component>(
                        new C2FFMPEGVideoEncodeComponent(
                                info, std::make_shared<C2FFMPEGVideoEncodeInterface>(info, mReflectorHelper)));
                return C2_OK;
            }
        }
        return C2_NOT_FOUND;
    }

    virtual c2_status_t createInterface(
            C2String name,
            std::shared_ptr<C2ComponentInterface>* const interface) override {
        if (::android::base::GetProperty("ro.waydroid.codec2-impl", "c2.ffmpeg") != "c2.ffmpeg") {
            return name.starts_with("c2.ffmpeg.") ? C2_OMITTED : C2_NOT_FOUND;
        }
        ALOGD("createInterface: %s", name.c_str());
        for (int i = 0; i < kNumAudioComponents; i++) {
            auto info = &kFFMPEGAudioComponents[i];
            if (name == info->name) {
                interface->reset();
                *interface = std::shared_ptr<C2ComponentInterface>(
                        new SimpleInterface<C2FFMPEGAudioDecodeInterface>(
                                info->name, 0, std::make_shared<C2FFMPEGAudioDecodeInterface>(info, mReflectorHelper)));
                return C2_OK;
            }
        }
        for (int i = 0; i < kNumVideoComponents; i++) {
            auto info = &kFFMPEGVideoComponents[i];
            if (name == info->name) {
                if (!shouldEnableCodec(name)) return C2_OMITTED;
                interface->reset();
                *interface = std::shared_ptr<C2ComponentInterface>(
                        new SimpleInterface<C2FFMPEGVideoDecodeInterface>(
                                info->name, 0, std::make_shared<C2FFMPEGVideoDecodeInterface>(info, mReflectorHelper)));
                return C2_OK;
            }
        }
        for (int i = 0; i < kNumVideoEncoderComponents; i++) {
            auto info = &kFFMPEGVideoEncoderComponents[i];
            if (name == info->name) {
                if (!C2FFMPEGVideoEncodeComponent::isAvailable()) return C2_OMITTED;
                interface->reset();
                *interface = std::shared_ptr<C2ComponentInterface>(
                        new SimpleInterface<C2FFMPEGVideoEncodeInterface>(
                                info->name, 0, std::make_shared<C2FFMPEGVideoEncodeInterface>(info, mReflectorHelper)));
                return C2_OK;
            }
        }
        ALOGE("createInterface: unknown component = %s", name.c_str());
        return C2_NOT_FOUND;
    }

    virtual std::vector<std::shared_ptr<const C2Component::Traits>>
            listComponents() override {
        std::vector<std::shared_ptr<const C2Component::Traits>> ret;
        // FIXME: Prefer OMX codecs for the time being...
        uint32_t defaultRank = ::android::base::GetUintProperty("debug.ffmpeg-codec2.rank", 0x110u);
        uint32_t defaultRankAudio = ::android::base::GetUintProperty("debug.ffmpeg-codec2.rank.audio", defaultRank);
        uint32_t defaultRankVideo = ::android::base::GetUintProperty("debug.ffmpeg-codec2.rank.video", defaultRank);
        ALOGD("listComponents: defaultRank=%x, defaultRankAudio=%x, defaultRankVideo=%x",
              defaultRank, defaultRankAudio, defaultRankVideo);
#define RANK_DISABLED 0xFFFFFFFF
        if (defaultRank != RANK_DISABLED) {
            if (defaultRankAudio != RANK_DISABLED) {
                for (int i = 0; i < kNumAudioComponents; i++) {
                    auto traits = std::make_shared<C2Component::Traits>();
                    traits->name = kFFMPEGAudioComponents[i].name;
                    traits->domain = C2Component::DOMAIN_AUDIO;
                    traits->kind = C2Component::KIND_DECODER;
                    traits->mediaType = kFFMPEGAudioComponents[i].mediaType;
                    traits->rank = defaultRankAudio;
                    ret.push_back(traits);
                }
            }
            if (defaultRankVideo != RANK_DISABLED) {
                for (int i = 0; i < kNumVideoComponents; i++) {
                    if (!shouldEnableCodec(kFFMPEGVideoComponents[i].name)) continue;
                    auto traits = std::make_shared<C2Component::Traits>();
                    traits->name = kFFMPEGVideoComponents[i].name;
                    traits->domain = C2Component::DOMAIN_VIDEO;
                    traits->kind = C2Component::KIND_DECODER;
                    traits->mediaType = kFFMPEGVideoComponents[i].mediaType;
                    traits->rank = defaultRankVideo;
                    ret.push_back(traits);
                }
            }
        }
        if (C2FFMPEGVideoEncodeComponent::isAvailable()) {
            uint32_t encoderRank = ffmpegAvcEncoderRank();
            for (int i = 0; i < kNumVideoEncoderComponents; i++) {
                auto traits = std::make_shared<C2Component::Traits>();
                traits->name = kFFMPEGVideoEncoderComponents[i].name;
                traits->domain = C2Component::DOMAIN_VIDEO;
                traits->kind = C2Component::KIND_ENCODER;
                traits->mediaType = kFFMPEGVideoEncoderComponents[i].mediaType;
                traits->rank = encoderRank;
                ret.push_back(traits);
            }
        }
        return ret;
    }

    virtual c2_status_t copyBuffer(
            std::shared_ptr<C2GraphicBuffer> /* src */,
            std::shared_ptr<C2GraphicBuffer> /* dst */) override {
        return C2_OMITTED;
    }

    virtual c2_status_t query_sm(
        const std::vector<C2Param*>& stackParams,
        const std::vector<C2Param::Index>& heapParamIndices,
        std::vector<std::unique_ptr<C2Param>>* const heapParams) const override {
        return mInterface.query(stackParams, heapParamIndices, C2_MAY_BLOCK, heapParams);
    }

    virtual c2_status_t config_sm(
            const std::vector<C2Param*>& params,
            std::vector<std::unique_ptr<C2SettingResult>>* const failures) override {
        return mInterface.config(params, C2_MAY_BLOCK, failures);
    }

    virtual std::shared_ptr<C2ParamReflector> getParamReflector() const override {
        return mReflectorHelper;
    }

    virtual c2_status_t querySupportedParams_nb(
            std::vector<std::shared_ptr<C2ParamDescriptor>>* const params) const override {
        return mInterface.querySupportedParams(params);
    }

    virtual c2_status_t querySupportedValues_sm(
            std::vector<C2FieldSupportedValuesQuery>& fields) const override {
        return mInterface.querySupportedValues(fields, C2_MAY_BLOCK);
    }

private:
    class Interface : public C2InterfaceHelper {
    public:
        Interface(const std::shared_ptr<C2ReflectorHelper> &helper)
            : C2InterfaceHelper(helper) {
            setDerivedInstance(this);

            addParameter(
                DefineParam(mIonUsageInfo, "ion-usage")
                .withDefault(new C2StoreIonUsageInfo())
                .withFields({
                    C2F(mIonUsageInfo, usage).flags(
                            {C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE}),
                    C2F(mIonUsageInfo, capacity).inRange(0, UINT32_MAX, 1024),
                    C2F(mIonUsageInfo, heapMask).any(),
                    C2F(mIonUsageInfo, allocFlags).flags({}),
                    C2F(mIonUsageInfo, minAlignment).equalTo(0)
                })
                .withSetter(SetIonUsage)
                .build());

            addParameter(
                DefineParam(mDmaBufUsageInfo, "dmabuf-usage")
                .withDefault(C2StoreDmaBufUsageInfo::AllocUnique(0))
                .withFields({
                    C2F(mDmaBufUsageInfo, m.usage).flags({C2MemoryUsage::CPU_READ | C2MemoryUsage::CPU_WRITE}),
                    C2F(mDmaBufUsageInfo, m.capacity).inRange(0, UINT32_MAX, 1024),
                    C2F(mDmaBufUsageInfo, m.allocFlags).flags({}),
                    C2F(mDmaBufUsageInfo, m.heapName).any(),
                })
                .withSetter(SetDmaBufUsage)
                .build());
        }

        virtual ~Interface() = default;

    private:
        static C2R SetIonUsage(bool /* mayBlock */, C2P<C2StoreIonUsageInfo> &me) {
            // Vendor's TODO: put appropriate mapping logic
            me.set().heapMask = ~0;
            me.set().allocFlags = 0;
            me.set().minAlignment = 0;
            return C2R::Ok();
        }

        static C2R SetDmaBufUsage(bool /* mayBlock */, C2P<C2StoreDmaBufUsageInfo> &me) {
            // Vendor's TODO: put appropriate mapping logic
            strncpy(me.set().m.heapName, "system", me.v.flexCount());
            me.set().m.allocFlags = 0;
            return C2R::Ok();
        }


        std::shared_ptr<C2StoreIonUsageInfo> mIonUsageInfo;
        std::shared_ptr<C2StoreDmaBufUsageInfo> mDmaBufUsageInfo;
    };
    std::shared_ptr<C2ReflectorHelper> mReflectorHelper;
    Interface mInterface;
};

} // namespace android

void runAidlService() {
    using namespace ::android;

    ABinderProcess_setThreadPoolMaxThreadCount(kThreadCount);
    ABinderProcess_startThreadPool();

    // Create IComponentStore service.
    using namespace ::aidl::android::hardware::media::c2;
    std::shared_ptr<IComponentStore> store;

    // TODO: Replace this with
    // store = new utils::ComponentStore(
    //         /* implementation of C2ComponentStore */);
    LOG(DEBUG) << "Instantiating Codec2's IComponentStore service...";
    store = ::ndk::SharedRefBase::make<utils::ComponentStore>(
            std::make_shared<StoreImpl>());

    if (store == nullptr) {
        LOG(ERROR) << "Cannot create Codec2's IComponentStore service.";
    } else {
        const std::string serviceName =
            std::string(IComponentStore::descriptor) + "/ffmpeg";
        binder_exception_t ex = AServiceManager_addService(
                store->asBinder().get(), serviceName.c_str());
        if (ex != EX_NONE) {
            LOG(ERROR) << "Cannot register Codec2's IComponentStore service"
                          " with instance name << \""
                       << serviceName << "\".";
        } else {
            LOG(DEBUG) << "Codec2's IComponentStore service registered. "
                          "Instance name: \"" << serviceName << "\".";
        }
    }

    ABinderProcess_joinThreadPool();
}

void runHidlService() {
    using namespace ::android;

    ProcessState::self()->startThreadPool();
    hardware::configureRpcThreadpool(kThreadCount, true /* callerWillJoin */);

    // Create IComponentStore service.
    {
        using namespace ::android::hardware::media::c2::V1_2;
        sp<IComponentStore> store;

        // TODO: Replace this with
        // store = new utils::ComponentStore(
        //         /* implementation of C2ComponentStore */);
        LOG(DEBUG) << "Instantiating Codec2's IComponentStore service...";
        store = new utils::ComponentStore(
                std::make_shared<StoreImpl>());

        if (store == nullptr) {
            LOG(ERROR) << "Cannot create Codec2's IComponentStore service.";
        } else {
            constexpr char const* serviceName = "ffmpeg";
            if (store->registerAsService(serviceName) != OK) {
                LOG(ERROR) << "Cannot register Codec2's IComponentStore service"
                              " with instance name << \""
                           << serviceName << "\".";
            } else {
                LOG(DEBUG) << "Codec2's IComponentStore service registered. "
                              "Instance name: \"" << serviceName << "\".";
            }
        }
    }

    hardware::joinRpcThreadpool();
}

int main(int /* argc */, char** /* argv */) {
    const bool aidlEnabled = ::aidl::android::hardware::media::c2::utils::IsSelected();
    LOG(DEBUG) << "android.hardware.media.c2-ffmpeg" << (aidlEnabled ? "-V1" : "@1.2")
               << "-service starting...";

    // Set up minijail to limit system calls.
    signal(SIGPIPE, SIG_IGN);
    android::SetUpMinijail(kBaseSeccompPolicyPath, kExtSeccompPolicyPath);
    if (aidlEnabled) {
        runAidlService();
    } else {
        runHidlService();
    }
    return 0;
}
