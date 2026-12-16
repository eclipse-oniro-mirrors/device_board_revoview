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

#ifndef HOS_CAMERA_UVC_VIDEO_BUFFERS_H
#define HOS_CAMERA_UVC_VIDEO_BUFFERS_H

#include <cstddef>
#include <cstdint>
#include <dlfcn.h>
#include <securec.h>

#include "uvc_decode_node.h"

namespace OHOS::Camera::Uvc {

// Resolve a required entry point using the vendor API declaration at the call site.
template <typename Function>
bool LoadVideoSymbol(void* library, const char* name, Function& function)
{
    function = reinterpret_cast<Function>(dlsym(library, name));
    if (function == nullptr) {
        CAMERA_LOGE("Missing UVC codec symbol %{public}s", name);
        return false;
    }
    return true;
}

struct IovaBuffer {
    DmaBuffer dma;
    unsigned long iova = 0;
    size_t mappedSize = 0;

    // Release the mapping once, before closing its DMA fd. A failed unmap must abort replacement.
    template <typename Handle, typename Api>
    bool Reset(Handle& handle, const Api& api, bool lock)
    {
        const int result = iova != 0 ? api.unmap(&handle, iova, mappedSize, lock) : 0;
        if (result != 0) {
            CAMERA_LOGE("UVC codec IOVA release failed: %{public}d", result);
        }
        iova = 0;
        mappedSize = 0;
        dma.Reset();
        return result == 0;
    }

    // Reuse a sufficiently large mapping. Library callbacks already holding the vendor lock pass false.
    template <typename Handle, typename Api>
    bool Reserve(size_t size, Handle& handle, const Api& api, bool lock)
    {
        if (size == 0) {
            return false;
        }
        if (iova != 0 && dma.Capacity() >= size && mappedSize >= size) {
            return true;
        }
        if (!Reset(handle, api, lock) || !dma.Reserve(size, "/dev/dma_heap/system-uncached")) {
            return false;
        }
        unsigned long address = 0;
        size_t length = 0;
        if (api.map(&handle, dma.FileDescriptor(), &address, &length, lock) != 0) {
            dma.Reset();
            return false;
        }
        iova = address;
        mappedSize = length;
        if (iova == 0 || mappedSize < size) {
            Reset(handle, api, lock);
            return false;
        }
        return true;
    }
};

struct DecodedPictureLayout {
    FrameSize image {};
    FrameSize coded {};
    uint32_t left = 0;
    uint32_t top = 0;

    // Check both planes and the even crop origin before exposing the reconstruction buffer.
    bool Fits(size_t capacity) const
    {
        return coded.Fits420(capacity) && image.Fits420(capacity) &&
            left % 2 == 0 && top % 2 == 0 && left <= coded.width && top <= coded.height &&
            image.width <= coded.width - left && image.height <= coded.height - top;
    }

    // The decoder validates this layout against the backing buffer before queueing a picture.
    bool CopyTo(const uint8_t* src, DecodeTarget& frame) const
    {
        if (!image.Fits420(frame.capacity)) {
            return false;
        }
        if (left == 0 && top == 0) {
            return CopyVideoFrame(src, {image, coded.width, coded.height, false}, frame);
        }

        const auto* luma = src + static_cast<size_t>(top) * coded.width + left;
        const auto* chroma = src + coded.Pixels() + static_cast<size_t>(top / 2) * coded.width + left;
        for (uint32_t y = 0; y < image.height; ++y) {
            if (memcpy_s(frame.address + static_cast<size_t>(y) * image.width, image.width,
                luma + static_cast<size_t>(y) * coded.width, image.width) != EOK) {
                return false;
            }
        }
        auto* targetChroma = frame.address + image.Pixels();
        for (uint32_t y = 0; y < image.height / 2; ++y) {
            SwapUvPairs(chroma + static_cast<size_t>(y) * coded.width,
                targetChroma + static_cast<size_t>(y) * image.width, image.width);
        }
        frame.size = image;
        return true;
    }
};

} // namespace OHOS::Camera::Uvc
#endif // HOS_CAMERA_UVC_VIDEO_BUFFERS_H
