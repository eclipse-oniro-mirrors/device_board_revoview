/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef HOS_CAMERA_UVC_AVC_BATCH_H
#define HOS_CAMERA_UVC_AVC_BATCH_H

#include <cstdint>
#include <memory>

#include "uvc_frame_layout.h"

namespace OHOS::Camera::Uvc {

class AvcBatch {
public:
    enum class Result { WAITING, READY, FAILED };

    // Create a two-slot encoder at the requested frames/s, bits/s and keyframe interval in frames.
    // A null result lets the caller fall back to the single-frame wrapper.
    static std::unique_ptr<AvcBatch> Create(FrameSize size, uint32_t fps, uint32_t bitrate, uint32_t gop);
    virtual ~AvcBatch() = default;
    AvcBatch(const AvcBatch&) = delete;
    AvcBatch& operator=(const AvcBatch&) = delete;
    AvcBatch(AvcBatch&&) = delete;
    AvcBatch& operator=(AvcBatch&&) = delete;

    // Submit packed NV21 with a monotonic timestamp in nanoseconds. READY replaces the input with
    // a previously submitted picture and its timestamp. WAITING consumes the frame without output.
    virtual Result Encode(IBuffer& buffer, uint64_t pts) = 0;

protected:
    AvcBatch() = default;
};

} // namespace OHOS::Camera::Uvc
#endif // HOS_CAMERA_UVC_AVC_BATCH_H
