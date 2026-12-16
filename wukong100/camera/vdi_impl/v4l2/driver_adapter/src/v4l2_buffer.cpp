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

#include "v4l2_buffer.h"

#include <limits>
#include <sys/mman.h>

#include "securec.h"
#include "v4l2_dev.h"

namespace OHOS::Camera {
HosV4L2Buffers::HosV4L2Buffers(enum v4l2_memory memType, enum v4l2_buf_type bufferType)
    : HosV4L2Buffers(memType, bufferType, HosV4L2Dev::v4l2Handle_)
{
}

HosV4L2Buffers::HosV4L2Buffers(enum v4l2_memory memType, enum v4l2_buf_type bufferType, V4l2AdapterInterface* adapter)
    : adapter_(adapter), memoryType_(memType), bufferType_(bufferType)
{
}

HosV4L2Buffers::~HosV4L2Buffers() {}

RetCode HosV4L2Buffers::V4L2ReqBuffers(int fd, int unsigned buffCont)
{
    struct v4l2_requestbuffers req = {};

    CAMERA_LOGD("V4L2ReqBuffers buffCont=%{public}d\n", buffCont);

    req.count = buffCont;
    req.type = bufferType_;
    req.memory = memoryType_;

    if (adapter_->ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        CAMERA_LOGE("does not support memory mapping %{public}s\n",
                    strerror(errno));
        return RC_ERROR;
    }

    if (req.count != buffCont) {
        CAMERA_LOGE("error Insufficient buffer memory on \n");

        req.count = 0;
        req.type = bufferType_;
        req.memory = memoryType_;
        if (adapter_->ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
            CAMERA_LOGE(
                "V4L2ReqBuffers does not release buffer	%{public}s\n",
                strerror(errno));
            return RC_ERROR;
        }

        return RC_ERROR;
    }
    return RC_OK;
}

RetCode HosV4L2Buffers::V4L2QueueBuffer(int fd, const std::shared_ptr<FrameSpec>& frameSpec)
{
    if (frameSpec == nullptr || frameSpec->buffer_ == nullptr) {
        return RC_ERROR;
    }

    struct v4l2_buffer buf = {};
    struct v4l2_plane planes[1] = {};
    if (bufferType_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
        buf.m.planes = planes;
    }

    std::lock_guard<std::mutex> lock(bufferLock_);
    const auto index = static_cast<uint32_t>(frameSpec->buffer_->GetIndex());
    if (memoryType_ == V4L2_MEMORY_MMAP && adapterBufferMap_.count(index) == 0) {
        return RC_ERROR;
    }
    MakeInqueueBuffer(buf, frameSpec);
    if (adapter_->ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
        CAMERA_LOGE("VIDIOC_QBUF failed: %{public}s", strerror(errno));
        return RC_ERROR;
    }
    queueBuffers_[fd][buf.index] = frameSpec;
    ++bufCont;
    return RC_OK;
}

void HosV4L2Buffers::MakeInqueueBuffer(
    struct v4l2_buffer& buf, const std::shared_ptr<FrameSpec>& frameSpec)
{
    CAMERA_LOGD("HosV4L2Buffers::MakeInqueueBuffer in.");

    buf.index = (uint32_t)frameSpec->buffer_->GetIndex();
    buf.type = bufferType_;
    buf.memory = memoryType_;

    switch (memoryType_) {
        case V4L2_MEMORY_MMAP:
            SetMmapInqueueBuffer(buf, frameSpec);
            break;
        case V4L2_MEMORY_USERPTR:
            SetInqueueBuffer(buf, frameSpec);
            break;
        case V4L2_MEMORY_OVERLAY:
            break;
        default:
            CAMERA_LOGE("It can not be happening - incorrect memoryType\n");
            return;
    }
    return;
}

void HosV4L2Buffers::SetInqueueBuffer(
    struct v4l2_buffer& buf, const std::shared_ptr<FrameSpec>& frameSpec)
{
    CAMERA_LOGD("HosV4L2Buffers::SetInqueueBuffer in.");
    if (bufferType_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
        buf.m.planes[0].length = frameSpec->buffer_->GetSize();
        buf.m.planes[0].m.userptr =
            (unsigned long)frameSpec->buffer_->GetVirAddress();
        buf.length = 1;
    } else if (bufferType_ == V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        buf.length = frameSpec->buffer_->GetSize();
        buf.m.userptr = (unsigned long)frameSpec->buffer_->GetVirAddress();
    }
    return;
}

void HosV4L2Buffers::SetMmapInqueueBuffer(
    struct v4l2_buffer& buf, const std::shared_ptr<FrameSpec>& frameSpec)
{
    CAMERA_LOGD("HosV4L2Buffers::SetMmapInqueueBuffer in.");
    if (bufferType_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
        buf.m.planes[0].length = adapterBufferMap_[buf.index].length;
        buf.m.planes[0].m.mem_offset = adapterBufferMap_[buf.index].offset;
        buf.length = 1;
    } else if (bufferType_ == V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        buf.length = adapterBufferMap_[buf.index].length;
        buf.m.offset = adapterBufferMap_[buf.index].offset;
    }
    return;
}

static void SetFrameTimestamp(const timeval& timestamp, IBuffer& buffer)
{
    constexpr int64_t microsPerSecond = 1000000;
    constexpr uint64_t nanosPerMicrosecond = 1000;
    constexpr uint64_t nanosPerSecond = microsPerSecond * nanosPerMicrosecond;
    if (timestamp.tv_sec < 0 || timestamp.tv_usec < 0 || timestamp.tv_usec >= microsPerSecond) {
        return;
    }

    const auto seconds = static_cast<uint64_t>(timestamp.tv_sec);
    const auto nanos = static_cast<uint64_t>(timestamp.tv_usec) * nanosPerMicrosecond;
    if (seconds <= (std::numeric_limits<uint64_t>::max() - nanos) / nanosPerSecond) {
        buffer.SetTimestamp(seconds * nanosPerSecond + nanos);
    }
}

bool HosV4L2Buffers::CopyMappedFrame(uint32_t index, uint32_t bytesUsed, uint32_t offset, IBuffer& buffer)
{
    const auto mapping = adapterBufferMap_.find(index);
    if (mapping == adapterBufferMap_.end()) {
        return false;
    }

    const auto& mapped = mapping->second;
    // Some built-in ISP drivers leave bytesused at zero for raw frames.
    const uint32_t length = bytesUsed == 0 ? mapped.length : bytesUsed - offset;
    auto* destination = buffer.GetVirAddress();
    if (mapped.start == nullptr || mapped.start == MAP_FAILED || destination == nullptr ||
        offset > mapped.length || length == 0 || length > mapped.length - offset || length > buffer.GetSize()) {
        return false;
    }
    const auto* source = static_cast<const uint8_t*>(mapped.start) + offset;
    return memcpy_s(destination, length, source, length) == EOK;
}

bool HosV4L2Buffers::PrepareDequeuedFrame(const v4l2_buffer& buf, uint32_t bytesUsed, uint32_t offset,
    IBuffer& buffer)
{
    if ((buf.flags & V4L2_BUF_FLAG_ERROR) != 0 || bytesUsed < offset) {
        return false;
    }

    const uint32_t length = bytesUsed - offset;
    const auto maxFrameSize = static_cast<uint32_t>(std::numeric_limits<int32_t>::max());
    if (length > maxFrameSize || length > buffer.GetSize() ||
        (length == 0 && adapter_ == &HosV4L2Dev::GetUvcAdapter())) {
        return false;
    }
    if (memoryType_ == V4L2_MEMORY_MMAP && !CopyMappedFrame(buf.index, bytesUsed, offset, buffer)) {
        return false;
    }
    buffer.SetEsFrameSize(static_cast<int32_t>(length));
    SetFrameTimestamp(buf.timestamp, buffer);
    return true;
}

RetCode HosV4L2Buffers::V4L2DequeueBuffer(int fd)
{
    struct v4l2_buffer buf = {};
    struct v4l2_plane planes[1] = {};
    if (bufCont < 1) {
        return RC_ERROR;
    }
    buf.type = bufferType_;
    buf.memory = memoryType_;
    const bool multiplanar = bufferType_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (multiplanar) {
        buf.m.planes = planes;
        buf.length = 1;
    }
    if (adapter_->ioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
        return RC_ERROR;
    }

    std::shared_ptr<FrameSpec> frame;
    BufCallback callback;
    {
        std::lock_guard<std::mutex> lock(bufferLock_);
        auto stream = queueBuffers_.find(fd);
        if (stream == queueBuffers_.end()) {
            return RC_ERROR;
        }
        auto queued = stream->second.find(buf.index);
        if (queued == stream->second.end()) {
            return RC_ERROR;
        }
        frame = queued->second;
        stream->second.erase(queued);
        --bufCont;
        callback = dequeueBuffer_;

        const uint32_t bytesUsed = multiplanar ? planes[0].bytesused : buf.bytesused;
        const uint32_t offset = multiplanar ? planes[0].data_offset : 0;
        auto& buffer = *frame->buffer_;
        if (!PrepareDequeuedFrame(buf, bytesUsed, offset, buffer)) {
            buffer.SetEsFrameSize(0);
            buffer.SetBufferStatus(CAMERA_BUFFER_STATUS_DROP);
        }
    }

    if (callback == nullptr) {
        return RC_ERROR;
    }
    callback(frame);
    return RC_OK;
}

RetCode HosV4L2Buffers::V4L2AllocBuffer(int fd, int buffcont)
{
    for (int i = 0; i < buffcont; i++) {
        struct v4l2_buffer buf = {};
        struct v4l2_plane planes[1] = {};
        CAMERA_LOGD("V4L2AllocBuffer %{public}d\n", i);

        buf.type = bufferType_;
        buf.memory = memoryType_;
        buf.index = i;
        if (bufferType_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            buf.m.planes = planes;
            buf.length = 1;
        }

        if (adapter_->ioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
            CAMERA_LOGE(
                "VIDIOC_QUERYBUF "
                "buf.index = "
                "%{public}d,failed: %{public}s\n",
                i, strerror(errno));
            return RC_ERROR;
        }

        CAMERA_LOGD("buf.length = %{public}d buf.index = %{public}d\n",
                    buf.length, buf.index);
        if (buf.length <= 0) {
            CAMERA_LOGE("RROR:user buff V4L2 buf.length failed\n");
            return RC_ERROR;
        }
        if (memoryType_ == V4L2_MEMORY_MMAP) {
            if (SetAdapterBuffer(fd, buf) != RC_OK) {
                return RC_ERROR;
            }
        }
    }
    return RC_OK;
}

RetCode HosV4L2Buffers::V4L2AllocBuffer(
    int fd, const std::shared_ptr<FrameSpec>& frameSpec)
{
    struct v4l2_buffer buf = {};
    struct v4l2_plane planes[1] = {};
    CAMERA_LOGD("V4L2AllocBuffer\n");

    if (frameSpec == nullptr || frameSpec->buffer_ == nullptr) {
        CAMERA_LOGE("V4L2AllocBuffer frameSpec is NULL\n");
        return RC_ERROR;
    }

    buf.type = bufferType_;
    buf.memory = memoryType_;
    buf.index = (uint32_t)frameSpec->buffer_->GetIndex();
    if (bufferType_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
        buf.m.planes = planes;
        buf.length = 1;
    }

    if (adapter_->ioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
        CAMERA_LOGE(
            "VIDIOC_QUERYBUF failed: "
            "%{public}s\n",
            strerror(errno));
        return RC_ERROR;
    }

    CAMERA_LOGD(
        "buf.length = %{public}d frameSpec->buffer_->GetSize() = %{public}d "
        "buf.index = %{public}d\n",
        buf.length, frameSpec->buffer_->GetSize(), buf.index);
    if (buf.length > frameSpec->buffer_->GetSize()) {
        CAMERA_LOGE("RROR:user buff < V4L2 buf.length\n");
        return RC_ERROR;
    }
    if (memoryType_ == V4L2_MEMORY_MMAP) {
        return SetAdapterBuffer(fd, buf);
    }
    return RC_OK;
}

RetCode HosV4L2Buffers::SetAdapterBuffer(int fd, struct v4l2_buffer& buf)
{
    const bool multiplanar = bufferType_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    const uint32_t length = multiplanar ? buf.m.planes[0].length : buf.length;
    const uint32_t offset = multiplanar ? buf.m.planes[0].m.mem_offset : buf.m.offset;
    if (length == 0) {
        return RC_ERROR;
    }

    std::lock_guard<std::mutex> lock(bufferLock_);
    const auto mapping = adapterBufferMap_.find(buf.index);
    if (mapping != adapterBufferMap_.end()) {
        const auto& mapped = mapping->second;
        return mapped.length == length && mapped.offset == offset ? RC_OK : RC_ERROR;
    }
    void* address = adapter_->mmap(nullptr, length, PROT_READ | PROT_WRITE, bufferType_, fd, offset);
    if (address == MAP_FAILED || address == nullptr) {
        CAMERA_LOGE("V4L2 mmap failed for index %{public}u", buf.index);
        return RC_ERROR;
    }
    adapterBufferMap_.emplace(buf.index, AdapterBuffer {address, length, offset, nullptr, 0, 0});
    return RC_OK;
}

RetCode HosV4L2Buffers::V4L2ReleaseBuffers(int fd)
{
    std::lock_guard<std::mutex> lock(bufferLock_);
    queueBuffers_.erase(fd);
    bufCont = 0;
    // The ISP can retire its buffers during STREAMOFF. A failed lookup in
    // the vendor adapter must not leave that address live for the next stream.
    const bool nativeUvc = adapter_ == &HosV4L2Dev::GetUvcAdapter();
    for (auto it = adapterBufferMap_.begin(); it != adapterBufferMap_.end();) {
        const auto& mapped = it->second;
        const int result = adapter_->munmap(mapped.start, mapped.length);
        if (nativeUvc && result < 0) {
            CAMERA_LOGE("V4L2 munmap failed for index %{public}u", it->first);
            ++it;
        } else {
            it = adapterBufferMap_.erase(it);
        }
    }
    return adapterBufferMap_.empty() ? V4L2ReqBuffers(fd, 0) : RC_ERROR;
}

void HosV4L2Buffers::SetV4L2BuffersCallback(BufCallback cb)
{
    CAMERA_LOGD("HosV4L2Buffers::SetV4L2BuffersCallback OK.");
    std::lock_guard<std::mutex> lock(bufferLock_);
    dequeueBuffer_ = cb;
}

RetCode HosV4L2Buffers::Flush(int fd)
{
    CAMERA_LOGD("HosV4L2Buffers::Flush\n");
    return RC_OK;
}

void HosV4L2Buffers::ReSetBufCont() { bufCont = 0; }
}  // namespace OHOS::Camera
