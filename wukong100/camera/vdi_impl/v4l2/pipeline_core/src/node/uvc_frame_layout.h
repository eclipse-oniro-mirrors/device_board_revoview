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

#ifndef HOS_CAMERA_UVC_FRAME_LAYOUT_H
#define HOS_CAMERA_UVC_FRAME_LAYOUT_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace OHOS::Camera {
class IBuffer;
class INode;
inline constexpr char UVC_DECODE_NODE_NAME[] = "UvcDecode";
namespace Uvc {

struct FrameSize {
    uint32_t width = 0;
    uint32_t height = 0;

    // Use pixel and byte counts only after validating the dimensions with Fits420.
    size_t Pixels() const;
    // Return the packed YUV420 length without row padding.
    size_t Bytes420() const;
    // Require positive even dimensions and a payload representable by the signed frame size.
    bool Fits420(size_t capacity) const;
};

struct Yuv420Layout {
    FrameSize size {};
    uint32_t stride = 0;
    uint32_t sliceHeight = 0;
    bool nv21 = false;

    // The interleaved chroma plane starts after all allocated luma rows.
    size_t ChromaOffset() const;
    // Check the last visible chroma byte against the supplied allocation size.
    bool Fits(size_t capacity) const;
    // A packed frame has no row or slice padding.
    bool IsPacked() const;
};

// Swap an even number of interleaved chroma bytes. In-place operation is supported.
void SwapUvPairs(const uint8_t* source, uint8_t* destination, size_t size);
// Convert packed NV21 to the requested output layout. Scratch is reused for in-place scaling.
bool PrepareFrameOutput(IBuffer& buffer, std::vector<uint8_t>& scratch);
// Estimate fps from recent dequeue timestamps. Return zero when no estimate is available.
uint32_t CaptureFrameRate(INode& source);

} // namespace Uvc
} // namespace OHOS::Camera
#endif // HOS_CAMERA_UVC_FRAME_LAYOUT_H
