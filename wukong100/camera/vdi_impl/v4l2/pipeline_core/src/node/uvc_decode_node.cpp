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

#include "uvc_decode_node.h"

#include <algorithm>
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>
#include <securec.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace OHOS::Camera {
namespace {
constexpr int64_t NANOSECONDS_PER_MICROSECOND = 1000;
} // namespace

namespace Uvc {

size_t FrameSize::Pixels() const
{
    return static_cast<size_t>(width) * height;
}

size_t FrameSize::Bytes420() const
{
    const size_t pixels = Pixels();
    return pixels + pixels / 2;
}

bool FrameSize::Fits420(size_t capacity) const
{
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    if (width == 0 || height == 0 || width % 2 != 0 || height % 2 != 0 || pixels > INT32_MAX) {
        return false;
    }
    const uint64_t bytes = pixels + pixels / 2;
    return bytes <= INT32_MAX && bytes <= capacity;
}

size_t Yuv420Layout::ChromaOffset() const
{
    return static_cast<size_t>(stride) * sliceHeight;
}

bool Yuv420Layout::Fits(size_t capacity) const
{
    if (!size.Fits420(capacity) || stride < size.width || sliceHeight < size.height) {
        return false;
    }
    const uint64_t lastRow = static_cast<uint64_t>(sliceHeight) + size.height / 2 - 1;
    return lastRow <= (capacity - size.width) / stride;
}

bool Yuv420Layout::IsPacked() const
{
    return stride == size.width && sliceHeight == size.height;
}

void SwapUvPairs(const uint8_t* source, uint8_t* destination, size_t size)
{
    size_t offset = 0;
#if defined(__ARM_NEON)
    constexpr size_t blockSize = sizeof(uint8x16_t);
    for (; size - offset >= blockSize; offset += blockSize) {
        const auto chroma = vld1q_u8(source + offset);
        vst1q_u8(destination + offset, vrev16q_u8(chroma));
    }
#endif
    for (; offset + 1 < size; offset += 2) {
        const auto first = source[offset];
        destination[offset] = source[offset + 1];
        destination[offset + 1] = first;
    }
}

namespace {
constexpr uint8_t JPEG_NV21_ENDIAN = 2;

Yuv420Layout Packed420(const FrameSize& size, bool nv21)
{
    return { size, size.width, size.height, nv21 };
}

bool CopyLuma(const uint8_t* src, const Yuv420Layout& from, uint8_t* dst, const Yuv420Layout& to)
{
    for (uint32_t y = 0; y < to.size.height; ++y) {
        const auto* row = src + static_cast<size_t>(y) * from.size.height / to.size.height * from.stride;
        auto* out = dst + static_cast<size_t>(y) * to.stride;
        if (from.size.width == to.size.width) {
            if (memcpy_s(out, to.size.width, row, to.size.width) != EOK) {
                return false;
            }
            continue;
        }
        for (uint32_t x = 0; x < to.size.width; ++x) {
            out[x] = row[static_cast<size_t>(x) * from.size.width / to.size.width];
        }
    }
    return true;
}

bool CopyChroma(const uint8_t* src, const Yuv420Layout& from, uint8_t* dst, const Yuv420Layout& to)
{
    src += from.ChromaOffset();
    dst += to.ChromaOffset();
    const size_t swap = from.nv21 != to.nv21 ? 1 : 0;
    const bool sameWidth = from.size.width == to.size.width;
    for (uint32_t y = 0; y < to.size.height / 2; ++y) {
        const auto* row = src + static_cast<size_t>(y) * from.size.height / to.size.height * from.stride;
        auto* out = dst + static_cast<size_t>(y) * to.stride;
        if (sameWidth && swap == 0) {
            if (memcpy_s(out, to.size.width, row, to.size.width) != EOK) {
                return false;
            }
            continue;
        }
        if (sameWidth) {
            SwapUvPairs(row, out, to.size.width);
            continue;
        }
        for (uint32_t x = 0; x < to.size.width; x += 2) {
            const size_t offset = (static_cast<size_t>(x) * from.size.width / to.size.width) & ~static_cast<size_t>(1);
            out[x] = row[offset + swap];
            out[x + 1] = row[offset + 1 - swap];
        }
    }
    return true;
}

// Callers validate both layouts against their backing buffers.
bool Copy420(const uint8_t* src, const Yuv420Layout& from, uint8_t* dst, const Yuv420Layout& to)
{
    if (from.IsPacked() && to.IsPacked() && from.size.width == to.size.width && from.size.height == to.size.height) {
        if (from.nv21 == to.nv21) {
            return memcpy_s(dst, to.size.Bytes420(), src, from.size.Bytes420()) == EOK;
        }
        const auto pixels = from.size.Pixels();
        if (memcpy_s(dst, pixels, src, pixels) != EOK) {
            return false;
        }
        SwapUvPairs(src + pixels, dst + pixels, pixels / 2);
        return true;
    }
    return CopyLuma(src, from, dst, to) && CopyChroma(src, from, dst, to);
}

void SwapChroma(uint8_t* data, const FrameSize& size)
{
    const auto pixels = size.Pixels();
    SwapUvPairs(data + pixels, data + pixels, pixels / 2);
}

bool ConvertYuyv(DecodeTarget& frame, size_t bytesUsed, std::vector<uint8_t>& chroma)
{
    const size_t pixels = frame.size.Pixels();
    if (pixels > bytesUsed / 2) {
        return false;
    }
    // Save chroma before compacting luma in-place over the packed input.
    chroma.resize(pixels / 2);
    auto* vu = chroma.data();
    const size_t stride = static_cast<size_t>(frame.size.width) * 2;
    for (uint32_t y = 0; y < frame.size.height; y += 2) {
        const auto* row = frame.address + static_cast<size_t>(y) * stride;
        const auto* next = row + stride;
        for (size_t x = 0; x < stride; x += 4) {
            *vu++ = static_cast<uint8_t>((row[x + 3] + next[x + 3] + 1) / 2);
            *vu++ = static_cast<uint8_t>((row[x + 1] + next[x + 1] + 1) / 2);
        }
    }
    for (size_t y = 0; y < pixels; ++y) {
        frame.address[y] = frame.address[y * 2];
    }
    return memcpy_s(frame.address + pixels, chroma.size(), chroma.data(), chroma.size()) == EOK;
}

} // namespace

bool CopyVideoFrame(const uint8_t* address, const Yuv420Layout& layout, DecodeTarget& frame)
{
    if (address == nullptr || frame.address == nullptr || !layout.size.Fits420(frame.capacity) ||
        !Copy420(address, layout, frame.address, Packed420(layout.size, true))) {
        return false;
    }
    frame.size = layout.size;
    return true;
}

DmaBuffer::~DmaBuffer()
{
    Reset();
}

bool DmaBuffer::Reserve(size_t size, const char* heapPath)
{
    if (size == 0 || heapPath == nullptr) {
        return false;
    }
    if (size_ >= size) {
        return true;
    }
    Reset();
    const int heap = open(heapPath, O_RDONLY | O_CLOEXEC);
    if (heap < 0) {
        return false;
    }
    dma_heap_allocation_data allocation {};
    allocation.len = size;
    allocation.fd_flags = O_RDWR | O_CLOEXEC;
    const int result = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &allocation);
    if (close(heap) != 0) {
        CAMERA_LOGW("Failed to close DMA heap, errno=%{public}d", errno);
    }
    if (result != 0) {
        return false;
    }
    fd_ = static_cast<int>(allocation.fd);
    void* map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (map == MAP_FAILED) {
        Reset();
        return false;
    }
    addr_ = static_cast<uint8_t*>(map);
    size_ = size;
    return true;
}

bool DmaBuffer::Sync(uint64_t flags) const
{
    dma_buf_sync sync { flags };
    constexpr int maxAttempts = 3;
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        if (ioctl(fd_, DMA_BUF_IOCTL_SYNC, &sync) == 0) {
            return true;
        }
        if (errno != EINTR && errno != EAGAIN) {
            break;
        }
    }
    return false;
}

void DmaBuffer::SetFrame(yuvbuf_frm& frame, uint32_t size) const
{
    frame.addr_vir.addr_y = reinterpret_cast<jpg_uint>(addr_);
    frame.fd = static_cast<uint32_t>(fd_);
    frame.buf_size = size;
}

uint8_t* DmaBuffer::Address() const
{
    return addr_;
}

int DmaBuffer::FileDescriptor() const
{
    return fd_;
}

size_t DmaBuffer::Capacity() const
{
    return size_;
}

void DmaBuffer::Reset()
{
    if (addr_ != nullptr) {
        if (munmap(addr_, size_) != 0) {
            CAMERA_LOGW("Failed to unmap DMA buffer, errno=%{public}d", errno);
        }
        addr_ = nullptr;
        size_ = 0;
    }
    if (fd_ >= 0) {
        if (close(fd_) != 0) {
            CAMERA_LOGW("Failed to close DMA buffer, errno=%{public}d", errno);
        }
        fd_ = -1;
    }
}

JpegDecoder::~JpegDecoder()
{
    Reset();
}

bool JpegDecoder::Decode(size_t size, DecodeTarget& frame)
{
    if (turbo_ == nullptr) {
        turbo_ = tjInitDecompress();
    }
    int jpegWidth = 0;
    int jpegHeight = 0;
    int subsampling = 0;
    int colorspace = 0;
    if (turbo_ == nullptr || tjDecompressHeader3(turbo_, frame.address, size, &jpegWidth, &jpegHeight,
        &subsampling, &colorspace) != 0 || jpegWidth != static_cast<int>(frame.size.width) ||
        jpegHeight != static_cast<int>(frame.size.height) || colorspace != TJCS_YCbCr) {
        return false;
    }
    if ((subsampling == TJSAMP_420 || subsampling == TJSAMP_422) && !hardwareFailed_) {
        if (DecodeHardware(size, frame)) {
            return CopyHardwareOutput(frame);
        }
        CAMERA_LOGW("UVC JPEG hardware decode unavailable for this stream, using TurboJPEG");
        CloseHardware();
        hardwareFailed_ = true;
    }
    return DecodeSoftware(size, subsampling, frame);
}

void JpegDecoder::Reset()
{
    CloseHardware();
    hardwareFailed_ = false;
    if (turbo_ != nullptr) {
        if (tjDestroy(turbo_) != 0) {
            CAMERA_LOGW("Failed to destroy UVC TurboJPEG decoder");
        }
        turbo_ = nullptr;
    }
    planes_.clear();
}

bool JpegDecoder::OpenHardware()
{
    if (jpegLibrary_ != nullptr) {
        return true;
    }
    jpegLibrary_ = dlopen("libjpeg_hw_sprd.z.so", RTLD_NOW | RTLD_LOCAL);
    if (jpegLibrary_ == nullptr) {
        return false;
    }
    auto init = reinterpret_cast<decltype(&sprd_jpeg_init)>(dlsym(jpegLibrary_, "sprd_jpeg_init"));
    decode_ = reinterpret_cast<decltype(&sprd_jpg_decode)>(dlsym(jpegLibrary_, "sprd_jpg_decode"));
    auto deinit = reinterpret_cast<decltype(&sprd_jpeg_deinit)>(dlsym(jpegLibrary_, "sprd_jpeg_deinit"));
    if (init == nullptr || decode_ == nullptr || deinit == nullptr || init(&jpeg_, OnJpegEvent) != 0) {
        CloseHardware();
        return false;
    }
    deinit_ = deinit;
    return true;
}

void JpegDecoder::OnJpegEvent(jpg_jpeg_evt, void*, void*)
{
    // The UVC path uses the synchronous decode result.
}

void JpegDecoder::CloseHardware()
{
    if (deinit_ != nullptr && deinit_(&jpeg_) != 0) {
        CAMERA_LOGW("Failed to deinitialize UVC JPEG decoder");
    }
    if (jpegLibrary_ != nullptr) {
        if (dlclose(jpegLibrary_) != 0) {
            CAMERA_LOGW("Failed to close UVC JPEG library");
        }
        jpegLibrary_ = nullptr;
    }
    decode_ = nullptr;
    deinit_ = nullptr;
    jpeg_ = {};
    input_.Reset();
    output_.Reset();
    temp_.Reset();
}

bool JpegDecoder::DecodeHardware(size_t size, const DecodeTarget& frame)
{
    const size_t pixels = frame.size.Pixels();
    const size_t outputCapacity = pixels * 2;
    if (size > UINT32_MAX || outputCapacity > UINT32_MAX || !OpenHardware() || !input_.Reserve(size) ||
        !output_.Reserve(outputCapacity) || !temp_.Reserve(outputCapacity) ||
        !input_.Sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE)) {
        return false;
    }
    const bool copied = memcpy_s(input_.Address(), size, frame.address, size) == EOK;
    if (!input_.Sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE) || !copied) {
        return false;
    }
    yuvbuf_frm input {};
    input.size = { frame.size.width, frame.size.height };
    input_.SetFrame(input, static_cast<uint32_t>(size));
    yuvbuf_frm output {};
    output.fmt = JPEGENC_YUV_420;
    output.size = input.size;
    output.data_end.y_endian = 1;
    output.data_end.uv_endian = JPEG_NV21_ENDIAN;
    output_.SetFrame(output, static_cast<uint32_t>(outputCapacity));
    output.addr_phy.addr_u = pixels;
    output.addr_vir.addr_u = output.addr_vir.addr_y + pixels;

    jpg_op_mean options {};
    options.slice_height = frame.size.height;
    options.is_sync = 1;
    temp_.SetFrame(options.temp_buf, static_cast<uint32_t>(outputCapacity));

    return decode_(&jpeg_, &input, &output, &options) == 0 &&
        output_.Sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
}

bool JpegDecoder::CopyHardwareOutput(DecodeTarget& frame)
{
    const size_t size = frame.size.Bytes420();
    const bool copied = memcpy_s(frame.address, size, output_.Address(), size) == EOK;
    if (!output_.Sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ)) {
        CAMERA_LOGW("UVC JPEG output synchronization failed");
        CloseHardware();
        hardwareFailed_ = true;
    }
    return copied;
}

bool JpegDecoder::DecodeSoftware(size_t size, int subsampling, DecodeTarget& frame)
{
    constexpr int planeCount = 3;
    // Fits420 and the JPEG header check bound both dimensions to positive int values.
    const int width = static_cast<int>(frame.size.width);
    const int height = static_cast<int>(frame.size.height);
    int strides[planeCount] {};
    int rows[planeCount] {};
    size_t sizes[planeCount] {};
    for (int i = 0; i < planeCount; ++i) {
        strides[i] = tjPlaneWidth(i, width, subsampling);
        rows[i] = tjPlaneHeight(i, height, subsampling);
        if (strides[i] <= 0 || rows[i] <= 0) {
            return false;
        }
        sizes[i] = static_cast<size_t>(strides[i]) * static_cast<size_t>(rows[i]);
    }
    planes_.resize(sizes[0] + sizes[1] + sizes[2]);
    unsigned char* planes[planeCount] {
        planes_.data(), planes_.data() + sizes[0], planes_.data() + sizes[0] + sizes[1]
    };
    if (tjDecompressToYUVPlanes(turbo_, frame.address, size, planes, width, strides, height, 0) != 0) {
        return false;
    }
    const size_t lumaStride = static_cast<size_t>(strides[0]);
    for (size_t y = 0; y < frame.size.height; ++y) {
        if (memcpy_s(frame.address + y * frame.size.width, frame.size.width,
            planes[0] + y * lumaStride, frame.size.width) != EOK) {
            return false;
        }
    }
    auto* vu = frame.address + frame.size.Pixels();
    const size_t chromaWidth = static_cast<size_t>(strides[1]);
    const size_t chromaHeight = static_cast<size_t>(rows[1]);
    for (size_t y = 0; y < frame.size.height / 2; ++y) {
        const size_t row = y * chromaHeight / (frame.size.height / 2);
        for (size_t x = 0; x < frame.size.width; x += 2) {
            const size_t col = x * chromaWidth / frame.size.width;
            *vu++ = planes[2][row * static_cast<size_t>(strides[2]) + col];
            *vu++ = planes[1][row * chromaWidth + col];
        }
    }
    return true;
}

static bool WriteFrame(const uint8_t* src, const Yuv420Layout& from,
    uint8_t* dst, const Yuv420Layout& to, std::vector<uint8_t>& scratch)
{
    if (src != dst) {
        return Copy420(src, from, dst, to);
    }
    if (to.IsPacked() && from.size.width == to.size.width && from.size.height == to.size.height) {
        if (from.nv21 != to.nv21) {
            SwapChroma(dst, to.size);
        }
        return true;
    }
    scratch.assign(src, src + from.size.Bytes420());
    return Copy420(scratch.data(), from, dst, to);
}

bool PrepareFrameOutput(IBuffer& buffer, std::vector<uint8_t>& scratch)
{
    const auto* src = static_cast<const uint8_t*>(buffer.GetVirAddress());
    const auto from = Packed420({ buffer.GetCurWidth(), buffer.GetCurHeight() }, true);
    const FrameSize size { buffer.GetWidth(), buffer.GetHeight() };
    if (src == nullptr || buffer.GetCurFormat() != CAMERA_FORMAT_YCRCB_420_SP ||
        !from.Fits(buffer.GetSize()) || !size.Fits420(buffer.GetSize())) {
        return false;
    }
    const bool encoded = buffer.GetEncodeType() != CAMERA_ENCODE_NULL;
    const int32_t format = buffer.GetFormat();
    if (!encoded && format != CAMERA_FORMAT_YCBCR_420_SP && format != CAMERA_FORMAT_YCRCB_420_SP) {
        return false;
    }
    const bool nv21 = encoded || format == CAMERA_FORMAT_YCRCB_420_SP;
    auto* surface = static_cast<uint8_t*>(buffer.GetSuffaceBufferAddr());
    const Yuv420Layout surfaceLayout { size, buffer.GetStride(), size.height, nv21 };
    const bool useSurface = !encoded && surface != nullptr && surfaceLayout.Fits(buffer.GetSuffaceBufferSize());
    auto* dst = useSurface ? surface : static_cast<uint8_t*>(buffer.GetVirAddress());
    const auto to = useSurface ? surfaceLayout : Packed420(size, nv21);
    if (!WriteFrame(src, from, dst, to, scratch)) {
        return false;
    }

    buffer.SetCurWidth(size.width);
    buffer.SetCurHeight(size.height);
    buffer.SetCurFormat(nv21 ? CAMERA_FORMAT_YCRCB_420_SP : CAMERA_FORMAT_YCBCR_420_SP);
    buffer.SetEsFrameSize(static_cast<int32_t>(size.Bytes420()));
    buffer.SetIsValidDataInSurfaceBuffer(useSurface);
    return true;
}

uint32_t CaptureFrameRate(INode& source)
{
    if (source.GetName().rfind(std::string(UVC_DECODE_NODE_NAME) + "#", 0) != 0) {
        return 0;
    }
    auto& decode = static_cast<UvcDecodeNode&>(source);
    std::lock_guard<std::mutex> lock(decode.mutex_);
    if (!decode.running_) {
        return 0;
    }
    // Ignore isolated long intervals when a frame was late or lost before the fork.
    const auto& times = decode.timestamps_;
    std::array<uint64_t, UvcDecodeNode::TIMESTAMP_COUNT - 1> intervals {};
    size_t count = 0;
    for (size_t i = 1; i < times.size(); ++i) {
        const size_t index = (decode.nextTimestamp_ + i) % times.size();
        const uint64_t prev = times[(index + times.size() - 1) % times.size()];
        if (prev != 0 && times[index] > prev) {
            intervals[count++] = times[index] - prev;
        }
    }
    if (count == 0) {
        return 0;
    }
    std::sort(intervals.begin(), intervals.begin() + count);
    const uint64_t period = intervals[count / 2];
    constexpr uint64_t nsPerSecond = 1000000000;
    return static_cast<uint32_t>((nsPerSecond + period / 2) / period);
}

} // namespace Uvc

RetCode UvcDecodeNode::Start(const int32_t streamId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const RetCode result = NodeBase::Start(streamId);
    if (result != RC_OK) {
        return result;
    }
    const auto ports = GetOutPorts();
    outputToPreview_ = std::any_of(ports.begin(), ports.end(), [](const auto& port) {
        const auto peer = port != nullptr ? port->Peer() : nullptr;
        const auto node = peer != nullptr ? peer->GetNode() : nullptr;
        return node != nullptr && node->GetType() == "preview";
    });
    timestamps_.fill(0);
    nextTimestamp_ = 0;
    running_ = true;
    return RC_OK;
}

RetCode UvcDecodeNode::Flush(const int32_t streamId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    timestamps_.fill(0);
    nextTimestamp_ = 0;
    captures_.clear();
    avc_.Reset();
    hevc_.Reset();
    jpeg_.Reset();
    return NodeBase::Flush(streamId);
}

RetCode UvcDecodeNode::Stop(const int32_t streamId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
    captures_.clear();
    avc_.Reset();
    hevc_.Reset();
    jpeg_.Reset();
    return NodeBase::Stop(streamId);
}

RetCode UvcDecodeNode::Capture(const int32_t streamId, const int32_t captureId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const RetCode result = NodeBase::Capture(streamId, captureId);
    if (result == RC_OK) {
        captures_.push_back(captureId);
    }
    return result;
}

void UvcDecodeNode::DeliverBuffer(std::shared_ptr<IBuffer>& buffer)
{
    if (buffer == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Process(*buffer);
        if (outputToPreview_ && buffer->GetBufferStatus() == CAMERA_BUFFER_STATUS_OK &&
            !Uvc::PrepareFrameOutput(*buffer, outputScratch_)) {
            buffer->SetBufferStatus(CAMERA_BUFFER_STATUS_DROP);
        }
    }
    NodeBase::DeliverBuffer(buffer);
}

void UvcDecodeNode::Process(IBuffer& buffer)
{
    const auto fourcc = static_cast<uint32_t>(buffer.GetCurFormat());
    const bool video = fourcc == V4L2_PIX_FMT_H264 || fourcc == V4L2_PIX_FMT_HEVC;
    if (!running_ || (captures_.empty() && !video)) {
        buffer.SetBufferStatus(CAMERA_BUFFER_STATUS_INVALID);
        return;
    }
    // Use DQBUF time before decoding and forking. The recording branch can already be dropping frames.
    if (buffer.GetBufferStatus() == CAMERA_BUFFER_STATUS_OK) {
        const auto timestamp = buffer.GetTimestamp();
        const auto previous = timestamps_[(nextTimestamp_ + timestamps_.size() - 1) % timestamps_.size()];
        if (timestamp <= previous) {
            timestamps_.fill(0);
        }
        timestamps_[nextTimestamp_] = timestamp;
        nextTimestamp_ = (nextTimestamp_ + 1) % timestamps_.size();
    }
    const auto result = buffer.GetBufferStatus() == CAMERA_BUFFER_STATUS_OK ?
        Decode(buffer, fourcc) : Uvc::DecodeResult::FAILED;
    if (result == Uvc::DecodeResult::WAITING || captures_.empty()) {
        buffer.SetBufferStatus(CAMERA_BUFFER_STATUS_INVALID);
        return;
    }
    buffer.SetCaptureId(captures_.front());
    captures_.pop_front();
    if (result == Uvc::DecodeResult::FAILED) {
        buffer.SetBufferStatus(CAMERA_BUFFER_STATUS_DROP);
    }
}

Uvc::DecodeResult UvcDecodeNode::Decode(IBuffer& buffer, uint32_t fourcc)
{
    Uvc::DecodeTarget frame { static_cast<uint8_t*>(buffer.GetVirAddress()), buffer.GetSize(),
        { buffer.GetCurWidth(), buffer.GetCurHeight() } };
    const int32_t bytesUsed = buffer.GetEsFrameInfo().size;
    if (frame.address == nullptr || !frame.size.Fits420(frame.capacity) ||
        bytesUsed <= 0 || static_cast<size_t>(bytesUsed) > frame.capacity) {
        return Uvc::DecodeResult::FAILED;
    }
    const auto result = Convert(fourcc, bytesUsed,
        static_cast<int64_t>(buffer.GetTimestamp() / NANOSECONDS_PER_MICROSECOND), frame);
    if (result != Uvc::DecodeResult::READY) {
        return result;
    }
    buffer.SetCurFormat(CAMERA_FORMAT_YCRCB_420_SP);
    buffer.SetCurWidth(frame.size.width);
    buffer.SetCurHeight(frame.size.height);
    buffer.SetEsFrameSize(static_cast<int32_t>(frame.size.Bytes420()));
    buffer.SetIsValidDataInSurfaceBuffer(false);
    if (frame.timestampUs > 0) {
        buffer.SetTimestamp(static_cast<uint64_t>(frame.timestampUs) * NANOSECONDS_PER_MICROSECOND);
    }
    return Uvc::DecodeResult::READY;
}

Uvc::DecodeResult UvcDecodeNode::Convert(uint32_t fourcc, int32_t bytesUsed, int64_t pts, Uvc::DecodeTarget& frame)
{
    const auto size = static_cast<size_t>(bytesUsed);
    switch (fourcc) {
        case V4L2_PIX_FMT_MJPEG:
            return jpeg_.Decode(size, frame) ? Uvc::DecodeResult::READY : Uvc::DecodeResult::FAILED;
        case V4L2_PIX_FMT_H264:
            return avc_.Decode(bytesUsed, pts, frame);
        case V4L2_PIX_FMT_HEVC:
            return hevc_.Decode(bytesUsed, pts, frame);
        case V4L2_PIX_FMT_NV12:
            if (size < frame.size.Bytes420()) {
                return Uvc::DecodeResult::FAILED;
            }
            Uvc::SwapChroma(frame.address, frame.size);
            return Uvc::DecodeResult::READY;
        case V4L2_PIX_FMT_YUYV:
            return Uvc::ConvertYuyv(frame, size, yuyvChroma_) ? Uvc::DecodeResult::READY : Uvc::DecodeResult::FAILED;
        default:
            return Uvc::DecodeResult::FAILED;
    }
}

REGISTERNODE(UvcDecodeNode, {UVC_DECODE_NODE_NAME})
} // namespace OHOS::Camera
