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

#ifndef HOS_CAMERA_UVC_HEVC_DECODER_H
#define HOS_CAMERA_UVC_HEVC_DECODER_H

#include <cstdint>
#include <memory>

namespace OHOS::Camera::Uvc {

struct DecodeTarget;
enum class DecodeResult;

class HevcDecoder {
public:
    // Hardware is acquired lazily on the first input packet.
    HevcDecoder();
    // Release all per-stream DMA mappings and the vendor decoder instance.
    ~HevcDecoder();
    // Decode size bytes of Annex B data in frame. READY replaces the input with packed NV21.
    // pts is in microseconds. WAITING preserves the capture request until a picture is available.
    DecodeResult Decode(int32_t size, int64_t pts, DecodeTarget& frame);
    // Drop pending pictures and allow initialization to be retried on the next stream.
    void Reset();

private:
    class Decoder;
    std::unique_ptr<Decoder> decoder_;
    bool initFailed_ = false;
};

} // namespace OHOS::Camera::Uvc
#endif // HOS_CAMERA_UVC_HEVC_DECODER_H
