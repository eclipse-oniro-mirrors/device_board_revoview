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

#ifndef HOS_CAMERA_UVC_DECODE_NODE_H
#define HOS_CAMERA_UVC_DECODE_NODE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "node_base.h"
#include "sprd_jpeg_decode_api.h"
#include "turbojpeg.h"
#include "uvc_avc_decoder.h"
#include "uvc_frame_layout.h"
#include "uvc_hevc_decoder.h"

namespace OHOS::Camera {
namespace Uvc {

struct DecodeTarget {
    uint8_t* address = nullptr;
    size_t capacity = 0;
    FrameSize size {};
    int64_t timestampUs = 0;
};

enum class DecodeResult {
    READY,
    WAITING,
    FAILED,
};

// The source layout must fit its backing store. The output is packed NV21.
bool CopyVideoFrame(const uint8_t* address, const Yuv420Layout& layout, DecodeTarget& frame);

class DmaBuffer {
public:
    DmaBuffer() = default;
    ~DmaBuffer();

    DmaBuffer(const DmaBuffer&) = delete;
    DmaBuffer& operator=(const DmaBuffer&) = delete;

    // A larger request invalidates any borrowed address and fd. Zero-length requests fail.
    bool Reserve(size_t size, const char* heapPath = "/dev/dma_heap/system");
    // Bracket CPU access with matching DMA_BUF_SYNC_START and DMA_BUF_SYNC_END flags.
    bool Sync(uint64_t flags) const;
    // Populate the vendor descriptor for at most Capacity() bytes without transferring ownership.
    void SetFrame(yuvbuf_frm& frame, uint32_t size) const;
    // The CPU mapping remains valid until Reset or reallocation.
    uint8_t* Address() const;
    // Return the borrowed DMA fd, or -1 before allocation.
    int FileDescriptor() const;
    // Return the mapped byte count, excluding any heap alignment padding.
    size_t Capacity() const;
    // Unmap and close the owned buffer. Repeated calls are safe.
    void Reset();

private:
    int fd_ = -1;
    uint8_t* addr_ = nullptr;
    size_t size_ = 0;
};

class JpegDecoder {
public:
    ~JpegDecoder();
    // Decode a size-byte JPEG in place. The caller must also reserve room for the NV21 output.
    bool Decode(size_t size, DecodeTarget& frame);
    // Re-enable hardware probing when the next stream starts.
    void Reset();

private:
    bool OpenHardware();
    static void OnJpegEvent(jpg_jpeg_evt, void*, void*);
    void CloseHardware();
    bool DecodeHardware(size_t size, const DecodeTarget& frame);
    bool CopyHardwareOutput(DecodeTarget& frame);
    bool DecodeSoftware(size_t size, int subsampling, DecodeTarget& frame);

    void* jpegLibrary_ = nullptr;
    JPEG_CODEC_CALLER_T jpeg_ {};
    decltype(&sprd_jpg_decode) decode_ = nullptr;
    decltype(&sprd_jpeg_deinit) deinit_ = nullptr;
    bool hardwareFailed_ = false;
    DmaBuffer input_;
    DmaBuffer output_;
    DmaBuffer temp_;
    tjhandle turbo_ = nullptr;
    std::vector<uint8_t> planes_;
};

} // namespace Uvc

class UvcDecodeNode : public NodeBase {
public:
    using NodeBase::NodeBase;

    // Resolve the preview path and start a new capture timing window.
    RetCode Start(const int32_t streamId) override;
    // Discard pending captures, timing history and decoder state without stopping the stream.
    RetCode Flush(const int32_t streamId) override;
    // Stop accepting frames and release all decoder resources for this stream.
    RetCode Stop(const int32_t streamId) override;
    // Queue successful requests in order. A decoder waiting for a keyframe keeps the request pending.
    RetCode Capture(const int32_t streamId, const int32_t captureId) override;
    // Process the frame under the stream lock, then notify downstream nodes outside the lock.
    void DeliverBuffer(std::shared_ptr<IBuffer>& buffer) override;

private:
    friend uint32_t Uvc::CaptureFrameRate(INode& source);
    void Process(IBuffer& buffer);
    Uvc::DecodeResult Decode(IBuffer& buffer, uint32_t fourcc);
    Uvc::DecodeResult Convert(uint32_t fourcc, int32_t bytesUsed, int64_t pts, Uvc::DecodeTarget& frame);

    std::mutex mutex_;
    bool running_ = false;
    bool outputToPreview_ = false;
    std::deque<int32_t> captures_;
    static constexpr size_t TIMESTAMP_COUNT = 8;
    std::array<uint64_t, TIMESTAMP_COUNT> timestamps_ {};
    size_t nextTimestamp_ = 0;
    Uvc::JpegDecoder jpeg_;
    Uvc::AvcDecoder avc_;
    Uvc::HevcDecoder hevc_;
    std::vector<uint8_t> yuyvChroma_;
    std::vector<uint8_t> outputScratch_;
};

} // namespace OHOS::Camera
#endif // HOS_CAMERA_UVC_DECODE_NODE_H
