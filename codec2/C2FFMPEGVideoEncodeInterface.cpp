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

#define LOG_TAG "C2FFMPEGVideoEncodeInterface"
#include <log/log.h>

#include <media/stagefright/foundation/MediaDefs.h>
#include "C2FFMPEGVideoEncodeInterface.h"

namespace android {

C2FFMPEGVideoEncodeInterface::C2FFMPEGVideoEncodeInterface(
        const C2FFMPEGComponentInfo* componentInfo,
        const std::shared_ptr<C2ReflectorHelper>& helper)
    : SimpleInterface<void>::BaseParams(
            helper,
            componentInfo->name,
            C2Component::KIND_ENCODER,
            C2Component::DOMAIN_VIDEO,
            componentInfo->mediaType) {
    noPrivateBuffers();
    noInputReferences();
    noOutputReferences();
    noTimeStretch();
    setDerivedInstance(this);

    addParameter(
            DefineParam(mInputUsage, C2_PARAMKEY_INPUT_STREAM_USAGE)
            .withConstValue(new C2StreamUsageTuning::input(
                    0u, (uint64_t)C2MemoryUsage::CPU_READ))
            .build());

    addParameter(
            DefineParam(mAttrib, C2_PARAMKEY_COMPONENT_ATTRIBUTES)
            .withConstValue(new C2ComponentAttributesSetting(
                    C2Component::ATTRIB_IS_TEMPORAL))
            .build());

    // 4096 covers 3840x2160 screenrecord. c2.android.avc.encoder stops at 2560.
    addParameter(
            DefineParam(mSize, C2_PARAMKEY_PICTURE_SIZE)
            .withDefault(new C2StreamPictureSizeInfo::input(0u, 16, 16))
            .withFields({
                C2F(mSize, width).inRange(2, 4096, 2),
                C2F(mSize, height).inRange(2, 4096, 2),
            })
            .withSetter(SizeSetter)
            .build());

    addParameter(
            DefineParam(mGop, C2_PARAMKEY_GOP)
            .withDefault(C2StreamGopTuning::output::AllocShared(0, 0u))
            .withFields({
                C2F(mGop, m.values[0].type_).any(),
                C2F(mGop, m.values[0].count).any()
            })
            .withSetter(GopSetter)
            .build());

    addParameter(
            DefineParam(mFrameRate, C2_PARAMKEY_FRAME_RATE)
            .withDefault(new C2StreamFrameRateInfo::output(0u, 30.))
            .withFields({C2F(mFrameRate, value).greaterThan(0.)})
            .withSetter(Setter<decltype(*mFrameRate)>::StrictValueWithNoDeps)
            .build());

    addParameter(
            DefineParam(mBitrateMode, C2_PARAMKEY_BITRATE_MODE)
            .withDefault(new C2StreamBitrateModeTuning::output(
                    0u, C2Config::BITRATE_VARIABLE))
            .withFields({C2F(mBitrateMode, value).oneOf({
                    C2Config::BITRATE_CONST,
                    C2Config::BITRATE_VARIABLE,
                    C2Config::BITRATE_IGNORE
            })})
            .withSetter(Setter<decltype(*mBitrateMode)>::StrictValueWithNoDeps)
            .build());

    addParameter(
            DefineParam(mBitrate, C2_PARAMKEY_BITRATE)
            .withDefault(new C2StreamBitrateInfo::output(0u, 8000000))
            .withFields({C2F(mBitrate, value).inRange(4096, 100000000)})
            .withSetter(BitrateSetter)
            .build());

    addParameter(
            DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
            .withDefault(new C2StreamProfileLevelInfo::output(
                    0u, PROFILE_AVC_CONSTRAINED_BASELINE, LEVEL_AVC_4_1))
            .withFields({
                C2F(mProfileLevel, profile).oneOf({
                    PROFILE_AVC_BASELINE,
                    PROFILE_AVC_CONSTRAINED_BASELINE,
                    PROFILE_AVC_MAIN,
                    PROFILE_AVC_HIGH,
                }),
                C2F(mProfileLevel, level).oneOf({
                    LEVEL_AVC_1, LEVEL_AVC_1B, LEVEL_AVC_1_1, LEVEL_AVC_1_2,
                    LEVEL_AVC_1_3, LEVEL_AVC_2, LEVEL_AVC_2_1, LEVEL_AVC_2_2,
                    LEVEL_AVC_3, LEVEL_AVC_3_1, LEVEL_AVC_3_2, LEVEL_AVC_4,
                    LEVEL_AVC_4_1, LEVEL_AVC_4_2, LEVEL_AVC_5, LEVEL_AVC_5_1,
                    LEVEL_AVC_5_2,
                }),
            })
            .withSetter(ProfileLevelSetter)
            .build());

    addParameter(
            DefineParam(mRequestSync, C2_PARAMKEY_REQUEST_SYNC_FRAME)
            .withDefault(new C2StreamRequestSyncFrameTuning::output(0u, C2_FALSE))
            .withFields({C2F(mRequestSync, value).oneOf({ C2_FALSE, C2_TRUE }) })
            .withSetter(Setter<decltype(*mRequestSync)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
            DefineParam(mSyncFramePeriod, C2_PARAMKEY_SYNC_FRAME_INTERVAL)
            .withDefault(new C2StreamSyncFrameIntervalTuning::output(0u, 1000000))
            .withFields({C2F(mSyncFramePeriod, value).any()})
            .withSetter(Setter<decltype(*mSyncFramePeriod)>::StrictValueWithNoDeps)
            .build());

    addParameter(
            DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
            .withDefault(new C2StreamColorAspectsInfo::input(
                    0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                    C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
            .withFields({
                C2F(mColorAspects, range).inRange(
                        C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                C2F(mColorAspects, primaries).inRange(
                        C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                C2F(mColorAspects, transfer).inRange(
                        C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                C2F(mColorAspects, matrix).inRange(
                        C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER)
            })
            .withSetter(ColorAspectsSetter)
            .build());
}

C2R C2FFMPEGVideoEncodeInterface::SizeSetter(
        bool mayBlock,
        const C2P<C2StreamPictureSizeInfo::input> &oldMe,
        C2P<C2StreamPictureSizeInfo::input> &me) {
    (void)mayBlock;
    C2R res = C2R::Ok();
    if (!me.F(me.v.width).supportsAtAll(me.v.width)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.width)));
        me.set().width = oldMe.v.width;
    }
    if (!me.F(me.v.height).supportsAtAll(me.v.height)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.height)));
        me.set().height = oldMe.v.height;
    }
    return res;
}

C2R C2FFMPEGVideoEncodeInterface::BitrateSetter(
        bool mayBlock, C2P<C2StreamBitrateInfo::output> &me) {
    (void)mayBlock;
    if (me.v.value < 4096) {
        me.set().value = 4096;
    }
    return C2R::Ok();
}

C2R C2FFMPEGVideoEncodeInterface::GopSetter(
        bool mayBlock, C2P<C2StreamGopTuning::output> &me) {
    (void)mayBlock;
    (void)me;
    return C2R::Ok();
}

C2R C2FFMPEGVideoEncodeInterface::ProfileLevelSetter(
        bool mayBlock, C2P<C2StreamProfileLevelInfo::output> &me) {
    (void)mayBlock;
    (void)me;
    return C2R::Ok();
}

C2R C2FFMPEGVideoEncodeInterface::ColorAspectsSetter(
        bool mayBlock, C2P<C2StreamColorAspectsInfo::input> &me) {
    (void)mayBlock;
    (void)me;
    return C2R::Ok();
}

}  // namespace android
