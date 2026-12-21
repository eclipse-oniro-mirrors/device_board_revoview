/*
 * Copyright (c) 2021 Huawei Device Co., Ltd.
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

#include "v4l2_fileformat.h"

#include "securec.h"
#include "v4l2_dev.h"

namespace OHOS::Camera {
HosFileFormat::HosFileFormat() : HosFileFormat(HosV4L2Dev::v4l2Handle_)
{
}

HosFileFormat::HosFileFormat(V4l2AdapterInterface* adapter) : adapter_(adapter)
{
}

HosFileFormat::~HosFileFormat() {}

void HosFileFormat::V4L2GetCurrentFormat(int fd, std::vector<DeviceFormat>& fmtDesc,
    struct v4l2_frmsizeenum &frmSize, struct v4l2_fmtdesc &enumFmtDesc)
{
    struct v4l2_frmivalenum  fraMival = {};
    constexpr int32_t fmtMax = 50;
    for (int k = 0; k < fmtMax; ++k) {
        fraMival.index = static_cast<uint32_t>(k);
        fraMival.pixel_format = frmSize.pixel_format;
        fraMival.width = frmSize.discrete.width;
        fraMival.height = frmSize.discrete.height;
        if (ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &fraMival) < 0) {
            break;
        }

        DeviceFormat currentFormat = {};
        currentFormat.fmtdesc.description = std::string(reinterpret_cast<char*>(enumFmtDesc.description));
        currentFormat.fmtdesc.pixelformat = enumFmtDesc.pixelformat;
        currentFormat.fmtdesc.width = frmSize.discrete.width;
        currentFormat.fmtdesc.height = frmSize.discrete.height;
        currentFormat.fmtdesc.fps.numerator = static_cast<int32_t>(fraMival.discrete.numerator);
        currentFormat.fmtdesc.fps.denominator = static_cast<int32_t>(fraMival.discrete.denominator);

        fmtDesc.push_back(currentFormat);

        CAMERA_LOGD("frame interval: %{public}d, %{public}d\n\n",
            fraMival.discrete.numerator, fraMival.discrete.denominator);
    }
}

RetCode HosFileFormat::V4L2SearchFormat(int fd, std::vector<DeviceFormat>& fmtDesc)
{
    int i = 0;
    int j = 0;
    struct v4l2_fmtdesc enumFmtDesc = {};
    struct v4l2_frmsizeenum frmSize = {};
    constexpr uint32_t fmtMax = 50;

    for (i = 0; i < fmtMax; ++i) {
        enumFmtDesc.index = i;
        enumFmtDesc.type = bufType_;
        if (adapter_->ioctl(fd, VIDIOC_ENUM_FMT, &enumFmtDesc) < 0) {
            break;
        }

        CAMERA_LOGD("[%{public}d]Supported format with description = %{public}s\n\n", i, enumFmtDesc.description);

        for (j = 0; j < fmtMax; ++j) {
            frmSize.index = j;
            frmSize.pixel_format = enumFmtDesc.pixelformat;
            if (adapter_->ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &frmSize) < 0) {
                break;
            }

            if (frmSize.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
                CAMERA_LOGD("V4L2_FRMSIZE_TYPE_DISCRETE width %{public}d x height %{public}d\n\n",
                    frmSize.discrete.width, frmSize.discrete.height);
            }

            V4L2GetCurrentFormat(fd, fmtDesc, frmSize, enumFmtDesc);
        }
    }

    if (i == 0) {
        CAMERA_LOGD("no valid supported formats\n");
        return RC_ERROR;
    }

    return RC_OK;
}

RetCode HosFileFormat::V4L2GetFmtDescs(int fd,
                                       std::vector<DeviceFormat>& fmtDesc)
{
    RetCode rc = RC_OK;

    std::vector<DeviceFormat>().swap(fmtDesc);

    if (fd < 0) {
        CAMERA_LOGE("V4L2GetFmtDescs fd error\n");
        return RC_ERROR;
    }

    V4L2SearchBufType(fd);
    if (bufType_ == V4L2_BUF_TYPE_PRIVATE) {
        CAMERA_LOGE("V4L2GetFmtDescs bufType_ == 0\n");
        return RC_ERROR;
    }

    rc = V4L2SearchFormat(fd, fmtDesc);
    if (rc != RC_OK) {
        CAMERA_LOGE("V4L2SearchFormat error\n");
    }

    return rc;
}

RetCode HosFileFormat::V4L2GetCapability(int fd, const std::string& devName,
                                         std::string& cameraId)
{
    struct v4l2_capability cap = {};

    const auto rc = adapter_->ioctl(fd, VIDIOC_QUERYCAP, &cap);
    if (rc < 0) {
        return RC_ERROR;
    }

    if (!(cap.capabilities & V4L2_CAP_STREAMING)) {
        return RC_ERROR;
    }

    if (!((cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) ||
          (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE))) {
        return RC_ERROR;
    }

    if (SPRDDRIVERNAME != std::string((char*)cap.driver)) {
        return RC_ERROR;
    }

    std::lock_guard<std::mutex> l(HosV4L2Dev::deviceFdLock_);
    auto itr = HosV4L2Dev::deviceMatch.find(cameraId);
    if (itr == HosV4L2Dev::deviceMatch.end()) {
        HosV4L2Dev::deviceMatch.insert(std::make_pair(cameraId, devName));
    } else {
        CAMERA_LOGE("v4l2 device cameraId = %{public}s repeat Insert  error\n",
                    cameraId.c_str());
    }
    CAMERA_LOGD("v4l2 driver name = %{public}s\n", cap.driver);
    CAMERA_LOGD("v4l2 devName = %{public}s\n", devName.c_str());
    CAMERA_LOGD("v4l2 device cameraId = %{public}s\n", cameraId.c_str());
    CAMERA_LOGD("v4l2 capabilities = 0x%{public}x\n", cap.capabilities);
    CAMERA_LOGD("v4l2 card: %{public}s\n", cap.card);
    CAMERA_LOGD("v4l2 bus info: %{public}s\n", cap.bus_info);

    return RC_OK;
}

static RetCode UpdateCaptureFormat(const v4l2_format& v4l2Format, DeviceFormat& format, bool nativeUvc)
{
    if (v4l2Format.type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
        const auto& pixel = v4l2Format.fmt.pix_mp;
        // QUERYBUF and QBUF provide one plane, including for the multi-planar API.
        if (nativeUvc && pixel.num_planes != 1) {
            CAMERA_LOGE("Unsupported UVC plane count %{public}u", pixel.num_planes);
            return RC_ERROR;
        }
        format.fmtdesc.pixelformat = pixel.pixelformat;
        format.fmtdesc.width = pixel.width;
        format.fmtdesc.height = pixel.height;
        format.fmtdesc.sizeimage = pixel.plane_fmt[0].sizeimage;
    } else if (v4l2Format.type == V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        const auto& pixel = v4l2Format.fmt.pix;
        format.fmtdesc.pixelformat = pixel.pixelformat;
        format.fmtdesc.width = pixel.width;
        format.fmtdesc.height = pixel.height;
        format.fmtdesc.sizeimage = pixel.sizeimage;
    }
    return RC_OK;
}

RetCode HosFileFormat::V4L2GetFmt(int fd, DeviceFormat& format)
{
    struct v4l2_format fmt = {};

    if (bufType_ == 0) {
        V4L2SearchBufType(fd);
        if (bufType_ == V4L2_BUF_TYPE_PRIVATE) {
            CAMERA_LOGE("V4L2GetFmt bufType_ == 0\n");
            return RC_ERROR;
        }
    }

    fmt.type = bufType_;
    const auto rc = adapter_->ioctl(fd, VIDIOC_G_FMT, &fmt);
    if (rc < 0) {
        CAMERA_LOGE(
            "error: VIDIOC_G_FMT failed: "
            "%{public}s\n",
            strerror(errno));
        return RC_ERROR;
    }

    return UpdateCaptureFormat(fmt, format, adapter_ == &HosV4L2Dev::GetUvcAdapter());
}

RetCode HosFileFormat::V4L2SetFmt(int fd, DeviceFormat& format)
{
    struct v4l2_format fmt = {};

    if (bufType_ == 0) {
        V4L2SearchBufType(fd);
        if (bufType_ == V4L2_BUF_TYPE_PRIVATE) {
            CAMERA_LOGE("V4L2GetFmt bufType_ == 0\n");
            return RC_ERROR;
        }
    }
    fmt.type = bufType_;

    if (fmt.type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
        fmt.fmt.pix_mp.pixelformat = format.fmtdesc.pixelformat;
        fmt.fmt.pix_mp.width = format.fmtdesc.width;
        fmt.fmt.pix_mp.height = format.fmtdesc.height;
        fmt.fmt.pix_mp.field = V4L2_FIELD_INTERLACED;
        fmt.fmt.pix_mp.num_planes = 1;
        CAMERA_LOGD(
            "VIDIOC_S_FMT fmt=%{public}d "
            "V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE\n",
            int(fmt.fmt.pix_mp.pixelformat));
    } else if (fmt.type == V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        fmt.fmt.pix.pixelformat = format.fmtdesc.pixelformat;
        fmt.fmt.pix.width = format.fmtdesc.width;
        fmt.fmt.pix.height = format.fmtdesc.height;
        CAMERA_LOGD(
            "VIDIOC_S_FMT fmt=%{public}d "
            "fmt.type=%{public}d\n",
            int(fmt.fmt.pix.pixelformat), fmt.type);
    }
    const auto rc = adapter_->ioctl(fd, VIDIOC_S_FMT, &fmt);
    if (rc < 0) {
        CAMERA_LOGE(
            "error: VIDIOC_S_FMT failed: "
            "%{public}s\n",
            strerror(errno));
        return RC_ERROR;
    }

    return UpdateCaptureFormat(fmt, format, adapter_ == &HosV4L2Dev::GetUvcAdapter());
}

RetCode HosFileFormat::V4L2GetCrop(int fd, DeviceFormat& format)
{
    struct v4l2_crop crop = {};

    if (bufType_ == 0) {
        V4L2SearchBufType(fd);
        if (bufType_ == V4L2_BUF_TYPE_PRIVATE) {
            CAMERA_LOGE("V4L2GetFmt bufType_ == 0\n");
            return RC_ERROR;
        }
    }
    crop.type = bufType_;

    const auto rc = adapter_->ioctl(fd, VIDIOC_G_CROP, &crop);
    if (rc < 0) {
        CAMERA_LOGE(
            "error: VIDIOC_G_CROP failed: "
            "%{public}s\n",
            strerror(errno));
        return RC_ERROR;
    }

    format.crop.left = crop.c.left;
    format.crop.top = crop.c.top;
    format.crop.width = crop.c.width;
    format.crop.height = crop.c.height;

    return RC_OK;
}

RetCode HosFileFormat::V4L2SetCrop(int fd, DeviceFormat& format)
{
    struct v4l2_crop crop = {};

    if (bufType_ == 0) {
        V4L2SearchBufType(fd);
        if (bufType_ == V4L2_BUF_TYPE_PRIVATE) {
            CAMERA_LOGE("V4L2GetFmt bufType_ == 0\n");
            return RC_ERROR;
        }
    }

    crop.type = bufType_;
    crop.c.left = format.crop.left;
    crop.c.top = format.crop.top;
    crop.c.width = format.crop.width;
    crop.c.height = format.crop.height;

    const auto rc = adapter_->ioctl(fd, VIDIOC_S_CROP, &crop);
    if (rc < 0) {
        CAMERA_LOGE(
            "error: VIDIOC_S_CROP failed: "
            "%{public}s\n",
            strerror(errno));
        return RC_ERROR;
    }

    return RC_OK;
}

RetCode HosFileFormat::V4L2GetCropCap(int fd, DeviceFormat& format)
{
    struct v4l2_cropcap cropcap = {};

    if (bufType_ == 0) {
        V4L2SearchBufType(fd);
        if (bufType_ == V4L2_BUF_TYPE_PRIVATE) {
            CAMERA_LOGE("V4L2GetFmt bufType_ == 0\n");
            return RC_ERROR;
        }
    }
    cropcap.type = bufType_;

    const auto rc = adapter_->ioctl(fd, VIDIOC_CROPCAP, &cropcap);
    if (rc < 0) {
        CAMERA_LOGE(
            "error: VIDIOC_CROPCAP failed: "
            "%{public}s\n",
            strerror(errno));
        return RC_ERROR;
    }

    format.cropcap.bounds.height = cropcap.bounds.height;
    format.cropcap.bounds.left = cropcap.bounds.left;
    format.cropcap.bounds.top = cropcap.bounds.top;
    format.cropcap.bounds.width = cropcap.bounds.width;

    format.cropcap.defrect.height = cropcap.defrect.height;
    format.cropcap.defrect.left = cropcap.defrect.left;
    format.cropcap.defrect.top = cropcap.defrect.top;
    format.cropcap.defrect.width = cropcap.defrect.width;

    format.cropcap.pixelaspect.denominator = cropcap.pixelaspect.denominator;
    format.cropcap.pixelaspect.numerator = cropcap.pixelaspect.numerator;

    return RC_OK;
}

int HosFileFormat::V4L2OpenDevice(const std::string& deviceName)
{
    if (deviceName.empty() || deviceName.size() >= PATH_MAX || adapter_ == nullptr) {
        return -1;
    }
    const int fd = adapter_->open(deviceName.c_str(), UNISOCV4L2OPENFLAG);
    if (fd < 0) {
        CAMERA_LOGE("V4L2OpenDevice open failed");
    }
    return fd;
}

void HosFileFormat::V4L2CloseDevice(int fd)
{
    if (adapter_->close(fd) < 0) {
        CAMERA_LOGE("V4L2CloseDevice close failed");
    }
}

void HosFileFormat::V4L2MatchDevice(std::vector<std::string>& cameraIDs)
{
    char devName[16] = {0};
    std::string name = DEVICENAMEX;
    int fd = 0;
    int rc = 0;
    size_t sensorNum = cameraIDs.size();

    for (size_t i = 0; i < sensorNum; ++i) {
        if (sprintf_s(devName, sizeof(devName), "%s%zu", name.c_str(), i) < 0) {
            CAMERA_LOGE("%{public}s: sprintf devName failed", __func__);
            continue;
        }

        fd = adapter_->open(devName, UNISOCV4L2OPENFLAG);
        if (fd < 0) {
            CAMERA_LOGE("%{public}s: open devName %{public}s failed", __func__,
                        devName);
            continue;
        }

        rc = V4L2GetCapability(fd, devName, cameraIDs.at(i));
        if (rc == RC_ERROR) {
            CAMERA_LOGE("%{public}s: V4L2GetCapability fail", __func__);
            V4L2CloseDevice(fd);
            continue;
        }
        CAMERA_LOGD("%{public}s: open devName = %{public}s end", __func__,
                    devName);
        V4L2CloseDevice(fd);
    }
    CAMERA_LOGD("%{public}s: open sensorNum =  %{public}d all end", __func__,
                (int)sensorNum);
}

int HosFileFormat::V4L2SearchBufType(int fd)
{
    struct v4l2_capability cap = {};
    bufType_ = V4L2_BUF_TYPE_PRIVATE;

    const auto rc = adapter_->ioctl(fd, VIDIOC_QUERYCAP, &cap);
    if (rc < 0) {
        CAMERA_LOGE("V4L2SearchBufType VIDIOC_QUERYCAP error\n");
        return static_cast<int>(V4L2_BUF_TYPE_PRIVATE);
    }

    const bool nativeUvc = adapter_ == &HosV4L2Dev::GetUvcAdapter();
    const uint32_t caps = nativeUvc && (cap.capabilities & V4L2_CAP_DEVICE_CAPS) != 0 ?
        cap.device_caps : cap.capabilities;
    if ((caps & V4L2_CAP_STREAMING) == 0) {
        CAMERA_LOGE(
            "V4L2SearchBufType capabilities is not support "
            "V4L2_CAP_STREAMING\n");
        return static_cast<int>(V4L2_BUF_TYPE_PRIVATE);
    }

    if (caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) {
        bufType_ = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    } else if (caps & V4L2_CAP_VIDEO_CAPTURE) {
        bufType_ = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    }

    return static_cast<int>(bufType_);
}
}  // namespace OHOS::Camera
