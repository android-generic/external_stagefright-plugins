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

#ifndef C2_FFMPEG_VIDEO_ENCODE_INTERFACE_H
#define C2_FFMPEG_VIDEO_ENCODE_INTERFACE_H

#include <SimpleC2Interface.h>
#include "C2FFMPEGCommon.h"

namespace android {

class C2FFMPEGVideoEncodeInterface : public SimpleInterface<void>::BaseParams {
public:
    explicit C2FFMPEGVideoEncodeInterface(
            const C2FFMPEGComponentInfo* componentInfo,
            const std::shared_ptr<C2ReflectorHelper>& helper);

    uint32_t getWidth() const { return mSize->width; }
    uint32_t getHeight() const { return mSize->height; }
    uint32_t getBitrate() const { return mBitrate->value; }
    float getFrameRate() const { return mFrameRate->value; }
    int64_t getSyncFramePeriod() const { return mSyncFramePeriod->value; }
    bool requestSync() const { return mRequestSync->value == C2_TRUE; }

private:
    static C2R SizeSetter(bool mayBlock,
            const C2P<C2StreamPictureSizeInfo::input> &oldMe,
            C2P<C2StreamPictureSizeInfo::input> &me);
    static C2R BitrateSetter(bool mayBlock, C2P<C2StreamBitrateInfo::output> &me);
    static C2R GopSetter(bool mayBlock, C2P<C2StreamGopTuning::output> &me);
    static C2R ProfileLevelSetter(bool mayBlock, C2P<C2StreamProfileLevelInfo::output> &me);
    static C2R ColorAspectsSetter(bool mayBlock, C2P<C2StreamColorAspectsInfo::input> &me);

    std::shared_ptr<C2StreamUsageTuning::input> mInputUsage;
    std::shared_ptr<C2StreamPictureSizeInfo::input> mSize;
    std::shared_ptr<C2StreamGopTuning::output> mGop;
    std::shared_ptr<C2StreamFrameRateInfo::output> mFrameRate;
    std::shared_ptr<C2StreamBitrateModeTuning::output> mBitrateMode;
    std::shared_ptr<C2StreamBitrateInfo::output> mBitrate;
    std::shared_ptr<C2StreamProfileLevelInfo::output> mProfileLevel;
    std::shared_ptr<C2StreamRequestSyncFrameTuning::output> mRequestSync;
    std::shared_ptr<C2StreamSyncFrameIntervalTuning::output> mSyncFramePeriod;
    std::shared_ptr<C2StreamColorAspectsInfo::input> mColorAspects;
};

}  // namespace android

#endif  // C2_FFMPEG_VIDEO_ENCODE_INTERFACE_H
