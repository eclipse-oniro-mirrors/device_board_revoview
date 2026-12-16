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

#include "uvc_avc_decoder.h"

#include <algorithm>
#include <array>
#include <deque>
#include <dlfcn.h>
#include <optional>
#include <securec.h>
#include <utility>
#include <vector>

#include "avc_dec_api.h"
#include "uvc_annex_b.h"
#include "uvc_video_buffers.h"

namespace OHOS::Camera::Uvc {
namespace {
using namespace OHOS::OMX;

constexpr char AVC_LIBRARY[] = "libomx_avcdec_hw_sprd.z.so";
constexpr size_t INTERNAL_BUFFER_SIZE = 1024 * 1024;
constexpr size_t STREAM_BUFFER_SIZE = 4 * 1024 * 1024;
constexpr size_t MAX_STREAM_BUFFER_SIZE = 16 * 1024 * 1024;
constexpr size_t MAX_DECODER_BUFFERS = 24;
constexpr uint32_t RECONSTRUCTION_ALIGNMENT = 64;
constexpr size_t MAX_PARAMETER_SET_SIZE = 4096;
constexpr uint8_t SLICE_NAL_TYPE = 1;
constexpr uint8_t SLICE_PARTITION_A_NAL_TYPE = 2;
constexpr uint8_t IDR_NAL_TYPE = 5;
constexpr uint8_t SPS_NAL_TYPE = 7;
constexpr uint8_t PPS_NAL_TYPE = 8;
constexpr uint8_t SUBSET_SPS_NAL_TYPE = 15;
constexpr uint8_t AUXILIARY_SLICE_NAL_TYPE = 19;
constexpr uint8_t DEPTH_SLICE_NAL_TYPE = 21;
constexpr size_t SPS_COUNT = 32;
constexpr size_t PPS_COUNT = 256;

bool HasChromaParameters(uint32_t profile)
{
    constexpr std::array<uint32_t, 14> profiles {44, 83, 86, 100, 110, 118, 122, 128,
        134, 135, 138, 139, 144, 244};
    return std::find(profiles.begin(), profiles.end(), profile) != profiles.end();
}

bool SkipScalingList(AnnexBBitReader& reader, uint32_t length)
{
    int64_t last = 8;
    int64_t next = 8;
    for (uint32_t i = 0; i < length; ++i) {
        if (next != 0) {
            int64_t delta = 0;
            if (!reader.Signed(delta)) {
                return false;
            }
            next = (last + delta) & 255;
        }
        last = next == 0 ? last : next;
    }
    return true;
}

bool ReadChromaParameters(AnnexBBitReader& reader)
{
    uint32_t chroma = 0;
    uint32_t lumaDepth = 0;
    uint32_t chromaDepth = 0;
    uint32_t ignored = 0;
    uint32_t scalingMatrix = 0;
    if (!reader.Unsigned(chroma) || chroma != 1 || !reader.Unsigned(lumaDepth) || lumaDepth != 0 ||
        !reader.Unsigned(chromaDepth) || chromaDepth != 0 || !reader.Read(1, ignored) ||
        !reader.Read(1, scalingMatrix)) {
        return false;
    }
    if (scalingMatrix == 0) {
        return true;
    }
    for (uint32_t i = 0; i < 8; ++i) {
        uint32_t present = 0;
        if (!reader.Read(1, present) || (present != 0 && !SkipScalingList(reader, i < 6 ? 16 : 64))) {
            return false;
        }
    }
    return true;
}

bool SkipPictureOrderParameters(AnnexBBitReader& reader)
{
    uint32_t ignored = 0;
    uint32_t type = 0;
    if (!reader.Unsigned(type) || type > 2) {
        return false;
    }
    if (type == 0) {
        return reader.Unsigned(ignored);
    }
    if (type == 2) {
        return true;
    }
    int64_t signedValue = 0;
    uint32_t cycle = 0;
    if (!reader.Read(1, ignored) || !reader.Signed(signedValue) || !reader.Signed(signedValue) ||
        !reader.Unsigned(cycle) || cycle > 255) {
        return false;
    }
    for (uint32_t i = 0; i < cycle; ++i) {
        if (!reader.Signed(signedValue)) {
            return false;
        }
    }
    return true;
}

bool ReadSpsProfile(AnnexBBitReader& reader, uint32_t& id)
{
    uint32_t profile = 0;
    uint32_t ignored = 0;
    if (!reader.Read(8, profile) || !reader.Read(16, ignored) || !reader.Unsigned(id) || id >= SPS_COUNT) {
        return false;
    }
    return !HasChromaParameters(profile) || ReadChromaParameters(reader);
}

bool ReadSpsDimensions(AnnexBBitReader& reader, const FrameSize& capacity)
{
    uint32_t widthInMbs = 0;
    uint32_t heightInMapUnits = 0;
    uint32_t onlyFrameMbs = 0;
    if (!reader.Unsigned(widthInMbs) || !reader.Unsigned(heightInMapUnits) || !reader.Read(1, onlyFrameMbs)) {
        return false;
    }
    constexpr uint32_t macroblockSize = 16;
    const auto codedWidth = (static_cast<uint64_t>(widthInMbs) + 1) * macroblockSize;
    const auto codedHeight = (static_cast<uint64_t>(heightInMapUnits) + 1) * macroblockSize * (2 - onlyFrameMbs);
    return codedWidth <= capacity.width && codedHeight <= capacity.height;
}

bool ReadSps(const uint8_t* begin, const uint8_t* end, const FrameSize& capacity,
    uint32_t& id, uint32_t& frameNumberBits)
{
    AnnexBBitReader reader(begin, end);
    uint32_t ignored = 0;
    uint32_t references = 0;
    uint32_t log2FrameNumberMinus4 = 0;
    if (!ReadSpsProfile(reader, id) || !reader.Unsigned(log2FrameNumberMinus4) || log2FrameNumberMinus4 > 12 ||
        !SkipPictureOrderParameters(reader)) {
        return false;
    }
    if (!reader.Unsigned(references) || references > MAX_REF_FRAME_NUMBER || !reader.Read(1, ignored) ||
        !ReadSpsDimensions(reader, capacity)) {
        return false;
    }
    frameNumberBits = log2FrameNumberMinus4 + 4;
    return true;
}

void SaveParameterSet(std::vector<uint8_t>& saved, const uint8_t* begin, const uint8_t* end)
{
    if (static_cast<size_t>(end - begin) <= MAX_PARAMETER_SET_SIZE) {
        saved.assign(begin, end);
    } else {
        saved.clear();
    }
}

class AvcSequence {
public:
    enum class Status {
        READY,
        WAITING,
        GAP,
        INVALID,
    };

    using Headers = std::array<const std::vector<uint8_t>*, 2>;

    // Inspect the whole packet before hardware submission. replay borrows cached sets until the next call.
    Status Inspect(const uint8_t* data, size_t size, const FrameSize& capacity, Headers& replay, bool& sawPicture);
    // Keep parameters across a sequence restart but discard the previous reference frame.
    void SeekIdr();

private:
    struct Sps {
        uint32_t frameNumberBits = 0;
        std::vector<uint8_t> nal;
    };

    struct Pps {
        std::optional<uint32_t> sps;
        std::vector<uint8_t> nal;
    };

    struct Picture {
        uint32_t frameNumber = 0;
        uint32_t frameNumberBits = 0;
        bool isIdr = false;
        bool isReference = false;
    };

    struct PacketSets {
        std::array<bool, SPS_COUNT> sps {};
        std::array<bool, PPS_COUNT> pps {};
        bool changed = false;
    };

    bool CacheParameters(const uint8_t* data, const uint8_t* end, const FrameSize& capacity, PacketSets& sets);
    Status InspectSlice(const uint8_t* nal, const uint8_t* end, const PacketSets& sets, Headers& replay,
        bool& sawPicture);
    Status PrepareReplay(const PacketSets& sets, uint32_t ppsId, Headers& replay);
    Status CheckPicture(const Picture& picture);
    Status ReadSlice(const uint8_t* nal, const uint8_t* end, uint8_t type, uint32_t& ppsId);

    std::array<Sps, SPS_COUNT> sequenceSets_;
    std::array<Pps, PPS_COUNT> pictureSets_;
    std::optional<Picture> previousReference_;
    bool sawSps_ = false;
    bool replayParameters_ = false;
};

void AvcSequence::SeekIdr()
{
    previousReference_.reset();
    replayParameters_ = true;
}

AvcSequence::Status AvcSequence::CheckPicture(const Picture& picture)
{
    if (picture.isIdr) {
        if (picture.frameNumber != 0 || !picture.isReference) {
            return Status::INVALID;
        }
        previousReference_ = picture;
        return Status::READY;
    }
    if (!previousReference_) {
        return Status::WAITING;
    }
    const auto& previous = *previousReference_;
    const uint32_t next = (previous.frameNumber + 1) % (1U << previous.frameNumberBits);
    // Several slices or complementary fields can share a frame number.
    if (picture.frameNumberBits != previous.frameNumberBits ||
        (picture.frameNumber != previous.frameNumber && picture.frameNumber != next)) {
        CAMERA_LOGW("UVC H.264 frame number discontinuity (%{public}u to %{public}u), waiting for IDR",
            previous.frameNumber, picture.frameNumber);
        return Status::GAP;
    }
    if (picture.isReference) {
        previousReference_ = picture;
    }
    return Status::READY;
}

AvcSequence::Status AvcSequence::ReadSlice(const uint8_t* nal, const uint8_t* end, uint8_t type, uint32_t& ppsId)
{
    AnnexBBitReader reader(nal + 1, end);
    uint32_t ignored = 0;
    uint32_t sliceType = 0;
    if (!reader.Unsigned(ignored) || !reader.Unsigned(sliceType) || sliceType > 9 ||
        !reader.Unsigned(ppsId) || ppsId >= pictureSets_.size()) {
        return Status::INVALID;
    }
    const auto spsId = pictureSets_[ppsId].sps;
    if (!spsId || sequenceSets_[*spsId].frameNumberBits == 0) {
        return previousReference_ ? Status::GAP : Status::WAITING;
    }
    uint32_t frameNumber = 0;
    const auto bits = sequenceSets_[*spsId].frameNumberBits;
    if (!reader.Read(bits, frameNumber)) {
        return Status::INVALID;
    }
    return CheckPicture({frameNumber, bits, type == IDR_NAL_TYPE, (*nal & 0x60) != 0});
}

bool AvcSequence::CacheParameters(const uint8_t* data, const uint8_t* end, const FrameSize& capacity,
    PacketSets& sets)
{
    const auto* nal = AnnexBNalPayload(data);
    uint32_t spsId = 0;
    if ((*nal & 0x1f) == PPS_NAL_TYPE) {
        AnnexBBitReader reader(nal + 1, end);
        uint32_t ppsId = 0;
        if (!reader.Unsigned(ppsId) || ppsId >= PPS_COUNT || !reader.Unsigned(spsId) || spsId >= SPS_COUNT) {
            return false;
        }
        pictureSets_[ppsId].sps = spsId;
        SaveParameterSet(pictureSets_[ppsId].nal, data, end);
        sets.pps[ppsId] = true;
    } else {
        uint32_t bits = 0;
        if (!ReadSps(nal + 1, end, capacity, spsId, bits)) {
            return false;
        }
        sequenceSets_[spsId].frameNumberBits = bits;
        SaveParameterSet(sequenceSets_[spsId].nal, data, end);
        sets.sps[spsId] = true;
        sawSps_ = true;
    }
    sets.changed = true;
    return true;
}

AvcSequence::Status AvcSequence::PrepareReplay(const PacketSets& sets, uint32_t ppsId, Headers& replay)
{
    // ReadSlice has validated both IDs. Replay the pair in decoding order if either is absent.
    const uint32_t spsId = *pictureSets_[ppsId].sps;
    if (!sets.sps[spsId] || !sets.pps[ppsId]) {
        const auto& sps = sequenceSets_[spsId].nal;
        const auto& pps = pictureSets_[ppsId].nal;
        if (sps.empty() || pps.empty()) {
            SeekIdr();
            return Status::WAITING;
        }
        replay = {&sps, &pps};
    }
    replayParameters_ = false;
    return Status::READY;
}

AvcSequence::Status AvcSequence::InspectSlice(const uint8_t* nal, const uint8_t* end, const PacketSets& sets,
    Headers& replay, bool& sawPicture)
{
    const uint8_t type = *nal & 0x1f;
    uint32_t ppsId = 0;
    const auto status = ReadSlice(nal, end, type, ppsId);
    if (status != Status::READY) {
        // The hardware never receives parameter sets in a skipped packet.
        if (status == Status::WAITING && sets.changed) {
            replayParameters_ = true;
        }
        return status;
    }
    sawPicture = true;
    return type == IDR_NAL_TYPE && replayParameters_ ? PrepareReplay(sets, ppsId, replay) : Status::READY;
}

bool IsParameterSet(uint8_t type)
{
    return type == SPS_NAL_TYPE || type == SUBSET_SPS_NAL_TYPE || type == PPS_NAL_TYPE;
}

bool IsCodedSlice(uint8_t type)
{
    return type == SLICE_NAL_TYPE || type == SLICE_PARTITION_A_NAL_TYPE || type == IDR_NAL_TYPE;
}

AvcSequence::Status AvcSequence::Inspect(const uint8_t* data, size_t size, const FrameSize& capacity,
    Headers& replay, bool& sawPicture)
{
    const auto* end = data + size;
    if (FindAnnexBStartCode(data, end) != data) {
        return Status::INVALID;
    }
    PacketSets sets;
    while (data != end) {
        const auto* nal = AnnexBNalPayload(data);
        if (nal == end || (*nal & 0x80) != 0) {
            return Status::INVALID;
        }
        const auto* next = FindAnnexBStartCode(nal + 1, end);
        const uint8_t type = *nal & 0x1f;
        if (IsParameterSet(type)) {
            if (!CacheParameters(data, next, capacity, sets)) {
                return Status::INVALID;
            }
        } else if (IsCodedSlice(type)) {
            const auto status = InspectSlice(nal, next, sets, replay, sawPicture);
            if (status != Status::READY) {
                return status;
            }
        } else if (type >= AUXILIARY_SLICE_NAL_TYPE && type <= DEPTH_SLICE_NAL_TYPE) {
            // The direct camera decoder has one reconstruction sequence.
            return Status::INVALID;
        }
        data = next;
    }
    if (!sawSps_ && sets.changed) {
        replayParameters_ = true;
    }
    return sawSps_ ? Status::READY : Status::WAITING;
}

struct AvcFunctions {
    FT_H264DecInit init = nullptr;
    FT_H264GetCodecCapability capability = nullptr;
    FT_H264DecGetInfo getInfo = nullptr;
    FT_H264DecMemInit initMemory = nullptr;
    FT_H264DecDecode decode = nullptr;
    FT_H264DecRelease release = nullptr;
    FtH264DecSetCurRecPic setPicture = nullptr;
    FtH264DecReleaseRefBuffers releaseReferences = nullptr;
    FtH264DecInitStructForNewSeq resetSequence = nullptr;
    FtH264DecGetIommuStatus iommuStatus = nullptr;
    FtH264DecGetIova map = nullptr;
    FtH264DecFreeIova unmap = nullptr;

    // A partially populated table is unusable. Stop on the first missing export.
    bool Load(void* library)
    {
        return LoadVideoSymbol(library, "H264DecInit", init) &&
            LoadVideoSymbol(library, "H264GetCodecCapability", capability) &&
            LoadVideoSymbol(library, "H264DecGetInfo", getInfo) &&
            LoadVideoSymbol(library, "H264DecMemInit", initMemory) &&
            LoadVideoSymbol(library, "H264DecDecode", decode) &&
            LoadVideoSymbol(library, "H264DecRelease", release) && LoadBufferApi(library);
    }

private:
    bool LoadBufferApi(void* library)
    {
        return LoadVideoSymbol(library, "H264Dec_SetCurRecPic", setPicture) &&
            LoadVideoSymbol(library, "H264Dec_ReleaseRefBuffers", releaseReferences) &&
            LoadVideoSymbol(library, "H264Dec_InitStructForNewSeq", resetSequence) &&
            LoadVideoSymbol(library, "H264Dec_get_IOMMU_status", iommuStatus) &&
            LoadVideoSymbol(library, "H264Dec_get_iova", map) &&
            LoadVideoSymbol(library, "H264Dec_free_iova", unmap);
    }
};

} // namespace

class AvcDecoder::Decoder {
public:
    // Release decoder references before tearing down their IOVA mappings.
    ~Decoder();
    // Initialize the vendor handle and validate the aligned reconstruction size.
    bool Start(const FrameSize& size);
    // Submit one validated input buffer and return at most one queued picture in frame.
    DecodeResult Decode(int32_t size, int64_t pts, DecodeTarget& frame);

private:
    struct Slot {
        IovaBuffer memory;
        DecodedPictureLayout layout {};
        uint32_t references = 0;
        bool queued = false;
    };

    struct Picture {
        Slot* slot;
        uint64_t pts;
    };

    static int Bind(void* user, void* cookie);
    static int Unbind(void* user, void* cookie);
    static int AllocateExtra(void* user, unsigned int size);
    static int AllocateMbInfo(void* user, unsigned int size, unsigned long* iova);
    Slot* FindSlot(const void* cookie);
    Slot* AcquireSlot();
    bool RestartSequence();
    bool CopyInput(const uint8_t* source, size_t size, const AvcSequence::Headers& replay, uint32_t& copied);
    bool UpdateLayout(Slot& slot);
    bool SubmitPicture(MMDecInput& input, MMDecOutput& output, MMDecRet& result);
    bool DecodePacket(uint32_t size, uint64_t pts);
    bool QueuePicture(const MMDecOutput& output);
    DecodeResult DeliverPicture(DecodeTarget& frame);

    AvcFunctions api_;
    AVCHandle handle_ {};
    bool initialized_ = false;
    bool needIdr_ = true;
    AvcSequence sequence_;
    int32_t pictureId_ = 0;
    FrameSize capacity_ {};
    std::vector<uint8_t> internal_;
    IovaBuffer stream_;
    IovaBuffer extra_;
    std::array<IovaBuffer, MAX_DECODER_BUFFERS> mbInfo_;
    size_t nextMbInfo_ = 0;
    std::array<Slot, MAX_DECODER_BUFFERS> slots_;
    std::deque<Picture> output_;
};

AvcDecoder::Decoder::~Decoder()
{
    if (initialized_) {
        api_.releaseReferences(&handle_);
        for (auto& slot : slots_) {
            slot.memory.Reset(handle_, api_, true);
        }
        for (auto& memory : mbInfo_) {
            memory.Reset(handle_, api_, true);
        }
        extra_.Reset(handle_, api_, true);
        stream_.Reset(handle_, api_, true);
        const auto result = api_.release(&handle_);
        if (result != MMDEC_OK) {
            CAMERA_LOGE("UVC H.264 decoder release failed: %{public}d", result);
        }
    }
}

bool AvcDecoder::Decoder::Start(const FrameSize& size)
{
    // The vendor library can run its SoC detection thread after a decoder instance is released.
    static void* const library = dlopen(AVC_LIBRARY, RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        CAMERA_LOGE("UVC H.264 decoder library could not load");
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
    handle_.vspMbinfomemcb = AllocateMbInfo;

    MMCodecBuffer common {};
    common.commonBufferPtr = internal_.data();
    common.size = INTERNAL_BUFFER_SIZE;
    MMDecVideoFormat format {};
    format.videoStd = H264;
    format.yuvFormat = YUV420SP_NV12;
    MMDecCodecPriority priority {-1, 0};
    const auto result = api_.init(&handle_, &common, &format, &priority);
    if (result != MMDEC_OK) {
        CAMERA_LOGE("UVC H.264 decoder could not initialize: %{public}d", result);
        return false;
    }
    initialized_ = true;
    MMDecCapability capability {};
    if (api_.iommuStatus(&handle_) < 0 || api_.capability(&handle_, &capability) != MMDEC_OK) {
        CAMERA_LOGE("UVC H.264 decoder IOMMU or capabilities unavailable");
        return false;
    }
    constexpr auto align = [](uint32_t dimension) {
        return (dimension + RECONSTRUCTION_ALIGNMENT - 1) & ~(RECONSTRUCTION_ALIGNMENT - 1);
    };
    if (size.width == 0 || size.height == 0 ||
        !((size.width <= capability.maxWidth && size.height <= capability.maxHeight) ||
          (size.height <= capability.maxWidth && size.width <= capability.maxHeight))) {
        CAMERA_LOGE("UVC H.264 decoder does not support %{public}ux%{public}u", size.width, size.height);
        return false;
    }
    capacity_ = {align(size.width), align(size.height)};
    CAMERA_LOGI("UVC direct H.264 hardware decoder initialized for %{public}ux%{public}u", size.width, size.height);
    return capacity_.Fits420(INT32_MAX);
}

AvcDecoder::Decoder::Slot* AvcDecoder::Decoder::FindSlot(const void* cookie)
{
    for (auto& slot : slots_) {
        if (&slot == cookie) {
            return &slot;
        }
    }
    return nullptr;
}

int AvcDecoder::Decoder::Bind(void* user, void* cookie)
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

int AvcDecoder::Decoder::Unbind(void* user, void* cookie)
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

int AvcDecoder::Decoder::AllocateExtra(void* user, unsigned int size)
{
    if (user == nullptr) {
        return -1;
    }
    auto& decoder = *static_cast<Decoder*>(user);
    if (!decoder.extra_.Reserve(size, decoder.handle_, decoder.api_, false)) {
        CAMERA_LOGE("UVC H.264 decoder could not allocate working memory");
        return -1;
    }
    std::array<MMCodecBuffer, MAX_MEM_TYPE> memory {};
    memory[HW_NO_CACHABLE].commonBufferPtr = decoder.extra_.dma.Address();
    memory[HW_NO_CACHABLE].commonBufferPtrPhy = decoder.extra_.iova;
    memory[HW_NO_CACHABLE].size = size;
    return decoder.api_.initMemory(&decoder.handle_, memory.data()) == MMDEC_OK ? 0 : -1;
}

int AvcDecoder::Decoder::AllocateMbInfo(void* user, unsigned int size, unsigned long* iova)
{
    if (user == nullptr) {
        return -1;
    }
    auto& decoder = *static_cast<Decoder*>(user);
    auto& memory = decoder.mbInfo_[decoder.nextMbInfo_];
    if (iova == nullptr || !memory.Reserve(size, decoder.handle_, decoder.api_, false)) {
        CAMERA_LOGE("UVC H.264 decoder could not allocate macroblock memory");
        return -1;
    }
    *iova = memory.iova;
    decoder.nextMbInfo_ = (decoder.nextMbInfo_ + 1) % decoder.mbInfo_.size();
    return 0;
}

AvcDecoder::Decoder::Slot* AvcDecoder::Decoder::AcquireSlot()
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

bool AvcDecoder::Decoder::RestartSequence()
{
    // Flush references before resuming at a random access picture. In particular, never ask
    // the vendor to synthesize reference pictures for an input frame-number gap.
    api_.releaseReferences(&handle_);
    for (const auto& picture : output_) {
        picture.slot->queued = false;
    }
    output_.clear();
    sequence_.SeekIdr();
    needIdr_ = true;
    return api_.resetSequence(&handle_) == MMDEC_OK;
}

bool AvcDecoder::Decoder::CopyInput(const uint8_t* source, size_t size,
    const AvcSequence::Headers& replay, uint32_t& copied)
{
    size_t total = size;
    for (const auto* nal : replay) {
        if (nal != nullptr) {
            total += nal->size();
        }
    }
    if (total > MAX_STREAM_BUFFER_SIZE ||
        !stream_.Reserve(std::max(STREAM_BUFFER_SIZE, total), handle_, api_, true)) {
        return false;
    }
    auto* const address = stream_.dma.Address();
    size_t offset = 0;
    for (const auto* nal : replay) {
        if (nal != nullptr) {
            if (memcpy_s(address + offset, total - offset, nal->data(), nal->size()) != EOK) {
                return false;
            }
            offset += nal->size();
        }
    }
    copied = static_cast<uint32_t>(total);
    return memcpy_s(address + offset, total - offset, source, size) == EOK;
}

bool AvcDecoder::Decoder::UpdateLayout(Slot& slot)
{
    // The shipped library writes one extension byte after the fields declared in the header.
    struct {
        H264SwDecInfo info;
        uint8_t extension;
    } buffer {};
    if (api_.getInfo(&handle_, &buffer.info) != MMDEC_OK) {
        return true;
    }
    const auto& info = buffer.info;
    if (info.picWidth == 0 && info.picHeight == 0) {
        return true;
    }
    if (info.high10En != 0 || info.picWidth > capacity_.width || info.picHeight > capacity_.height) {
        CAMERA_LOGE("UVC H.264 decoder returned unsupported output geometry");
        return false;
    }
    const FrameSize coded {info.picWidth, info.picHeight};
    slot.layout = {{info.cropParams.cropOutWidth, info.cropParams.cropOutHeight},
        coded, info.cropParams.cropLeftOffset, info.cropParams.cropTopOffset};
    if (slot.layout.image.width == 0 && slot.layout.image.height == 0) {
        slot.layout = {coded, coded};
    }
    return slot.layout.Fits(slot.memory.dma.Capacity());
}

bool AvcDecoder::Decoder::QueuePicture(const MMDecOutput& output)
{
    auto* slot = FindSlot(output.pBufferHeader);
    if (slot == nullptr || slot->queued || !slot->layout.Fits(slot->memory.dma.Capacity())) {
        CAMERA_LOGE("UVC H.264 decoder returned an invalid picture");
        return false;
    }
    slot->queued = true;
    output_.push_back({slot, output.pts});
    return true;
}

bool AvcDecoder::Decoder::SubmitPicture(MMDecInput& input, MMDecOutput& output, MMDecRet& result)
{
    auto* slot = AcquireSlot();
    if (slot == nullptr) {
        CAMERA_LOGE("UVC H.264 decoder has no reconstruction buffer");
        return false;
    }
    if (pictureId_ == INT32_MAX) {
        return false;
    }
    api_.setPicture(&handle_, slot->memory.dma.Address(), reinterpret_cast<uint8_t*>(slot->memory.iova),
        slot, ++pictureId_, 0);
    result = api_.decode(&handle_, &input, &output);
    needIdr_ = result != MMDEC_OK;
    if (result != MMDEC_OK && result != MMDEC_FRAME_SEEK_IVOP && result != MMDEC_STREAM_ERROR &&
        result != MMDEC_MEMORY_ALLOCED) {
        CAMERA_LOGE("UVC H.264 hardware decode failed: %{public}d", result);
        return false;
    }
    return UpdateLayout(*slot) && (output.frameEffective == 0 || QueuePicture(output));
}

bool AvcDecoder::Decoder::DecodePacket(uint32_t remaining, uint64_t pts)
{
    auto* stream = stream_.dma.Address();
    bool retryWithoutProgress = true;
    while (remaining > 0) {
        MMDecInput input {};
        input.pStream = stream;
        input.pStreamPhy = stream_.iova;
        input.dataLength = remaining;
        input.nTimeStamp = pts;
        input.expectedIVOP = needIdr_;
        input.beDisplayed = 1;
        input.fbcMode = FBC_NONE;
        MMDecOutput output {};
        MMDecRet result = MMDEC_OK;
        if (!SubmitPicture(input, output, result)) {
            return false;
        }
        const uint32_t consumed = input.dataLength;
        if (consumed > remaining) {
            return false;
        }
        if (consumed == 0) {
            // A memory callback can initialize the decoder before it consumes the current NAL.
            if (retryWithoutProgress && (result == MMDEC_MEMORY_ALLOCED || output.frameEffective != 0)) {
                retryWithoutProgress = false;
                continue;
            }
            return result == MMDEC_STREAM_ERROR || result == MMDEC_FRAME_SEEK_IVOP;
        }
        retryWithoutProgress = true;
        remaining -= consumed;
        if (remaining != 0 && memmove_s(stream, stream_.dma.Capacity(), stream + consumed,
            remaining) != EOK) {
            return false;
        }
    }
    return true;
}

DecodeResult AvcDecoder::Decoder::DeliverPicture(DecodeTarget& frame)
{
    if (output_.empty()) {
        return DecodeResult::WAITING;
    }
    const auto picture = output_.front();
    output_.pop_front();
    picture.slot->queued = false;
    if (!picture.slot->layout.CopyTo(picture.slot->memory.dma.Address(), frame)) {
        return DecodeResult::FAILED;
    }
    frame.timestampUs = picture.pts <= static_cast<uint64_t>(INT64_MAX) ? static_cast<int64_t>(picture.pts) : 0;
    return DecodeResult::READY;
}

DecodeResult AvcDecoder::Decoder::Decode(int32_t size, int64_t pts, DecodeTarget& frame)
{
    const int32_t padding = GetAnnexBLeadingPaddingSize(frame.address, size);
    const auto* source = frame.address + padding;
    const auto bytes = static_cast<uint32_t>(size - padding);
    AvcSequence::Headers replay {};
    bool sawPicture = false;
    const auto status = sequence_.Inspect(source, bytes, capacity_, replay, sawPicture);
    if (status == AvcSequence::Status::INVALID) {
        CAMERA_LOGW("UVC H.264 decoder rejected incomplete Annex B data or unsupported SPS");
        return DecodeResult::FAILED;
    }
    if (status == AvcSequence::Status::GAP) {
        return RestartSequence() ? DecodeResult::WAITING : DecodeResult::FAILED;
    }
    if (status == AvcSequence::Status::WAITING) {
        return DecodeResult::WAITING;
    }
    uint32_t submitted = 0;
    if (!CopyInput(source, bytes, replay, submitted)) {
        CAMERA_LOGE("UVC H.264 decoder could not copy input");
        return DecodeResult::FAILED;
    }
    if (!DecodePacket(submitted, static_cast<uint64_t>(std::max<int64_t>(pts, 0)))) {
        return DecodeResult::FAILED;
    }
    if (sawPicture && needIdr_) {
        return RestartSequence() ? DecodeResult::WAITING : DecodeResult::FAILED;
    }
    return DeliverPicture(frame);
}

AvcDecoder::AvcDecoder() = default;
AvcDecoder::~AvcDecoder() = default;

DecodeResult AvcDecoder::Decode(int32_t size, int64_t pts, DecodeTarget& frame)
{
    if (initFailed_ || size <= 0 || static_cast<size_t>(size) > MAX_STREAM_BUFFER_SIZE ||
        static_cast<size_t>(size) > frame.capacity || frame.address == nullptr) {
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
    if (result == DecodeResult::FAILED) {
        Reset();
    }
    return result;
}

void AvcDecoder::Reset()
{
    decoder_.reset();
    initFailed_ = false;
}

} // namespace OHOS::Camera::Uvc
