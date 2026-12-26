/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "MaskEngineClient.h"

#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif
#include <cerrno>
#include <cstring>

#include "Network/sockutil.h"
#include "Util/logger.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

MaskEngineClient::MaskEngineClient(EventPoller::Ptr poller)
    : _poller(std::move(poller)), _decoder([this](MaskProto::Message &msg) { onMessage(msg); }) {}

MaskEngineClient::~MaskEngineClient() {
    _closed = true;
    if (_open_timer) {
        _open_timer->cancel();
    }
    if (_speed_timer) {
        _speed_timer->cancel();
    }
    if (_sock) {
        _sock->closeSock();
    }
}

// 连接 edge-mask 的 unix socket，失败时返回原因（空表示成功）/ Connect to edge-mask's unix socket; returns why it failed (empty on success)
string MaskEngineClient::connectEngine(const string &socket_path) {
#if defined(_WIN32)
    return "unix sockets are not supported on this platform";
#else
    // 非阻塞 connect：本机 unix socket 的 connect 立即完成或立即失败；edge-mask 卡住、监听队列满时返回 EAGAIN，
    // 按引擎不可用处理，不会阻塞源流所在的线程
    // Non-blocking connect: on a local unix socket it completes or fails right away; when edge-mask hangs and its
    // listen queue is full it returns EAGAIN, taken as engine unavailable, never blocking the source's poller
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return string("socket(): ") + strerror(errno);
    }
    SockUtil::setNoBlocked(fd, true);
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (socket_path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return "socket path too long: " + socket_path;
    }
    strncpy(addr.sun_path, socket_path.data(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        auto err = string("connect ") + socket_path + ": " + strerror(errno);
        ::close(fd);
        return err;
    }
    _sock = Socket::createSocket(_poller, false);
    if (!_sock->fromSock(fd, SockNum::Sock_TCP)) {
        return "attach socket to poller failed";
    }
    return "";
#endif
}

void MaskEngineClient::open(const string &socket_path, const Json::Value &request, int timeout_ms, OpenCB cb) {
    _on_open = std::move(cb);
    weak_ptr<MaskEngineClient> weak_self = shared_from_this();
    auto err = connectEngine(socket_path);
    if (!err.empty()) {
        // 本地立即失败也在 poller 上异步回调，与其他结果一致（cb 绝不在 open() 返回前执行）
        // An immediate local failure is reported asynchronously on the poller too, like every other result (cb never
        // runs before open() returns)
        _poller->async([weak_self, err]() {
            if (auto strong_self = weak_self.lock()) {
                strong_self->fail("engine-unavailable", err);
            }
        }, false);
        return;
    }
    _sock->setOnRead([weak_self](Buffer::Ptr &buf, struct sockaddr *, int) {
        auto strong_self = weak_self.lock();
        if (!strong_self || strong_self->_closed) {
            return;
        }
        if (!strong_self->_decoder.input(buf->data(), buf->size())) {
            strong_self->fail("protocol", "malformed message from edge-mask: " + strong_self->_decoder.lastError());
        }
    });
    _sock->setOnErr([weak_self](const SockException &ex) {
        if (auto strong_self = weak_self.lock()) {
            strong_self->fail("disconnected", ex.what());
        }
    });
    _sock->setOnFlush([weak_self]() {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return false;
        }
        // 排空可能就发生在 send() 里：回调异步投递，不在调用方（MaskSource 送帧）的栈里重入它（恢复回放读取可能同步
        // 送来新帧、甚至关闭打码流）
        // The drain may happen inside send(): the callback is posted, never re-entering the caller (MaskSource sending
        // a frame) on its stack (resuming the replay may deliver frames synchronously, or even close the masked stream)
        strong_self->_poller->async([weak_self]() {
            auto strong_self = weak_self.lock();
            if (strong_self && strong_self->_on_drain && !strong_self->_closed) {
                strong_self->_on_drain();
            }
        }, false);
        return true;
    });
    _open_timer = _poller->doDelayTask(timeout_ms, [weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            if (!strong_self->_opened) {
                strong_self->fail("timeout", "no OPEN_ACK from edge-mask");
            }
        }
        return 0;
    });
    Json::FastWriter writer;
    send(MaskProto::encode(MaskProto::kOpen, writer.write(request)));
}

void MaskEngineClient::onMessage(MaskProto::Message &msg) {
    if (_closed) {
        return;
    }
    switch (msg.type) {
        case MaskProto::kOpenAck: {
            if (_opened) {
                return;
            }
            _opened = true;
            if (_open_timer) {
                _open_timer->cancel();
                _open_timer = nullptr;
            }
            OpenResult result;
            result.ok = true;
            Json::Reader reader;
            reader.parse(msg.payload, result.ack);
            auto cb = std::move(_on_open);
            _on_open = nullptr;
            if (cb) {
                cb(result);
            }
            return;
        }
        case MaskProto::kBusy:
        case MaskProto::kError: {
            // {"reason": busy / engine-unavailable / bad-request / internal, "detail": ...}
            Json::Value err;
            Json::Reader reader;
            reader.parse(msg.payload, err);
            auto reason = err["reason"].asString();
            if (reason.empty()) {
                reason = msg.type == MaskProto::kBusy ? MaskProto::kReasonBusy : "error";
            }
            fail(reason, err["detail"].asString());
            return;
        }
        case MaskProto::kOutFrame: {
            MaskProto::FrameInfo frame;
            if (!_opened || !MaskProto::parseFrame(msg, frame)) {
                fail("protocol", "unexpected OUT_FRAME");
                return;
            }
            if (_on_frame) {
                // 负载整段 move 进帧缓冲，去掉帧字段即为压缩帧，不再拷贝 / Move the payload into the frame buffer and
                // skip the frame fields: the compressed frame with no further copy
                auto data = std::make_shared<BufferLikeString>(std::move(msg.payload));
                data->erase(0, MaskProto::kFrameFieldsSize);
                frame.data = data->data();
                frame.size = data->size();
                _on_frame(frame, data);
            }
            return;
        }
        case MaskProto::kSpeedAck: {
            // 一次只有一个 SPEED 在等回复（见 requestSpeed），引擎按顺序逐个回复，所以收到的 SPEED_ACK 就是它的
            // Only one SPEED awaits its answer at a time (see requestSpeed) and the engine answers in order, so this
            // SPEED_ACK is that one's
            if (!_on_speed) {
                fail("protocol", "SPEED_ACK without a pending SPEED");
                return;
            }
            Json::Value ack;
            Json::Reader reader;
            if (!reader.parse(msg.payload, ack) || !ack.isObject() || !ack["ok"].isBool()) {
                fail("protocol", "malformed SPEED_ACK from edge-mask");
                return;
            }
            if (_speed_timer) {
                _speed_timer->cancel();
                _speed_timer = nullptr;
            }
            auto cb = std::move(_on_speed);
            _on_speed = nullptr;
            bool ok = ack["ok"].asBool();
            string reason;
            if (!ok) {
                reason = ack["reason"].asString();
                if (reason.empty()) {
                    reason = "refused";
                }
                auto detail = ack["detail"].asString();
                if (!detail.empty()) {
                    reason += " " + detail;
                }
            }
            cb(ok, reason);
            return;
        }
        default:
            fail("protocol", "unexpected message type " + to_string(msg.type));
            return;
    }
}

void MaskEngineClient::fail(const string &code, const string &message) {
    if (_closed) {
        return;
    }
    _closed = true;
    if (_open_timer) {
        _open_timer->cancel();
        _open_timer = nullptr;
    }
    if (_speed_timer) {
        _speed_timer->cancel();
        _speed_timer = nullptr;
    }
    // 还在等 SPEED_ACK 的请求按失败回复，不让它的 PLAY 一直等 / A SPEED still awaiting its answer fails, so its PLAY is answered
    auto speed_cb = std::move(_on_speed);
    _on_speed = nullptr;
    if (_sock) {
        _sock->closeSock();
    }
    if (speed_cb) {
        speed_cb(false, code + ": " + message);
    }
    if (!_opened) {
        auto cb = std::move(_on_open);
        _on_open = nullptr;
        if (cb) {
            OpenResult result;
            result.code = code;
            result.message = message;
            cb(result);
        }
        return;
    }
    auto cb = std::move(_on_error);
    _on_error = nullptr;
    if (cb) {
        cb(code + ": " + message);
    }
}

void MaskEngineClient::send(string data) {
    if (_closed || !_sock) {
        return;
    }
    _sock->send(std::move(data));
}

void MaskEngineClient::sendFrame(uint32_t epoch, bool key_frame, uint64_t pts_ms, const char *data, size_t size) {
    send(MaskProto::encodeFrame(MaskProto::kFrame, epoch, key_frame, static_cast<int64_t>(pts_ms) * 1000, data, size));
}

void MaskEngineClient::flush(uint32_t epoch) {
    Json::Value v;
    v["epoch"] = epoch;
    Json::FastWriter writer;
    send(MaskProto::encode(MaskProto::kFlush, writer.write(v)));
}

void MaskEngineClient::requestSpeed(float speed, uint32_t epoch, int timeout_ms, SpeedCB cb) {
    // 发送失败可能经回调让持有方（MaskSource）当场释放本对象：持有自己到函数结束，发送放在最后
    // A failed send may have the owner (MaskSource) release this object through the callbacks right away: hold self
    // until the function ends, and send last
    auto self = shared_from_this();
    if (_closed) {
        cb(false, "closed");
        return;
    }
    if (_on_speed) {
        // 一次只发一个 SPEED：SPEED_ACK 不带请求标识，只能按顺序对应。上一个还没回复时新的直接按失败回复
        // One SPEED at a time: SPEED_ACK carries no request id and is matched by order only. While one is unanswered
        // a new one fails right away
        cb(false, "pending");
        return;
    }
    _on_speed = std::move(cb);
    weak_ptr<MaskEngineClient> weak_self = self;
    if (_speed_timer) {
        _speed_timer->cancel();
    }
    _speed_timer = _poller->doDelayTask(timeout_ms, [weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            if (strong_self->_on_speed) {
                // 引擎状态不明：按会话失败处理，绝不在不确定的状态下继续出流 / Engine state unknown: fail the session
                strong_self->fail("timeout", "no SPEED_ACK from edge-mask");
            }
        }
        return 0;
    });
    Json::Value v;
    v["speed"] = speed;
    v["epoch"] = epoch;
    Json::FastWriter writer;
    send(MaskProto::encode(MaskProto::kSpeed, writer.write(v)));
}

void MaskEngineClient::setOnDrain(DrainCB cb) {
    _on_drain = std::move(cb);
}

void MaskEngineClient::close() {
    if (_closed) {
        return;
    }
    auto self = shared_from_this(); // 同 requestSpeed：发送之后还要改成员 / as requestSpeed: members change after the send
    send(MaskProto::encode(MaskProto::kClose, ""));
    _closed = true;
    _on_open = nullptr;
    _on_error = nullptr;
    _on_frame = nullptr;
    auto speed_cb = std::move(_on_speed);
    _on_speed = nullptr;
    _on_drain = nullptr;
    if (_speed_timer) {
        _speed_timer->cancel();
        _speed_timer = nullptr;
    }
    if (_open_timer) {
        _open_timer->cancel();
        _open_timer = nullptr;
    }
    if (_sock) {
        // 留一点时间把 CLOSE 发出去再断开（对端收到 CLOSE 或断连都会结束会话）
        // Give CLOSE a moment to go out before disconnecting (either ends the session on the peer)
        auto sock = std::move(_sock);
        sock->setOnRead(nullptr);
        sock->setOnErr(nullptr);
        sock->setOnFlush(nullptr);
        _poller->doDelayTask(500, [sock]() {
            sock->closeSock();
            return 0;
        });
    }
    if (speed_cb) {
        speed_cb(false, "closed");
    }
}

size_t MaskEngineClient::pendingMessages() {
    return _sock ? _sock->getSendBufferCount() : 0;
}

} // namespace mediakit
