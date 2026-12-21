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

#ifndef HOS_CAMERA_CODEC_NODE_H
#define HOS_CAMERA_CODEC_NODE_H

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "avch264encclient.h"
#include "camera.h"
#include "jpeg_api.h"
#include "node_base.h"

namespace OHOS::Camera {
namespace Uvc {
class AvcBatch;
}

enum VIDEO_RECORD_STATUS { START, ENCODING, STOP };

typedef int JpegEncodecFunc(struct JpgOpMean&, struct YuvbufFrm&,
                            struct YuvbufFrm&, void*);

class CodecNode : public NodeBase {
   public:
    CodecNode(const std::string& name, const std::string& type,
              const std::string& cameraId);
    ~CodecNode() override;
    CameraId ConvertCameraId(const std::string& cameraId);
    RetCode Start(const int32_t streamId) override;
    RetCode Stop(const int32_t streamId) override;
    void DeliverBuffer(std::shared_ptr<IBuffer>& buffer) override;
    virtual RetCode Capture(const int32_t streamId,
                            const int32_t captureId) override;
    RetCode CancelCapture(const int32_t streamId) override;
    RetCode Flush(const int32_t streamId);

    AvcH264EncInterface* CreateAvcH264EncInterface();
    static void* DlOpenJpegWrapperLib();
    static JpegEncodecFunc* DlDlsymJpegEncodecFunc();
    static void* jpeghandler;
    static JpegEncodecFunc* jpegencodecfunc;

   private:
    struct CaptureTransform {
        bool front = false;
        bool mirror = false;
        uint32_t jpegRotation = 0;
    };

    RetCode ConfigJpegOrientation(common_metadata_header_t* data);
    RetCode ConfigJpegQuality(common_metadata_header_t* data);
    RetCode ConfigCaptureMirror(common_metadata_header_t* data);
    RetCode Config(const int32_t streamId, const CaptureMeta& meta);
    void Yuv420ToJpegWithUnisoc(std::shared_ptr<IBuffer>& buffer, const CaptureTransform& transform);
    bool ConfigureH264(IBuffer& buffer);
    bool EncodeH264(IBuffer& buffer, const CaptureTransform& transform);
    bool EncodeSingleH264(IBuffer& buffer, uint64_t pts);
    bool StartH264(IBuffer& buffer, uint32_t& headerSize);
    void StopH264();
    void ResetH264Locked();

    static void SetJpegTransformParams(const CaptureTransform& transform, JpgOpMean& mean);
    bool PrepareCodecInput(IBuffer& buffer, CaptureTransform& transform);
    void PreparePreviewBuffer(IBuffer& buffer);

    std::mutex encoderMutex_;
    std::unique_ptr<AvcH264EncInterface> encoder_;
    std::atomic<int32_t> requestedCapture_ {-1};
    int32_t encodingCapture_ = -1;
    MMInputParams input_ {};
    bool batchDisabled_ = false;
    bool encoderStarted_ = false;
    bool waitingForKey_ = false;
    bool waitingForRate_ = false;
    std::unique_ptr<Uvc::AvcBatch> batch_;
    std::vector<std::shared_ptr<IPort>> outPutPorts_;
    std::shared_ptr<IBufferPool> bufferPool_ = nullptr;
    std::mutex settingsMutex_;
    uint32_t jpegRotation_ = 0;
    uint32_t jpegQuality_;
    uint8_t captureMirror_ = 0;
    std::weak_ptr<INode> uvcInput_;
    std::mutex uvcMutex_;
    std::vector<uint8_t> uvcScratch_;
    std::mutex stillcaptureMutex_;
    int stillcaptureok_ = 0;
};
}  // namespace OHOS::Camera
#endif
