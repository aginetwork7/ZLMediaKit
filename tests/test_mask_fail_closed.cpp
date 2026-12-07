/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 打码 fail-closed 自测：用一个假的 edge-mask（unix socket）驱动 MaskEngineClient 和 MaskSource，
// 验证任何失败都只会失败或关闭打码流、打码流的画面只来自引擎输出。直接运行，全部通过时退出码为 0
// Fail-closed self-test of masking: a fake edge-mask (unix socket) drives MaskEngineClient and MaskSource, checking
// that every failure only fails or closes the masked stream and that its pictures come from engine output only.
// Run it; exit code 0 means all checks passed
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Common/MediaSource.h"
#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Mask/MaskEngineClient.h"
#include "Mask/MaskProtocol.h"
#include "Mask/MaskSource.h"
#include "Network/Session.h"
#include "Poller/EventPoller.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

static int g_failed = 0;
#define CHECK_TRUE(cond)                                                             \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failed;                                                              \
        }                                                                            \
    } while (0)

namespace {

// 320x240 baseline 的 SPS / PPS（带起始码）/ SPS / PPS of a 320x240 baseline stream (with start codes)
const string kSps = string("\x00\x00\x00\x01", 4) + string("\x67\x42\xc0\x0d\xdc\x14\x1f\xb0\x11\x00\x00\x03\x00\x01\x00\x00\x03\x00\x32\x0f\x14\x2b\x80", 23);
const string kPps = string("\x00\x00\x00\x01", 4) + string("\x68\xce\x0f\x2c\x80", 5);
// 源流的“原始画面”和引擎的“打码画面”各带一个标记 / Raw source pictures and masked engine pictures carry a marker each
const string kRawIdr = string("\x00\x00\x00\x01\x65\x88", 6) + "RAW-PICTURE";
const string kMaskedIdr = string("\x00\x00\x00\x01\x65\x88", 6) + "MASKED-PICTURE";

bool waitUntil(const function<bool()> &cond, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 10) {
        if (cond()) {
            return true;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    return cond();
}

void setConfig(const string &key, const string &value) {
    mINI::Instance()[key] = value;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
}

bool readAll(int fd, char *buf, size_t size) {
    while (size) {
        auto n = ::read(fd, buf, size);
        if (n <= 0) {
            return false;
        }
        buf += n;
        size -= n;
    }
    return true;
}

bool writeAll(int fd, const string &data) {
    size_t done = 0;
    while (done < data.size()) {
        auto n = ::write(fd, data.data() + done, data.size() - done);
        if (n <= 0) {
            return false;
        }
        done += n;
    }
    return true;
}

// 假的 edge-mask：每个连接按 script 处理收到的消息；script 返回 false 时断开连接
// Fake edge-mask: each connection hands its messages to script; script returning false drops the connection
class FakeEngine {
public:
    using Script = function<bool(int fd, const MaskProto::Message &msg)>;

    FakeEngine(const string &path, Script script) : _path(path), _script(std::move(script)) {
        ::unlink(_path.data());
        _listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, _path.data(), sizeof(addr.sun_path) - 1);
        ::bind(_listen_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
        ::listen(_listen_fd, 8);
        _thread = thread([this]() { run(); });
    }

    ~FakeEngine() {
        _stop = true;
        ::shutdown(_listen_fd, SHUT_RDWR);
        ::close(_listen_fd);
        {
            lock_guard<mutex> lck(_mtx);
            if (_conn_fd >= 0) {
                ::shutdown(_conn_fd, SHUT_RDWR);
            }
        }
        if (_thread.joinable()) {
            _thread.join();
        }
        ::unlink(_path.data());
    }

    vector<MaskProto::Message> received() {
        lock_guard<mutex> lck(_mtx);
        return _received;
    }

    size_t count(uint8_t type) {
        size_t n = 0;
        for (auto &msg : received()) {
            n += msg.type == type;
        }
        return n;
    }

private:
    void run() {
        while (!_stop) {
            int fd = ::accept(_listen_fd, nullptr, nullptr);
            if (fd < 0) {
                return;
            }
            {
                lock_guard<mutex> lck(_mtx);
                _conn_fd = fd;
            }
            serve(fd);
            {
                lock_guard<mutex> lck(_mtx);
                _conn_fd = -1;
            }
            ::close(fd);
        }
    }

    void serve(int fd) {
        while (!_stop) {
            char header[MaskProto::kHeaderSize];
            if (!readAll(fd, header, sizeof(header))) {
                return;
            }
            uint32_t size = (uint8_t)header[4] | ((uint8_t)header[5] << 8) | ((uint8_t)header[6] << 16) | ((uint32_t)(uint8_t)header[7] << 24);
            MaskProto::Message msg;
            msg.type = (uint8_t)header[3];
            msg.payload.resize(size);
            if (size && !readAll(fd, &msg.payload[0], size)) {
                return;
            }
            {
                lock_guard<mutex> lck(_mtx);
                _received.push_back(msg);
            }
            if (!_script(fd, msg)) {
                return;
            }
        }
    }

    string _path;
    Script _script;
    int _listen_fd = -1;
    int _conn_fd = -1;
    atomic<bool> _stop { false };
    thread _thread;
    mutex _mtx;
    vector<MaskProto::Message> _received;
};

// 回复 OPEN_ACK，之后把每个 FRAME 换成打码画面回给 ZLM（epoch / pts 原样带回）
// Answer OPEN_ACK, then return every FRAME as a masked picture (epoch / pts echoed)
bool echoMasked(int fd, const MaskProto::Message &msg) {
    if (msg.type == MaskProto::kOpen) {
        return writeAll(fd, MaskProto::encode(MaskProto::kOpenAck, "{\"width\":320,\"height\":240}"));
    }
    if (msg.type == MaskProto::kFrame) {
        MaskProto::FrameInfo in;
        if (!MaskProto::parseFrame(msg, in)) {
            return false;
        }
        return writeAll(fd, MaskProto::encodeFrame(MaskProto::kOutFrame, in.epoch, in.keyFrame(), in.pts_us, kMaskedIdr.data(), kMaskedIdr.size()));
    }
    return true;
}

class DummySession : public Session {
public:
    using Session::Session;
    void onRecv(const Buffer::Ptr &buf) override {}
    void onError(const SockException &err) override {}
    void onManager() override {}
};

// 一路直播源：持续送关键帧（SPS + PPS + IDR），画面带原始标记 / A live source sending key frames carrying the raw marker
class LiveSource {
public:
    explicit LiveSource(const string &stream) {
        ProtocolOption option;
        option.enable_hls = false;
        option.enable_hls_fmp4 = false;
        option.enable_mp4 = false;
        option.enable_rtmp = false;
        option.enable_ts = false;
        option.enable_fmp4 = false;
        option.auto_close = false;
        _tuple = MediaTuple { DEFAULT_VHOST, "live", stream, "" };
        _muxer = make_shared<MultiMediaSourceMuxer>(_tuple, 0.0f, option);
        _poller = _muxer->getOwnerPoller(MediaSource::NullMediaSource());
        auto muxer = _muxer;
        _poller->sync([muxer]() {
            muxer->addTrack(make_shared<H264Track>(kSps, kPps));
            muxer->addTrackCompleted();
        });
        weak_ptr<MultiMediaSourceMuxer> weak_muxer = _muxer;
        auto dts = make_shared<uint64_t>(0);
        _timer = _poller->doDelayTask(40, [weak_muxer, dts]() -> uint64_t {
            auto muxer = weak_muxer.lock();
            if (!muxer) {
                return 0;
            }
            for (auto *nal : { &kSps, &kPps, &kRawIdr }) {
                auto frame = Factory::getFrameFromPtr(CodecH264, nal->data(), nal->size(), *dts, *dts);
                muxer->inputFrame(Frame::getCacheAbleFrame(frame));
            }
            *dts += 40;
            return 40;
        });
    }

    ~LiveSource() {
        _timer->cancel();
        auto muxer = std::move(_muxer);
        _poller->sync([&muxer]() { muxer = nullptr; });
    }

    string maskedStream() const { return _tuple.stream + "/" + MaskRequest::parse("mask=true").tag(); }

private:
    MediaTuple _tuple;
    MultiMediaSourceMuxer::Ptr _muxer;
    EventPoller::Ptr _poller;
    EventPoller::DelayTask::Ptr _timer;
};

MediaSource::Ptr findMasked(const string &stream, const Session::Ptr &session) {
    MediaInfo info("rtsp://127.0.0.1/live/" + stream + "?mask=true");
    atomic<bool> done { false };
    MediaSource::Ptr result;
    MediaSource::findAsync(info, session, [&](const MediaSource::Ptr &src) {
        result = src;
        done = true;
    });
    waitUntil([&]() { return done.load(); }, 10000);
    return result;
}

// 调用方先放掉自己持有的打码流：注册表只认还活着的流，测试手里的引用会让它一直可查
// The caller drops its own reference first: the registry finds any source still alive, and the test's reference
// would keep it findable
bool maskedGone(const string &masked_stream) {
    return waitUntil([&]() { return !MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", masked_stream, false); }, 3000);
}

struct AcquireResult {
    atomic<bool> done { false };
    bool ok = false;
    string code;
};

void acquire(const MediaSource::Ptr &masked, const EventPoller::Ptr &poller, AcquireResult &out) {
    auto ok = MaskSource::acquire(*masked, poller, [&out](bool ok, const string &code) {
        out.ok = ok;
        out.code = code;
        out.done = true;
    });
    CHECK_TRUE(ok);
    waitUntil([&]() { return out.done.load(); }, 5000);
    CHECK_TRUE(out.done);
}

// MaskRequest：只有空值和明确的否定值不打码 / MaskRequest: only empty and explicit negatives are unmasked
void testParse() {
    for (auto v : { "true", "1", "yes", "on", "TRUE", "%74rue" }) {
        CHECK_TRUE(MaskRequest::parse(string("mask=") + v).enabled);
    }
    for (auto v : { "", "0", "false", "no", "off", "False" }) {
        CHECK_TRUE(!MaskRequest::parse(string("mask=") + v).enabled);
    }
    CHECK_TRUE(!MaskRequest::parse("").enabled);
    CHECK_TRUE(!MaskRequest::parse("fps=15").enabled);
}

// MaskEngineClient：每种失败都恰好报告一次 / MaskEngineClient: every failure is reported exactly once
void testClient(const EventPoller::Ptr &poller, const string &path) {
    auto openWith = [&](const string &sock_path, int timeout_ms, MaskEngineClient::Ptr &client, MaskEngineClient::OpenResult &result) {
        atomic<int> calls { 0 };
        poller->sync([&]() {
            client = make_shared<MaskEngineClient>(poller);
            client->open(sock_path, Json::Value(), timeout_ms, [&](const MaskEngineClient::OpenResult &r) {
                result = r;
                ++calls;
            });
        });
        waitUntil([&]() { return calls.load() > 0; }, timeout_ms + 3000);
        this_thread::sleep_for(chrono::milliseconds(50));
        CHECK_TRUE(calls == 1);
    };

    {
        // 没有 edge-mask / No edge-mask listening
        MaskEngineClient::Ptr client;
        MaskEngineClient::OpenResult result;
        openWith(path + ".none", 1000, client, result);
        CHECK_TRUE(!result.ok && result.code == "engine-unavailable");
        poller->sync([&]() { client = nullptr; });
    }
    {
        // 资源占满 / Busy
        FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) {
            writeAll(fd, MaskProto::encode(MaskProto::kBusy, "{\"reason\":\"busy\",\"detail\":\"K full\"}"));
            return false;
        });
        MaskEngineClient::Ptr client;
        MaskEngineClient::OpenResult result;
        openWith(path, 1000, client, result);
        CHECK_TRUE(!result.ok && result.code == "busy");
        poller->sync([&]() { client = nullptr; });
    }
    {
        // 一直不回 OPEN_ACK / OPEN_ACK never comes
        FakeEngine engine(path, [](int, const MaskProto::Message &) { return true; });
        MaskEngineClient::Ptr client;
        MaskEngineClient::OpenResult result;
        openWith(path, 300, client, result);
        CHECK_TRUE(!result.ok && result.code == "timeout");
        poller->sync([&]() { client = nullptr; });
    }
    {
        // 回了格式错误的数据 / Malformed bytes
        FakeEngine engine(path, [](int fd, const MaskProto::Message &) {
            writeAll(fd, string(16, '\xff'));
            return true;
        });
        MaskEngineClient::Ptr client;
        MaskEngineClient::OpenResult result;
        openWith(path, 1000, client, result);
        CHECK_TRUE(!result.ok && result.code == "protocol");
        poller->sync([&]() { client = nullptr; });
    }
    {
        // OPEN_ACK 之后：SPEED 一直没有回复按会话失败（onError），被新 SPEED 顶掉的旧 SPEED 按失败回复
        // After OPEN_ACK: a SPEED never answered fails the session (onError); a SPEED replaced by a newer one is
        // answered as failed
        FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) {
            if (msg.type == MaskProto::kOpen) {
                return writeAll(fd, MaskProto::encode(MaskProto::kOpenAck, "{}"));
            }
            return true;
        });
        MaskEngineClient::Ptr client;
        MaskEngineClient::OpenResult result;
        openWith(path, 1000, client, result);
        CHECK_TRUE(result.ok);
        atomic<int> errors { 0 };
        atomic<int> first_calls { 0 };
        atomic<int> second_calls { 0 };
        string first_reason;
        poller->sync([&]() {
            client->setOnError([&](const string &) { ++errors; });
            client->requestSpeed(2.0f, 1, 300, [&](bool ok, const string &reason) {
                first_reason = ok ? "ok" : reason;
                ++first_calls;
            });
            client->requestSpeed(4.0f, 2, 300, [&](bool, const string &) { ++second_calls; });
        });
        waitUntil([&]() { return errors.load() > 0; }, 3000);
        this_thread::sleep_for(chrono::milliseconds(50));
        CHECK_TRUE(first_calls == 1 && first_reason == "superseded");
        CHECK_TRUE(errors == 1);
        // 会话失败后挂着的 SPEED 不再回调 / The pending SPEED gets no callback once the session failed
        CHECK_TRUE(second_calls == 0);
        poller->sync([&]() { client = nullptr; });
    }
}

// MaskSource：打码开关关闭时拒绝；引擎拒绝、出错、不出帧都关闭打码流；打码流的画面只来自引擎
// MaskSource: refused when masking is off; an engine refusal, error or silence closes the masked stream; its
// pictures come from the engine only
void testMaskSource(const EventPoller::Ptr &poller, const string &path) {
    auto session = make_shared<DummySession>(Socket::createSocket(poller));

    {
        // 打码开关关闭：不给原始流 / Masking disabled: never the raw stream
        LiveSource live("off");
        setConfig(Mask::kEnable, "0");
        CHECK_TRUE(!findMasked("off", session));
        setConfig(Mask::kEnable, "1");
    }
    {
        // 没有 edge-mask：PLAY 前的 acquire 失败，打码流关闭 / No edge-mask: acquire fails and the masked stream closes
        setConfig(Mask::kSocketPath, path + ".none");
        LiveSource live("none");
        auto masked = findMasked("none", session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            AcquireResult res;
            acquire(masked, poller, res);
            CHECK_TRUE(!res.ok && res.code == "engine-unavailable");
            masked = nullptr;
            CHECK_TRUE(maskedGone(live.maskedStream()));
        }
    }
    setConfig(Mask::kSocketPath, path);
    {
        // 资源占满：acquire 返回 busy（RtspSession 回 453），打码流关闭 / Busy: acquire says busy (453) and the stream closes
        FakeEngine engine(path, [](int fd, const MaskProto::Message &) {
            writeAll(fd, MaskProto::encode(MaskProto::kBusy, "{\"reason\":\"busy\"}"));
            return false;
        });
        LiveSource live("busy");
        auto masked = findMasked("busy", session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            AcquireResult res;
            acquire(masked, poller, res);
            CHECK_TRUE(!res.ok && res.code == "busy");
            masked = nullptr;
            CHECK_TRUE(maskedGone(live.maskedStream()));
        }
    }
    {
        // 正常打码：视频送进引擎，打码流只出引擎的画面；引擎随后出错，打码流关闭
        // Normal masking: video goes to the engine and the masked stream carries engine pictures only; then the
        // engine fails and the masked stream closes
        atomic<bool> fail_now { false };
        FakeEngine engine(path, [&fail_now](int fd, const MaskProto::Message &msg) {
            if (fail_now && msg.type == MaskProto::kFrame) {
                writeAll(fd, MaskProto::encode(MaskProto::kError, "{\"reason\":\"internal\",\"detail\":\"test\"}"));
                return false;
            }
            return echoMasked(fd, msg);
        });
        LiveSource live("echo");
        auto masked = findMasked("echo", session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            auto ring = masked->getMuxer()->getFrameRing();
            atomic<int> masked_pictures { 0 };
            atomic<int> raw_pictures { 0 };
            MultiMediaSourceMuxer::RingType::RingReader::Ptr reader;
            poller->sync([&]() {
                reader = ring->attach(poller, false);
                reader->setReadCB([&](const Frame::Ptr &frame) {
                    if (frame->getTrackType() != TrackVideo || frame->configFrame()) {
                        return;
                    }
                    string data(frame->data(), frame->size());
                    if (data.find("RAW-PICTURE") != string::npos) {
                        ++raw_pictures;
                    }
                    if (data.find("MASKED-PICTURE") != string::npos) {
                        ++masked_pictures;
                    }
                });
            });
            AcquireResult res;
            acquire(masked, poller, res);
            CHECK_TRUE(res.ok);
            waitUntil([&]() { return masked_pictures.load() >= 10; }, 5000);
            CHECK_TRUE(masked_pictures >= 10);
            CHECK_TRUE(raw_pictures == 0);
            // 送进引擎的是源流的画面 / What reaches the engine is the source picture
            bool engine_got_raw = false;
            for (auto &msg : engine.received()) {
                engine_got_raw = engine_got_raw || (msg.type == MaskProto::kFrame && msg.payload.find("RAW-PICTURE") != string::npos);
            }
            CHECK_TRUE(engine_got_raw);

            masked = nullptr;
            ring = nullptr;
            fail_now = true;
            CHECK_TRUE(maskedGone(live.maskedStream()));
            CHECK_TRUE(raw_pictures == 0);
            poller->sync([&]() { reader = nullptr; });
        }
    }
    {
        // 引擎收帧但一直不出帧：超过 stallTimeoutMS 关闭打码流 / The engine takes frames but never outputs: closed after stallTimeoutMS
        setConfig(Mask::kStallTimeoutMS, "1500");
        FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) {
            if (msg.type == MaskProto::kOpen) {
                return writeAll(fd, MaskProto::encode(MaskProto::kOpenAck, "{}"));
            }
            return true;
        });
        LiveSource live("stall");
        auto masked = findMasked("stall", session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            AcquireResult res;
            acquire(masked, poller, res);
            CHECK_TRUE(res.ok);
            CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kFrame) > 0; }, 3000));
            masked = nullptr;
            // 刚送帧时还没超时 / Not timed out right after the first frames
            CHECK_TRUE(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", live.maskedStream(), false) != nullptr);
            CHECK_TRUE(waitUntil([&]() { return !MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", live.maskedStream(), false); }, 6000));
        }
    }
}

} // namespace

int main() {
    Logger::Instance().add(std::make_shared<ConsoleChannel>("ConsoleChannel", LError));
    // 打码流在测试期间不会因为没人 PLAY 被回收 / Masked streams are not reclaimed for lack of PLAY during the test
    setConfig(Mask::kPlayWaitSec, "60");
    setConfig(Mask::kOpenTimeoutMS, "2000");
    auto path = "/tmp/zlm_mask_test_" + to_string(getpid()) + ".sock";
    auto poller = EventPollerPool::Instance().getPoller();

    testParse();
    testClient(poller, path);
    testMaskSource(poller, path);

    if (g_failed) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failed);
        return 1;
    }
    std::printf("OK\n");
    return 0;
}
