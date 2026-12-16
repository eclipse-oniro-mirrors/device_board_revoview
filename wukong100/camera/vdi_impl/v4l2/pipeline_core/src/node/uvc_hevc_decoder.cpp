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

#include "uvc_hevc_decoder.h"

#include <algorithm>
#include <array>
#include <deque>
#include <dlfcn.h>
#include <securec.h>
#include <utility>
#include <vector>

#include "hevc_dec_api.h"
#include "uvc_annex_b.h"
#include "uvc_video_buffers.h"

namespace OHOS::Camera::Uvc {
namespace {
using namespace OHOS::OMX;

constexpr char HEVC_LIBRARY[] = "libomx_hevcdec_hw_sprd.z.so";
constexpr size_t INTERNAL_BUFFER_SIZE = 1024 * 1024;
constexpr size_t STREAM_BUFFER_SIZE = 3 * 1024 * 1024;
constexpr size_t MAX_STREAM_BUFFER_SIZE = 16 * 1024 * 1024;
constexpr size_t MAX_EXTRA_BUFFER_SIZE = 64 * 1024 * 1024;
constexpr size_t MAX_CTU_BUFFER_SIZE = 4 * 1024 * 1024;
constexpr size_t MAX_CTU_BUFFERS = 17;
constexpr size_t MAX_RECONSTRUCTION_BUFFERS = 24;
constexpr uint32_t RECONSTRUCTION_ALIGNMENT = 64;
constexpr uint32_t START_CODE_PADDING = 4;
constexpr int32_t DECODER_THREAD_COUNT = 4;
constexpr uint8_t SPS_NAL_TYPE = 33;
constexpr uint8_t LAST_VCL_NAL_TYPE = 31;
constexpr uint32_t HEVC_TEMPORAL_SUBLAYERS = 7;

bool SkipBits(AnnexBBitReader& bits, uint32_t count)
{
    uint32_t ignored = 0;
    while (count > 32) {
        if (!bits.Read(32, ignored)) {
            return false;
        }
        count -= 32;
    }
    return bits.Read(count, ignored);
}

bool SkipProfileTierLevel(AnnexBBitReader& bits, uint32_t sublayers)
{
    constexpr uint32_t profileBits = 88;
    constexpr uint32_t levelBits = 8;
    if (!SkipBits(bits, profileBits + levelBits)) {
        return false;
    }
    std::array<uint32_t, HEVC_TEMPORAL_SUBLAYERS - 1> flags {};
    for (uint32_t i = 0; i < sublayers; ++i) {
        if (!bits.Read(2, flags[i])) {
            return false;
        }
    }
    if (sublayers != 0 && !SkipBits(bits, (HEVC_TEMPORAL_SUBLAYERS + 1 - sublayers) * 2)) {
        return false;
    }
    for (uint32_t i = 0; i < sublayers; ++i) {
        if (((flags[i] & 2) != 0 && !SkipBits(bits, profileBits)) ||
            ((flags[i] & 1) != 0 && !SkipBits(bits, levelBits))) {
            return false;
        }
    }
    return true;
}

bool ValidateConformanceWindow(AnnexBBitReader& bits, uint32_t width, uint32_t height)
{
    uint32_t present = 0;
    if (!bits.Read(1, present)) {
        return false;
    }
    if (present == 0) {
        return true;
    }
    uint32_t left = 0;
    uint32_t right = 0;
    uint32_t top = 0;
    uint32_t bottom = 0;
    return bits.Unsigned(left) && bits.Unsigned(right) && bits.Unsigned(top) && bits.Unsigned(bottom) &&
        static_cast<uint64_t>(left) + right < width / 2 &&
        static_cast<uint64_t>(top) + bottom < height / 2;
}

bool ValidateSpsBufferParameters(AnnexBBitReader& bits, uint32_t sublayers)
{
    uint32_t log2Poc = 0;
    uint32_t orderingInfoPresent = 0;
    if (!bits.Unsigned(log2Poc) || log2Poc > 12 || !bits.Read(1, orderingInfoPresent)) {
        return false;
    }
    for (uint32_t i = orderingInfoPresent != 0 ? 0 : sublayers; i <= sublayers; ++i) {
        uint32_t maxReferences = 0;
        uint32_t reorder = 0;
        uint32_t latency = 0;
        if (!bits.Unsigned(maxReferences) || maxReferences >= 16 || !bits.Unsigned(reorder) ||
            reorder > maxReferences || !bits.Unsigned(latency)) {
            return false;
        }
    }
    uint32_t minBlock = 0;
    uint32_t diffBlock = 0;
    // SPS expresses the minimum block in powers of two starting at 8, with a 64-pixel maximum CTU.
    return bits.Unsigned(minBlock) && minBlock <= 3 && bits.Unsigned(diffBlock) && diffBlock <= 3 - minBlock;
}

bool ValidateSpsPicture(AnnexBBitReader& bits, const FrameSize& capacity)
{
    uint32_t chroma = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    if (!bits.Unsigned(chroma) || chroma != 1 || !bits.Unsigned(width) || !bits.Unsigned(height)) {
        return false;
    }
    if (width == 0 || height == 0 || width % 2 != 0 || height % 2 != 0) {
        return false;
    }
    return width <= capacity.width && height <= capacity.height && ValidateConformanceWindow(bits, width, height);
}

bool ValidateSps(const uint8_t* begin, const uint8_t* end, const FrameSize& capacity)
{
    AnnexBBitReader bits(begin, end);
    uint32_t id = 0;
    uint32_t sublayers = 0;
    uint32_t bitDepth = 0;
    if (!SkipBits(bits, 4) || !bits.Read(3, sublayers) || sublayers >= HEVC_TEMPORAL_SUBLAYERS) {
        return false;
    }
    if (!SkipBits(bits, 1) || !SkipProfileTierLevel(bits, sublayers) || !bits.Unsigned(id) || id >= 16) {
        return false;
    }
    if (!ValidateSpsPicture(bits, capacity)) {
        return false;
    }
    // Both bit_depth_luma_minus8 and bit_depth_chroma_minus8 must be zero.
    if (!bits.Unsigned(bitDepth) || bitDepth != 0 || !bits.Unsigned(bitDepth) || bitDepth != 0) {
        return false;
    }
    return ValidateSpsBufferParameters(bits, sublayers);
}

bool InspectPacket(const uint8_t* data, size_t size, const FrameSize& capacity, bool& sawSps, bool& missingSps)
{
    const auto* end = data + size;
    if (FindAnnexBStartCode(data, end) != data) {
        return false;
    }
    while (data != end) {
        const auto* nal = AnnexBNalPayload(data);
        // Only single-layer HEVC is supported by this camera pipeline.
        if (end - nal < 2 || (nal[0] & 0x81) != 0 || (nal[1] & 0xf8) != 0 || (nal[1] & 7) == 0) {
            return false;
        }
        const auto* next = FindAnnexBStartCode(nal + 2, end);
        const uint8_t type = (nal[0] >> 1) & 0x3f;
        if (type == SPS_NAL_TYPE) {
            if (!ValidateSps(nal + 2, next, capacity)) {
                return false;
            }
            sawSps = true;
        } else if (type <= LAST_VCL_NAL_TYPE && !sawSps) {
            missingSps = true;
        }
        data = next;
    }
    return true;
}

struct HevcFunctions {
    FT_H265DecInit init = nullptr;
    FT_H265GetCodecCapability capability = nullptr;
    FT_H265DecGetInfo getInfo = nullptr;
    FT_H265DecMemInit initMemory = nullptr;
    FT_H265DecDecode decode = nullptr;
    FT_H265DecRelease release = nullptr;
    FtH265DecSetCurRecPic setPicture = nullptr;
    FtH265DecReleaseRefBuffers releaseReferences = nullptr;
    FtH265DecGetIommuStatus iommuStatus = nullptr;
    FtH265DecGetIova map = nullptr;
    FtH265DecFreeIova unmap = nullptr;

    // A partially populated table is unusable. Stop on the first missing export.
    bool Load(void* library)
    {
        return LoadVideoSymbol(library, "H265DecInit", init) &&
            LoadVideoSymbol(library, "H265GetCodecCapability", capability) &&
            LoadVideoSymbol(library, "H265DecGetInfo", getInfo) &&
            LoadVideoSymbol(library, "H265DecMemInit", initMemory) &&
            LoadVideoSymbol(library, "H265DecDecode", decode) &&
            LoadVideoSymbol(library, "H265DecRelease", release) && LoadBufferApi(library);
    }

private:
    bool LoadBufferApi(void* library)
    {
        return LoadVideoSymbol(library, "H265Dec_SetCurRecPic", setPicture) &&
            LoadVideoSymbol(library, "H265Dec_ReleaseRefBuffers", releaseReferences) &&
            LoadVideoSymbol(library, "H265Dec_get_IOMMU_status", iommuStatus) &&
            LoadVideoSymbol(library, "H265Dec_get_iova", map) &&
            LoadVideoSymbol(library, "H265Dec_free_iova", unmap);
    }
};

} // namespace

class HevcDecoder::Decoder {
public:
    // Release decoder references before tearing down their IOVA mappings.
    ~Decoder();
    // Initialize the vendor handle and validate the aligned reconstruction size.
    bool Start(const FrameSize& size);
    // Submit one validated input buffer and return at most one queued picture in frame.
    DecodeResult Decode(int32_t size, int64_t pts, DecodeTarget& frame);
    // Fatal hardware or allocation errors require a fresh decoder on the next packet.
    bool IsUsable() const
    {
        return usable_;
    }

private:
    struct Slot {
        IovaBuffer memory;
        DecodedPictureLayout layout {};
        int64_t timestampUs = 0;
        uint32_t references = 0;
        bool queued = false;
    };

    static int Bind(void* user, void* cookie);
    static int Unbind(void* user, void* cookie);
    static int AllocateExtra(void* user, unsigned int size);
    static int AllocateCtu(void* user, unsigned int size, unsigned long* address);
    Slot* FindSlot(const void* cookie);
    Slot* AcquireSlot();
    bool UpdateLayout(Slot& slot);
    bool SubmitPicture(MMDecInput& input, MMDecOutput& output, MMDecRet& result, int64_t pts);
    bool DecodePacket(uint32_t size, int64_t pts);
    bool QueuePicture(const MMDecOutput& output);
    DecodeResult DeliverPicture(DecodeTarget& frame);

    HevcFunctions api_;
    HEVCHandle handle_ {};
    FrameSize capacity_ {};
    bool initialized_ = false;
    bool usable_ = true;
    bool needIrap_ = true;
    bool sawSps_ = false;
    int32_t pictureId_ = 0;
    std::vector<uint8_t> internal_;
    IovaBuffer stream_;
    IovaBuffer extra_;
    std::array<IovaBuffer, MAX_CTU_BUFFERS> ctu_;
    size_t ctuIndex_ = 0;
    std::array<Slot, MAX_RECONSTRUCTION_BUFFERS> slots_;
    std::deque<Slot*> output_;
};

HevcDecoder::Decoder::~Decoder()
{
    if (!initialized_) {
        return;
    }
    api_.releaseReferences(&handle_);
    for (auto& slot : slots_) {
        slot.memory.Reset(handle_, api_, true);
    }
    for (auto& memory : ctu_) {
        memory.Reset(handle_, api_, true);
    }
    extra_.Reset(handle_, api_, true);
    stream_.Reset(handle_, api_, true);
    const auto result = api_.release(&handle_);
    if (result != MMDEC_OK) {
        CAMERA_LOGE("UVC HEVC decoder release failed: %{public}d", result);
    }
}

bool HevcDecoder::Decoder::Start(const FrameSize& size)
{
    // Keep the vendor library available to any process-wide hardware threads.
    static void* const library = dlopen(HEVC_LIBRARY, RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        CAMERA_LOGE("UVC HEVC decoder library could not load");
        return false;
    }
    if (!api_.Load(library)) {
        return false;
    }
    internal_.resize(INTERNAL_BUFFER_SIZE);
    handle_.userdata = this;
    handle_.vspBindcb = Bind;
    handle_.vspUnbindcb = Unbind;
    handle_.vspExtmemcb = AllocateExtra;
    handle_.vspCtuinfomemcb = AllocateCtu;

    MMCodecBuffer common {};
    common.commonBufferPtr = internal_.data();
    common.size = INTERNAL_BUFFER_SIZE;
    MMDecVideoFormat format {};
    format.videoStd = H265;
    format.yuvFormat = YUV420SP_NV12;
    format.useThreadCnt = DECODER_THREAD_COUNT;
    MMDecCodecPriority priority {-1, 0};
    const auto result = api_.init(&handle_, &common, &format, &priority);
    if (result != MMDEC_OK) {
        CAMERA_LOGE("UVC HEVC decoder could not initialize: %{public}d", result);
        return false;
    }
    initialized_ = true;
    MMDecCapability capability {};
    if (api_.iommuStatus(&handle_) < 0 || api_.capability(&handle_, &capability) != MMDEC_OK) {
        CAMERA_LOGE("UVC HEVC decoder IOMMU or capabilities unavailable");
        return false;
    }
    if (size.width == 0 || size.height == 0 || size.width > capability.maxWidth || size.height > capability.maxHeight) {
        CAMERA_LOGE("UVC HEVC hardware decoder does not support %{public}ux%{public}u", size.width, size.height);
        return false;
    }
    constexpr auto align = [](uint32_t dimension) {
        return (dimension + RECONSTRUCTION_ALIGNMENT - 1) & ~(RECONSTRUCTION_ALIGNMENT - 1);
    };
    capacity_ = {align(size.width), align(size.height)};
    CAMERA_LOGI("UVC direct HEVC hardware decoder initialized for %{public}ux%{public}u", size.width, size.height);
    return capacity_.Fits420(INT32_MAX);
}

HevcDecoder::Decoder::Slot* HevcDecoder::Decoder::FindSlot(const void* cookie)
{
    for (auto& slot : slots_) {
        if (&slot == cookie) {
            return &slot;
        }
    }
    return nullptr;
}

int HevcDecoder::Decoder::Bind(void* user, void* cookie)
{
    if (user == nullptr) {
        return -1;
    }
    auto* slot = static_cast<Decoder*>(user)->FindSlot(cookie);
    if (slot == nullptr || slot->references == UINT32_MAX) {
        return -1;
    }
    ++slot->references;
    return 0;
}

int HevcDecoder::Decoder::Unbind(void* user, void* cookie)
{
    if (user == nullptr) {
        return -1;
    }
    auto* slot = static_cast<Decoder*>(user)->FindSlot(cookie);
    if (slot == nullptr) {
        return -1;
    }
    if (slot->references != 0) {
        --slot->references;
    }
    return 0;
}

int HevcDecoder::Decoder::AllocateExtra(void* user, unsigned int size)
{
    if (user == nullptr) {
        return -1;
    }
    auto& decoder = *static_cast<Decoder*>(user);
    if (size > MAX_EXTRA_BUFFER_SIZE || !decoder.extra_.Reserve(size, decoder.handle_, decoder.api_, false)) {
        CAMERA_LOGE("UVC HEVC decoder could not allocate working memory: %{public}u bytes", size);
        return -1;
    }
    std::array<MMCodecBuffer, MAX_MEM_TYPE> memory {};
    memory[HW_NO_CACHABLE].commonBufferPtr = decoder.extra_.dma.Address();
    memory[HW_NO_CACHABLE].commonBufferPtrPhy = decoder.extra_.iova;
    memory[HW_NO_CACHABLE].size = size;
    if (decoder.api_.initMemory(&decoder.handle_, memory.data()) != MMDEC_OK) {
        return -1;
    }
    decoder.ctuIndex_ = 0;
    return 0;
}

int HevcDecoder::Decoder::AllocateCtu(void* user, unsigned int size, unsigned long* address)
{
    if (user == nullptr) {
        return -1;
    }
    auto& decoder = *static_cast<Decoder*>(user);
    if (address == nullptr || size > MAX_CTU_BUFFER_SIZE || decoder.ctuIndex_ >= decoder.ctu_.size()) {
        return -1;
    }
    auto& memory = decoder.ctu_[decoder.ctuIndex_];
    if (!memory.Reset(decoder.handle_, decoder.api_, false) ||
        !memory.Reserve(size, decoder.handle_, decoder.api_, false)) {
        CAMERA_LOGE("UVC HEVC decoder could not allocate CTU memory: %{public}u bytes", size);
        return -1;
    }
    *address = memory.iova;
    ++decoder.ctuIndex_;
    return 0;
}

HevcDecoder::Decoder::Slot* HevcDecoder::Decoder::AcquireSlot()
{
    for (auto& slot : slots_) {
        if (slot.references == 0 && !slot.queued) {
            // getInfo can return no layout while the decoder collects sequence headers.
            slot.layout = {};
            return slot.memory.Reserve(capacity_.Bytes420(), handle_, api_, true) ? &slot : nullptr;
        }
    }
    return nullptr;
}

bool HevcDecoder::Decoder::UpdateLayout(Slot& slot)
{
    H265SwDecInfo info {};
    if (api_.getInfo(&handle_, &info) != MMDEC_OK || info.picWidth == 0) {
        return true;
    }
    if (info.high10En != 0 || info.picWidth > capacity_.width || info.picHeight > capacity_.height ||
        info.numFrames >= slots_.size()) {
        CAMERA_LOGE("UVC HEVC decoder returned unsupported output geometry");
        return false;
    }
    const FrameSize coded {info.picWidth, info.picHeight};
    slot.layout = {{info.cropParams.cropOutWidth, info.cropParams.cropOutHeight},
        coded, info.cropParams.cropLeftOffset, info.cropParams.cropTopOffset};
    if (slot.layout.image.width == 0 && slot.layout.image.height == 0) {
        slot.layout = {coded, coded};
    }
    if (!slot.layout.Fits(slot.memory.dma.Capacity())) {
        CAMERA_LOGE("UVC HEVC invalid output layout: coded %{public}ux%{public}u, crop %{public}ux%{public}u "
            "at %{public}u,%{public}u", coded.width, coded.height, slot.layout.image.width,
            slot.layout.image.height, slot.layout.left, slot.layout.top);
        return false;
    }
    return true;
}

bool HevcDecoder::Decoder::QueuePicture(const MMDecOutput& output)
{
    auto* slot = FindSlot(output.pBufferHeader);
    if (slot == nullptr || slot->queued || !slot->layout.Fits(slot->memory.dma.Capacity())) {
        CAMERA_LOGE("UVC HEVC decoder returned an invalid picture");
        return false;
    }
    slot->queued = true;
    output_.push_back(slot);
    return true;
}

bool HevcDecoder::Decoder::SubmitPicture(MMDecInput& input, MMDecOutput& output, MMDecRet& result,
    int64_t pts)
{
    auto* slot = AcquireSlot();
    if (slot == nullptr || pictureId_ == INT32_MAX) {
        CAMERA_LOGE("UVC HEVC decoder has no reconstruction buffer");
        return false;
    }
    // The vendor HEVC timestamp field is 32-bit. Keep the capture timestamp on the picture cookie.
    slot->timestampUs = pts;
    api_.setPicture(&handle_, slot->memory.dma.Address(), reinterpret_cast<uint8_t*>(slot->memory.iova),
        nullptr, slot, ++pictureId_, slot->memory.dma.FileDescriptor());
    result = api_.decode(&handle_, &input, &output);
    needIrap_ = result != MMDEC_OK;
    if (result != MMDEC_OK && result != MMDEC_FRAME_SEEK_IVOP && result != MMDEC_STREAM_ERROR &&
        result != MMDEC_MEMORY_ALLOCED) {
        CAMERA_LOGE("UVC HEVC hardware decode failed: %{public}d", result);
        return false;
    }
    return UpdateLayout(*slot) && (output.frameEffective == 0 || QueuePicture(output));
}

bool HevcDecoder::Decoder::DecodePacket(uint32_t remaining, int64_t pts)
{
    auto* stream = stream_.dma.Address();
    bool retryWithoutProgress = true;
    while (remaining != 0) {
        std::fill_n(stream + remaining, START_CODE_PADDING, 0);
        MMDecInput input {};
        input.pStream = stream;
        input.pStreamPhy = stream_.iova;
        input.dataLength = remaining;
        input.expectedIVOP = needIrap_;
        input.beDisplayed = 1;
        input.fbcMode = FBC_NONE;
        MMDecOutput output {};
        MMDecRet result = MMDEC_OK;
        if (!SubmitPicture(input, output, result, pts)) {
            return false;
        }
        const uint32_t consumed = input.dataLength;
        if (consumed > remaining) {
            CAMERA_LOGE("UVC HEVC decoder consumed %{public}u of %{public}u offered bytes", consumed, remaining);
            return false;
        }
        if (consumed == 0) {
            // A sequence change can return OK before consuming the packet. Retry once with the updated layout.
            if (retryWithoutProgress &&
                (result == MMDEC_OK || result == MMDEC_MEMORY_ALLOCED || output.frameEffective != 0)) {
                retryWithoutProgress = false;
                continue;
            }
            if (result == MMDEC_STREAM_ERROR || result == MMDEC_FRAME_SEEK_IVOP) {
                return true;
            }
            CAMERA_LOGE("UVC HEVC decoder made no input progress: %{public}d", result);
            return false;
        }
        retryWithoutProgress = true;
        remaining -= consumed;
        if (remaining != 0 && memmove_s(stream, stream_.dma.Capacity(), stream + consumed, remaining) != EOK) {
            return false;
        }
    }
    return true;
}

DecodeResult HevcDecoder::Decoder::DeliverPicture(DecodeTarget& frame)
{
    if (output_.empty()) {
        return DecodeResult::WAITING;
    }
    auto* slot = output_.front();
    output_.pop_front();
    slot->queued = false;
    if (!slot->layout.CopyTo(slot->memory.dma.Address(), frame)) {
        return DecodeResult::FAILED;
    }
    frame.timestampUs = slot->timestampUs;
    return DecodeResult::READY;
}

DecodeResult HevcDecoder::Decoder::Decode(int32_t size, int64_t pts, DecodeTarget& frame)
{
    const int32_t padding = GetAnnexBLeadingPaddingSize(frame.address, size);
    const auto* source = frame.address + padding;
    const auto bytes = static_cast<uint32_t>(size - padding);
    bool sawSps = sawSps_;
    bool missingSps = false;
    if (!InspectPacket(source, bytes, capacity_, sawSps, missingSps)) {
        needIrap_ = true;
        CAMERA_LOGD("UVC HEVC decoder rejected incomplete Annex B data or unsupported SPS");
        return output_.empty() ? DecodeResult::FAILED : DeliverPicture(frame);
    }
    if (missingSps) {
        return DecodeResult::FAILED;
    }
    if (!stream_.Reserve(std::max(STREAM_BUFFER_SIZE, static_cast<size_t>(bytes)) + START_CODE_PADDING,
        handle_, api_, true) || memcpy_s(stream_.dma.Address(), stream_.dma.Capacity(), source, bytes) != EOK) {
        CAMERA_LOGE("UVC HEVC decoder could not copy input");
        usable_ = false;
        return DecodeResult::FAILED;
    }
    if (!DecodePacket(bytes, pts)) {
        usable_ = false;
        return DecodeResult::FAILED;
    }
    sawSps_ = sawSps;
    return DeliverPicture(frame);
}

HevcDecoder::HevcDecoder() = default;
HevcDecoder::~HevcDecoder() = default;

DecodeResult HevcDecoder::Decode(int32_t size, int64_t pts, DecodeTarget& frame)
{
    if (size <= 0 || static_cast<size_t>(size) > MAX_STREAM_BUFFER_SIZE ||
        static_cast<size_t>(size) > frame.capacity || frame.address == nullptr || initFailed_) {
        return DecodeResult::FAILED;
    }
    if (decoder_ == nullptr) {
        auto decoder = std::make_unique<Decoder>();
        if (!decoder->Start(frame.size)) {
            initFailed_ = true;
            return DecodeResult::FAILED;
        }
        decoder_ = std::move(decoder);
    }
    const auto result = decoder_->Decode(size, pts, frame);
    if (!decoder_->IsUsable()) {
        decoder_.reset();
    }
    return result;
}

void HevcDecoder::Reset()
{
    decoder_.reset();
    initFailed_ = false;
}

} // namespace OHOS::Camera::Uvc
