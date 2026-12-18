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

#ifndef HOS_CAMERA_UVC_ANNEX_B_H
#define HOS_CAMERA_UVC_ANNEX_B_H

#include <algorithm>
#include <cstdint>

namespace OHOS::Camera::Uvc {

class AnnexBBitReader {
public:
    // Borrow the NAL payload in [data, end) for the lifetime of this reader.
    AnnexBBitReader(const uint8_t* data, const uint8_t* end) : data_(data), end_(end) {}

    // Consume up to 32 bits, failing on truncated input or malformed emulation prevention.
    bool Read(uint32_t count, uint32_t& value)
    {
        if (count > VALUE_BITS) {
            return false;
        }
        value = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (bitsLeft_ == 0 && !NextByte()) {
                return false;
            }
            --bitsLeft_;
            value = (value << 1) | ((byte_ >> bitsLeft_) & 1U);
        }
        return true;
    }

    // Decode an unsigned Exp-Golomb code with at most 31 leading zero bits.
    bool Unsigned(uint32_t& value)
    {
        uint32_t zeros = 0;
        uint32_t bit = 0;
        do {
            if (!Read(1, bit) || (bit == 0 && ++zeros >= VALUE_BITS)) {
                return false;
            }
        } while (bit == 0);
        uint32_t suffix = 0;
        if (!Read(zeros, suffix)) {
            return false;
        }
        value = (1U << zeros) - 1 + suffix;
        return true;
    }

    // Map the Exp-Golomb code to alternating positive and negative values.
    bool Signed(int64_t& value)
    {
        uint32_t code = 0;
        if (!Unsigned(code)) {
            return false;
        }
        value = (code & 1) != 0 ? static_cast<int64_t>(code / 2) + 1 : -static_cast<int64_t>(code / 2);
        return true;
    }

private:
    static constexpr uint32_t VALUE_BITS = 32;

    bool NextByte()
    {
        if (data_ == end_) {
            return false;
        }
        byte_ = *data_++;
        if (zeros_ == 2 && byte_ == 3) {
            if (data_ == end_ || *data_ > 3) {
                return false;
            }
            byte_ = *data_++;
            zeros_ = 0;
        }
        zeros_ = byte_ == 0 ? std::min(zeros_ + 1, 2) : 0;
        bitsLeft_ = 8;
        return true;
    }

    const uint8_t* data_;
    const uint8_t* end_;
    uint32_t bitsLeft_ = 0;
    uint8_t byte_ = 0;
    int zeros_ = 0;
};

// Locate a three- or four-byte prefix, returning end if the packet has none.
inline const uint8_t* FindAnnexBStartCode(const uint8_t* data, const uint8_t* end)
{
    for (; end - data >= 3; ++data) {
        if (data[0] == 0 && data[1] == 0 && (data[2] == 1 ||
            (end - data >= 4 && data[2] == 0 && data[3] == 1))) {
            return data;
        }
    }
    return end;
}

// start must point to a prefix already checked by FindAnnexBStartCode.
inline const uint8_t* AnnexBNalPayload(const uint8_t* start)
{
    return start + (start[2] == 1 ? 3 : 4);
}

// Strip only leading zeros before a complete start code and NAL header.
inline int32_t GetAnnexBLeadingPaddingSize(const uint8_t* data, int32_t size)
{
    constexpr int32_t startCodeZeros = 3;
    const auto* firstNonzero = std::find_if(data, data + size, [](uint8_t byte) { return byte != 0; });
    const auto zeroCount = firstNonzero - data;
    if (zeroCount <= startCodeZeros || zeroCount >= size - 1 || *firstNonzero != 1) {
        return 0;
    }
    // The decoder reports consumed bytes from the NAL start code. Strip padding before submission.
    return static_cast<int32_t>(zeroCount) - startCodeZeros;
}

} // namespace OHOS::Camera::Uvc
#endif // HOS_CAMERA_UVC_ANNEX_B_H
