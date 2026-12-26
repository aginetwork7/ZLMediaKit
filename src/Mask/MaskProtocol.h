/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_MASKPROTOCOL_H
#define ZLMEDIAKIT_MASKPROTOCOL_H

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>

namespace mediakit {

// media service <-> edge-mask 打码会话协议（与 edge-mask 仓库的 src/ipc/protocol.h 一致，两边的测试用同一组字节
// 校验线上格式，见 tests/test_mask_fail_closed.cpp）：每条消息 = 8 字节头 + 负载，整数一律小端序。
//   头：magic u16 = 0x4D45（"EM"）、version u8 = 1、type u8、length u32（负载字节数）
//   控制消息的负载是 JSON；FRAME / OUT_FRAME 的负载是 epoch u32、flags u32（bit0 关键帧）、pts i64（微秒）+ 压缩帧
// Session protocol between the media service and edge-mask (matches src/ipc/protocol.h in the edge-mask repo; both
// sides check the wire format against the same bytes, see tests/test_mask_fail_closed.cpp). Each message = 8-byte
// header + payload, little-endian integers.
//   Header: magic u16 = 0x4D45 ("EM"), version u8 = 1, type u8, length u32 (payload bytes)
//   Control payloads are JSON; a FRAME / OUT_FRAME payload is epoch u32, flags u32 (bit0 keyframe), pts i64 (us)
//   followed by the compressed frame
namespace MaskProto {

constexpr uint16_t kMagic = 0x4D45;
constexpr uint8_t kVersion = 1;
constexpr size_t kHeaderSize = 8;
constexpr size_t kMaxPayload = 16 * 1024 * 1024;
constexpr size_t kFrameFieldsSize = 16; // epoch u32 + flags u32 + pts_us i64
constexpr uint32_t kFlagKeyFrame = 0x1;

enum Type : uint8_t {
    kOpen = 0x01,      // -> 引擎：源流规格 + 打码参数 / -> engine: source spec + mask params
    kOpenAck = 0x02,   // <- 引擎：输出方案 / <- engine: output plan
    kBusy = 0x03,      // <- 引擎：拒绝（reason = busy / engine-unavailable / bad-request），随后断开
                       // <- engine: refused (reason = busy / engine-unavailable / bad-request), then disconnects
    kError = 0x04,     // <- 引擎：会话出错，随后断开 / <- engine: session failed, then disconnects
    kFrame = 0x10,     // -> 引擎：一个压缩帧 / -> engine: one access unit
    kOutFrame = 0x11,  // <- 引擎：打码后的压缩帧，带回输入的 epoch 和 pts / <- engine: masked access unit
    kFlush = 0x20,     // -> 引擎：seek，JSON {"epoch":N} / -> engine: seek
    kSpeed = 0x21,     // -> 引擎：改倍速，JSON {"speed":x,"epoch":N} / -> engine: speed change
    kSpeedAck = 0x22,  // <- 引擎：{"ok":true,...} / {"ok":false,"reason","detail"}
    kClose = 0x30,     // -> 引擎：结束会话 / -> engine: end of session
};

// 引擎拒绝原因里表示“名额暂时不够、可重试”的那个（BUSY、SPEED_ACK 的 reason），RTSP 据此回 453（设备转 1077）
// The refusal reason meaning "no room now, retry later" (BUSY and SPEED_ACK reason); RTSP answers it with 453
constexpr const char kReasonBusy[] = "busy";
// 设备资源不够、一时恢复不了（可用内存低于下限、主循环接不进会话、硬件编解码器分配失败），RTSP 回 507（设备转 1078）
// The device is short of resources and will not recover soon (memory below the floor, a stuck main loop, hardware
// codecs that cannot be allocated): RTSP answers 507
constexpr const char kReasonOverloaded[] = "overloaded";
// 引擎在限定时间内没回 OPEN_ACK / SPEED_ACK。不能断定是设备资源不够（比如 edge-mask 还在启动、预热），按 503 处理
// No OPEN_ACK / SPEED_ACK in time. It does not tell the device is short of resources (edge-mask may still be
// starting or warming up), so it is answered 503
constexpr const char kReasonTimeout[] = "timeout";

// 引擎拒绝原因对应的 RTSP 状态行，打码 PLAY 和改倍速共用，拉流方（box rtsplib）按它区分：
// - 453 Not Enough Bandwidth：名额不够（busy），稍后可重试，设备转 1077；
// - 507 Insufficient Resources：设备资源不够（overloaded），设备转 1078。RTSP/1.0（RFC 2326）没有定义 507，借用 HTTP 的
//   状态码，只在打码流上出现；
// - 503 Service Unavailable：其他（引擎超时没回复、引擎不可用、会话出错、打码流已关闭），设备转 23003
// The RTSP status line for an engine refusal reason, shared by masked PLAY and speed changes; the puller (box rtsplib)
// tells them apart:
// - 453 Not Enough Bandwidth: no room (busy), retry later; the device answers 1077;
// - 507 Insufficient Resources: the device is short of resources (overloaded); the device answers 1078. RTSP/1.0
//   (RFC 2326) has no 507: it is borrowed from HTTP and used on masked streams only;
// - 503 Service Unavailable: anything else (no answer in time, engine unavailable, session error, masked stream
//   closed); the device answers 23003
inline const char *refusalStatus(const std::string &reason) {
    auto starts = [&reason](const char *prefix) { return reason.compare(0, strlen(prefix), prefix) == 0; };
    if (starts(kReasonBusy)) {
        return "453 Not Enough Bandwidth";
    }
    if (starts(kReasonOverloaded)) {
        return "507 Insufficient Resources";
    }
    return "503 Service Unavailable";
}

struct Message {
    uint8_t type = 0;
    std::string payload;
};

struct FrameInfo {
    uint32_t epoch = 0;
    uint32_t flags = 0;
    int64_t pts_us = 0;
    // 指向消息负载（不拥有），只在回调期间有效，需要保留时必须拷贝
    // Borrowed from the message payload: valid only during the callback, copy it to keep it
    const char *data = nullptr;
    size_t size = 0;
    bool keyFrame() const { return (flags & kFlagKeyFrame) != 0; }
};

// 编码一条消息（头 + 负载）/ Encode one message (header + payload)
std::string encode(uint8_t type, const std::string &payload);
// 编码 FRAME / OUT_FRAME / Encode FRAME / OUT_FRAME
std::string encodeFrame(uint8_t type, uint32_t epoch, bool key_frame, int64_t pts_us, const char *data, size_t size);
// 解析 FRAME / OUT_FRAME 的负载；格式错误返回 false / Parse a FRAME / OUT_FRAME payload; false if malformed
bool parseFrame(const Message &msg, FrameInfo &out);

// 流式解码：喂入任意切分的字节，凑齐一条消息就回调一次；格式错误时返回 false，调用方应断开连接。
// 每个负载字节只拷贝一次：头解析完后直接写进这条消息自己的 payload；回调可以把 payload move 走
// Streaming decoder: feed arbitrarily split bytes, one callback per complete message; returns false
// on a malformed stream, after which the caller must drop the connection.
// Each payload byte is copied once: after the header, bytes go straight into the message's own payload, and the
// callback may move the payload out
class Decoder {
public:
    using MessageCB = std::function<void(Message &msg)>;
    explicit Decoder(MessageCB cb) : _cb(std::move(cb)) {}
    bool input(const char *data, size_t size);
    // input 返回 false 时的具体原因 / Why input returned false
    const std::string &lastError() const { return _error; }

private:
    bool fail(std::string error);

    // 还没收齐的头 / The header received so far
    std::string _header;
    // 头已收齐、正在收负载的消息 / The message whose header is in and whose payload is being received
    bool _in_payload = false;
    size_t _length = 0;
    Message _msg;
    std::string _error;
    MessageCB _cb;
};

} // namespace MaskProto
} // namespace mediakit

#endif // ZLMEDIAKIT_MASKPROTOCOL_H
