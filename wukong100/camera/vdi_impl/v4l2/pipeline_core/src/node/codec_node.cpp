/*
 * Copyright (c) 2021 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *     http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "codec_node.h"

#include <dlfcn.h>

#include <algorithm>
#include <ctime>
#include <utility>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "uvc_avc_batch.h"
#include "uvc_frame_layout.h"
#include "vdi_types.h"
#define HIGHQUALITYJPEG    100
#define YUV420UVENDIAN     2
#define MAXKEYINTERVAL     10
#define QP                 8

namespace OHOS::Camera {
constexpr uint32_t DEFAULT_FRAME_RATE = 30;
constexpr int ROTATION_90 = 90;
constexpr int ROTATION_180 = 180;
constexpr int ROTATION_270 = 270;
constexpr int ROTATION_0 = 0;

void* CodecNode::jpeghandler = DlOpenJpegWrapperLib();
JpegEncodecFunc* CodecNode::jpegencodecfunc = DlDlsymJpegEncodecFunc();

AvcH264EncInterface* CodecNode::CreateAvcH264EncInterface()
{
    // Share the library, never the encoder state or the number of input slots.
    static void* const library = dlopen("/vendor/lib64/libsprd_h264enc_wrapper.z.so", RTLD_LAZY);
    if (library == nullptr) {
        CAMERA_LOGE("Failed to load Unisoc H264 encoder");
        return nullptr;
    }
    using CreateInstance = AvcH264EncInterface* (*)();
    static const auto create = reinterpret_cast<CreateInstance>(dlsym(library, "CreateAvcH264Encoder"));
    if (create == nullptr) {
        CAMERA_LOGE("Missing CreateAvcH264Encoder");
        return nullptr;
    }
    return create();
}

CodecNode::CodecNode(const std::string& name, const std::string& type,
                     const std::string& cameraId)
    : NodeBase(name, type, cameraId)
{
    {
        std::lock_guard<std::mutex> guard(stillcaptureMutex_);
        stillcaptureok_ = 0;
    }
    CAMERA_LOGV("%{public}s enter, type(%{public}s)\n", name_.c_str(),
                type_.c_str());
}

CodecNode::~CodecNode()
{
    {
        std::lock_guard<std::mutex> guard(stillcaptureMutex_);
        stillcaptureok_ = 0;
    }

    StopH264();
    CAMERA_LOGI("~CodecNode Node exit.");
}

static std::shared_ptr<INode> GetInputNode(const INode& node)
{
    const auto ports = node.GetInPorts();
    if (ports.size() != 1 || !ports.front()) {
        return nullptr;
    }
    const auto peer = ports.front()->Peer();
    return peer != nullptr ? peer->GetNode() : nullptr;
}

static std::shared_ptr<INode> FindUvcInput(const INode& node)
{
    for (auto input = GetInputNode(node); input != nullptr; input = GetInputNode(*input)) {
        const auto name = input->GetName();
        const auto type = name.substr(0, name.find('#'));
        if (type == UVC_DECODE_NODE_NAME) {
            return input;
        }
        if (type != "fork") {
            break;
        }
    }
    return nullptr;
}

RetCode CodecNode::Start(const int32_t streamId)
{
    CAMERA_LOGI("CodecNode::Start streamId = %{public}d\n", streamId);
    uint64_t bufferPoolId = 0;
    StopH264();
    {
        std::lock_guard<std::mutex> guard(stillcaptureMutex_);
        stillcaptureok_ = 0;
    }

    auto outputs = GetOutPorts();
    for (const auto& out : outputs) {
        if (!out) {
            CAMERA_LOGE("Missing codec output port");
            return RC_ERROR;
        }
        bufferPoolId = out->format_.bufferPoolId_;
    }

    BufferManager* bufferManager = Camera::BufferManager::GetInstance();
    if (bufferManager == nullptr) {
        CAMERA_LOGE("scale buffer get instance failed");
        return RC_ERROR;
    }

    bufferPool_ = bufferManager->GetBufferPool(bufferPoolId);
    if (bufferPool_ == nullptr) {
        CAMERA_LOGE("get bufferpool failed: %{public}zu", bufferPoolId);
        return RC_ERROR;
    }
    const auto source = FindUvcInput(*this);
    {
        std::lock_guard<std::mutex> lock(uvcMutex_);
        uvcInput_ = source;
        outPutPorts_ = std::move(outputs);
    }
    return RC_OK;
}

RetCode CodecNode::Stop(const int32_t streamId)
{
    CAMERA_LOGI("CodecNode::Stop streamId = %{public}d\n", streamId);
    StopH264();
    {
        std::lock_guard<std::mutex> guard(stillcaptureMutex_);
        stillcaptureok_ = 0;
    }
    return RC_OK;
}

RetCode CodecNode::Flush(const int32_t streamId)
{
    CAMERA_LOGI("CodecNode::Flush streamId = %{public}d\n", streamId);
    return RC_OK;
}

static size_t GetYuv420Size(const IBuffer& buffer)
{
    const Uvc::FrameSize size {buffer.GetWidth(), buffer.GetHeight()};
    return buffer.GetVirAddress() && size.Fits420(buffer.GetSize()) ? size.Bytes420() : 0;
}

template <size_t sampleSize>
static void ReverseSamples(uint8_t* data, size_t bytes)
{
    static_assert(sampleSize == 1 || sampleSize == 2);
    // Reverse Y bytes or whole VU pairs, preserving the chroma order within each pair.
    size_t left = 0;
    size_t right = bytes - bytes % sampleSize;
#if defined(__ARM_NEON)
    constexpr size_t blockSize = sizeof(uint8x16_t);
    constexpr int halfBlockSize = blockSize / 2;
    const auto reverseBlock = [](uint8x16_t block) {
        const auto reversed = sampleSize == 1 ? vrev64q_u8(block) :
            vreinterpretq_u8_u16(vrev64q_u16(vreinterpretq_u16_u8(block)));
        return vextq_u8(reversed, reversed, halfBlockSize);
    };
    while (right - left >= 2 * blockSize) {
        right -= blockSize;
        const auto first = vld1q_u8(data + left);
        const auto last = vld1q_u8(data + right);
        vst1q_u8(data + left, reverseBlock(last));
        vst1q_u8(data + right, reverseBlock(first));
        left += blockSize;
    }
#endif
    while (right - left >= 2 * sampleSize) {
        right -= sampleSize;
        for (size_t offset = 0; offset < sampleSize; ++offset) {
            std::swap(data[left + offset], data[right + offset]);
        }
        left += sampleSize;
    }
}

static void Rotate420Sp180(uint8_t* data, size_t pixels)
{
    ReverseSamples<1>(data, pixels);
    ReverseSamples<2>(data + pixels, pixels / 2);
}

static void Mirror420SpHorizontally(uint8_t* data, size_t width, size_t height)
{
    for (size_t row = 0; row < height; ++row) {
        ReverseSamples<1>(data + row * width, width);
    }
    auto* chroma = data + width * height;
    for (size_t row = 0; row < height / 2; ++row) {
        ReverseSamples<2>(chroma + row * width, width);
    }
}

struct CodecMetadataTag {
    std::string cameraId1 = "lcam001";
    CameraId cameraId2 = CAMERA_FIRST;
};

const CodecMetadataTag CODEC_MAP_CAMERA_ID[] = {
    {"lcam001", CAMERA_FIRST}, {"lcam002", CAMERA_SECOND},
    {"lcam003", CAMERA_THIRD}, {"lcam004", CAMERA_FOURTH},
    {"lcam005", CAMERA_FIFTH}, {"lcam006", CAMERA_SIXTH}};

CameraId CodecNode::ConvertCameraId(const std::string& cameraId)
{
    for (auto cameraID : CODEC_MAP_CAMERA_ID) {
        if (cameraID.cameraId1 == cameraId) {
            return cameraID.cameraId2;
        }
    }
    return CAMERA_FIRST;
}

RetCode CodecNode::ConfigJpegOrientation(common_metadata_header_t* data)
{
    camera_metadata_item_t entry;
    int ret = FindCameraMetadataItem(data, OHOS_JPEG_ORIENTATION, &entry);
    if (ret != 0 || entry.count == 0 || entry.data.i32 == nullptr) {
        CAMERA_LOGI("tag OHOS_JPEG_ORIENTATION not found");
        return RC_OK;
    }

    int32_t ohosRotation = *entry.data.i32;
    if (ohosRotation == OHOS_CAMERA_JPEG_ROTATION_0) {
        jpegRotation_ = ROTATION_0;
    } else if (ohosRotation == OHOS_CAMERA_JPEG_ROTATION_90) {
        jpegRotation_ = ROTATION_90;
    } else if (ohosRotation == OHOS_CAMERA_JPEG_ROTATION_180) {
        jpegRotation_ = ROTATION_180;
    } else {
        jpegRotation_ = ROTATION_270;
    }
    return RC_OK;
}

RetCode CodecNode::ConfigJpegQuality(common_metadata_header_t* data)
{
    camera_metadata_item_t entry;
    int ret = FindCameraMetadataItem(data, OHOS_JPEG_QUALITY, &entry);
    if (ret != 0) {
        CAMERA_LOGI("tag OHOS_JPEG_QUALITY not found");
        return RC_OK;
    }

    const int highQualityJpeg = 100;
    const int middleQualityJpeg = 95;
    const int lowQualityJpeg = 85;

    CAMERA_LOGI("OHOS_JPEG_QUALITY is = %{public}d",
                static_cast<int>(entry.data.u8[0]));
    if (*entry.data.i32 == OHOS_CAMERA_JPEG_LEVEL_LOW) {
        jpegQuality_ = lowQualityJpeg;
    } else if (*entry.data.i32 == OHOS_CAMERA_JPEG_LEVEL_MIDDLE) {
        jpegQuality_ = middleQualityJpeg;
    } else if (*entry.data.i32 == OHOS_CAMERA_JPEG_LEVEL_HIGH) {
        jpegQuality_ = highQualityJpeg;
    } else {
        jpegQuality_ = highQualityJpeg;
    }
    return RC_OK;
}

RetCode CodecNode::ConfigCaptureMirror(common_metadata_header_t* data)
{
    camera_metadata_item_t entry;
    int ret = FindCameraMetadataItem(data, OHOS_CONTROL_CAPTURE_MIRROR, &entry);
    if (ret != 0 || entry.count == 0 || entry.data.u8 == nullptr) {
        CAMERA_LOGI("tag OHOS_CONTROL_CAPTURE_MIRROR not found");
        return RC_OK;
    }
    captureMirror_ = entry.data.u8[0];
    CAMERA_LOGI("ConfigCaptureMirror is = %{public}d", captureMirror_);
    return RC_OK;
}

RetCode CodecNode::Config(const int32_t streamId, const CaptureMeta& meta)
{
    (void)streamId;
    if (meta == nullptr) {
        CAMERA_LOGE("meta is nullptr");
        return RC_ERROR;
    }

    common_metadata_header_t* data = meta->get();
    if (data == nullptr) {
        CAMERA_LOGE("data is nullptr");
        return RC_ERROR;
    }

    std::lock_guard<std::mutex> lock(settingsMutex_);
    RetCode rc = ConfigJpegOrientation(data);

    rc = ConfigJpegQuality(data);

    rc = ConfigCaptureMirror(data);
    return rc;
}

void* CodecNode::DlOpenJpegWrapperLib()
{
    void* jpeghandlertmp = nullptr;
    CAMERA_LOGD("dlopen /vendor/lib64/libsprd_jpegenc_wrapper.z.so enter");
    jpeghandlertmp =
        dlopen("/vendor/lib64/libsprd_jpegenc_wrapper.z.so", RTLD_LAZY);
    if (jpeghandlertmp == nullptr) {
        CAMERA_LOGE(
            "failed to dlopen  /vendor/lib64/libsprd_jpegenc_wrapper.z.so, "
            "%{public}s",
            dlerror());
        return nullptr;
    }
    CAMERA_LOGD(
        "dlopen /vendor/lib64/libsprd_jpegenc_wrapper.z.so jpeghandler = "
        "%{public}p",
        jpeghandlertmp);
    return jpeghandlertmp;
}

JpegEncodecFunc* CodecNode::DlDlsymJpegEncodecFunc()
{
    if (jpeghandler == nullptr) {
        jpeghandler = DlOpenJpegWrapperLib();
        if (jpeghandler == nullptr) {
            CAMERA_LOGE(
                "failed to dlopen  /vendor/lib64/libsprd_jpegenc_wrapper.z.so, "
                "jpeghandler == nullptr");
            return nullptr;
        }
    }
    JpegEncodecFunc* jpegencodecfunctmp =
        (JpegEncodecFunc*)dlsym(jpeghandler, "UnisocJpegEncodecFunc");
    const char* dlsymError = dlerror();
    if (dlsymError) {
        CAMERA_LOGE("Cannot load symbol UnisocJpegEncodecFunc, %{public}s",
                    dlerror());
        return nullptr;
    }
    CAMERA_LOGD(
        "dlsym UnisocJpegEncodecFunc jpeghandler = %{public}p,jpegencodecfunc= "
        "%{public}p",
        jpeghandler, jpegencodecfunctmp);
    return jpegencodecfunctmp;
}

void CodecNode::SetJpegTransformParams(const CaptureTransform& transform, JpgOpMean& mean)
{
    // The JPEG hardware applies flip and mirror after its clockwise quarter turn.
    // Only the front MIPI module needs a 180 degree mounting correction.
    const bool reverse = (transform.jpegRotation >= ROTATION_180) != transform.front;
    mean.rotation = transform.jpegRotation == ROTATION_90 || transform.jpegRotation == ROTATION_270;
    mean.flip = reverse;
    mean.mirror = reverse != transform.mirror;
}

void CodecNode::Yuv420ToJpegWithUnisoc(std::shared_ptr<IBuffer>& buffer, const CaptureTransform& transform)
{
    if (buffer == nullptr) {
        return;
    }

    if (jpegencodecfunc == nullptr) {
        jpegencodecfunc = DlDlsymJpegEncodecFunc();
    }
    const size_t frameSize = GetYuv420Size(*buffer);
    if (jpegencodecfunc == nullptr || frameSize == 0) {
        buffer->SetBufferStatus(CAMERA_BUFFER_STATUS_INVALID);
        return;
    }

    JpgOpMean mean {};
    mean.isSync = 1;
    mean.qualityLevel = HIGHQUALITYJPEG;
    SetJpegTransformParams(transform, mean);

    YuvbufFrm src {};
    src.fmt = JPEGENC_YUV_420;
    src.size.width = buffer->GetWidth();
    src.size.height = buffer->GetHeight();
    src.addrPhy.addrU = src.size.width * src.size.height;
    src.dataEnd.yEndian = 1;
    src.dataEnd.uvEndian = YUV420UVENDIAN;
    YuvbufFrm dst {};
    dst.bufSize = static_cast<uint32_t>(frameSize);
    dst.size.width = mean.rotation ? src.size.height : src.size.width;
    dst.size.height = mean.rotation ? src.size.width : src.size.height;
    if (jpegencodecfunc(mean, src, dst, buffer->GetVirAddress()) != 0 || dst.bufSize == 0 || dst.bufSize > frameSize) {
        buffer->SetBufferStatus(CAMERA_BUFFER_STATUS_INVALID);
        return;
    }
    // Capture buffers are returned to the source pool. Keep their allocation
    // size so the next raw or compressed frame can reuse the same storage.
    buffer->SetEsFrameSize(static_cast<int32_t>(dst.bufSize));
}

// Use the resolution tiers from recorder_configs.xml as bitrate targets for
// the board encoder. Round intermediate sizes up and cap larger frames at FHD.
static constexpr uint32_t GetH264Bitrate(uint32_t width, uint32_t height)
{
    struct Profile {
        uint32_t pixels;
        uint32_t bitsPerSecond;
    };
    constexpr Profile profiles[] = {
        {176 * 144, 192000},
        {320 * 240, 1200000},
        {352 * 288, 1536000},
        {640 * 480, 5000000},
        {1280 * 720, 12000000},
    };
    constexpr uint32_t fullHdBitrate = 17000000;
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    for (const auto& profile : profiles) {
        if (pixels <= profile.pixels) {
            return profile.bitsPerSecond;
        }
    }
    return fullHdBitrate;
}

static void SetInput(MMInputParams& input, uint32_t width, uint32_t height)
{
    input.width = width;
    input.height = height;
    input.format = H264;
    input.framerate = DEFAULT_FRAME_RATE;
    input.maxKeyInterval = MAXKEYINTERVAL;
    input.cbr = 1;
    input.bitrate = GetH264Bitrate(width, height);
    input.qp = QP;
    input.yuvFormat = MMENC_YUV420SP_NV21;
    input.vsp = MMENC_VSP;
    input.fbcMode = FBC_NONE;
    input.orgHeight = input.height;
    input.orgWidth = input.width;
}

bool CodecNode::StartH264(IBuffer& buffer, uint32_t& headerSize)
{
    auto* data = static_cast<char*>(buffer.GetVirAddress());
    if (encoder_->VspStart(&input_, data, headerSize) < 0) {
        CAMERA_LOGE("VspStart failed");
        encoder_.reset();
        return false;
    }
    encoderStarted_ = true;
    waitingForKey_ = true;
    if (headerSize > buffer.GetSize() || headerSize > INT32_MAX) {
        CAMERA_LOGE("Invalid AVC header size %{public}u", headerSize);
        ResetH264Locked();
        return false;
    }
    return true;
}

void CodecNode::ResetH264Locked()
{
    if (encoderStarted_) {
        if (encoder_->VspStop() != 0) {
            CAMERA_LOGE("VspStop failed");
        }
        encoderStarted_ = false;
    }
    encoder_.reset();
    batch_.reset();
    waitingForRate_ = false;
    batchDisabled_ = false;
    encodingCapture_ = -1;
}

void CodecNode::StopH264()
{
    requestedCapture_ = -1;
    std::lock_guard<std::mutex> lock(encoderMutex_);
    ResetH264Locked();
}

static uint64_t GetPts()
{
    constexpr uint32_t secToNs = 1000000000;
    struct timespec timestamp = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &timestamp) != 0) {
        CAMERA_LOGE("Failed to read the recording timestamp");
        return 0;
    }
    uint64_t time = static_cast<uint64_t>(timestamp.tv_sec) * secToNs +
                    static_cast<uint64_t>(timestamp.tv_nsec);
    return time;
}

bool CodecNode::ConfigureH264(IBuffer& buffer)
{
    std::shared_ptr<INode> source;
    {
        std::lock_guard<std::mutex> lock(uvcMutex_);
        source = uvcInput_.lock();
    }
    const uint32_t fps = source ? Uvc::CaptureFrameRate(*source) : 0;
    if (source && fps == 0 && !waitingForRate_) {
        // Without preview the first capture has no preceding DQBUF timestamp.
        waitingForRate_ = true;
        return false;
    }
    input_ = {};
    SetInput(input_, buffer.GetWidth(), buffer.GetHeight());
    constexpr uint32_t highRateThreshold = 45;
    constexpr uint32_t highRate = 60;
    constexpr uint32_t fullHdWidth = 1920;
    constexpr uint32_t fullHdHeight = 1080;
    if (fps >= highRateThreshold && input_.width <= fullHdWidth && input_.height <= fullHdHeight) {
        input_.framerate = highRate;
        if (!batchDisabled_ && input_.width == fullHdWidth && input_.height == fullHdHeight) {
            batch_ = Uvc::AvcBatch::Create({input_.width, input_.height}, input_.framerate,
                input_.bitrate, input_.maxKeyInterval);
        }
    }
    if (!batch_) {
        encoder_.reset(CreateAvcH264EncInterface());
        if (!encoder_) {
            return false;
        }
    }
    CAMERA_LOGI("H264 %{public}ux%{public}u rate=%{public}u GOP=%{public}u bitrate=%{public}u batch=%{public}d",
        input_.width, input_.height, input_.framerate, input_.maxKeyInterval, input_.bitrate, batch_ ? 2 : 1);
    return true;
}

bool CodecNode::EncodeH264(IBuffer& buffer, const CaptureTransform& transform)
{
    std::lock_guard<std::mutex> lock(encoderMutex_);
    const uint64_t pts = GetPts();
    const int32_t captureId = buffer.GetCaptureId();
    if (pts == 0 || captureId != requestedCapture_ || GetYuv420Size(buffer) == 0) {
        return false;
    }
    if (encodingCapture_ != captureId) {
        ResetH264Locked();
        encodingCapture_ = captureId;
    }
    if (!batch_ && !encoder_ && !ConfigureH264(buffer)) {
        return false;
    }
    if (input_.width != buffer.GetWidth() || input_.height != buffer.GetHeight()) {
        CAMERA_LOGE("AVC input dimensions changed during capture");
        return false;
    }
    // Keep the negotiated video geometry. The recorder owns display rotation.
    if (transform.mirror) {
        Mirror420SpHorizontally(static_cast<uint8_t*>(buffer.GetVirAddress()), buffer.GetWidth(), buffer.GetHeight());
    }
    if (batch_) {
        const auto result = batch_->Encode(buffer, pts);
        if (result == Uvc::AvcBatch::Result::FAILED) {
            CAMERA_LOGE("Dual-frame AVC encode failed, switching to single-frame encoding");
            batch_.reset();
            batchDisabled_ = true;
        }
        return result == Uvc::AvcBatch::Result::READY;
    }
    return EncodeSingleH264(buffer, pts);
}

bool CodecNode::EncodeSingleH264(IBuffer& buffer, uint64_t pts)
{
    uint32_t bytes = 0;
    if (!encoderStarted_ && !StartH264(buffer, bytes)) {
        return false;
    }
    int type = 0;
    if (encoder_->VspEnc(&input_, static_cast<char*>(buffer.GetVirAddress()), bytes, type) != 0) {
        CAMERA_LOGE("VspEnc failed");
        return false;
    }
    // Rate control can skip a frame. Do not accept a skipped picture as the first IDR.
    if (bytes == 0 || bytes > buffer.GetSize() || bytes > INT32_MAX) {
        return false;
    }
    if (type == 0) {
        waitingForKey_ = false;
    }
    buffer.SetEsKeyFrame(type == 0);
    buffer.SetEsFrameSize(static_cast<int32_t>(bytes));
    buffer.SetEsTimestamp(pts);
    return !waitingForKey_;
}

bool CodecNode::PrepareCodecInput(IBuffer& buffer, CaptureTransform& transform)
{
    std::lock_guard<std::mutex> lock(uvcMutex_);
    const bool isUvc = !uvcInput_.expired();
    if (buffer.GetEncodeType() != CAMERA_ENCODE_NULL) {
        transform.front = !isUvc && ConvertCameraId(cameraId_) == CAMERA_SECOND;
        std::lock_guard<std::mutex> settingsLock(settingsMutex_);
        // The built-in rear camera does not support photo mirroring. The
        // system Camera app also sends its selfie preference on rear captures.
        const bool rearPhoto = !isUvc && !transform.front &&
            buffer.GetEncodeType() == VDI::Camera::V1_0::ENCODE_TYPE_JPEG;
        transform.mirror = transform.front || (!rearPhoto && captureMirror_ != 0);
        transform.jpegRotation = jpegRotation_;
    }
    if (!isUvc) {
        return true;
    }
    if (buffer.GetEncodeType() != CAMERA_ENCODE_NULL) {
        const auto port = std::find_if(outPutPorts_.begin(), outPutPorts_.end(), [&buffer](const auto& out) {
            return out->format_.bufferPoolId_ == buffer.GetPoolId();
        });
        if (port == outPutPorts_.end() || (*port)->format_.w_ <= 0 || (*port)->format_.h_ <= 0) {
            CAMERA_LOGE("Missing output dimensions for UVC encoded stream %{public}d", buffer.GetStreamId());
            buffer.SetBufferStatus(CAMERA_BUFFER_STATUS_DROP);
            return false;
        }
        // The encoder consumes a packed frame at the stream dimensions. The Surface may be larger for alignment.
        buffer.SetWidth(static_cast<uint32_t>((*port)->format_.w_));
        buffer.SetHeight(static_cast<uint32_t>((*port)->format_.h_));
    }
    if (Uvc::PrepareFrameOutput(buffer, uvcScratch_)) {
        // UVC preview is ready for delivery without the MIPI orientation transform.
        return buffer.GetEncodeType() != CAMERA_ENCODE_NULL;
    }
    buffer.SetBufferStatus(CAMERA_BUFFER_STATUS_DROP);
    return false;
}

void CodecNode::PreparePreviewBuffer(IBuffer& buffer)
{
    const size_t yuvLength = GetYuv420Size(buffer);
    if (yuvLength == 0) {
        buffer.SetBufferStatus(CAMERA_BUFFER_STATUS_DROP);
        return;
    }
    buffer.SetEsFrameSize(static_cast<int32_t>(yuvLength));
    if (ConvertCameraId(cameraId_) != CAMERA_FIRST) {
        const size_t pixels = static_cast<size_t>(buffer.GetWidth()) * buffer.GetHeight();
        Rotate420Sp180(static_cast<uint8_t*>(buffer.GetVirAddress()), pixels);
    }
}

void CodecNode::DeliverBuffer(std::shared_ptr<IBuffer>& buffer)
{
    if (buffer == nullptr) {
        CAMERA_LOGE("CodecNode::DeliverBuffer frameSpec is null");
        return;
    }
    const int32_t id = buffer->GetStreamId();
    const auto encodeType = buffer->GetEncodeType();
    CAMERA_LOGD("CodecNode::DeliverBuffer StreamId %{public}d, encodetype=%{public}d", id, encodeType);
    if (buffer->GetBufferStatus() != CAMERA_BUFFER_STATUS_OK) {
        CAMERA_LOGE("CodecNode BufferStatus() != CAMERA_BUFFER_STATUS_OK StreamId %{public}d", id);
        return NodeBase::DeliverBuffer(buffer);
    }
    CaptureTransform transform;
    if (!PrepareCodecInput(*buffer, transform)) {
        return NodeBase::DeliverBuffer(buffer);
    }
    if (encodeType == VDI::Camera::V1_0::ENCODE_TYPE_JPEG) {
        {
            std::lock_guard<std::mutex> guard(stillcaptureMutex_);
            if (stillcaptureok_ == 0) {
                Yuv420ToJpegWithUnisoc(buffer, transform);
                stillcaptureok_ = (buffer->GetBufferStatus() == CAMERA_BUFFER_STATUS_OK) ? 1 : 0;
            } else {
                buffer->SetBufferStatus(CAMERA_BUFFER_STATUS_INVALID);
            }
        }
        CAMERA_LOGI("CodecNode::node codec enter jpeg,%{public}d", (int)buffer->GetSize());
        return NodeBase::DeliverBuffer(buffer);
    }
    if (encodeType == VDI::Camera::V1_0::ENCODE_TYPE_H264) {
        if (!EncodeH264(*buffer, transform)) {
            buffer->SetBufferStatus(CAMERA_BUFFER_STATUS_INVALID);
        }
        // DeliverBuffer can synchronously call CancelCapture. Release encoderMutex_ first.
        return NodeBase::DeliverBuffer(buffer);
    }
    PreparePreviewBuffer(*buffer);
    NodeBase::DeliverBuffer(buffer);
}

RetCode CodecNode::Capture(const int32_t streamId, const int32_t captureId)
{
    (void)streamId;
    requestedCapture_ = captureId;
    CAMERA_LOGV("CodecNode::Capture streamid = %{public}d, captureid = %{public}d", streamId, captureId);
    return RC_OK;
}

RetCode CodecNode::CancelCapture(const int32_t streamId)
{
    CAMERA_LOGI("CodecNode::CancelCapture streamid = %{public}d", streamId);
    StopH264();
    {
        std::lock_guard<std::mutex> guard(stillcaptureMutex_);
        stillcaptureok_ = 0;
    }
    return RC_OK;
}

REGISTERNODE(CodecNode, {"Codec"})
}  // namespace OHOS::Camera
