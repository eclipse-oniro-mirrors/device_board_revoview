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

#include "v4l2_uvc.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iterator>
#include <mutex>
#include <poll.h>

#include "securec.h"
#include "v4l2_control.h"
#include "v4l2_dev.h"
#include "v4l2_fileformat.h"

namespace OHOS::Camera {
namespace {
std::atomic<bool> g_uvcDetectEnable {false};
constexpr char UVC_DRIVER[] = "uvcvideo";
constexpr char VIDEO_PREFIX[] = "video";
constexpr size_t VIDEO_PREFIX_LENGTH = sizeof(VIDEO_PREFIX) - 1;

bool IsUvcCapture(const v4l2_capability& cap)
{
    const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) != 0 ? cap.device_caps : cap.capabilities;
    return strncmp(reinterpret_cast<const char*>(cap.driver), UVC_DRIVER, sizeof(cap.driver)) == 0 &&
        (caps & V4L2_CAP_STREAMING) != 0 && (caps & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_CAPTURE_MPLANE)) != 0;
}

std::string MatchUvcDevice(const std::string& name, const std::string& path, bool added)
{
    std::lock_guard<std::mutex> lock(HosV4L2Dev::deviceFdLock_);
    auto& devices = HosV4L2Dev::deviceMatch;
    if (!added) {
        const auto found = devices.find(name);
        if (found == devices.end() || found->second != path) {
            return {};
        }
        devices.erase(found);
        return name;
    }
    const auto sameNode = [&name, &path](const auto& entry) {
        return entry.first.rfind(name, 0) == 0 && entry.second == path;
    };
    if (std::any_of(devices.begin(), devices.end(), sameNode)) {
        return {};
    }
    for (int index = 0; index < MAXUVCNODE; ++index) {
        const std::string candidate = index == 0 ? name : name + std::to_string(index);
        if (devices.emplace(candidate, path).second) {
            return candidate;
        }
    }
    return {};
}
} // namespace

HosV4L2UVC::HosV4L2UVC() {}
HosV4L2UVC::~HosV4L2UVC() {}

void HosV4L2UVC::V4L2UvcSearchCapability(const std::string devName,
                                         const std::string v4l2Device,
                                         bool inOut)
{
    control_.clear();
    format_.clear();
    if (!inOut || devName.empty() || v4l2Device.empty()) {
        return;
    }
    char absPath[PATH_MAX] = {};
    if (realpath(v4l2Device.c_str(), absPath) == nullptr) {
        CAMERA_LOGE("UVC realpath failed");
        return;
    }
    auto& adapter = HosV4L2Dev::GetUvcAdapter();
    HosFileFormat fileFormat(&adapter);
    const int fd = fileFormat.V4L2OpenDevice(absPath);
    if (fd < 0) {
        return;
    }

    HosV4L2Control control(&adapter);
    if (fileFormat.V4L2GetFmtDescs(fd, format_) != RC_OK || control.V4L2GetControls(fd, control_) != RC_OK) {
        CAMERA_LOGW("Failed to query UVC capabilities");
    }
    fileFormat.V4L2CloseDevice(fd);
}

void HosV4L2UVC::V4L2UvcMatchDev(const std::string name, const std::string v4l2Device, bool inOut)
{
    V4L2UvcSearchCapability(name, v4l2Device, inOut);
    if (inOut && (control_.empty() || format_.empty())) {
        CAMERA_LOGW("UVC %{public}s has no usable controls or capture formats", v4l2Device.c_str());
        return;
    }

    const auto deviceName = MatchUvcDevice(name, v4l2Device, inOut);
    if (!deviceName.empty()) {
        uvcCallbackFun_(deviceName, control_, format_, inOut);
    }
}

RetCode HosV4L2UVC::V4L2UvcGetCap(const std::string v4l2Device,
                                  struct v4l2_capability& cap)
{
    char absPath[PATH_MAX] = {};
    if (realpath(v4l2Device.c_str(), absPath) == nullptr) {
        CAMERA_LOGE("UVC realpath failed");
        return RC_ERROR;
    }
    auto& adapter = HosV4L2Dev::GetUvcAdapter();
    HosFileFormat fileFormat(&adapter);
    const int fd = fileFormat.V4L2OpenDevice(absPath);
    if (fd < 0) {
        return RC_ERROR;
    }
    const auto rc = adapter.ioctl(fd, VIDIOC_QUERYCAP, &cap);
    fileFormat.V4L2CloseDevice(fd);
    return rc == 0 && IsUvcCapture(cap) ? RC_OK : RC_ERROR;
}

RetCode HosV4L2UVC::V4L2UVCGetCapability(int fd, const std::string devName,
                                         std::string& cameraId)
{
    struct v4l2_capability capability = {};

    if (HosV4L2Dev::GetUvcAdapter().ioctl(fd, VIDIOC_QUERYCAP, &capability) != 0 ||
        !IsUvcCapture(capability) || cameraId != reinterpret_cast<const char*>(capability.driver)) {
        return RC_ERROR;
    }
    V4L2UvcMatchDev(cameraId, devName, true);
    return RC_OK;
}

void HosV4L2UVC::V4L2UvcEnmeDevices()
{
    struct stat sta = {};
    std::string name = DEVICENAMEX;
    char devName[16] = {0};
    std::string cameraId = UVC_DRIVER;
    HosFileFormat fileFormat(&HosV4L2Dev::GetUvcAdapter());

    for (int j = 0; j < MAXVIDEODEVICE; ++j) {
        if ((sprintf_s(devName, sizeof(devName), "%s%d", name.c_str(), j)) <
            0) {
            CAMERA_LOGE("%{public}s: sprintf devName failed", __func__);
            return;
        }

        if (stat(devName, &sta) != 0) {
            continue;
        }

        if (!S_ISCHR(sta.st_mode)) {
            continue;
        }

        const int fd = fileFormat.V4L2OpenDevice(devName);
        if (fd < 0) {
            continue;
        }

        if (V4L2UVCGetCapability(fd, devName, cameraId) != RC_OK) {
            CAMERA_LOGD("Skipping non-UVC capture node");
        }
        fileFormat.V4L2CloseDevice(fd);
    }
}

const char* HosV4L2UVC::V4L2GetUsbValue(const char* key, const char* str,
                                        int len)
{
    if (key == nullptr || str == nullptr || len <= 0 || strlen(key) > len) {
        return nullptr;
    }

    const char* pos = strstr(str, key);
    if (pos == nullptr) {
        return nullptr;
    }

    if (pos + strlen(key) - str > len) {
        return nullptr;
    }
    return pos + strlen(key);
}

void HosV4L2UVC::V4L2GetUsbString(std::string& action, std::string& subsystem,
                                  std::string& devnode, char* buf,
                                  unsigned int len)
{
    int lineLen = 0;
    int pos = 0;
    const char* retVal;

    CAMERA_LOGD("UVC:V4L2GetUsbString enter\n");

    lineLen = strlen(buf);
    while (pos + lineLen < len && lineLen) {
        if (action == "") {
            retVal = V4L2GetUsbValue("ACTION=", buf + pos, lineLen);
            if (retVal == nullptr) {
                action = "";
            } else {
                action = std::string(retVal);
                CAMERA_LOGD("UVC:V4L2GetUsbString action %{public}s\n",
                            action.c_str());
            }
        }

        if (subsystem == "") {
            retVal = V4L2GetUsbValue("SUBSYSTEM=", buf + pos, lineLen);
            if (retVal == nullptr) {
                subsystem = "";
            } else {
                subsystem = std::string(retVal);
                CAMERA_LOGD("UVC:V4L2GetUsbString subsystem %{public}s\n",
                            subsystem.c_str());
            }
        }

        if (devnode == "") {
            retVal = V4L2GetUsbValue("DEVNAME=", buf + pos, lineLen);
            if (retVal == nullptr) {
                devnode = "";
            } else {
                devnode = std::string(retVal);
                CAMERA_LOGD("UVC:V4L2GetUsbString devnode %{public}s\n",
                            devnode.c_str());
            }
        }

        pos += lineLen + 1;
        lineLen = strlen(buf + pos);
    }

    CAMERA_LOGD("UVC:V4L2GetUsbString exit\n");
}

void HosV4L2UVC::loopUvcDevice()
{
    constexpr int pollTimeoutMs = 1000;
    constexpr size_t bufferSize = 4096;
    constexpr size_t deviceIndex = 0;
    constexpr size_t stopIndex = 1;
    pollfd fds[] {{uDevFd_, POLLIN, 0}, {eventFd_, POLLIN, 0}};
    V4L2UvcEnmeDevices();
    while (g_uvcDetectEnable) {
        const int ready = poll(fds, std::size(fds), pollTimeoutMs);
        if (ready == 0 || (ready < 0 && errno == EINTR)) {
            continue;
        }
        if (ready < 0 || fds[stopIndex].revents != 0 ||
            (fds[deviceIndex].revents & (POLLHUP | POLLNVAL)) != 0) {
            break;
        }
        char buf[bufferSize] = {};
        sockaddr_nl sender {};
        socklen_t senderLength = sizeof(sender);
        const ssize_t len = recvfrom(uDevFd_, buf, sizeof(buf) - 1, MSG_DONTWAIT,
            reinterpret_cast<sockaddr*>(&sender), &senderLength);
        if (len > 0 && senderLength == sizeof(sender) && sender.nl_family == AF_NETLINK && sender.nl_pid == 0 &&
            CheckBuf(static_cast<unsigned int>(len), buf) != 0) {
            break;
        }
    }
}

int HosV4L2UVC::CheckBuf(unsigned int len, char* buf)
{
    if (!g_uvcDetectEnable) {
        return -1;
    }
    if (len == 0 || buf == nullptr) {
        return 0;
    }
    std::string action;
    std::string subsystem;
    std::string devnode;
    V4L2GetUsbString(action, subsystem, devnode, buf, len);
    UpdateV4L2UvcMatchDev(action, subsystem, devnode);
    return 0;
}

void HosV4L2UVC::UpdateV4L2UvcMatchDev(std::string& action,
                                       std::string& subsystem,
                                       std::string& devnode)
{
    if (subsystem != "video4linux" || devnode.rfind(VIDEO_PREFIX, 0) != 0 || devnode.size() <= VIDEO_PREFIX_LENGTH ||
        devnode.find_first_not_of("0123456789", VIDEO_PREFIX_LENGTH) != std::string::npos) {
        return;
    }

    const std::string devName = "/dev/" + devnode;
    if (action == "remove") {
        std::string name;
        {
            std::lock_guard<std::mutex> lock(HosV4L2Dev::deviceFdLock_);
            const auto& devices = HosV4L2Dev::deviceMatch;
            const auto found = std::find_if(devices.begin(), devices.end(), [&devName](const auto& entry) {
                return entry.first.rfind(UVC_DRIVER, 0) == 0 && entry.second == devName;
            });
            if (found != devices.end()) {
                name = found->first;
            }
        }
        if (!name.empty()) {
            V4L2UvcMatchDev(name, devName, false);
        }
    } else if (action == "add") {
        // Wait for the device node only on add. Other kernel events must not delay removal.
        constexpr auto deviceReadyDelay = std::chrono::milliseconds(200);
        std::this_thread::sleep_for(deviceReadyDelay);
        v4l2_capability cap {};
        if (g_uvcDetectEnable && V4L2UvcGetCap(devName, cap) == RC_OK) {
            V4L2UvcMatchDev(reinterpret_cast<const char*>(cap.driver), devName, true);
        }
    }
}

void HosV4L2UVC::V4L2UvcDetectUnInit()
{
    if (uvcDetectThread_ == nullptr) {
        return;
    }
    g_uvcDetectEnable = false;
    const uint64_t stop = 1;
    ssize_t written;
    do {
        written = write(eventFd_, &stop, sizeof(stop));
    } while (written < 0 && errno == EINTR);
    if (written != static_cast<ssize_t>(sizeof(stop))) {
        CAMERA_LOGW("UVC eventfd wakeup failed, waiting for poll timeout");
    }
    uvcDetectThread_->join();
    delete uvcDetectThread_;
    uvcDetectThread_ = nullptr;
    close(uDevFd_);
    close(eventFd_);
    uDevFd_ = -1;
    eventFd_ = -1;
    uvcDetectEnable_ = 0;
}

RetCode HosV4L2UVC::V4L2UvcDetectInit(UvcCallback cb)
{
    int rc = 0;
    struct sockaddr_nl nls;

    CAMERA_LOGD("UVC:V4L2Detect enter\n");

    if (cb == nullptr || uvcDetectEnable_) {
        CAMERA_LOGE("UVC:V4L2Detect is on or UvcCallback is NULL\n");
        return RC_ERROR;
    }

    uvcCallbackFun_ = cb;

    uDevFd_ = socket(PF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT);
    if (uDevFd_ < 0) {
        CAMERA_LOGE("UVC:V4L2Detect socket() error\n");
        return RC_ERROR;
    }

    memset_s(&nls, sizeof(nls), 0, sizeof(nls));
    nls.nl_family = AF_NETLINK;
    nls.nl_pid = getpid();
    nls.nl_groups = 1;
    rc = bind(uDevFd_, (struct sockaddr*)&nls, sizeof(nls));
    if (rc < 0) {
        CAMERA_LOGE("UVC:V4L2Detect bind() error\n");
        goto error;
    }

    eventFd_ = eventfd(0, 0);
    if (eventFd_ < 0) {
        CAMERA_LOGE("UVC:V4L2Detect eventfd error\n");
        goto error;
    }

    g_uvcDetectEnable = true;
    uvcDetectEnable_ = 1;
    uvcDetectThread_ =
        new (std::nothrow) std::thread(&HosV4L2UVC::loopUvcDevice, this);
    if (uvcDetectThread_ == nullptr) {
        g_uvcDetectEnable = false;
        CAMERA_LOGE("UVC:V4L2Detect create loopUVCDevice thread error\n");
        goto error1;
    }
    return RC_OK;

error1:
    close(eventFd_);
    uvcDetectEnable_ = 0;
    uvcCallbackFun_ = nullptr;
error:
    close(uDevFd_);

    return RC_ERROR;
}
}  // namespace OHOS::Camera
