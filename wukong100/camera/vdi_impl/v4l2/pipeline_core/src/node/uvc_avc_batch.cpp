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

#include "uvc_avc_batch.h"

#include <array>
#include <cstddef>
#include <dlfcn.h>
#include <linux/dma-buf.h>
#include <new>
#include <securec.h>

#include "avc_enc_api.h"
#include "uvc_video_buffers.h"

namespace OHOS::Camera::Uvc {
namespace {
constexpr char AVC_ENCODER_LIBRARY[] = "libomx_avcenc_hw_sprd.z.so";
constexpr size_t SLOT_COUNT = 2;
constexpr size_t INTERNAL_BYTES = 2 * 1024 * 1024;
constexpr size_t STREAM_BYTES = 4 * 1024 * 1024;
// GetFnum selects both p7885 cores above 60. The actual frame rate is passed to SetConf.
constexpr uint32_t DUAL_SLOT_RATE = 61;
constexpr uint8_t NV21_BIT_DEPTH = 8;
constexpr uint32_t INITIAL_QP = 28;
constexpr uint32_t MS_PER_SECOND = 1000;
constexpr uint64_t NS_PER_MS = 1000000;

struct AvcFunctions {
    FT_H264EncPreInit preInit = nullptr;
    FT_H264EncGetFnum slots = nullptr;
    FT_H264EncInit init = nullptr;
    FT_H264EncGetConf get = nullptr;
    FT_H264EncSetConf set = nullptr;
    FT_H264EncGenHeader header = nullptr;
    FT_H264EncStrmEncode encode = nullptr;
    FT_H264EncRelease release = nullptr;
    FT_H264EncGetIommuStatus iommuStatus = nullptr;
    // The p7885 snake_case exports also take a mapping lock flag.
    int (*map)(AVCHandle*, int, unsigned long*, size_t*, unsigned int) = nullptr;
    int (*unmap)(AVCHandle*, unsigned long, size_t, unsigned int) = nullptr;

    // The p7885 mappings use the same handle as the stream encoder.
    bool LoadMemoryApi(void* library)
    {
        return LoadVideoSymbol(library, "H264Enc_get_IOMMU_status", iommuStatus) &&
            LoadVideoSymbol(library, "H264Enc_get_iova", map) &&
            LoadVideoSymbol(library, "H264Enc_free_iova", unmap);
    }

    // Resolve the configuration and initialization calls before the first submission.
    bool LoadConfigApi(void* library)
    {
        return LoadVideoSymbol(library, "H264EncPreInit", preInit) &&
            LoadVideoSymbol(library, "H264EncGetFnum", slots) &&
            LoadVideoSymbol(library, "H264EncInit", init) &&
            LoadVideoSymbol(library, "H264EncGetConf", get) &&
            LoadVideoSymbol(library, "H264EncSetConf", set);
    }

    // Require all symbols before opening either VPU.
    bool Load(void* library)
    {
        return LoadConfigApi(library) && LoadVideoSymbol(library, "H264EncGenHeader", header) &&
            LoadVideoSymbol(library, "H264EncStrmEncode", encode) &&
            LoadVideoSymbol(library, "H264EncRelease", release) &&
            LoadMemoryApi(library);
    }
};

class BatchEncoder final : public AvcBatch {
public:
    explicit BatchEncoder(FrameSize size) : size_(size) {}
    ~BatchEncoder() override;
    // Allocate both input/output pairs and set up rate control before accepting frames.
    bool Start(uint32_t fps, uint32_t bitrate, uint32_t gop);
    Result Encode(IBuffer& buffer, uint64_t pts) override;

private:
    static int AllocateExtra(void* user, unsigned int bytes, MMCodecBuffer* out);
    bool InitBuffers();
    bool Configure(uint32_t fps, uint32_t bitrate, uint32_t gop);
    bool CopyInput(size_t slot, const IBuffer& buffer);
    bool AppendNal(const MMEncOut& output, size_t slot, IBuffer& buffer, size_t& offset);
    bool PrepareInput(MMEncIn& input) const;
    Result Submit(IBuffer& buffer);
    Result Deliver(size_t slot, IBuffer& buffer, size_t offset);

    const FrameSize size_;
    void* library_ = nullptr;
    AvcFunctions api_ {};
    AVCHandle handle_ {};
    std::unique_ptr<uint8_t[]> internal_;
    IovaBuffer extra_;
    std::array<IovaBuffer, SLOT_COUNT> inputs_;
    std::array<IovaBuffer, SLOT_COUNT> streams_;
    std::array<uint64_t, SLOT_COUNT> pts_ {};
    MMEncOut output_ {};
    uint64_t startPts_ = 0;
    bool firstBatch_ = true;
    bool haveFirst_ = false;
};

BatchEncoder::~BatchEncoder()
{
    // PreInit can leave the first VPU open if opening the second one fails.
    if (handle_.videoEncoderData != nullptr) {
        for (size_t i = 0; i < SLOT_COUNT; ++i) {
            inputs_[i].Reset(handle_, api_, true);
            streams_[i].Reset(handle_, api_, true);
        }
        extra_.Reset(handle_, api_, true);
        if (api_.release(&handle_) != MMENC_OK) {
            CAMERA_LOGE("AVC encoder release failed");
        }
    }
    if (library_ != nullptr && dlclose(library_) != 0) {
        CAMERA_LOGE("AVC encoder library close failed");
    }
}

int BatchEncoder::AllocateExtra(void* user, unsigned int bytes, MMCodecBuffer* out)
{
    auto* self = static_cast<BatchEncoder*>(user);
    if (!self || !out || bytes == 0 || !self->extra_.Reserve(bytes, self->handle_, self->api_, true)) {
        return -1;
    }
    out->commonBufferPtr = self->extra_.dma.Address();
    out->commonBufferPtrPhy = self->extra_.iova;
    out->size = bytes;
    return 0;
}

bool BatchEncoder::InitBuffers()
{
    MMCodecBSBuffer bitstream {};
    bitstream.size = STREAM_BYTES;
    for (size_t i = 0; i < SLOT_COUNT; ++i) {
        if (!inputs_[i].Reserve(size_.Bytes420(), handle_, api_, true) ||
            !streams_[i].Reserve(STREAM_BYTES, handle_, api_, true)) {
            return false;
        }
        bitstream.commonBufferPtr[i] = streams_[i].dma.Address();
        bitstream.commonBufferPtrPhy[i] = streams_[i].iova;
    }
    MMEncVideoInfo video {};
    video.frameWidth = static_cast<int32_t>(size_.width);
    video.frameHeight = static_cast<int32_t>(size_.height);
    video.orgWidth = video.frameWidth;
    video.orgHeight = video.frameHeight;
    video.timeScale = MS_PER_SECOND;
    video.yuvFormat = MMENC_YUV420SP_NV21;
    video.bitDepth = NV21_BIT_DEPTH;
    MMEncCodecPriority priority {};
    return api_.init(&handle_, &bitstream, &video, &priority) == MMENC_OK;
}

bool BatchEncoder::Configure(uint32_t fps, uint32_t bitrate, uint32_t gop)
{
    MMEncConfig config {};
    if (api_.get(&handle_, &config) != MMENC_OK) {
        return false;
    }
    config.rateCtrlEnable = 1;
    config.targetBitRate = bitrate;
    config.frameRate = fps;
    config.pFrames = gop - 1;
    config.vbvBufSize = bitrate / 2;
    config.qpIvop = INITIAL_QP;
    config.qpPvop = INITIAL_QP;
    config.profileAndLevel = 1;

    // Set the scene on both cores first. On p7885 SetConf forces QP 28
    // in dual-slot mode, even with rateCtrlEnable set. GetFnum also selects
    // the active slots, so initialize rate control for one picture at a time
    // and restore the allocated pair before generating headers or encoding.
    auto dualConfig = config;
    return api_.set(&handle_, &dualConfig) == MMENC_OK &&
        api_.slots(&handle_, size_.width, size_.height, fps) == 1 &&
        api_.set(&handle_, &config) == MMENC_OK &&
        api_.slots(&handle_, size_.width, size_.height, DUAL_SLOT_RATE) == SLOT_COUNT;
}

bool BatchEncoder::Start(uint32_t fps, uint32_t bitrate, uint32_t gop)
{
    library_ = dlopen(AVC_ENCODER_LIBRARY, RTLD_NOW | RTLD_LOCAL);
    if (!library_ || !api_.Load(library_)) {
        return false;
    }
    internal_.reset(new (std::nothrow) uint8_t[INTERNAL_BYTES] {});
    if (!internal_) {
        return false;
    }
    handle_.userData = this;
    handle_.vspExtmemcb = AllocateExtra;
    MMCodecBuffer internal {};
    internal.commonBufferPtr = internal_.get();
    internal.size = INTERNAL_BYTES;
    if (api_.preInit(&handle_, &internal) != MMENC_OK) {
        return false;
    }
    return api_.iommuStatus(&handle_) >= 0 &&
        api_.slots(&handle_, size_.width, size_.height, DUAL_SLOT_RATE) == SLOT_COUNT &&
        InitBuffers() && Configure(fps, bitrate, gop);
}

bool BatchEncoder::CopyInput(size_t slot, const IBuffer& buffer)
{
    auto& dma = inputs_[slot].dma;
    if (!dma.Sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE)) {
        return false;
    }
    const auto result = memcpy_s(dma.Address(), dma.Capacity(), buffer.GetVirAddress(), size_.Bytes420());
    return dma.Sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE) && result == EOK;
}

bool BatchEncoder::AppendNal(const MMEncOut& output, size_t slot, IBuffer& buffer, size_t& offset)
{
    constexpr uint8_t startCode[] = {0, 0, 0, 1};
    auto& dma = streams_[slot].dma;
    const auto* source = output.pOutBuf[slot];
    if (!source || output.strmSize[slot] <= static_cast<int32_t>(sizeof(startCode))) {
        return false;
    }
    const size_t length = static_cast<size_t>(output.strmSize[slot]);
    const auto address = reinterpret_cast<uintptr_t>(source);
    const auto base = reinterpret_cast<uintptr_t>(dma.Address());
    if (address < base) {
        return false;
    }
    const uintptr_t pos = address - base;
    if (pos >= dma.Capacity() || length > dma.Capacity() - pos || offset > buffer.GetSize() ||
        length > buffer.GetSize() - offset || !dma.Sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ)) {
        return false;
    }
    auto* dest = static_cast<uint8_t*>(buffer.GetVirAddress()) + offset;
    const size_t space = buffer.GetSize() - offset;
    const bool ok = memcpy_s(dest, space, startCode, sizeof(startCode)) == EOK &&
        memcpy_s(dest + sizeof(startCode), space - sizeof(startCode), source + sizeof(startCode),
            length - sizeof(startCode)) == EOK;
    offset += length;
    return dma.Sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ) && ok;
}

AvcBatch::Result BatchEncoder::Deliver(size_t slot, IBuffer& buffer, size_t offset)
{
    // A zero-sized picture is a rate-control skip. Keep the other slot.
    if (!firstBatch_ && output_.strmSize[slot] == 0) {
        return Result::WAITING;
    }
    const bool key = output_.vopType[slot] == 0;
    if ((firstBatch_ && !key) || !AppendNal(output_, slot, buffer, offset)) {
        return Result::FAILED;
    }
    buffer.SetEsFrameSize(static_cast<int32_t>(offset));
    buffer.SetEsKeyFrame(key);
    buffer.SetEsTimestamp(pts_[slot]);
    return Result::READY;
}

bool BatchEncoder::PrepareInput(MMEncIn& input) const
{
    if (pts_[0] < startPts_ || (pts_[0] - startPts_) / NS_PER_MS > INT32_MAX) {
        return false;
    }
    input.orgImgWidth = static_cast<int32_t>(size_.width);
    input.orgImgHeight = static_cast<int32_t>(size_.height);
    input.timeStamp = static_cast<int32_t>((pts_[0] - startPts_) / NS_PER_MS);
    input.channelQuality = 1;
    input.yuvFormat = MMENC_YUV420SP_NV21;
    input.needIvoP = firstBatch_;
    for (size_t i = 0; i < SLOT_COUNT; ++i) {
        if (inputs_[i].iova > UINTPTR_MAX - size_.Bytes420()) {
            return false;
        }
        auto& plane = input.srcYuvAddr[i];
        plane.pSrcY = inputs_[i].dma.Address();
        plane.pSrcU = plane.pSrcY + size_.Pixels();
        plane.pSrcYPhy = reinterpret_cast<uint8_t*>(inputs_[i].iova);
        plane.pSrcUPhy = reinterpret_cast<uint8_t*>(inputs_[i].iova + size_.Pixels());
    }
    return true;
}

AvcBatch::Result BatchEncoder::Submit(IBuffer& buffer)
{
    size_t offset = 0;
    if (firstBatch_) {
        startPts_ = pts_[0];
        for (int isSps : {1, 0}) {
            MMEncOut header {};
            if (api_.header(&handle_, &header, isSps) != MMENC_OK || !AppendNal(header, 0, buffer, offset)) {
                return Result::FAILED;
            }
        }
    }
    MMEncIn input {};
    if (!PrepareInput(input)) {
        return Result::FAILED;
    }
    output_ = {};
    if (api_.encode(&handle_, &input, &output_) != MMENC_OK) {
        return Result::FAILED;
    }
    const auto result = Deliver(0, buffer, offset);
    firstBatch_ = false;
    return result;
}

AvcBatch::Result BatchEncoder::Encode(IBuffer& buffer, uint64_t pts)
{
    const size_t slot = haveFirst_ ? 1 : 0;
    if (buffer.GetVirAddress() == nullptr || buffer.GetWidth() != size_.width || buffer.GetHeight() != size_.height ||
        !size_.Fits420(buffer.GetSize()) || !CopyInput(slot, buffer)) {
        return Result::FAILED;
    }
    pts_[slot] = pts;
    haveFirst_ = !haveFirst_;
    if (slot == 1) {
        return Submit(buffer);
    }
    // The second bitstream stays valid until the next submission. Return it
    // on the next input without holding a Surface or scanning Annex B boundaries.
    if (firstBatch_) {
        return Result::WAITING;
    }
    return Deliver(1, buffer, 0);
}
} // namespace

std::unique_ptr<AvcBatch> AvcBatch::Create(FrameSize size, uint32_t fps, uint32_t bitrate, uint32_t gop)
{
    if (!size.Fits420(INT32_MAX) || fps == 0 || bitrate == 0 || gop == 0) {
        return nullptr;
    }
    std::unique_ptr<BatchEncoder> encoder(new (std::nothrow) BatchEncoder(size));
    if (!encoder || !encoder->Start(fps, bitrate, gop)) {
        CAMERA_LOGE("Failed to initialize p7885 dual-frame AVC encoder");
        return nullptr;
    }
    return encoder;
}

} // namespace OHOS::Camera::Uvc
