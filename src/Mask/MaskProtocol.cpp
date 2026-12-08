/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "MaskProtocol.h"

#include <algorithm>

namespace mediakit {
namespace MaskProto {

namespace {

template <typename T>
void putLE(std::string &out, T v) {
    for (size_t i = 0; i < sizeof(T); ++i) {
        out.push_back(static_cast<char>((static_cast<uint64_t>(v) >> (8 * i)) & 0xFF));
    }
}

template <typename T>
T getLE(const char *p) {
    auto u = reinterpret_cast<const uint8_t *>(p);
    uint64_t v = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
        v |= static_cast<uint64_t>(u[i]) << (8 * i);
    }
    return static_cast<T>(v);
}

void putHeader(std::string &out, uint8_t type, size_t length) {
    putLE<uint16_t>(out, kMagic);
    out.push_back(static_cast<char>(kVersion));
    out.push_back(static_cast<char>(type));
    putLE<uint32_t>(out, static_cast<uint32_t>(length));
}

bool isFrame(uint8_t type) {
    return type == kFrame || type == kOutFrame;
}

} // namespace

std::string encode(uint8_t type, const std::string &payload) {
    std::string out;
    out.reserve(kHeaderSize + payload.size());
    putHeader(out, type, payload.size());
    out.append(payload);
    return out;
}

std::string encodeFrame(uint8_t type, uint32_t epoch, bool key_frame, int64_t pts_us, const char *data, size_t size) {
    std::string out;
    out.reserve(kHeaderSize + kFrameFieldsSize + size);
    putHeader(out, type, kFrameFieldsSize + size);
    putLE<uint32_t>(out, epoch);
    putLE<uint32_t>(out, key_frame ? kFlagKeyFrame : 0);
    putLE<int64_t>(out, pts_us);
    out.append(data, size);
    return out;
}

bool parseFrame(const Message &msg, FrameInfo &out) {
    if (!isFrame(msg.type) || msg.payload.size() < kFrameFieldsSize) {
        return false;
    }
    const char *p = msg.payload.data();
    out.epoch = getLE<uint32_t>(p);
    out.flags = getLE<uint32_t>(p + 4);
    out.pts_us = getLE<int64_t>(p + 8);
    out.data = p + kFrameFieldsSize;
    out.size = msg.payload.size() - kFrameFieldsSize;
    return true;
}

bool Decoder::fail(std::string error) {
    _error = std::move(error);
    return false;
}

bool Decoder::input(const char *data, size_t size) {
    while (true) {
        if (!_in_payload) {
            if (!size) {
                return true;
            }
            auto take = std::min(kHeaderSize - _header.size(), size);
            _header.append(data, take);
            data += take;
            size -= take;
            if (_header.size() < kHeaderSize) {
                return true;
            }
            const char *h = _header.data();
            if (getLE<uint16_t>(h) != kMagic) {
                return fail("bad magic " + std::to_string(getLE<uint16_t>(h)));
            }
            if (static_cast<uint8_t>(h[2]) != kVersion) {
                return fail("protocol version " + std::to_string(static_cast<uint8_t>(h[2])) + ", expected " + std::to_string(kVersion));
            }
            _length = getLE<uint32_t>(h + 4);
            if (_length > kMaxPayload) {
                return fail("payload of " + std::to_string(_length) + " bytes over the limit");
            }
            _msg.type = static_cast<uint8_t>(h[3]);
            _msg.payload.clear();
            _header.clear();
            _in_payload = true;
        }
        auto take = std::min(_length - _msg.payload.size(), size);
        if (take) {
            if (_msg.payload.empty()) {
                // 数据到了才按整条预留，只有头的消息不占内存 / Reserve the whole payload once data arrives, not for a bare header
                _msg.payload.reserve(_length);
            }
            _msg.payload.append(data, take);
            data += take;
            size -= take;
        }
        if (_msg.payload.size() < _length) {
            return true;
        }
        _in_payload = false;
        if (isFrame(_msg.type) && _length < kFrameFieldsSize) {
            return fail("frame message type " + std::to_string(_msg.type) + " shorter than its fields");
        }
        Message msg = std::move(_msg);
        _msg = Message();
        _cb(msg);
    }
}

} // namespace MaskProto
} // namespace mediakit
