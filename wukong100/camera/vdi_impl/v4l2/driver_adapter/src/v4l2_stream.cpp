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

#include <cstring>
#include <linux/videodev2.h>
#include "v4l2_dev.h"
#include "v4l2_stream.h"

namespace OHOS::Camera {
HosV4L2Streams::HosV4L2Streams(enum v4l2_buf_type bufferType)
    : HosV4L2Streams(bufferType, HosV4L2Dev::v4l2Handle_)
{
}

HosV4L2Streams::HosV4L2Streams(enum v4l2_buf_type bufferType, V4l2AdapterInterface* adapter)
    : adapter_(adapter), bufferType_(bufferType)
{
}

HosV4L2Streams::~HosV4L2Streams() {}

RetCode HosV4L2Streams::V4L2StreamOn(int fd)
{
    enum v4l2_buf_type buf_type = bufferType_;
    CAMERA_LOGD("HosV4L2Streams::V4L2StreamOn\n");

    const auto rc = adapter_->ioctl(fd, VIDIOC_STREAMON, &buf_type);
    if (rc < 0) {
        CAMERA_LOGE("VIDIOC_STREAMON failed: %{public}s\n", strerror(errno));
        return RC_ERROR;
    }

    CAMERA_LOGD("HosV4L2Streams::V4L2StreamOn success\n");

    return RC_OK;
}

RetCode HosV4L2Streams::V4L2StreamOff(int fd)
{
    enum v4l2_buf_type buf_type = bufferType_;
    CAMERA_LOGD("HosV4L2Streams::V4L2StreamOff\n");

    const auto rc = adapter_->ioctl(fd, VIDIOC_STREAMOFF, &buf_type);
    if (rc < 0) {
        CAMERA_LOGE("VIDIOC_STREAMOFF failed: %{public}s\n", strerror(errno));
        return RC_ERROR;
    }

    return RC_OK;
}

RetCode HosV4L2Streams::V4L2StreamFPSGet(int fd, DeviceFormat& format)
{
    struct v4l2_streamparm Stream_Parm = {};

    Stream_Parm.type = bufferType_;

    const auto rc = adapter_->ioctl(fd, VIDIOC_G_PARM, &Stream_Parm);
    if (rc < 0) {
        CAMERA_LOGE("VIDIOC_G_PARM failed: %{public}s\n", strerror(errno));
        return RC_ERROR;
    }

    format.fmtdesc.fps.numerator = Stream_Parm.parm.capture.timeperframe.numerator;
    format.fmtdesc.fps.denominator = Stream_Parm.parm.capture.timeperframe.denominator;

    return RC_OK;
}

RetCode HosV4L2Streams::V4L2StreamFPSSet(int fd, DeviceFormat& format)
{
    struct v4l2_streamparm Stream_Parm = {};

    Stream_Parm.type = bufferType_;

    Stream_Parm.parm.capture.timeperframe.denominator = format.fmtdesc.fps.denominator;
    Stream_Parm.parm.capture.timeperframe.numerator = format.fmtdesc.fps.numerator;

    const auto rc = adapter_->ioctl(fd, VIDIOC_S_PARM, &Stream_Parm);
    if (rc < 0) {
        CAMERA_LOGE("VIDIOC_S_PARM failed: %{public}s\n", strerror(errno));
        return RC_ERROR;
    }

    return RC_OK;
}
} // namespace OHOS::Camera
