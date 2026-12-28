/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 打码 fail-closed 自测：用一个假的 edge-mask（unix socket）驱动 MaskEngineClient、MaskSource 和 RTSP 会话，
// 验证任何失败都只会失败或关闭打码流、打码流的画面只来自引擎输出。直接运行，全部通过时退出码为 0。
// unix socket 只在 POSIX 平台上有，Windows 上直接通过
// Fail-closed self-test of masking: a fake edge-mask (unix socket) drives MaskEngineClient, MaskSource and RTSP
// sessions, checking that every failure only fails or closes the masked stream and that its pictures come from
// engine output only. Run it; exit code 0 means all checks passed. Unix sockets exist on POSIX only, so on Windows it
// just passes
#if defined(_WIN32)
#include <cstdio>
int main() {
    std::printf("SKIP: unix sockets are not available on this platform\n");
    return 0;
}
#else

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Common/MediaSink.h"
#include "Common/MediaSource.h"
#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Mask/MaskEngineClient.h"
#include "Mask/MaskProtocol.h"
#include "Mask/MaskSource.h"
#include "Network/Session.h"
#include "Network/TcpServer.h"
#include "Player/ExtPlaybackProxy.h"
#include "Poller/EventPoller.h"
#include "Record/MP4Muxer.h"
#include "Rtsp/RtspAuthMode.h"
#include "Rtsp/RtspMediaSource.h"
#include "Rtsp/RtspMuxer.h"
#include "Rtsp/RtspPlayer.h"
#include "Rtsp/RtspPlayerImp.h"
#include "Rtsp/RtspSession.h"
#include "RtspReplay/RtspReplayReader.h"
#include "RtspReplay/RtspReplaySourceFactory.h"
#include "Util/MD5.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"
#include "ext-codec/G711.h"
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
// 源流的 P 帧（first_mb_in_slice = 0，单独成帧）/ A source P-frame (first_mb_in_slice = 0, a frame of its own)
const string kRawP = string("\x00\x00\x00\x01\x41\x9a", 6) + "RAW-PICTURE";

bool waitUntil(const function<bool()> &cond, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 10) {
        if (cond()) {
            return true;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    return cond();
}

void sleepMS(int ms) {
    this_thread::sleep_for(chrono::milliseconds(ms));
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
        _ok = _listen_fd >= 0 && ::bind(_listen_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0
            && ::listen(_listen_fd, 8) == 0;
        CHECK_TRUE(_ok);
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

    // 已经断开的连接数 / Connections that have ended
    int disconnects() const { return _disconnects; }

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
            ++_disconnects;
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
    bool _ok = false;
    int _listen_fd = -1;
    int _conn_fd = -1;
    atomic<bool> _stop { false };
    atomic<int> _disconnects { 0 };
    thread _thread;
    mutex _mtx;
    vector<MaskProto::Message> _received;
};

bool answerOpen(int fd) {
    return writeAll(fd, MaskProto::encode(MaskProto::kOpenAck, "{\"width\":320,\"height\":240}"));
}

// 回复 OPEN_ACK，之后把每个 FRAME 换成打码画面回给 ZLM（epoch / pts 原样带回），SPEED 一律接受
// Answer OPEN_ACK, then return every FRAME as a masked picture (epoch / pts echoed); every SPEED is accepted
bool echoMasked(int fd, const MaskProto::Message &msg) {
    switch (msg.type) {
        case MaskProto::kOpen: return answerOpen(fd);
        case MaskProto::kFrame: {
            MaskProto::FrameInfo in;
            if (!MaskProto::parseFrame(msg, in)) {
                return false;
            }
            return writeAll(fd, MaskProto::encodeFrame(MaskProto::kOutFrame, in.epoch, in.keyFrame(), in.pts_us, kMaskedIdr.data(), kMaskedIdr.size()));
        }
        case MaskProto::kSpeed: return writeAll(fd, MaskProto::encode(MaskProto::kSpeedAck, "{\"ok\":true}"));
        default: return true;
    }
}

uint32_t frameEpoch(const MaskProto::Message &msg) {
    MaskProto::FrameInfo info;
    return MaskProto::parseFrame(msg, info) ? info.epoch : (uint32_t)-1;
}

// 送进引擎的源画面：序号和是否关键帧 / A source picture sent to the engine: its number and whether it is a key frame
struct SentPicture {
    int seq;
    bool key;
};

vector<SentPicture> sentPictures(FakeEngine &engine) {
    vector<SentPicture> ret;
    static const string kTag = "RAW-PICTURE#";
    for (auto &msg : engine.received()) {
        MaskProto::FrameInfo info;
        if (msg.type != MaskProto::kFrame || !MaskProto::parseFrame(msg, info)) {
            continue;
        }
        string data(info.data, info.size);
        auto pos = data.find(kTag);
        if (pos != string::npos) {
            ret.push_back({ atoi(data.data() + pos + kTag.size()), info.keyFrame() });
        }
    }
    return ret;
}

// 收到第一个 FRAME 后停 stall_ms 不读 socket（引擎卡住），之后照常打码
// Stop reading the socket for stall_ms after the first FRAME (a stuck engine), then mask as usual
FakeEngine::Script stallOnce(int stall_ms) {
    auto stalled = make_shared<atomic<bool>>(false);
    return [stalled, stall_ms](int fd, const MaskProto::Message &msg) {
        if (msg.type == MaskProto::kFrame && !stalled->exchange(true)) {
            sleepMS(stall_ms);
        }
        return echoMasked(fd, msg);
    };
}

class DummySession : public Session {
public:
    using Session::Session;
    void onRecv(const Buffer::Ptr &buf) override {}
    void onError(const SockException &err) override {}
    void onManager() override {}
};

// 回放源的事件：记下 seek / 倍速 / 暂停，结果可控 / Events of a playback source: records seek / speed / pause, results controllable
class FakePlaybackEvent : public MediaSourceEvent {
public:
    explicit FakePlaybackEvent(EventPoller::Ptr poller) : _poller(std::move(poller)) {}
    atomic<uint64_t> position { 0 };
    atomic<bool> seek_ok { true };
    atomic<bool> speed_ok { true };
    atomic<float> last_speed { 0 };
    atomic<int> pause_on { 0 };
    atomic<int> pause_off { 0 };
    atomic<bool> paused { false };

    bool seekTo(MediaSource &sender, uint32_t stamp) override {
        if (!seek_ok) {
            return false;
        }
        position = stamp;
        return true;
    }
    bool speed(MediaSource &sender, float speed) override {
        last_speed = speed;
        return speed_ok;
    }
    bool pause(MediaSource &sender, bool pause) override {
        ++(pause ? pause_on : pause_off);
        paused = pause;
        return true;
    }
    EventPoller::Ptr getOwnerPoller(MediaSource &sender) override { return _poller; }

private:
    EventPoller::Ptr _poller;
};

// 源流的画面：每 gop 帧一个关键帧（SPS + PPS + IDR），其余是 P 帧；每帧带原始标记和序号（RAW-PICTURE#n#），
// 再补 pad 字节
// Source pictures: a key frame (SPS + PPS + IDR) every gop frames, P-frames between; each carries the raw marker and
// its number (RAW-PICTURE#n#), then pad bytes
struct SourceShape {
    size_t pad = 0;
    int gop = 1;
};

// 一路源流，每 40 毫秒一帧，画面见 SourceShape。app 为 replay 时按本机回放处理，时间戳跟着 seek 走
// A source with a picture every 40 ms, see SourceShape. Under the replay app it is a local replay whose stamps follow seeks
class TestSource {
public:
    TestSource(const string &app, const string &stream, bool with_events = false, SourceShape shape = SourceShape()) {
        ProtocolOption option;
        option.enable_hls = false;
        option.enable_hls_fmp4 = false;
        option.enable_mp4 = false;
        option.enable_rtmp = false;
        option.enable_ts = false;
        option.enable_fmp4 = false;
        option.auto_close = false;
        // 时间戳原样保留（回放 seek 后的时间戳要跳到新位置）/ Stamps kept as is (a replay's stamps jump to the new position at a seek)
        option.modify_stamp = ProtocolOption::kModifyStampOff;
        _tuple = MediaTuple { DEFAULT_VHOST, app, stream, "" };
        _muxer = make_shared<MultiMediaSourceMuxer>(_tuple, 0.0f, option);
        _poller = _muxer->getOwnerPoller(MediaSource::NullMediaSource());
        if (with_events) {
            events = make_shared<FakePlaybackEvent>(_poller);
            _muxer->setMediaListener(events);
        }
        auto muxer = _muxer;
        _poller->sync([muxer]() {
            muxer->addTrack(make_shared<H264Track>(kSps, kPps));
            muxer->addTrackCompleted();
        });
        weak_ptr<MultiMediaSourceMuxer> weak_muxer = _muxer;
        auto events = this->events;
        auto bframes = _bframes;
        auto dts = make_shared<uint64_t>(0);
        auto seq = make_shared<uint32_t>(0);
        _timer = _poller->doDelayTask(40, [weak_muxer, dts, events, bframes, seq, shape]() -> uint64_t {
            auto muxer = weak_muxer.lock();
            if (!muxer) {
                return 0;
            }
            if (events) {
                // 位置跟着 seek 走 / The position follows seeks
                auto cur = events->position.load();
                *dts = cur;
                events->position.compare_exchange_strong(cur, cur + 40);
            }
            auto n = (*seq)++;
            const bool key = n % shape.gop == 0;
            auto picture = (key ? kRawIdr : kRawP) + "#" + to_string(n) + "#" + string(shape.pad, 'p');
            vector<const string *> nals { &picture };
            if (key) {
                nals = { &kSps, &kPps, &picture };
            }
            for (auto *nal : nals) {
                auto pts = *bframes ? *dts + 80 : *dts;
                auto frame = Factory::getFrameFromPtr(CodecH264, nal->data(), nal->size(), *dts, pts);
                muxer->inputFrame(Frame::getCacheAbleFrame(frame));
            }
            if (!events) {
                *dts += 40;
            }
            return 40;
        });
    }

    ~TestSource() {
        _timer->cancel();
        auto muxer = std::move(_muxer);
        _poller->sync([&muxer]() { muxer = nullptr; });
    }

    void setBFrames(bool on) { *_bframes = on; }
    const MediaTuple &tuple() const { return _tuple; }
    string maskedStream() const { return _tuple.stream + "/" + MaskRequest::parse("mask=true").tag(); }
    MediaSource::Ptr find() const { return MediaSource::find(RTSP_SCHEMA, _tuple.vhost, _tuple.app, _tuple.stream, false); }

    shared_ptr<FakePlaybackEvent> events;

private:
    MediaTuple _tuple;
    MultiMediaSourceMuxer::Ptr _muxer;
    EventPoller::Ptr _poller;
    EventPoller::DelayTask::Ptr _timer;
    shared_ptr<atomic<bool>> _bframes = make_shared<atomic<bool>>(false);
};

struct FindState {
    atomic<bool> done { false };
    MediaSource::Ptr result;
};

MediaSource::Ptr waitFound(const shared_ptr<FindState> &st) {
    CHECK_TRUE(waitUntil([st]() { return st->done.load(); }, 12000));
    return st->done ? st->result : nullptr;
}

// 回调可能在等待超时之后才到，状态放在共享对象里 / The callback may come after the wait timed out, so state lives in a shared object
MediaSource::Ptr findMasked(const string &url, const Session::Ptr &session) {
    auto st = make_shared<FindState>();
    MediaSource::findAsync(MediaInfo(url), session, [st](const MediaSource::Ptr &src) {
        st->result = src;
        st->done = true;
    });
    return waitFound(st);
}

MediaSource::Ptr findMasked(const TestSource &source, const Session::Ptr &session) {
    return findMasked("rtsp://127.0.0.1/" + source.tuple().app + "/" + source.tuple().stream + "?mask=true", session);
}

// 本机回放的源不走回放会话工厂，直接派生打码流 / A local replay source skips the replay session factory and is masked directly
MediaSource::Ptr findMaskedPlayback(const TestSource &source, const Session::Ptr &session) {
    if (!waitUntil([&]() { return source.find() != nullptr; }, 5000)) {
        return nullptr;
    }
    auto st = make_shared<FindState>();
    auto url = "rtsp://127.0.0.1/" + source.tuple().app + "/" + source.tuple().stream + "?mask=true";
    MaskSource::findAsync(MediaInfo(url), MaskRequest::parse("mask=true"), source.find(), session, [st](const MediaSource::Ptr &src) {
        st->result = src;
        st->done = true;
    });
    return waitFound(st);
}

// 调用方先放掉自己持有的打码流：注册表只认还活着的流，测试手里的引用会让它一直可查
// The caller drops its own reference first: the registry finds any source still alive, and the test's reference
// would keep it findable
bool maskedGone(const TestSource &source, int timeout_ms = 3000) {
    return waitUntil([&]() {
        return !MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, source.tuple().app, source.maskedStream(), false);
    }, timeout_ms);
}

struct CallResult {
    atomic<bool> done { false };
    bool ok = false;
    string code;
};

shared_ptr<CallResult> acquire(const MediaSource::Ptr &masked, const EventPoller::Ptr &poller) {
    auto res = make_shared<CallResult>();
    auto acquired = MaskSource::acquire(*masked, poller, [res](bool ok, const string &code) {
        res->ok = ok;
        res->code = code;
        res->done = true;
    });
    CHECK_TRUE(acquired == MaskSource::Acquire::kPending);
    CHECK_TRUE(waitUntil([res]() { return res->done.load(); }, 5000));
    return res;
}

shared_ptr<CallResult> requestSpeed(const MediaSource::Ptr &masked, const EventPoller::Ptr &poller, float speed, bool wait = true) {
    auto res = make_shared<CallResult>();
    CHECK_TRUE(MaskSource::requestSpeed(*masked, speed, poller, [res](bool ok, const string &reason) {
        res->ok = ok;
        res->code = reason;
        res->done = true;
    }));
    if (wait) {
        CHECK_TRUE(waitUntil([res]() { return res->done.load(); }, 5000));
    }
    return res;
}

// 打码流输出里的视频画面 / Video pictures in the masked output
class OutputWatcher {
public:
    OutputWatcher(const MediaSource::Ptr &masked, const EventPoller::Ptr &poller) : _poller(poller) {
        auto ring = masked->getMuxer()->getFrameRing();
        auto st = _state;
        poller->sync([&]() {
            _reader = ring->attach(poller, false);
            _reader->setReadCB([st](const Frame::Ptr &frame) {
                if (frame->getTrackType() != TrackVideo || frame->configFrame()) {
                    return;
                }
                string data(frame->data(), frame->size());
                lock_guard<mutex> lck(st->mtx);
                if (data.find("RAW-PICTURE") != string::npos) {
                    ++st->raw;
                }
                if (data.find("MASKED-PICTURE") != string::npos) {
                    ++st->masked;
                    st->dts.push_back(frame->dts());
                }
            });
        });
    }
    ~OutputWatcher() {
        auto reader = std::move(_reader);
        _poller->sync([&reader]() { reader = nullptr; });
    }
    int masked() const {
        lock_guard<mutex> lck(_state->mtx);
        return _state->masked;
    }
    int raw() const {
        lock_guard<mutex> lck(_state->mtx);
        return _state->raw;
    }
    vector<uint64_t> takeDts() {
        lock_guard<mutex> lck(_state->mtx);
        auto ret = std::move(_state->dts);
        _state->dts.clear();
        return ret;
    }

private:
    struct State {
        mutable mutex mtx;
        int masked = 0;
        int raw = 0;
        vector<uint64_t> dts;
    };
    shared_ptr<State> _state = make_shared<State>();
    EventPoller::Ptr _poller;
    MultiMediaSourceMuxer::RingType::RingReader::Ptr _reader;
};

// MaskRequest：只有空值和明确的否定值不打码；参数越界的打码请求无效
// MaskRequest: only empty and explicit negatives are unmasked; a masked request with out-of-range params is invalid
void testParse() {
    for (auto v : { "true", "1", "yes", "on", "TRUE", "%74rue" }) {
        CHECK_TRUE(MaskRequest::parse(string("mask=") + v).enabled);
    }
    for (auto v : { "", "0", "false", "no", "off", "False" }) {
        CHECK_TRUE(!MaskRequest::parse(string("mask=") + v).enabled);
    }
    CHECK_TRUE(!MaskRequest::parse("").enabled);
    CHECK_TRUE(!MaskRequest::parse("fps=15").enabled);
    CHECK_TRUE(MaskRequest::parse("mask=true&fps=15&speed_fps=10&res=720").valid);
    for (auto bad : { "fps=-1", "fps=61", "fps=abc", "res=99999", "speed_fps=1000" }) {
        CHECK_TRUE(!MaskRequest::parse(string("mask=true&") + bad).valid);
    }
    CHECK_TRUE(MaskRequest::stripParams("mask=true&fps=15&token=abc&res=720&x=1") == "token=abc&x=1");
    CHECK_TRUE(MaskRequest::stripParams("mask=true") == "");
    // 键名不区分大小写，与 parse 一致（否则去不掉，打码请求会无限递归）/ Keys are case-insensitive, as in parse (or the
    // masked request would recurse forever)
    CHECK_TRUE(MaskRequest::stripParams("Mask=1&FPS=10&a=b") == "a=b");
}

// 线上格式：按 edge-mask 的 src/ipc/protocol.h 写出的固定字节 / Wire format: fixed bytes written from edge-mask's src/ipc/protocol.h
// Engine refusal reason -> RTSP status: busy 453 (1077), overloaded 507 (1078), and no answer in time is 503 (23003),
// not 507: edge-mask still starting or warming up is not a device short of resources (ZLMediaKit#12 review)
void testRefusalStatus() {
    CHECK_TRUE(string(MaskProto::refusalStatus("busy")) == "453 Not Enough Bandwidth");
    CHECK_TRUE(string(MaskProto::refusalStatus("busy no room")) == "453 Not Enough Bandwidth");
    CHECK_TRUE(string(MaskProto::refusalStatus("overloaded")) == "507 Insufficient Resources");
    CHECK_TRUE(string(MaskProto::refusalStatus("timeout")) == "503 Service Unavailable");
    CHECK_TRUE(string(MaskProto::refusalStatus("engine-unavailable")) == "503 Service Unavailable");
    CHECK_TRUE(string(MaskProto::refusalStatus("internal")) == "503 Service Unavailable");
}

void testProtocol() {
    auto open = MaskProto::encode(MaskProto::kOpen, "{}");
    const string golden_open = string("\x45\x4d\x01\x01\x02\x00\x00\x00{}", 10);
    CHECK_TRUE(open == golden_open);
    auto frame = MaskProto::encodeFrame(MaskProto::kFrame, 7, true, -5, "ab", 2);
    const string golden_frame = string("\x45\x4d\x01\x10\x12\x00\x00\x00"
                                       "\x07\x00\x00\x00\x01\x00\x00\x00"
                                       "\xfb\xff\xff\xff\xff\xff\xff\xff"
                                       "ab", 26);
    CHECK_TRUE(frame == golden_frame);

    // 一个字节一个字节地喂、多条消息拼在一起，按顺序解出 / Fed one byte at a time and concatenated, decoded in order
    vector<MaskProto::Message> got;
    MaskProto::Decoder decoder([&](const MaskProto::Message &msg) { got.push_back(msg); });
    auto stream = open + frame + MaskProto::encode(MaskProto::kClose, "");
    for (auto c : stream) {
        CHECK_TRUE(decoder.input(&c, 1));
    }
    CHECK_TRUE(got.size() == 3 && got[0].type == MaskProto::kOpen && got[1].type == MaskProto::kFrame && got[2].type == MaskProto::kClose);
    if (got.size() == 3) {
        MaskProto::FrameInfo info;
        CHECK_TRUE(MaskProto::parseFrame(got[1], info) && info.epoch == 7 && info.keyFrame() && info.pts_us == -5);
        CHECK_TRUE(info.size == 2 && string(info.data, info.size) == "ab");
    }
    got.clear();
    CHECK_TRUE(decoder.input(stream.data(), stream.size()) && got.size() == 3);

    auto expectFail = [](const string &bytes, const char *why) {
        MaskProto::Decoder d([](const MaskProto::Message &) {});
        CHECK_TRUE(!d.input(bytes.data(), bytes.size()));
        CHECK_TRUE(d.lastError().find(why) != string::npos);
    };
    expectFail(string(16, '\xff'), "magic");
    expectFail(string("\x45\x4d\x02\x01\x00\x00\x00\x00", 8), "version");
    expectFail(string("\x45\x4d\x01\x02\x01\x00\x00\x01", 8), "limit");
    expectFail(string("\x45\x4d\x01\x11\x02\x00\x00\x00xx", 10), "shorter");
    // 正好上限的长度不算错（只是还没收完）/ A length right at the limit is fine (just not complete yet)
    auto at_limit = string("\x45\x4d\x01\x02", 4);
    for (int i = 0; i < 4; ++i) {
        at_limit.push_back((char)((MaskProto::kMaxPayload >> (8 * i)) & 0xff));
    }
    MaskProto::Decoder d([](const MaskProto::Message &) {});
    CHECK_TRUE(d.input(at_limit.data(), at_limit.size()));
}

// 外接回放的时间窗口和 PLAY Range / The external playback window and PLAY Range
void testExtPlaybackWindow() {
    mINI opts;
    CHECK_TRUE(!ExtPlaybackWindow::parse(opts).valid());
    opts["ext_playback_begin"] = "1700000100";
    opts["ext_playback_origin"] = "1700000000";
    opts["ext_playback_end"] = "1700000200";
    auto w = ExtPlaybackWindow::parse(opts);
    CHECK_TRUE(w.valid() && w.origin_ms == 1700000000000ULL && w.begin_ms == 1700000100000ULL && w.clock);
    CHECK_TRUE(w.playRange(100000) == "clock=20231114T221500Z-20231114T221640Z");
    opts["ext_playback_range"] = "npt";
    w = ExtPlaybackWindow::parse(opts);
    CHECK_TRUE(!w.clock && w.playRange(130000) == "npt=30.00-" && w.playRange(0) == "npt=0.00-");
    // 起点晚于 begin 时按 begin / An origin after begin falls back to begin
    opts["ext_playback_origin"] = "1700000500";
    CHECK_TRUE(ExtPlaybackWindow::parse(opts).origin_ms == 1700000100000ULL);
}

// 外接回放的控制队列和位置：一次一个请求，排队只留最新的控制和倍速，回复后先控制再倍速；位置随 PLAY、暂停、倍速变化
// External playback control queue and position: one request at a time, only the latest control and speed queue, after
// an answer the control goes before the speed; the position follows PLAY, pause and speed changes
void testExtPlaybackControl() {
    using Op = ExtPlaybackControl::Op;
    using Reply = ExtPlaybackControl::Reply;
    mINI opts;
    opts["ext_playback_begin"] = "1700000100";
    opts["ext_playback_origin"] = "1700000000";
    ExtPlaybackControl ctl;
    ctl.reset(ExtPlaybackWindow::parse(opts));
    ExtPlaybackControl::Request req;

    // 第一个 PLAY 从注册的起点开始，回复前位置不走 / The first PLAY starts at the registered begin; no progress before its answer
    auto first = ctl.start();
    CHECK_TRUE(first.op == Op::kPlay && first.pos_ms == 100000);
    CHECK_TRUE(ctl.position(1000) == 100000);
    // 等回复时：seek 排队、后来的 seek 顶掉它，倍速单独排队 / While waiting: a seek queues, a later seek replaces it, speed queues apart
    CHECK_TRUE(!ctl.seek(5000, 1000, req));
    CHECK_TRUE(!ctl.seek(7000, 1000, req));
    CHECK_TRUE(!ctl.speed(2.0f, 1000, req));
    CHECK_TRUE(ctl.onReply(true, 2000) == Reply::kDone);
    CHECK_TRUE(ctl.position(3000) == 101000);
    // 回复后先发最新的 seek，倍速等它的回复 / After the answer the latest seek goes first, the speed waits for its answer
    CHECK_TRUE(ctl.takeNext(3000, req) && req.op == Op::kSeek && req.pos_ms == 7000);
    CHECK_TRUE(!ctl.takeNext(3000, req));
    CHECK_TRUE(ctl.onReply(true, 3000) == Reply::kDone);
    CHECK_TRUE(ctl.position(4000) == 8000);
    CHECK_TRUE(ctl.takeNext(4000, req) && req.op == Op::kSpeed && req.speed == 2.0f);
    // 倍速回复前位置还按 1 倍走，回复后按 2 倍 / 1x until the speed is answered, 2x after
    CHECK_TRUE(ctl.position(5000) == 9000);
    CHECK_TRUE(ctl.onReply(true, 5000) == Reply::kDone);
    CHECK_TRUE(!ctl.takeNext(5000, req));
    CHECK_TRUE(ctl.position(6000) == 11000);

    // 暂停：回复后位置停住；恢复从停住的位置继续 / Pause: the position stops once answered; resume goes on from there
    CHECK_TRUE(ctl.pause(6000, req) && req.op == Op::kPause && ctl.paused());
    CHECK_TRUE(ctl.onReply(true, 6500) == Reply::kDone);
    CHECK_TRUE(ctl.position(9000) == 12000);
    CHECK_TRUE(ctl.resume(9000, req) && req.op == Op::kSeek && req.pos_ms == 12000 && !ctl.paused());
    CHECK_TRUE(ctl.onReply(true, 9000) == Reply::kDone);
    CHECK_TRUE(ctl.position(10000) == 14000);
    // 没暂停过的恢复什么都不发 / A resume while not paused sends nothing
    CHECK_TRUE(!ctl.resume(10000, req) && !ctl.inflight());

    // 排队的恢复按发出时的位置（暂停期间不走）/ A queued resume uses the position when it goes out (still while paused)
    CHECK_TRUE(ctl.pause(10000, req));
    CHECK_TRUE(!ctl.resume(10000, req));
    CHECK_TRUE(ctl.onReply(true, 10000) == Reply::kDone);
    CHECK_TRUE(ctl.takeNext(20000, req) && req.op == Op::kSeek && req.pos_ms == 14000);
    CHECK_TRUE(ctl.onReply(true, 20000) == Reply::kDone);

    // 暂停失败不算控制失败，位置照走 / A failed pause is not a failed control, the position keeps going
    CHECK_TRUE(ctl.pause(21000, req));
    CHECK_TRUE(ctl.onReply(false, 21000) == Reply::kDone);
    CHECK_TRUE(ctl.position(22000) == 18000);

    // seek 失败：控制失败，清空排队 / A failed seek: the control fails and the queue is cleared
    CHECK_TRUE(ctl.seek(30000, 22000, req));
    CHECK_TRUE(!ctl.speed(4.0f, 22000, req));
    CHECK_TRUE(ctl.onReply(false, 22000) == Reply::kFailed);
    CHECK_TRUE(!ctl.takeNext(22000, req) && !ctl.inflight());
    // 倍速失败同样结束；第一个 PLAY 失败按普通拉流失败处理 / A failed speed ends it too; a failed first PLAY is an ordinary pull failure
    CHECK_TRUE(ctl.speed(4.0f, 23000, req));
    CHECK_TRUE(ctl.onReply(false, 23000) == Reply::kFailed);
    ctl.reset(ExtPlaybackWindow::parse(opts));
    ctl.start();
    CHECK_TRUE(ctl.onReply(false, 0) == Reply::kDone);
    // 请求超时：清空排队 / A request timing out clears the queue
    CHECK_TRUE(ctl.seek(1000, 0, req));
    CHECK_TRUE(!ctl.seek(2000, 0, req));
    ctl.abort();
    CHECK_TRUE(!ctl.takeNext(0, req));

    // 倍速没变不发控制（拉流端每次 PLAY 常带 Scale: 1.0，摄像头不支持 Scale 时会结束拉流）
    // An unchanged speed sends no control (pullers often send Scale: 1.0 with every PLAY; a camera rejecting Scale
    // would end the pull)
    ctl.reset(ExtPlaybackWindow::parse(opts));
    ctl.start();
    CHECK_TRUE(ctl.onReply(true, 0) == Reply::kDone);
    CHECK_TRUE(!ctl.speed(1.0f, 0, req) && !ctl.inflight());
    CHECK_TRUE(ctl.speed(2.0f, 0, req) && req.speed == 2.0f);
    // 和在途的一样：不排队 / Same as the one in flight: nothing queued
    CHECK_TRUE(!ctl.speed(2.0f, 0, req));
    // 排队一个新倍速，再改回在途的：排队的撤掉 / Queue a new speed, then go back to the one in flight: the queued one goes
    CHECK_TRUE(!ctl.speed(4.0f, 0, req));
    CHECK_TRUE(ctl.effectiveSpeed() == 4.0f);
    CHECK_TRUE(!ctl.speed(2.0f, 0, req));
    CHECK_TRUE(ctl.onReply(true, 0) == Reply::kDone);
    CHECK_TRUE(!ctl.takeNext(0, req) && ctl.effectiveSpeed() == 2.0f);
    CHECK_TRUE(!ctl.speed(2.0f, 0, req) && !ctl.inflight());
    // 在途 2、排队 4，再要 4（拉流端每个 PLAY 都带当前倍速）：排队的不动，回复后照常发出 4
    // 2 in flight, 4 queued, 4 again (pullers send the current speed with every PLAY): the queued 4 stays and is
    // sent after the answer
    CHECK_TRUE(ctl.speed(4.0f, 0, req) && req.speed == 4.0f);
    CHECK_TRUE(ctl.onReply(true, 0) == Reply::kDone);
    CHECK_TRUE(ctl.speed(2.0f, 0, req) && req.speed == 2.0f);
    CHECK_TRUE(!ctl.speed(4.0f, 0, req));
    CHECK_TRUE(!ctl.speed(4.0f, 0, req));
    CHECK_TRUE(ctl.effectiveSpeed() == 4.0f);
    CHECK_TRUE(ctl.onReply(true, 0) == Reply::kDone);
    CHECK_TRUE(ctl.takeNext(0, req) && req.op == Op::kSpeed && req.speed == 4.0f);
    CHECK_TRUE(ctl.onReply(true, 0) == Reply::kDone);
    CHECK_TRUE(!ctl.takeNext(0, req) && ctl.effectiveSpeed() == 4.0f);

    // 排队的 seek 不被暂停顶掉：seek 先发，回复后再发暂停 / A queued seek is not replaced by a pause: the seek goes
    // first, the pause after its answer
    ctl.reset(ExtPlaybackWindow::parse(opts));
    ctl.start();
    CHECK_TRUE(ctl.onReply(true, 0) == Reply::kDone);
    CHECK_TRUE(ctl.pause(0, req) && req.op == Op::kPause);
    CHECK_TRUE(!ctl.seek(50000, 0, req) && ctl.hasQueuedSeek());
    CHECK_TRUE(!ctl.pause(0, req) && ctl.hasQueuedSeek() && ctl.paused());
    CHECK_TRUE(ctl.onReply(true, 0) == Reply::kDone);
    CHECK_TRUE(ctl.takeNext(0, req) && req.op == Op::kSeek && req.pos_ms == 50000);
    CHECK_TRUE(ctl.onReply(true, 1000) == Reply::kDone);
    CHECK_TRUE(ctl.position(1000) == 50000);
    CHECK_TRUE(ctl.takeNext(1000, req) && req.op == Op::kPause);
    CHECK_TRUE(ctl.onReply(true, 2000) == Reply::kDone);
    CHECK_TRUE(!ctl.takeNext(2000, req) && ctl.position(9000) == 51000);

    // 排队的 seek 不被恢复顶掉（恢复由 seek 的 PLAY 完成），也撤掉补发的暂停
    // A queued seek is not replaced by a resume (the seek's PLAY resumes) and the pause queued after it is dropped
    CHECK_TRUE(ctl.resume(9000, req) && req.op == Op::kSeek && req.pos_ms == 51000);
    CHECK_TRUE(!ctl.seek(60000, 9000, req));
    CHECK_TRUE(!ctl.pause(9000, req));
    CHECK_TRUE(!ctl.resume(9000, req) && ctl.hasQueuedSeek() && !ctl.paused());
    CHECK_TRUE(ctl.onReply(true, 9000) == Reply::kDone);
    CHECK_TRUE(ctl.takeNext(9000, req) && req.op == Op::kSeek && req.pos_ms == 60000);
    CHECK_TRUE(!ctl.hasQueuedSeek());
    CHECK_TRUE(ctl.onReply(true, 9000) == Reply::kDone);
    CHECK_TRUE(!ctl.takeNext(9000, req) && !ctl.inflight());

    // 多次 seek 只留最后一个，补发的暂停跟着最后一个 / Several seeks keep the last; a pause after them follows the last
    CHECK_TRUE(ctl.pause(10000, req));
    CHECK_TRUE(!ctl.seek(70000, 10000, req));
    CHECK_TRUE(!ctl.pause(10000, req));
    CHECK_TRUE(!ctl.seek(80000, 10000, req) && ctl.hasQueuedSeek());
    CHECK_TRUE(ctl.onReply(true, 10000) == Reply::kDone);
    CHECK_TRUE(ctl.takeNext(10000, req) && req.op == Op::kSeek && req.pos_ms == 80000);
    CHECK_TRUE(ctl.onReply(true, 10000) == Reply::kDone);
    CHECK_TRUE(!ctl.takeNext(10000, req) && !ctl.paused());
    // 暂停后的恢复照旧可以替换排队的暂停 / A resume still replaces a queued pause (no seek queued)
    CHECK_TRUE(ctl.seek(90000, 11000, req));
    CHECK_TRUE(!ctl.pause(11000, req) && !ctl.hasQueuedSeek());
    CHECK_TRUE(!ctl.resume(11000, req));
    CHECK_TRUE(ctl.onReply(true, 11000) == Reply::kDone);
    CHECK_TRUE(ctl.takeNext(12000, req) && req.op == Op::kSeek && req.pos_ms == 91000);
    // 被替换的 seek 失败：控制失败，补发的暂停也清掉 / A seek failing clears the pause queued after it as well
    CHECK_TRUE(!ctl.seek(95000, 12000, req));
    CHECK_TRUE(!ctl.pause(12000, req));
    CHECK_TRUE(ctl.onReply(true, 12000) == Reply::kDone);
    CHECK_TRUE(ctl.takeNext(12000, req) && req.pos_ms == 95000);
    CHECK_TRUE(ctl.onReply(false, 12000) == Reply::kFailed);
    CHECK_TRUE(!ctl.takeNext(12000, req) && !ctl.inflight());
}

// 回放的会话 NPT：以窗口起点为原点，窗口起点早于第一个分片也对；早于窗口起点为 0；偏移超过 uint32 按上限
// Replay session NPT: relative to the window begin, also when the window begins before the first segment; 0 before
// the window begin; offsets past uint32 are clamped
void testReplaySessionNpt() {
    // 第一个分片 10:00:10 开始，窗口 10:00:00 开始 / The first segment starts at 10:00:10, the window at 10:00:00
    CHECK_TRUE(RtspReplayReader::sessionNpt(1700000010000ULL, 1700000000000ULL, 0) == 10000);
    CHECK_TRUE(RtspReplayReader::sessionNpt(1700000010000ULL, 1700000000000ULL, 5000) == 15000);
    // 窗口从第一个分片中间开始 / The window begins inside the first segment
    CHECK_TRUE(RtspReplayReader::sessionNpt(1700000000000ULL, 1700000030000ULL, 40000) == 10000);
    CHECK_TRUE(RtspReplayReader::sessionNpt(1700000000000ULL, 1700000030000ULL, 20000) == 0);
    CHECK_TRUE(RtspReplayReader::sessionNpt(1700000000000ULL, 1700000030000ULL, 1ULL << 40) == 0xFFFFFFFFULL - 30000);
}

// RtspMuxer 跟随时间戳的 NTP：所有 track 共用第一个包的时间戳作起点，早于起点的包 NTP 也早；resetTracks 后重新取起点
// RtspMuxer NTP following stamps: all tracks share the first packet's stamp as the origin, a packet before it gets an
// earlier NTP; resetTracks takes a new origin
void testRtspMuxerNtp() {
    struct Packet {
        TrackType type;
        uint64_t stamp_ms;
        uint64_t ntp_ms;
    };
    RtspMuxer muxer;
    muxer.setNtpFollowStamp(true);
    vector<Packet> out;
    muxer.getRtpRing()->setDelegate(make_shared<RingDelegateHelper>([&](RtpPacket::Ptr rtp, bool) {
        out.push_back({ rtp->type, (uint64_t)rtp->getStamp() * 1000 / rtp->sample_rate, rtp->ntp_stamp });
    }));
    auto addTracks = [&]() {
        muxer.addTrack(make_shared<H264Track>(kSps, kPps));
        muxer.addTrack(make_shared<G711Track>(CodecG711A, 8000, 1, 16));
        muxer.addTrackCompleted();
    };
    auto video = [&](uint64_t dts) {
        for (auto *nal : { &kSps, &kPps, &kRawIdr }) {
            muxer.inputFrame(Frame::getCacheAbleFrame(Factory::getFrameFromPtr(CodecH264, nal->data(), nal->size(), dts, dts)));
        }
    };
    auto audio = [&](uint64_t dts) {
        auto frame = FrameImp::create();
        frame->_codec_id = CodecG711A;
        static const string pcm(160, '\xd5');
        frame->_buffer.assign(pcm.data(), pcm.size());
        frame->_dts = dts;
        muxer.inputFrame(frame);
    };
    // NTP 和时间戳的差在所有包上都一样，且有早于第一个包的音频 / The NTP minus the stamp is the same on every packet, and
    // some audio is earlier than the first packet
    auto check = [&](size_t from) {
        CHECK_TRUE(out.size() > from + 2);
        if (out.size() <= from + 2) {
            return;
        }
        auto &first = out[from];
        bool earlier = false;
        for (size_t i = from; i < out.size(); ++i) {
            CHECK_TRUE((int64_t)out[i].ntp_ms - (int64_t)out[i].stamp_ms == (int64_t)first.ntp_ms - (int64_t)first.stamp_ms);
            if (out[i].stamp_ms < first.stamp_ms) {
                earlier = true;
                CHECK_TRUE(out[i].type == TrackAudio && out[i].ntp_ms < first.ntp_ms);
            }
        }
        CHECK_TRUE(earlier);
    };
    addTracks();
    // 视频先出（第二个视频帧把第一个推出来），之后到的音频时间戳更早 / Video goes out first (the second video frame
    // pushes out the first), the audio after it has earlier stamps
    video(1000);
    video(1040);
    audio(900);
    audio(920);
    video(1080);
    CHECK_TRUE(!out.empty() && out[0].type == TrackVideo);
    check(0);
    auto first_ntp = out.empty() ? 0 : out[0].ntp_ms;

    // resetTracks 后第一个包重新落在起点上 / After resetTracks the first packet lands on the origin again
    muxer.resetTracks();
    auto from = out.size();
    addTracks();
    video(50000);
    video(50040);
    audio(49900);
    audio(49920);
    video(50080);
    CHECK_TRUE(out.size() > from && out[from].type == TrackVideo && out[from].ntp_ms == first_ntp);
    check(from);
}

// MaskEngineClient：每种失败都恰好报告一次，回调总是异步 / MaskEngineClient: every failure is reported exactly once, always asynchronously
void testClient(const EventPoller::Ptr &poller, const string &path) {
    struct OpenState {
        atomic<int> calls { 0 };
        MaskEngineClient::OpenResult result;
    };
    auto openWith = [&](const string &sock_path, int timeout_ms, MaskEngineClient::Ptr &client) {
        auto st = make_shared<OpenState>();
        bool called_inside_open = false;
        poller->sync([&]() {
            client = make_shared<MaskEngineClient>(poller);
            client->open(sock_path, Json::Value(), timeout_ms, [st](const MaskEngineClient::OpenResult &r) {
                st->result = r;
                ++st->calls;
            });
            called_inside_open = st->calls > 0;
        });
        CHECK_TRUE(!called_inside_open);
        waitUntil([st]() { return st->calls.load() > 0; }, timeout_ms + 3000);
        sleepMS(50);
        CHECK_TRUE(st->calls == 1);
        return st;
    };
    auto release = [&](MaskEngineClient::Ptr &client) { poller->sync([&]() { client = nullptr; }); };

    {
        // 没有 edge-mask / No edge-mask listening
        MaskEngineClient::Ptr client;
        auto st = openWith(path + ".none", 1000, client);
        CHECK_TRUE(!st->result.ok && st->result.code == "engine-unavailable");
        release(client);
    }
    {
        // 资源占满 / Busy
        FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) {
            writeAll(fd, MaskProto::encode(MaskProto::kBusy, "{\"reason\":\"busy\",\"detail\":\"K full\"}"));
            return false;
        });
        MaskEngineClient::Ptr client;
        auto st = openWith(path, 1000, client);
        CHECK_TRUE(!st->result.ok && st->result.code == "busy");
        release(client);
    }
    {
        // 一直不回 OPEN_ACK / OPEN_ACK never comes
        FakeEngine engine(path, [](int, const MaskProto::Message &) { return true; });
        MaskEngineClient::Ptr client;
        auto st = openWith(path, 300, client);
        CHECK_TRUE(!st->result.ok && st->result.code == "timeout");
        release(client);
    }
    {
        // 回了格式错误的数据，原因写在 message 里 / Malformed bytes, the cause in the message
        FakeEngine engine(path, [](int fd, const MaskProto::Message &) {
            writeAll(fd, string(16, '\xff'));
            return true;
        });
        MaskEngineClient::Ptr client;
        auto st = openWith(path, 1000, client);
        CHECK_TRUE(!st->result.ok && st->result.code == "protocol" && st->result.message.find("magic") != string::npos);
        release(client);
    }
    {
        // OPEN_ACK 之后：一次只发一个 SPEED，后来的按 pending 失败；SPEED 一直没回复时它按失败回复，会话失败（onError）
        // After OPEN_ACK: one SPEED at a time, a later one fails with pending; a SPEED never answered fails and the
        // session fails (onError)
        FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) {
            return msg.type == MaskProto::kOpen ? answerOpen(fd) : true;
        });
        MaskEngineClient::Ptr client;
        auto st = openWith(path, 1000, client);
        CHECK_TRUE(st->result.ok);
        struct SpeedState {
            atomic<int> errors { 0 };
            atomic<int> first_calls { 0 };
            atomic<int> second_calls { 0 };
            string first_reason;
            string second_reason;
        };
        auto ss = make_shared<SpeedState>();
        poller->sync([&]() {
            client->setOnError([ss](const string &) { ++ss->errors; });
            client->requestSpeed(2.0f, 1, 300, [ss](bool ok, const string &reason) {
                ss->first_reason = ok ? "ok" : reason;
                ++ss->first_calls;
            });
            client->requestSpeed(4.0f, 2, 300, [ss](bool ok, const string &reason) {
                ss->second_reason = ok ? "ok" : reason;
                ++ss->second_calls;
            });
        });
        waitUntil([ss]() { return ss->errors.load() > 0; }, 3000);
        sleepMS(50);
        CHECK_TRUE(ss->second_calls == 1 && ss->second_reason == "pending");
        CHECK_TRUE(ss->first_calls == 1 && ss->first_reason.find("timeout") == 0);
        CHECK_TRUE(ss->errors == 1);
        release(client);
    }
    {
        // 改倍速时 edge-mask 已经断开：持有方在出错回调里当场释放客户端（像 MaskSource 关闭时那样），请求按失败回复、
        // 不崩溃
        // edge-mask is gone when the speed changes: the owner releases the client right in the error callback (as
        // MaskSource does when it closes); the request fails and nothing crashes
        for (int round = 0; round < 20; ++round) {
            FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) {
                if (msg.type == MaskProto::kOpen) {
                    answerOpen(fd);
                }
                return false; // 回完 OPEN_ACK 就断开 / disconnect right after OPEN_ACK
            });
            MaskEngineClient::Ptr client;
            auto st = openWith(path, 1000, client);
            CHECK_TRUE(st->result.ok);
            auto res = make_shared<CallResult>();
            poller->sync([&]() {
                if (!client) {
                    res->done = true;
                    return;
                }
                client->setOnError([&client](const string &) { client = nullptr; });
                // 第几次断开被发现不确定：有时发送时已经断开 / When the disconnect is seen varies: sometimes at the send
                sleepMS(round % 5 * 10);
                client->requestSpeed(2.0f, 1, 1000, [res](bool ok, const string &reason) {
                    res->ok = ok;
                    res->code = reason;
                    res->done = true;
                });
            });
            CHECK_TRUE(waitUntil([res]() { return res->done.load(); }, 3000));
            CHECK_TRUE(!res->ok);
            release(client);
        }
    }
    {
        // SPEED_ACK 按顺序对应：先拒绝再接受，各自回到各自的请求；格式错误的 SPEED_ACK 让会话失败
        // SPEED_ACKs match by order: a refusal then an acceptance each reach their own request; a malformed SPEED_ACK
        // fails the session
        auto speeds = make_shared<atomic<int>>(0);
        FakeEngine engine(path, [speeds](int fd, const MaskProto::Message &msg) {
            if (msg.type == MaskProto::kOpen) {
                return answerOpen(fd);
            }
            if (msg.type == MaskProto::kSpeed) {
                switch ((*speeds)++) {
                    case 0: return writeAll(fd, MaskProto::encode(MaskProto::kSpeedAck, "{\"ok\":false,\"reason\":\"busy\",\"detail\":\"no room\"}"));
                    case 1: return writeAll(fd, MaskProto::encode(MaskProto::kSpeedAck, "{\"ok\":true}"));
                    default: return writeAll(fd, MaskProto::encode(MaskProto::kSpeedAck, "not json"));
                }
            }
            return true;
        });
        MaskEngineClient::Ptr client;
        auto st = openWith(path, 1000, client);
        CHECK_TRUE(st->result.ok);
        auto errors = make_shared<atomic<int>>(0);
        poller->sync([&]() { client->setOnError([errors](const string &) { ++*errors; }); });
        for (int i = 0; i < 3; ++i) {
            auto res = make_shared<CallResult>();
            poller->sync([&]() {
                client->requestSpeed(2.0f + i, i + 1, 2000, [res](bool ok, const string &reason) {
                    res->ok = ok;
                    res->code = reason;
                    res->done = true;
                });
            });
            CHECK_TRUE(waitUntil([res]() { return res->done.load(); }, 3000));
            if (i == 0) {
                CHECK_TRUE(!res->ok && res->code == "busy no room");
            } else if (i == 1) {
                CHECK_TRUE(res->ok);
            } else {
                CHECK_TRUE(!res->ok && res->code.find("protocol") == 0);
            }
        }
        CHECK_TRUE(waitUntil([errors]() { return errors->load() == 1; }, 2000));
        release(client);
    }
}

// MediaSink 的音频时间戳规则 / MediaSink's audio stamp rules
class TestSink : public MediaSink {
public:
    atomic<bool> all_ready { false };
    bool onTrackReady(const Track::Ptr &track) override { return true; }
    void onAllTrackReady() override { all_ready = true; }
    bool onTrackFrame(const Frame::Ptr &frame) override { return true; }
};

void testMediaSinkAudio() {
    auto audioFrame = [](uint64_t dts) {
        auto frame = FrameImp::create();
        frame->_codec_id = CodecG711A;
        static const string pcm(160, '\xd5');
        frame->_buffer.assign(pcm.data(), pcm.size());
        frame->_dts = dts;
        return frame;
    };
    auto videoFrames = [](TestSink &sink, uint64_t dts) {
        for (auto *nal : { &kSps, &kPps, &kRawIdr }) {
            sink.inputFrame(Frame::getCacheAbleFrame(Factory::getFrameFromPtr(CodecH264, nal->data(), nal->size(), dts, dts)));
        }
    };
    // 第 i 帧音频的时间戳由 audio_dts 给出；返回就绪时的 track 数（0 表示没就绪）
    // audio_dts gives the stamp of audio frame i; returns the tracks when ready (0: not ready)
    auto runWith = [&](bool with_video, const function<uint64_t(int)> &audio_dts, int frames, int interval_ms) -> size_t {
        TestSink sink;
        if (with_video) {
            sink.addTrack(make_shared<H264Track>(kSps, kPps));
        }
        sink.addTrack(make_shared<G711Track>(CodecG711A, 8000, 1, 16));
        sink.addTrackCompleted();
        for (int i = 0; i < frames; ++i) {
            if (with_video) {
                videoFrames(sink, i * 20);
            }
            sink.inputFrame(audioFrame(audio_dts(i)));
            sleepMS(interval_ms);
        }
        return sink.all_ready ? sink.getTracks(false).size() : 0;
    };
    auto run = [&](bool with_video, bool frozen, int frames, int interval_ms) -> size_t {
        return runWith(with_video, [frozen](int i) -> uint64_t { return frozen ? 0 : i * 20; }, frames, interval_ms);
    };
    // 正常音频：音视频一起就绪 / Normal audio: ready with video
    CHECK_TRUE(run(true, false, 5, 10) == 2);
    // 有视频、音频时间戳不动：超过 10 帧且 500 毫秒后丢掉音频，只剩视频 / With video and frozen audio: dropped after 10 frames and 500 ms
    CHECK_TRUE(run(true, true, 40, 20) == 1);
    // 还没到阈值：不丢、也不就绪 / Below the thresholds: neither dropped nor ready
    CHECK_TRUE(run(true, true, 5, 10) == 0);
    // 开头时间戳不动、在阈值前开始前进（15 帧、约 300 毫秒，帧数够了时间还不够）：保留，音视频一起就绪
    // Frozen at first, advancing before the thresholds (15 frames in about 300 ms: enough frames, not enough time):
    // kept, ready with video
    CHECK_TRUE(runWith(true, [](int i) -> uint64_t { return i < 15 ? 0 : (i - 14) * 20; }, 25, 20) == 2);
    // 纯音频、时间戳不动：保留并就绪 / Audio only with frozen stamps: kept and ready
    CHECK_TRUE(run(false, true, 3, 10) == 1);
    // 关闭 dropFrozenAudio：按原来的方式处理 / dropFrozenAudio off: handled as before
    setConfig(General::kDropFrozenAudio, "0");
    CHECK_TRUE(run(true, true, 5, 10) == 2);
    setConfig(General::kDropFrozenAudio, "1");
}

// 打码流：打码开关、参数、协议的拒绝；引擎拒绝、出错、不出帧都关闭打码流；画面只来自引擎；回收；冒名
// Masked streams: refusals by switch, params and protocol; an engine refusal, error or silence closes the masked stream;
// pictures from the engine only; reclaim; name squatting
void testMaskSource(const EventPoller::Ptr &poller, const string &path) {
    auto session = make_shared<DummySession>(Socket::createSocket(poller));

    {
        // 打码开关关闭、非 RTSP、参数越界：不给原始流，也不连引擎 / Masking off, not RTSP, params out of range: never the raw stream, no engine
        FakeEngine engine(path, echoMasked);
        setConfig(Mask::kSocketPath, path);
        TestSource live("live", "off");
        setConfig(Mask::kEnable, "0");
        CHECK_TRUE(!findMasked(live, session));
        setConfig(Mask::kEnable, "1");
        CHECK_TRUE(!findMasked("rtmp://127.0.0.1/live/off?mask=true", session));
        CHECK_TRUE(!findMasked("rtsp://127.0.0.1/live/off?mask=true&fps=1000", session));
        // 大写的参数名同样是打码请求，不能卡死或递归 / Upper-case keys are masked requests too, with no hang or recursion
        CHECK_TRUE(findMasked("rtsp://127.0.0.1/live/off?MASK=true", session) != nullptr);
        CHECK_TRUE(engine.count(MaskProto::kOpen) == 0);
    }
    {
        // 没有 edge-mask：PLAY 前的 acquire 失败，打码流关闭 / No edge-mask: acquire fails and the masked stream closes
        setConfig(Mask::kSocketPath, path + ".none");
        TestSource live("live", "none");
        auto masked = findMasked(live, session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            auto res = acquire(masked, poller);
            CHECK_TRUE(!res->ok && res->code == "engine-unavailable");
            // 已关闭的打码流再 acquire：不可用（RtspSession 回 503）/ Acquire on the closed masked stream: unavailable (503)
            CHECK_TRUE(waitUntil([&]() { return MaskSource::acquire(*masked, poller, [](bool, const string &) {}) == MaskSource::Acquire::kUnavailable; }, 2000));
            masked = nullptr;
            CHECK_TRUE(maskedGone(live));
        }
    }
    setConfig(Mask::kSocketPath, path);
    {
        // 资源占满：acquire 返回 busy（RtspSession 回 453），打码流关闭 / Busy: acquire says busy (453) and the stream closes
        FakeEngine engine(path, [](int fd, const MaskProto::Message &) {
            writeAll(fd, MaskProto::encode(MaskProto::kBusy, "{\"reason\":\"busy\"}"));
            return false;
        });
        TestSource live("live", "busy");
        auto masked = findMasked(live, session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            auto res = acquire(masked, poller);
            CHECK_TRUE(!res->ok && res->code == "busy");
            masked = nullptr;
            CHECK_TRUE(maskedGone(live));
        }
    }
    {
        // 正常打码：视频送进引擎，打码流只出引擎的画面；引擎随后出错，打码流关闭，并释放引擎会话
        // Normal masking: video goes to the engine and the masked stream carries engine pictures only; then the
        // engine fails, the masked stream closes and the engine session is released
        auto fail_now = make_shared<atomic<bool>>(false);
        FakeEngine engine(path, [fail_now](int fd, const MaskProto::Message &msg) {
            if (*fail_now && msg.type == MaskProto::kFrame) {
                writeAll(fd, MaskProto::encode(MaskProto::kError, "{\"reason\":\"internal\",\"detail\":\"test\"}"));
                return false;
            }
            return echoMasked(fd, msg);
        });
        TestSource live("live", "echo");
        auto masked = findMasked(live, session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            unique_ptr<OutputWatcher> out(new OutputWatcher(masked, poller));
            auto res = acquire(masked, poller);
            CHECK_TRUE(res->ok);
            CHECK_TRUE(waitUntil([&]() { return out->masked() >= 10; }, 5000));
            CHECK_TRUE(out->raw() == 0);
            bool engine_got_raw = false;
            for (auto &msg : engine.received()) {
                engine_got_raw = engine_got_raw || (msg.type == MaskProto::kFrame && msg.payload.find("RAW-PICTURE") != string::npos);
            }
            CHECK_TRUE(engine_got_raw);
            masked = nullptr;
            *fail_now = true;
            CHECK_TRUE(maskedGone(live));
            CHECK_TRUE(out->raw() == 0);
            CHECK_TRUE(waitUntil([&]() { return engine.disconnects() >= 1; }, 3000));
        }
    }
    {
        // 引擎收帧但一直不出帧：超过 stallTimeoutMS 关闭打码流，并向引擎发 CLOSE
        // The engine takes frames but never outputs: closed after stallTimeoutMS, with CLOSE sent to the engine
        setConfig(Mask::kStallTimeoutMS, "1500");
        FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) { return msg.type == MaskProto::kOpen ? answerOpen(fd) : true; });
        TestSource live("live", "stall");
        auto masked = findMasked(live, session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            auto res = acquire(masked, poller);
            CHECK_TRUE(res->ok);
            CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kFrame) > 0; }, 3000));
            masked = nullptr;
            // 刚送帧时还没超时 / Not timed out right after the first frames
            CHECK_TRUE(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", live.maskedStream(), false) != nullptr);
            CHECK_TRUE(maskedGone(live, 6000));
            CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kClose) == 1; }, 3000));
        }
        setConfig(Mask::kStallTimeoutMS, "10000");
    }
    {
        // 回收：DESCRIBE 后一直没人 PLAY；最后一个观看者离开；离开后马上又来（seek 重建读游标）不回收
        // Reclaim: never played after DESCRIBE; the last viewer left; a viewer back right away (a seek re-attaching) keeps it
        FakeEngine engine(path, echoMasked);
        setConfig(Mask::kPlayWaitSec, "1");
        {
            TestSource live("live", "unplayed");
            auto masked = findMasked(live, session);
            CHECK_TRUE(masked != nullptr);
            masked = nullptr;
            CHECK_TRUE(maskedGone(live, 3000));
        }
        setConfig(Mask::kPlayWaitSec, "60");
        TestSource live("live", "viewer");
        auto masked = dynamic_pointer_cast<RtspMediaSource>(findMasked(live, session));
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            CHECK_TRUE(acquire(masked, poller)->ok);
            auto attach = [&]() {
                RtspMediaSource::RingType::RingReader::Ptr reader;
                poller->sync([&]() { reader = masked->getRing()->attach(poller, true); });
                return reader;
            };
            auto detach = [&](RtspMediaSource::RingType::RingReader::Ptr &reader) { poller->sync([&]() { reader = nullptr; }); };
            auto reader = attach();
            sleepMS(300);
            detach(reader);
            sleepMS(100);
            reader = attach();
            sleepMS(1200);
            CHECK_TRUE(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", live.maskedStream(), false) != nullptr);
            detach(reader);
            masked = nullptr;
            CHECK_TRUE(maskedGone(live, 2000));
        }
    }
    {
        // 冒名：别的流先占了打码流的名字，打码请求一律失败，绝不给它 / Squatting: another stream holds the masked name first;
        // masked requests fail and never get it
        FakeEngine engine(path, echoMasked);
        TestSource live("live", "squat");
        TestSource squatter("live", live.maskedStream());
        CHECK_TRUE(waitUntil([&]() { return squatter.find() != nullptr; }, 3000));
        CHECK_TRUE(!findMasked(live, session));
        auto squat_src = squatter.find();
        CHECK_TRUE(squat_src && MaskSource::acquire(*squat_src, poller, [](bool, const string &) {}) == MaskSource::Acquire::kUnavailable);
        CHECK_TRUE(engine.count(MaskProto::kOpen) == 0);
    }
}

// 直播积压：引擎卡住、待发消息超过 maxPendingFrames 时丢帧，恢复后从关键帧接着送；打码流只出引擎画面
// Live backlog: with the engine stuck and pending messages over maxPendingFrames, frames are dropped and sending goes
// on from a key frame afterwards; the masked stream carries engine pictures only
void testLiveBacklog(const EventPoller::Ptr &poller, const string &path) {
    auto session = make_shared<DummySession>(Socket::createSocket(poller));
    setConfig(Mask::kMaxPendingFrames, "2");
    {
        FakeEngine engine(path, stallOnce(1500));
        SourceShape shape;
        shape.pad = 256 * 1024;
        shape.gop = 5;
        TestSource live("live", "backlog", false, shape);
        auto masked = findMasked(live, session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            OutputWatcher out(masked, poller);
            CHECK_TRUE(acquire(masked, poller)->ok);
            CHECK_TRUE(waitUntil([&]() { return sentPictures(engine).size() >= 30; }, 15000));
            auto sent = sentPictures(engine);
            CHECK_TRUE(!sent.empty() && sent.front().key);
            bool gap = false;
            for (size_t i = 1; i < sent.size(); ++i) {
                if (sent[i].seq != sent[i - 1].seq + 1) {
                    gap = true;
                    // 丢帧之后送的第一帧一定是关键帧 / The first frame sent after a drop is always a key frame
                    CHECK_TRUE(sent[i].key);
                }
            }
            CHECK_TRUE(gap);
            auto masked_before = out.masked();
            CHECK_TRUE(waitUntil([&]() { return out.masked() > masked_before + 5; }, 5000));
            CHECK_TRUE(out.raw() == 0);
        }
    }
    setConfig(Mask::kMaxPendingFrames, "60");
}

uint32_t lastFrameEpoch(FakeEngine &engine) {
    auto msgs = engine.received();
    for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
        if (it->type == MaskProto::kFrame) {
            return frameEpoch(*it);
        }
    }
    return (uint32_t)-1;
}

// 本机回放打码流：seek、倍速、B 帧 / Masked local replays: seek, speed, B-frames
void testMaskedPlayback(const EventPoller::Ptr &poller, const string &path) {
    auto session = make_shared<DummySession>(Socket::createSocket(poller));
    GET_CONFIG(string, replay_app, Rtsp::kReplayAppName);
    {
        auto speed_mode = make_shared<atomic<int>>(0); // 0 接受 / accept, 1 资源不够 / busy, 2 晚回 / late
        FakeEngine engine(path, [speed_mode](int fd, const MaskProto::Message &msg) {
            if (msg.type == MaskProto::kSpeed) {
                if (*speed_mode == 1) {
                    return writeAll(fd, MaskProto::encode(MaskProto::kSpeedAck, "{\"ok\":false,\"reason\":\"busy\",\"detail\":\"no room\"}"));
                }
                if (*speed_mode == 2) {
                    sleepMS(500);
                }
            }
            return echoMasked(fd, msg);
        });
        TestSource replay(replay_app, "dev1/ch1/main/sid_aaaa", true);
        auto masked = findMaskedPlayback(replay, session);
        CHECK_TRUE(masked != nullptr);
        if (!masked) {
            return;
        }
        CHECK_TRUE(MaskSource::isPlayback(*masked) && !MaskSource::isExtPlayback(*masked));
        OutputWatcher out(masked, poller);
        CHECK_TRUE(acquire(masked, poller)->ok);
        CHECK_TRUE(waitUntil([&]() { return out.masked() >= 5; }, 5000));

        // seek：引擎收到新 epoch 的 FLUSH，之后的输出都在新位置 / seek: the engine gets FLUSH of the new epoch and the
        // output stays at the new position afterwards
        CHECK_TRUE(masked->seekTo(60000));
        CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kFlush) == 1; }, 2000));
        sleepMS(500);
        out.takeDts();
        sleepMS(800);
        auto dts = out.takeDts();
        CHECK_TRUE(!dts.empty());
        for (auto d : dts) {
            CHECK_TRUE(d >= 59000);
        }
        CHECK_TRUE(out.raw() == 0);

        // 倍速：引擎资源不够时保持原 epoch / speed: refused by the engine, the epoch stays
        *speed_mode = 1;
        auto refused = requestSpeed(masked, poller, 2.0f);
        CHECK_TRUE(!refused->ok && refused->code.find(MaskProto::kReasonBusy) == 0);
        sleepMS(200);
        auto frames_before = engine.count(MaskProto::kFrame);
        CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kFrame) > frames_before + 3; }, 3000));
        CHECK_TRUE(lastFrameEpoch(engine) == 1);

        // 倍速：引擎接受后源流改倍速，之后送引擎的帧用新 epoch / speed: accepted, the source changes speed and frames
        // to the engine use the new epoch afterwards
        *speed_mode = 0;
        auto granted = requestSpeed(masked, poller, 2.0f);
        CHECK_TRUE(granted->ok);
        CHECK_TRUE(masked->speed(2.0f));
        CHECK_TRUE(replay.events->last_speed == 2.0f);
        CHECK_TRUE(waitUntil([&]() {
            auto msgs = engine.received();
            for (auto &msg : msgs) {
                if (msg.type == MaskProto::kFrame && frameEpoch(msg) == 2) {
                    return true;
                }
            }
            return false;
        }, 3000));

        // 倍速：上一个还没回复时新的按 pending 失败 / speed: a new one fails with pending while one is unanswered
        *speed_mode = 2;
        auto slow = requestSpeed(masked, poller, 4.0f, false);
        sleepMS(100);
        auto second = requestSpeed(masked, poller, 8.0f);
        CHECK_TRUE(!second->ok && second->code == "pending");
        CHECK_TRUE(waitUntil([slow]() { return slow->done.load(); }, 3000) && slow->ok);

        // 引擎接受了、源流却改不成倍速：打码流关闭 / Accepted by the engine but the source refuses the speed: closed
        replay.events->speed_ok = false;
        CHECK_TRUE(!masked->speed(4.0f));
        masked = nullptr;
        CHECK_TRUE(maskedGone(replay));
        CHECK_TRUE(out.raw() == 0);
    }
    {
        // B 帧：会话中途发现 B 帧时关闭；同一路录像的下一个回放会话 OPEN 带 b_frames=true
        // B-frames: found mid-session, the stream closes; the next replay session of the same recording opens with b_frames=true
        FakeEngine engine(path, echoMasked);
        {
            TestSource replay(replay_app, "dev2/ch1/main/sid_bbbb", true);
            auto masked = findMaskedPlayback(replay, session);
            CHECK_TRUE(masked != nullptr);
            if (masked) {
                CHECK_TRUE(acquire(masked, poller)->ok);
                CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kFrame) > 0; }, 3000));
                replay.setBFrames(true);
                masked = nullptr;
                CHECK_TRUE(maskedGone(replay));
            }
        }
        TestSource replay(replay_app, "dev2/ch1/main/sid_cccc", true);
        auto masked = findMaskedPlayback(replay, session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            CHECK_TRUE(acquire(masked, poller)->ok);
            auto msgs = engine.received();
            int opens = 0;
            bool second_has_bframes = false;
            for (auto &msg : msgs) {
                if (msg.type == MaskProto::kOpen && ++opens == 2) {
                    second_has_bframes = msg.payload.find("\"b_frames\":true") != string::npos;
                }
            }
            CHECK_TRUE(opens == 2 && second_has_bframes);
        }
    }
    {
        // 回放积压：引擎卡住时暂停回放读取、不丢帧，排空后恢复 / Replay back-pressure: with the engine stuck the replay
        // is paused instead of dropping frames, and resumed once drained
        setConfig(Mask::kMaxPendingFrames, "2");
        FakeEngine engine(path, stallOnce(1500));
        SourceShape shape;
        shape.pad = 256 * 1024;
        TestSource replay(replay_app, "dev3/ch1/main/sid_dddd", true, shape);
        auto masked = findMaskedPlayback(replay, session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            CHECK_TRUE(acquire(masked, poller)->ok);
            CHECK_TRUE(waitUntil([&]() { return replay.events->pause_on.load() > 0; }, 3000));
            CHECK_TRUE(waitUntil([&]() { return replay.events->pause_off.load() > 0 && !replay.events->paused; }, 8000));
            CHECK_TRUE(waitUntil([&]() { return sentPictures(engine).size() >= 30; }, 8000));
            auto sent = sentPictures(engine);
            for (size_t i = 1; i < sent.size(); ++i) {
                CHECK_TRUE(sent[i].seq == sent[i - 1].seq + 1);
            }
        }
        setConfig(Mask::kMaxPendingFrames, "60");
    }
    {
        // OPEN 已发出、还没回复时改倍速：引擎的倍速已由 OPEN 定下，按未就绪拒绝，不当作已接受
        // A speed change while OPEN is sent but unanswered: the engine's speed is fixed by that OPEN, so it is refused
        // as not ready, never taken as granted
        FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) {
            if (msg.type == MaskProto::kOpen) {
                sleepMS(800);
            }
            return echoMasked(fd, msg);
        });
        TestSource replay(replay_app, "dev5/ch1/main/sid_ffff", true);
        auto masked = findMaskedPlayback(replay, session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            auto opened = make_shared<CallResult>();
            CHECK_TRUE(MaskSource::acquire(*masked, poller, [opened](bool ok, const string &code) {
                opened->ok = ok;
                opened->done = true;
            }) == MaskSource::Acquire::kPending);
            CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kOpen) == 1; }, 2000));
            auto refused = requestSpeed(masked, poller, 2.0f);
            CHECK_TRUE(!refused->ok && refused->code == "pending");
            CHECK_TRUE(string(MaskProto::refusalStatus(refused->code)) == "503 Service Unavailable");
            CHECK_TRUE(waitUntil([opened]() { return opened->done.load(); }, 3000) && opened->ok);
            CHECK_TRUE(engine.count(MaskProto::kSpeed) == 0);
        }
    }
    {
        // 等 SPEED_ACK 时引擎让整个会话失败（BUSY）：不是可重试的拒绝（453），按 closed（503）回复
        // The engine fails the whole session (BUSY) while a SPEED awaits its answer: not a retryable refusal (453),
        // answered as closed (503)
        FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) {
            if (msg.type == MaskProto::kSpeed) {
                writeAll(fd, MaskProto::encode(MaskProto::kBusy, "{\"reason\":\"busy\",\"detail\":\"engine full\"}"));
                return false;
            }
            return echoMasked(fd, msg);
        });
        TestSource replay(replay_app, "dev6/ch1/main/sid_gggg", true);
        auto masked = findMaskedPlayback(replay, session);
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            CHECK_TRUE(acquire(masked, poller)->ok);
            auto failed = requestSpeed(masked, poller, 2.0f);
            CHECK_TRUE(!failed->ok && failed->code == "closed");
            CHECK_TRUE(string(MaskProto::refusalStatus(failed->code)) == "503 Service Unavailable");
        }
    }
}

// 一个最简单的 RTSP 客户端：每次发一个请求、读一个回复 / A minimal RTSP client: one request, one reply at a time
class RtspTestClient {
public:
    explicit RtspTestClient(uint16_t port, string user = "u", string password = "pw")
        : _user(std::move(user)), _password(std::move(password)) {
        _fd = ::socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        struct timeval tv { 8, 0 };
        setsockopt(_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        CHECK_TRUE(::connect(_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
    }
    ~RtspTestClient() { ::close(_fd); }

    // 返回回复（含头和正文），连接关闭或超时时为空 / The reply (headers and body), empty on close or timeout
    // DESCRIBE 回 401 时按 Digest（默认用户 u、密码 pw，测试里的鉴权监听接受它；realm 固定为 test）再发一次
    // A DESCRIBE answered 401 is sent again with Digest auth (by default user u, password pw, accepted by the test's
    // auth listeners; realm test)
    string request(const string &method, const string &url, const string &headers = "") {
        auto reply = send(method, url, headers);
        if (method == "DESCRIBE" && status(reply) == 401) {
            auto pos = reply.find("nonce=\"");
            auto nonce = pos == string::npos ? string() : reply.substr(pos + 7, reply.find('"', pos + 7) - pos - 7);
            auto ha1 = MD5(_user + ":test:" + _password).hexdigest();
            auto ha2 = MD5("DESCRIBE:" + url).hexdigest();
            auto response = MD5(ha1 + ":" + nonce + ":" + ha2).hexdigest();
            reply = send(method, url, headers + "Authorization: Digest username=\"" + _user + "\", realm=\"test\", nonce=\"" + nonce
                         + "\", uri=\"" + url + "\", response=\"" + response + "\"\r\n");
        }
        return reply;
    }

    string send(const string &method, const string &url, const string &headers) {
        auto cseq = ++_cseq;
        auto req = method + " " + url + " RTSP/1.0\r\nCSeq: " + to_string(cseq) + "\r\n" + headers + "\r\n";
        writeAll(_fd, req);
        string reply;
        char buf[4096];
        while (true) {
            // 跳过 PLAY 之后在同一连接上收到的 RTP 包（$ + 通道 + 2 字节长度）/ Skip the RTP packets interleaved after PLAY
            while (reply.size() >= 4 && reply[0] == '$') {
                size_t len = ((uint8_t)reply[2] << 8) | (uint8_t)reply[3];
                if (reply.size() < 4 + len) {
                    break;
                }
                reply.erase(0, 4 + len);
            }
            auto end = reply[0] == '$' ? string::npos : reply.find("\r\n\r\n");
            if (end != string::npos) {
                auto pos = reply.find("Content-Length:");
                size_t body = pos == string::npos || pos > end ? 0 : (size_t)atoi(reply.data() + pos + 15);
                if (reply.size() >= end + 4 + body) {
                    lastCSeqOk = reply.find("CSeq: " + to_string(cseq) + "\r\n") != string::npos;
                    return reply;
                }
            }
            auto n = ::read(_fd, buf, sizeof(buf));
            if (n <= 0) {
                return reply;
            }
            reply.append(buf, n);
        }
    }

    static int status(const string &reply) { return reply.size() > 12 ? atoi(reply.data() + 9) : 0; }
    static string header(const string &reply, const string &name) {
        auto pos = reply.find(name + ": ");
        if (pos == string::npos) {
            return "";
        }
        pos += name.size() + 2;
        return reply.substr(pos, reply.find_first_of(";\r", pos) - pos);
    }

    bool lastCSeqOk = false;

private:
    string _user;
    string _password;
    int _fd = -1;
    int _cseq = 0;
};

// RTSP 会话：PLAY 时的 453 / 503 / 200、组播拒绝、CSeq / RTSP sessions: 453 / 503 / 200 at PLAY, multicast refusal, CSeq
void testRtspSession(const string &path) {
    // RTSP 鉴权：realm 固定，用户 u 的密码为 pw / RTSP auth: a fixed realm, user u with password pw
    static int auth_tag;
    NoticeCenter::Instance().addListener(&auth_tag, Broadcast::kBroadcastOnGetRtspRealm, [](BroadcastOnGetRtspRealmArgs) { invoker("test"); });
    NoticeCenter::Instance().addListener(&auth_tag, Broadcast::kBroadcastOnRtspAuth, [](BroadcastOnRtspAuthArgs) { invoker(false, "pw"); });
    auto server = make_shared<TcpServer>();
    server->start<RtspSession>(0, "127.0.0.1");
    auto port = server->getPort();
    // stream 不带 app 时按 live / Without an app, stream is under live
    auto describeSetup = [&](RtspTestClient &client, const string &stream, const string &transport) -> string {
        auto url = "rtsp://127.0.0.1:" + to_string(port) + "/" + (stream.find('/') == string::npos ? "live/" : "") + stream + "?mask=true";
        auto sdp = client.request("DESCRIBE", url, "Accept: application/sdp\r\n");
        CHECK_TRUE(RtspTestClient::status(sdp) == 200);
        auto base = RtspTestClient::header(sdp, "Content-Base");
        auto pos = sdp.find("a=control:", sdp.find("m=video"));
        auto control = pos == string::npos ? string() : sdp.substr(pos + 10, sdp.find("\r\n", pos) - pos - 10);
        auto track_url = control.find("rtsp://") == 0 ? control : base + control;
        return client.request("SETUP", track_url, "Transport: " + transport + "\r\n");
    };
    const string tcp = "RTP/AVP/TCP;unicast;interleaved=0-1";
    {
        // 组播：SETUP 回 461，引擎不会被连 / Multicast: SETUP gets 461 and the engine is never contacted
        FakeEngine engine(path, echoMasked);
        TestSource live("live", "rtsp_multicast");
        RtspTestClient client(port);
        auto setup = describeSetup(client, "rtsp_multicast", "RTP/AVP;multicast");
        CHECK_TRUE(RtspTestClient::status(setup) == 461);
        CHECK_TRUE(engine.count(MaskProto::kOpen) == 0);
    }
    {
        // 资源占满：PLAY 回 453 并断开 / Busy: PLAY gets 453 and the connection closes
        FakeEngine engine(path, [](int fd, const MaskProto::Message &) {
            writeAll(fd, MaskProto::encode(MaskProto::kBusy, "{\"reason\":\"busy\"}"));
            return false;
        });
        TestSource live("live", "rtsp_busy");
        RtspTestClient client(port);
        auto setup = describeSetup(client, "rtsp_busy", tcp);
        CHECK_TRUE(RtspTestClient::status(setup) == 200);
        auto play = client.request("PLAY", "rtsp://127.0.0.1:" + to_string(port) + "/live/rtsp_busy?mask=true",
                                   "Session: " + RtspTestClient::header(setup, "Session") + "\r\nRange: npt=0.000-\r\n");
        CHECK_TRUE(RtspTestClient::status(play) == 453 && client.lastCSeqOk);
        CHECK_TRUE(play.find("Connection: Close") != string::npos || play.find("Connection: close") != string::npos);
    }
    {
        // 引擎出错：PLAY 回 503 / Engine error: PLAY gets 503
        FakeEngine engine(path, [](int fd, const MaskProto::Message &) {
            writeAll(fd, MaskProto::encode(MaskProto::kError, "{\"reason\":\"internal\"}"));
            return false;
        });
        TestSource live("live", "rtsp_error");
        RtspTestClient client(port);
        auto setup = describeSetup(client, "rtsp_error", tcp);
        auto play = client.request("PLAY", "rtsp://127.0.0.1:" + to_string(port) + "/live/rtsp_error?mask=true",
                                   "Session: " + RtspTestClient::header(setup, "Session") + "\r\n");
        CHECK_TRUE(RtspTestClient::status(play) == 503 && client.lastCSeqOk);
    }
    {
        // 正常：PLAY 回一次 200；无效的倍速回 400 / Normal: one PLAY 200; an invalid speed gets 400
        FakeEngine engine(path, echoMasked);
        TestSource live("live", "rtsp_ok");
        RtspTestClient client(port);
        auto setup = describeSetup(client, "rtsp_ok", tcp);
        auto session_id = RtspTestClient::header(setup, "Session");
        auto url = "rtsp://127.0.0.1:" + to_string(port) + "/live/rtsp_ok?mask=true";
        auto play = client.request("PLAY", url, "Session: " + session_id + "\r\n");
        CHECK_TRUE(RtspTestClient::status(play) == 200 && client.lastCSeqOk);
        auto bad = client.request("PLAY", url, "Session: " + session_id + "\r\nScale: nan\r\n");
        CHECK_TRUE(RtspTestClient::status(bad) == 400);
    }
    {
        // 打码回放：引擎没名额改倍速回 453、源 seek 不成回 457，会话都保持 / Masked replay: a speed change the engine has
        // no room for gets 453 and a seek the source refuses gets 457, the session staying in both
        GET_CONFIG(string, replay_app, Rtsp::kReplayAppName);
        FakeEngine engine(path, [](int fd, const MaskProto::Message &msg) {
            if (msg.type == MaskProto::kSpeed) {
                return writeAll(fd, MaskProto::encode(MaskProto::kSpeedAck, "{\"ok\":false,\"reason\":\"busy\",\"detail\":\"no room\"}"));
            }
            return echoMasked(fd, msg);
        });
        TestSource replay(replay_app, "rtsp_replay", true);
        CHECK_TRUE(waitUntil([&]() { return replay.find() != nullptr; }, 5000));
        RtspTestClient client(port);
        auto setup = describeSetup(client, replay_app + "/rtsp_replay", tcp);
        CHECK_TRUE(RtspTestClient::status(setup) == 200);
        auto session_hdr = "Session: " + RtspTestClient::header(setup, "Session") + "\r\n";
        auto url = "rtsp://127.0.0.1:" + to_string(port) + "/" + replay_app + "/rtsp_replay?mask=true";
        CHECK_TRUE(RtspTestClient::status(client.request("PLAY", url, session_hdr)) == 200);
        auto speed = client.request("PLAY", url, session_hdr + "Scale: 2\r\n");
        CHECK_TRUE(RtspTestClient::status(speed) == 453 && client.lastCSeqOk);
        CHECK_TRUE(speed.find("Connection: Close") == string::npos && speed.find("Connection: close") == string::npos);
        CHECK_TRUE(replay.events->last_speed == 0.0f);
        replay.events->seek_ok = false;
        auto seek = client.request("PLAY", url, session_hdr + "Range: npt=30.000-\r\n");
        CHECK_TRUE(RtspTestClient::status(seek) == 457 && client.lastCSeqOk);
        replay.events->seek_ok = true;
        auto seek_ok = client.request("PLAY", url, session_hdr + "Range: npt=10.000-\r\n");
        CHECK_TRUE(RtspTestClient::status(seek_ok) == 200 && replay.events->position >= 10000);
    }
    {
        // 打码回放：引擎接受改倍速后重入 PLAY，只回一次 200（原 CSeq、带 Scale），源按新倍速走，不再问引擎；之后的 PLAY
        // 不会因为还在等而回 455。带 Range 的改倍速同样只回一次 200
        // Masked replay: once the engine grants a speed the PLAY is re-entered and answered 200 exactly once (its own
        // CSeq, with Scale), the source takes the speed and the engine is not asked again; a later PLAY is not answered
        // 455 as if still pending. A speed change with a Range is answered 200 once as well
        GET_CONFIG(string, replay_app, Rtsp::kReplayAppName);
        FakeEngine engine(path, echoMasked);
        TestSource replay(replay_app, "rtsp_replay_speed", true);
        CHECK_TRUE(waitUntil([&]() { return replay.find() != nullptr; }, 5000));
        RtspTestClient client(port);
        auto setup = describeSetup(client, replay_app + "/rtsp_replay_speed", tcp);
        CHECK_TRUE(RtspTestClient::status(setup) == 200);
        auto session_hdr = "Session: " + RtspTestClient::header(setup, "Session") + "\r\n";
        auto url = "rtsp://127.0.0.1:" + to_string(port) + "/" + replay_app + "/rtsp_replay_speed?mask=true";
        CHECK_TRUE(RtspTestClient::status(client.request("PLAY", url, session_hdr)) == 200);
        auto speed = client.request("PLAY", url, session_hdr + "Scale: 2\r\n");
        CHECK_TRUE(RtspTestClient::status(speed) == 200 && client.lastCSeqOk);
        CHECK_TRUE(RtspTestClient::header(speed, "Scale") == "2");
        CHECK_TRUE(replay.events->last_speed == 2.0f);
        CHECK_TRUE(engine.count(MaskProto::kSpeed) == 1);
        auto again = client.request("PLAY", url, session_hdr);
        CHECK_TRUE(RtspTestClient::status(again) == 200 && client.lastCSeqOk);
        auto with_range = client.request("PLAY", url, session_hdr + "Scale: 4\r\nRange: npt=10.000-\r\n");
        CHECK_TRUE(RtspTestClient::status(with_range) == 200 && client.lastCSeqOk);
        CHECK_TRUE(replay.events->last_speed == 4.0f && replay.events->position >= 10000);
        CHECK_TRUE(engine.count(MaskProto::kSpeed) == 2);
    }
    {
        // 打码回放：引擎接受了倍速，源却改不成：回一次 503（原 CSeq）/ Masked replay: the engine granted the speed but
        // the source refuses it: answered 503 once (its own CSeq)
        GET_CONFIG(string, replay_app, Rtsp::kReplayAppName);
        FakeEngine engine(path, echoMasked);
        TestSource replay(replay_app, "rtsp_replay_refuse", true);
        CHECK_TRUE(waitUntil([&]() { return replay.find() != nullptr; }, 5000));
        RtspTestClient client(port);
        auto setup = describeSetup(client, replay_app + "/rtsp_replay_refuse", tcp);
        CHECK_TRUE(RtspTestClient::status(setup) == 200);
        auto session_hdr = "Session: " + RtspTestClient::header(setup, "Session") + "\r\n";
        auto url = "rtsp://127.0.0.1:" + to_string(port) + "/" + replay_app + "/rtsp_replay_refuse?mask=true";
        CHECK_TRUE(RtspTestClient::status(client.request("PLAY", url, session_hdr)) == 200);
        replay.events->speed_ok = false;
        auto speed = client.request("PLAY", url, session_hdr + "Scale: 2\r\n");
        CHECK_TRUE(RtspTestClient::status(speed) == 503 && client.lastCSeqOk);
        CHECK_TRUE(RtspTestClient::header(speed, "Scale").empty());
        CHECK_TRUE(engine.count(MaskProto::kSpeed) == 1);
    }
    {
        // 网络慢：握手总共超过 playWaitSec，但每一步之间没超过，打码流一直等到 PLAY；之后没人再请求就照常回收
        // A slow network: the handshake takes longer than playWaitSec in total but no single step does, so the masked
        // stream waits for the PLAY; once nobody asks for it any more it is reclaimed as before
        setConfig(Mask::kPlayWaitSec, "2");
        FakeEngine engine(path, echoMasked);
        TestSource live("live", "rtsp_slow");
        auto url = "rtsp://127.0.0.1:" + to_string(port) + "/live/rtsp_slow?mask=true";
        {
            RtspTestClient probe(port);
            CHECK_TRUE(RtspTestClient::status(probe.request("DESCRIBE", url, "Accept: application/sdp\r\n")) == 200);
        }
        sleepMS(1300);
        RtspTestClient client(port);
        auto sdp = client.request("DESCRIBE", url, "Accept: application/sdp\r\n");
        CHECK_TRUE(RtspTestClient::status(sdp) == 200);
        auto base = RtspTestClient::header(sdp, "Content-Base");
        auto pos = sdp.find("a=control:", sdp.find("m=video"));
        auto control = pos == string::npos ? string() : sdp.substr(pos + 10, sdp.find("\r\n", pos) - pos - 10);
        sleepMS(1300);
        auto setup = client.request("SETUP", control.find("rtsp://") == 0 ? control : base + control, "Transport: " + tcp + "\r\n");
        CHECK_TRUE(RtspTestClient::status(setup) == 200);
        sleepMS(1300);
        CHECK_TRUE(RtspTestClient::status(client.request("PLAY", url, "Session: " + RtspTestClient::header(setup, "Session") + "\r\n")) == 200);

        TestSource idle("live", "rtsp_idle");
        RtspTestClient left(port);
        CHECK_TRUE(RtspTestClient::status(left.request("DESCRIBE", "rtsp://127.0.0.1:" + to_string(port) + "/live/rtsp_idle?mask=true", "Accept: application/sdp\r\n")) == 200);
        CHECK_TRUE(maskedGone(idle, 4000));
        setConfig(Mask::kPlayWaitSec, "60");
    }
    server = nullptr;
    NoticeCenter::Instance().delListener(&auth_tag);
}

} // namespace

// 写一个录像分片：H.264（每 25 帧一个关键帧）加 G.711 音频，每 40 毫秒一帧
// Write a recording segment: H.264 (a key frame every 25 pictures) plus G.711 audio, one of each every 40 ms
void writeSegment(const string &file, int duration_ms, int first_seq) {
    MP4Muxer muxer;
    muxer.openMP4(file);
    muxer.addTrack(make_shared<H264Track>(kSps, kPps));
    muxer.addTrack(make_shared<G711Track>(CodecG711A, 8000, 1, 16));
    const string audio(320, '\x55');
    for (int dts = 0, n = 0; dts < duration_ms; dts += 40, ++n) {
        const bool key = n % 25 == 0;
        auto picture = (key ? kRawIdr : kRawP) + "#" + to_string(first_seq + n) + "#";
        vector<const string *> nals { &picture };
        if (key) {
            nals = { &kSps, &kPps, &picture };
        }
        for (auto *nal : nals) {
            muxer.inputFrame(Frame::getCacheAbleFrame(Factory::getFrameFromPtr(CodecH264, nal->data(), nal->size(), dts, dts)));
        }
        muxer.inputFrame(Frame::getCacheAbleFrame(Factory::getFrameFromPtr(CodecG711A, audio.data(), audio.size(), dts, dts)));
    }
    muxer.closeMP4();
}

// 回放遇到录像空洞：跳到下一个分片继续，打码流不断开，空洞两侧的画面都送进引擎、都打码输出
// A replay meets a recording gap: it skips to the next segment and goes on; the masked stream stays up and the
// pictures on both sides of the gap reach the engine and come out masked
void testReplayGap(const EventPoller::Ptr &poller, const string &path) {
    setConfig(Mask::kStallTimeoutMS, "2000");
    auto session = make_shared<DummySession>(Socket::createSocket(poller));
    GET_CONFIG(string, replay_app, Rtsp::kReplayAppName);
    auto prefix = "/tmp/zlm_mask_gap_" + to_string(getpid());
    const string files[] = { prefix + "_0.mp4", prefix + "_1.mp4" };
    static constexpr uint64_t kBegin = 1797404648000ULL;
    static constexpr int kSegmentMS = 3000;
    static constexpr uint64_t kGapMS = 246000;
    writeSegment(files[0], kSegmentMS, 0);
    writeSegment(files[1], kSegmentMS * 2, 1000);
    {
        RtspReplayCatalogResult catalog;
        auto add = [&](const string &file, uint64_t begin, uint64_t duration) {
            RtspReplaySegment segment;
            segment._file_path = file;
            segment._begin_at_ms = begin;
            segment._end_at_ms = begin + duration;
            segment._duration_ms = duration;
            catalog._segments.push_back(segment);
        };
        const uint64_t second = kBegin + kSegmentMS + kGapMS;
        add(files[0], kBegin, kSegmentMS);
        add(files[1], second, kSegmentMS * 2);
        catalog._window_begin_at_ms = kBegin;
        catalog._window_end_at_ms = second + kSegmentMS * 2;

        FakeEngine engine(path, echoMasked);
        ProtocolOption option;
        option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = option.enable_rtmp = option.enable_ts = option.enable_fmp4 = false;
        MediaTuple tuple { DEFAULT_VHOST, replay_app, "dev4/ch1/main/sid_eeee", "" };
        auto reader = make_shared<RtspReplayReader>(tuple, catalog, option);
        CHECK_TRUE(reader->start());
        auto find = [&]() { return MediaSource::find(RTSP_SCHEMA, tuple.vhost, tuple.app, tuple.stream, false); };
        CHECK_TRUE(waitUntil([&]() { return find() != nullptr; }, 3000));
        auto src = find();
        auto st = make_shared<FindState>();
        if (src) {
            MaskSource::findAsync(MediaInfo("rtsp://127.0.0.1/" + tuple.app + "/" + tuple.stream + "?mask=true"), MaskRequest::parse("mask=true"), src, session,
                                  [st](const MediaSource::Ptr &found) {
                                      st->result = found;
                                      st->done = true;
                                  });
        }
        src = nullptr;
        auto masked = waitFound(st);
        st->result = nullptr;
        CHECK_TRUE(masked != nullptr);
        if (masked) {
            OutputWatcher out(masked, poller);
            CHECK_TRUE(acquire(masked, poller)->ok);
            auto after = [&]() {
                int n = 0;
                for (auto &pic : sentPictures(engine)) {
                    n += pic.seq >= 1000;
                }
                return n;
            };
            CHECK_TRUE(waitUntil([&]() { return after() >= 100; }, 12000));
            auto dts = out.takeDts();
            CHECK_TRUE(!dts.empty() && dts.back() >= kSegmentMS + kGapMS);
            CHECK_TRUE(out.raw() == 0);
        }
        reader->stop();
    }
    for (auto &file : files) {
        ::unlink(file.data());
    }
    setConfig(Mask::kStallTimeoutMS, "10000");
}

// 鉴权文件的附加账号（app_users）：只能播自己的 app，mask_only 时只能播打码流；类型不对或与主账号同名的条目只忽略它自己，
// 主账号照常；文件改了重新读取
// Extra accounts of the auth file (app_users): an account plays only its app, with mask_only only masked streams; a
// badly typed entry, or one named like the main account, is ignored on its own and the main account keeps working;
// a changed file is read again
void testRtspAppUsers(const string &path) {
    auto file = "/tmp/zlm_mask_auth_" + to_string(getpid()) + ".json";
    auto writeFile = [&](const string &json) {
        ofstream ofs(file, ios::trunc);
        ofs << json;
    };
    writeFile(R"({"username":"u","password":"pw","app_users":[)"
              R"({"app":"ext","username":"x","password":"xpw","mask_only":true},)"
              R"({"app":"ext","username":"y","password":5},)"
              R"({"app":"ext","username":"z","password":"zpw","mask_only":"true"},)"
              R"("not an object",)"
              R"({"app":"ext","username":"u","password":"other"}]})");
    setConfig(Rtsp::kAuthFile, file);
    setConfig(Rtsp::kAuthRealm, "test");
    auto server = make_shared<TcpServer>();
    server->start<RtspSession>(0, "127.0.0.1");
    auto base = "rtsp://127.0.0.1:" + to_string(server->getPort()) + "/";
    FakeEngine engine(path, echoMasked);
    TestSource live("live", "app_users");
    TestSource ext("ext", "app_users");
    CHECK_TRUE(waitUntil([&]() { return live.find() && ext.find(); }, 5000));
    auto describe = [&](const string &user, const string &password, const string &stream) {
        RtspTestClient client(server->getPort(), user, password);
        return RtspTestClient::status(client.request("DESCRIBE", base + stream, "Accept: application/sdp\r\n"));
    };
    // 主账号能播一切 / The main account plays anything
    CHECK_TRUE(describe("u", "pw", "live/app_users") == 200);
    CHECK_TRUE(describe("u", "pw", "ext/app_users?mask=true") == 200);
    CHECK_TRUE(describe("u", "bad", "live/app_users") == 401);
    // ext 账号只能播 ext 的打码流 / The ext account plays masked ext streams only
    CHECK_TRUE(describe("x", "xpw", "ext/app_users?mask=true") == 200);
    CHECK_TRUE(describe("x", "xpw", "live/app_users?mask=true") == 401);
    CHECK_TRUE(describe("x", "xpw", "live/app_users") == 401);
    CHECK_TRUE(describe("x", "xpw", "ext/app_users") == 401);
    CHECK_TRUE(describe("x", "bad", "ext/app_users?mask=true") == 401);
    // 类型不对的条目、与主账号同名的条目都被忽略 / Badly typed entries and one named like the main account are ignored
    CHECK_TRUE(describe("y", "5", "ext/app_users?mask=true") == 401);
    CHECK_TRUE(describe("z", "zpw", "ext/app_users?mask=true") == 401);
    CHECK_TRUE(describe("u", "other", "ext/app_users?mask=true") == 401);
    // 文件改了重新读取：去掉 x 后它被拒 / A changed file is read again: x is refused once removed
    writeFile(R"({"username":"u","password":"pw","app_users":[]})");
    CHECK_TRUE(describe("x", "xpw", "ext/app_users?mask=true") == 401);
    CHECK_TRUE(describe("u", "pw", "live/app_users") == 200);
    setConfig(Rtsp::kAuthFile, "");
    ::unlink(file.data());
}

// ZLM_RTSP_AUTH_MODE=off：都不要账号；ext 下的流不带有效的 mask=true 就按流不存在回复，其他 app 的原始画面照常。
// 模式是全局的，结束前要改回 on
// ZLM_RTSP_AUTH_MODE=off: no accounts; streams of ext are answered as missing unless the request asks for masking, while
// other apps still play raw. The mode is global, so it is set back to on at the end
void testRtspAuthOffExt(const string &path) {
    ::setenv("ZLM_RTSP_AUTH_MODE", "off", 1);
    loadRtspAuthMode();
    auto server = make_shared<TcpServer>();
    server->start<RtspSession>(0, "127.0.0.1");
    auto base = "rtsp://127.0.0.1:" + to_string(server->getPort()) + "/";
    FakeEngine engine(path, echoMasked);
    TestSource live("live", "auth_off");
    TestSource ext("ext", "auth_off");
    CHECK_TRUE(waitUntil([&]() { return live.find() && ext.find(); }, 5000));
    auto describe = [&](const string &url) {
        RtspTestClient client(server->getPort());
        return RtspTestClient::status(client.send("DESCRIBE", base + url, "Accept: application/sdp\r\n"));
    };
    CHECK_TRUE(describe("ext/auth_off?mask=true") == 200);
    CHECK_TRUE(describe("ext/auth_off?Mask=1&fps=15") == 200);
    for (auto url : { "ext/auth_off", "ext/auth_off?", "ext/auth_off?mask=", "ext/auth_off?mask=false", "ext/auth_off?mask=0", "ext/auth_off?fps=15",
                      "ext/auth_off?x=mask=true", "ext/auth_off?mask=true&fps=9999", "/ext//auth_off", "ext/auth_off?vhost=__defaultVhost__" }) {
        CHECK_TRUE(describe(url) == 404);
    }
    // 先用别的地址发 OPTIONS、再 DESCRIBE 原始地址，也不能绕过 / An OPTIONS for another url first is no way around it
    for (auto first : { "ext/auth_off", "live/auth_off", "ext/auth_off?mask=true" }) {
        RtspTestClient client(server->getPort());
        CHECK_TRUE(RtspTestClient::status(client.send("OPTIONS", base + first, "")) == 200);
        auto sdp = client.send("DESCRIBE", base + "ext/auth_off", "Accept: application/sdp\r\n");
        if (RtspTestClient::status(sdp) == 200) {
            // 会话认第一个地址，后面的地址不起作用：放出来的只能是第一个地址的流
            // The session keeps its first url and ignores later ones: only that stream may come out
            CHECK_TRUE(string(first) != "ext/auth_off");
            auto first_path = string(first).substr(0, string(first).find('?'));
            CHECK_TRUE(RtspTestClient::header(sdp, "Content-Base").find(first_path) != string::npos);
        } else {
            CHECK_TRUE(string(first) == "ext/auth_off");
        }
    }
    // 盒子自己摄像头的原始画面不受影响 / This device's own cameras still play raw
    CHECK_TRUE(describe("live/auth_off") == 200);
    CHECK_TRUE(describe("live/auth_off?mask=true") == 200);
    ::unsetenv("ZLM_RTSP_AUTH_MODE");
    loadRtspAuthMode();
}

// 拉流代理的 no_redirect（Client::kNoRedirect）：源回 302 时按失败处理，不去连 Location；不带这个选项照常跟随跳转
// A pull with no_redirect (Client::kNoRedirect) fails on a 302 from the source and never connects to its Location;
// without the option the redirect is followed as before
static atomic<int> g_redirect_target_hits {0};
static atomic<uint16_t> g_redirect_target_port {0};

class RedirectSession : public Session {
public:
    using Session::Session;
    void onRecv(const Buffer::Ptr &buf) override {
        _buf.append(buf->data(), buf->size());
        auto end = _buf.find("\r\n\r\n");
        if (end == string::npos) {
            return;
        }
        string cseq;
        auto pos = _buf.find("CSeq:");
        if (pos != string::npos) {
            auto eol = _buf.find("\r\n", pos);
            cseq = _buf.substr(pos + 5, eol - pos - 5);
        }
        _buf.clear();
        SockSender::send("RTSP/1.0 302 Moved Temporarily\r\nCSeq:" + cseq + "\r\nLocation: rtsp://127.0.0.1:" +
                         to_string(g_redirect_target_port.load()) + "/target/s\r\nContent-Length: 0\r\n\r\n");
    }
    void onError(const SockException &) override {}
    void onManager() override {}

private:
    string _buf;
};

class CountSession : public Session {
public:
    CountSession(const Socket::Ptr &sock) : Session(sock) { ++g_redirect_target_hits; }
    void onRecv(const Buffer::Ptr &) override {}
    void onError(const SockException &) override {}
    void onManager() override {}
};

void testNoRedirect(const EventPoller::Ptr &poller) {
    auto target = make_shared<TcpServer>();
    target->start<CountSession>(0, "127.0.0.1");
    g_redirect_target_port = target->getPort();
    auto source = make_shared<TcpServer>();
    source->start<RedirectSession>(0, "127.0.0.1");
    auto url = "rtsp://127.0.0.1:" + to_string(source->getPort()) + "/ext/s";
    auto play = [&](bool no_redirect) {
        g_redirect_target_hits = 0;
        auto done = make_shared<atomic<bool>>(false);
        auto failed = make_shared<atomic<bool>>(false);
        RtspPlayerImp::Ptr player;
        poller->sync([&]() {
            player = make_shared<RtspPlayerImp>(poller);
            (*player)[Client::kRtpType] = Rtsp::RTP_TCP;
            (*player)[Client::kTimeoutMS] = 1500;
            if (no_redirect) {
                (*player)[Client::kNoRedirect] = 1;
            }
            player->setOnPlayResult([done, failed](const SockException &ex) {
                *failed = (bool)ex;
                *done = true;
            });
            player->play(url);
        });
        auto finished = waitUntil([&]() { return done->load() || g_redirect_target_hits > 0; }, 5000);
        poller->sync([&]() { player = nullptr; });
        return make_pair(finished && failed->load(), g_redirect_target_hits.load());
    };
    auto refused = play(true);
    CHECK_TRUE(refused.first);
    CHECK_TRUE(refused.second == 0);
    // 对照：不带选项时去连了跳转目标 / Control: without the option the redirect target is connected to
    auto followed = play(false);
    CHECK_TRUE(followed.second > 0);
}

// 打码流一侧的外接回放：seek 后源确认新位置前的帧不送引擎、也不输出；确认后从新位置继续，输出的绝对时间对齐到确认的位置；
// 一直不确认就关闭打码流（不早于代理控制超时的两倍加 5 秒）
// The masked side of an external playback: after a seek, frames before the source confirms the position neither reach
// the engine nor the output; once confirmed it goes on from there with the output's absolute time aligned to the
// confirmed position; a seek never confirmed closes the masked stream (not before twice the proxy's control timeout
// plus 5 s)
void testMaskedExtPlayback(const EventPoller::Ptr &poller, const string &path) {
    auto session = make_shared<DummySession>(Socket::createSocket(poller));
    setConfig(Mask::kExtSeekTimeoutMS, "1000"); // 代理超时 500 毫秒时实际按 6 秒 / 6 s in effect with a 500 ms proxy timeout
    // 源确认 seek 用的时间（约 2.5 秒）超过卡住超时（2 秒）：确认后开始送帧才算卡住，不会因为等确认被关掉
    // The source takes longer to confirm the seek (about 2.5 s) than the stall timeout (2 s): the stall clock starts
    // when sending resumes, so waiting for the confirmation does not close the stream
    setConfig(Mask::kStallTimeoutMS, "2000");
    // 引擎处理一个新 epoch 的第一帧要 1.5 秒（像真机上 seek 后的首帧延迟）；卡住检查每秒一次，一定落在这段里
    // The engine takes 1.5 s for the first frame of a new epoch (like the first frame after a seek on a device); the
    // stall check runs every second, so it always lands in that window
    auto last_epoch = make_shared<uint32_t>(0);
    FakeEngine engine(path, [last_epoch](int fd, const MaskProto::Message &msg) {
        if (msg.type == MaskProto::kFrame) {
            auto epoch = frameEpoch(msg);
            if (epoch != *last_epoch) {
                *last_epoch = epoch;
                sleepMS(1500);
            }
        }
        return echoMasked(fd, msg);
    });
    // 外接回放代理只用来登记窗口和超时（拉流本身失败也无妨）；打码流的源是同名的测试源
    // The ext playback proxy only registers the window and timeout (its own pull failing is fine); the masked
    // stream's source is a test source of the same name
    MediaTuple tuple { DEFAULT_VHOST, "ext", "mask_ext", "" };
    auto proxy = make_shared<ExtPlaybackProxy>(tuple, ProtocolOption(), 0);
    auto &opts = static_cast<mINI &>(*proxy);
    opts[Client::kTimeoutMS] = 500;
    opts["ext_playback_begin"] = 1700000000;
    opts["ext_playback_end"] = 1700003600;
    proxy->getPoller()->sync([&]() { proxy->play("rtsp://127.0.0.1:1/none"); });
    CHECK_TRUE(ExtPlaybackProxy::find(tuple.shortUrl()) != nullptr);

    TestSource source("ext", "mask_ext", true);
    CHECK_TRUE(waitUntil([&]() { return source.find() != nullptr; }, 5000));
    auto masked = findMasked(source, session);
    CHECK_TRUE(masked != nullptr);
    if (!masked) {
        proxy->getPoller()->sync([&]() { proxy = nullptr; });
        return;
    }
    CHECK_TRUE(MaskSource::isExtPlayback(*masked));
    {
        OutputWatcher out(masked, poller);
        CHECK_TRUE(acquire(masked, poller)->ok);
        CHECK_TRUE(waitUntil([&]() { return out.masked() >= 5; }, 5000));

        // seek：源收到 seek，新 epoch 的 FLUSH；源确认前没有帧进引擎，也没有输出
        // seek: the source gets it, FLUSH of a new epoch; nothing reaches the engine or the output before the source
        // confirms
        CHECK_TRUE(masked->seekTo(60000));
        CHECK_TRUE(source.events->position >= 60000);
        CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kFlush) == 1; }, 2000));
        sleepMS(300);
        auto frames = engine.count(MaskProto::kFrame);
        out.takeDts();
        sleepMS(600);
        CHECK_TRUE(engine.count(MaskProto::kFrame) == frames);
        CHECK_TRUE(out.takeDts().empty());

        // 源确认：从新位置的关键帧继续，输出第一帧的绝对时间就是确认的位置
        // Confirmed: it goes on from a keyframe of the new position, and the first output picture's absolute time is
        // the confirmed position
        const string key = tuple.shortUrl();
        // 前一个 seek 迟到的确认（别的位置）不放开闸门 / A late confirmation of an earlier seek (another position) does
        // not open the gates
        const uint64_t stale_ms = 1700000000ull * 1000 + 10000;
        NoticeCenter::Instance().emitEvent(ExtPlaybackProxy::kBroadcastExtPlaybackPositioned, key, stale_ms);
        sleepMS(500);
        CHECK_TRUE(engine.count(MaskProto::kFrame) == frames);
        CHECK_TRUE(out.takeDts().empty());
        sleepMS(1100);
        const uint64_t position_ms = 1700000000ull * 1000 + 60000;
        NoticeCenter::Instance().emitEvent(ExtPlaybackProxy::kBroadcastExtPlaybackPositioned, key, position_ms);
        auto closes_before = engine.count(MaskProto::kClose);
        CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kFrame) > frames + 3; }, 3000));
        sleepMS(2500); // 首帧的 1.5 秒加卡住检查的间隔 / the first frame's 1.5 s plus the stall check interval
        CHECK_TRUE(engine.count(MaskProto::kClose) == closes_before);
        auto dts = out.takeDts(); // 确认之后的全部输出 / every output since the confirmation
        CHECK_TRUE(!dts.empty());
        if (!dts.empty()) {
            auto first = *std::min_element(dts.begin(), dts.end());
            auto base = masked->getMuxer()->getRtpExtTimeBaseMS();
            CHECK_TRUE(base + first == position_ms);
        }
        CHECK_TRUE(out.raw() == 0);

        // 再 seek、源一直不确认：按代理超时推出的时间（6 秒）关闭，不按配置的 1 秒
        // Another seek the source never confirms: closed after the time derived from the proxy timeout (6 s), not the
        // configured 1 s
        auto closes = engine.count(MaskProto::kClose);
        CHECK_TRUE(masked->seekTo(120000));
        sleepMS(4000);
        CHECK_TRUE(engine.count(MaskProto::kClose) == closes);
        CHECK_TRUE(waitUntil([&]() { return engine.count(MaskProto::kClose) > closes; }, 4000));
    }
    masked = nullptr;
    setConfig(Mask::kExtSeekTimeoutMS, "25000");
    setConfig(Mask::kStallTimeoutMS, "10000");
    proxy->getPoller()->sync([&]() { proxy = nullptr; });
}

// 外接回放源（假的 RTSP 回放服务器）：记下每个请求；PLAY / PAUSE 按脚本回复（可延迟、可不回），保活立即回 200，
// 开始播放后每 40 毫秒发一个 RTP 包（让拉流端按心跳发保活）
// A fake external playback source (an RTSP playback server): every request is noted; PLAY / PAUSE are answered as
// scripted (delayed, or never), keepalives at once with 200, and once playing an RTP packet goes every 40 ms (so the
// puller sends its keepalives on the beat)
struct ExtSourceRequest {
    string method, range, scale;
    uint64_t at_ms = 0; // 收到的时间 / when received
};

struct ExtSourceScript {
    mutex mtx;
    vector<ExtSourceRequest> requests;
    // 第 n 个控制（首次 PLAY 之后的 PLAY / PAUSE，从 0 数）的回复码，-1 不回；回复延迟（毫秒）
    // Status of the n-th control (PLAY / PAUSE after the first PLAY, from 0), -1 never answers; and its delay (ms)
    function<int(int n, const ExtSourceRequest &)> status = [](int, const ExtSourceRequest &) { return 200; };
    function<int(int n, const ExtSourceRequest &)> delay_ms = [](int, const ExtSourceRequest &) { return 0; };
    vector<uint64_t> replied_at; // 每个控制回复发出的时间 / when each control's answer went out
    atomic<bool> drop { false }; // 断开当前连接（下一个 RTP 节拍时）/ drop the connection (at the next RTP beat)
    atomic<int> keepalive_delay_ms { 0 }; // 保活回复的延迟 / delay of the keepalive answers

    void reset() {
        lock_guard<mutex> lck(mtx);
        requests.clear();
        replied_at.clear();
        drop = false;
        keepalive_delay_ms = 0;
        status = [](int, const ExtSourceRequest &) { return 200; };
        delay_ms = [](int, const ExtSourceRequest &) { return 0; };
    }
    vector<ExtSourceRequest> controls() {
        lock_guard<mutex> lck(mtx);
        vector<ExtSourceRequest> out;
        bool first_play = true;
        for (auto &r : requests) {
            if (r.method == "PAUSE" || r.method == "PLAY") {
                if (r.method == "PLAY" && first_play) {
                    first_play = false;
                    continue;
                }
                out.push_back(r);
            }
        }
        return out;
    }
    size_t count(const string &method) {
        lock_guard<mutex> lck(mtx);
        size_t n = 0;
        for (auto &r : requests) {
            n += r.method == method;
        }
        return n;
    }
    size_t keepalives() {
        lock_guard<mutex> lck(mtx);
        size_t n = 0;
        for (auto &r : requests) {
            n += r.method == "GET_PARAMETER" || r.method == "OPTIONS";
        }
        return n;
    }
};
static ExtSourceScript g_ext_src;

class ExtSourceSession : public Session {
public:
    using Session::Session;
    void onRecv(const Buffer::Ptr &buf) override {
        _buf.append(buf->data(), buf->size());
        size_t end;
        while ((end = _buf.find("\r\n\r\n")) != string::npos) {
            auto req = _buf.substr(0, end + 4);
            _buf.erase(0, end + 4);
            handle(req);
        }
    }
    void onError(const SockException &) override {}
    void onManager() override {}

private:
    static string header(const string &req, const string &name) {
        auto pos = req.find("\r\n" + name + ":");
        if (pos == string::npos) {
            return "";
        }
        pos += name.size() + 3;
        while (pos < req.size() && req[pos] == ' ') {
            ++pos;
        }
        return req.substr(pos, req.find("\r\n", pos) - pos);
    }

    void reply(const string &cseq, int status, const string &extra = "", const string &body = "") {
        SockSender::send("RTSP/1.0 " + to_string(status) + (status == 200 ? " OK" : " Error") + "\r\nCSeq: " + cseq +
                         "\r\nSession: 1234\r\n" + extra + "Content-Length: " + to_string(body.size()) + "\r\n\r\n" + body);
    }

    void handle(const string &req) {
        ExtSourceRequest r;
        r.method = req.substr(0, req.find(' '));
        r.range = header(req, "Range");
        r.scale = header(req, "Scale");
        r.at_ms = getCurrentMillisecond();
        auto cseq = header(req, "CSeq");
        int n = -1;
        int status = 200, delay = 0;
        {
            lock_guard<mutex> lck(g_ext_src.mtx);
            g_ext_src.requests.push_back(r);
            if (r.method == "PLAY" || r.method == "PAUSE") {
                if (r.method == "PLAY" && !_played) {
                    _played = true;
                } else {
                    n = _controls++;
                    status = g_ext_src.status(n, r);
                    delay = g_ext_src.delay_ms(n, r);
                }
            }
        }
        if (r.method == "OPTIONS") {
            reply(cseq, 200, "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, GET_PARAMETER, TEARDOWN\r\n");
        } else if (r.method == "DESCRIBE") {
            auto url = req.substr(req.find(' ') + 1);
            url = url.substr(0, url.find(' '));
            string sdp = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=ext\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\n"
                         "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:trackID=0\r\n";
            reply(cseq, 200, "Content-Base: " + url + "/\r\nContent-Type: application/sdp\r\n", sdp);
        } else if (r.method == "SETUP") {
            reply(cseq, 200, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n");
        } else if (n < 0 && (r.method == "GET_PARAMETER" || (r.method == "OPTIONS" && _played)) && g_ext_src.keepalive_delay_ms) {
            weak_ptr<ExtSourceSession> weak_self = static_pointer_cast<ExtSourceSession>(shared_from_this());
            getPoller()->doDelayTask(g_ext_src.keepalive_delay_ms, [weak_self, cseq]() -> uint64_t {
                if (auto strong_self = weak_self.lock()) {
                    strong_self->reply(cseq, 200);
                }
                return 0;
            });
        } else if (n < 0) {
            reply(cseq, 200); // 首次 PLAY、保活、TEARDOWN / the first PLAY, keepalives, TEARDOWN
            if (r.method == "PLAY") {
                sendRtp();
            }
        } else if (status >= 0) {
            weak_ptr<ExtSourceSession> weak_self = static_pointer_cast<ExtSourceSession>(shared_from_this());
            getPoller()->doDelayTask(delay, [weak_self, cseq, status]() -> uint64_t {
                if (auto strong_self = weak_self.lock()) {
                    {
                        lock_guard<mutex> lck(g_ext_src.mtx);
                        g_ext_src.replied_at.push_back(getCurrentMillisecond());
                    }
                    strong_self->reply(cseq, status);
                }
                return 0;
            });
        }
    }

    void sendRtp() {
        weak_ptr<ExtSourceSession> weak_self = static_pointer_cast<ExtSourceSession>(shared_from_this());
        getPoller()->doDelayTask(40, [weak_self]() -> uint64_t {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return 0;
            }
            if (g_ext_src.drop.exchange(false)) {
                strong_self->shutdown(SockException(Err_other, "dropped by the test"));
                return 0;
            }
            auto seq = strong_self->_seq++;
            uint32_t stamp = seq * 3600;
            string rtp(12, '\0');
            rtp[0] = (char)0x80;
            rtp[1] = 96;
            rtp[2] = (char)(seq >> 8);
            rtp[3] = (char)seq;
            for (int i = 0; i < 4; ++i) {
                rtp[4 + i] = (char)(stamp >> (24 - 8 * i));
            }
            rtp[11] = 1;
            rtp += string("\x41\x9a\x00\x10", 4); // 一个 P 帧切片 / one P-slice NAL
            string frame = "$";
            frame += '\0';
            frame += (char)(rtp.size() >> 8);
            frame += (char)rtp.size();
            strong_self->SockSender::send(frame + rtp);
            return 40;
        });
    }

    string _buf;
    bool _played = false;
    int _controls = 0;
    uint16_t _seq = 1;
};

// 外接回放的 RTSP 控制链路（RtspPlayer 对着假的回放源）：被后来的 seek 取代的确认不报定位、seek / 倍速被拒和没回复都结束拉流、
// 回复后才发排队的下一个、保活的回复不会被当成控制的确认
// The external playback RTSP control path (RtspPlayer against a fake playback source): a confirmation superseded by a
// later seek is not reported as positioned, a refused or unanswered seek / speed ends the pull, the queued next
// control goes only after the answer, and a keepalive's answer is never taken as a control's
void testExtPlaybackRtsp(const EventPoller::Ptr &poller) {
    auto server = make_shared<TcpServer>();
    server->start<ExtSourceSession>(0, "127.0.0.1");
    auto url = "rtsp://127.0.0.1:" + to_string(server->getPort()) + "/ext/playback";

    struct Run {
        RtspPlayerImp::Ptr player;
        shared_ptr<atomic<bool>> played = make_shared<atomic<bool>>(false);
        shared_ptr<atomic<int>> positioned = make_shared<atomic<int>>(0);
        shared_ptr<atomic<int>> positioned_early = make_shared<atomic<int>>(0); // 早于源的回复 / before the source answered
        shared_ptr<atomic<int>> shutdown_code = make_shared<atomic<int>>(-1);
    };
    auto start = [&](int beat_ms) {
        g_ext_src.reset();
        Run run;
        poller->sync([&]() {
            run.player = make_shared<RtspPlayerImp>(poller);
            auto &p = *run.player;
            p[Client::kRtpType] = Rtsp::RTP_TCP;
            p[Client::kTimeoutMS] = 800;
            p[Client::kMediaTimeoutMS] = 60000;
            p[Client::kWaitTrackReady] = false;
            p[Client::kBeatIntervalMS] = beat_ms;
            p[Client::kRtspBeatType] = 2; // 只发信令保活 / command keepalives only
            p["ext_playback_begin"] = 1700000000;
            p["ext_playback_end"] = 1700003600;
            p["ext_playback_range"] = "npt";
            auto played = run.played;
            auto positioned = run.positioned;
            auto early = run.positioned_early;
            auto code = run.shutdown_code;
            p.setOnPlayResult([played](const SockException &ex) { *played = !ex; });
            p.setOnResume([positioned, early]() {
                lock_guard<mutex> lck(g_ext_src.mtx);
                if (g_ext_src.replied_at.empty()) {
                    ++*early;
                }
                ++*positioned;
            });
            p.setOnShutdown([code](const SockException &ex) { *code = ex.getErrCode(); });
            p.play(url);
        });
        CHECK_TRUE(waitUntil([&]() { return run.played->load(); }, 3000));
        return run;
    };
    auto stop = [&](Run &run) { poller->sync([&]() { run.player = nullptr; }); };
    auto onPoller = [&](Run &run, function<void(RtspPlayer &)> fn) {
        auto player = run.player;
        poller->sync([&]() { fn(*player); });
    };

    {
        // 两次快速 seek：第二个等第一个回复后才发，只报一次定位（第二个的）/ Two quick seeks: the second goes after the
        // first's answer, and positioned is reported once (for the second)
        auto run = start(60000);
        g_ext_src.delay_ms = [](int n, const ExtSourceRequest &) { return n == 0 ? 300 : 0; };
        onPoller(run, [](RtspPlayer &p) {
            p.extSeekTo(10000);
            p.extSeekTo(20000);
        });
        CHECK_TRUE(waitUntil([&]() { return run.positioned->load() == 1; }, 3000));
        sleepMS(200);
        auto controls = g_ext_src.controls();
        CHECK_TRUE(controls.size() == 2);
        if (controls.size() == 2) {
            CHECK_TRUE(controls[0].range == "npt=10.00-" && controls[1].range == "npt=20.00-");
            lock_guard<mutex> lck(g_ext_src.mtx);
            CHECK_TRUE(!g_ext_src.replied_at.empty() && controls[1].at_ms >= g_ext_src.replied_at[0]);
        }
        CHECK_TRUE(run.positioned->load() == 1 && run.shutdown_code->load() == -1);
        stop(run);
    }
    {
        // 暂停排在 seek 后面：PAUSE 等 seek 的 200 回了才发 / A pause queued behind a seek: the PAUSE goes only after
        // the seek's 200
        auto run = start(60000);
        g_ext_src.delay_ms = [](int n, const ExtSourceRequest &) { return n == 0 ? 300 : 0; };
        onPoller(run, [](RtspPlayer &p) {
            p.extSeekTo(10000);
            p.pause(true);
        });
        CHECK_TRUE(waitUntil([&]() { return g_ext_src.controls().size() == 2; }, 3000));
        auto controls = g_ext_src.controls();
        if (controls.size() == 2) {
            CHECK_TRUE(controls[0].method == "PLAY" && controls[1].method == "PAUSE");
            lock_guard<mutex> lck(g_ext_src.mtx);
            CHECK_TRUE(!g_ext_src.replied_at.empty() && controls[1].at_ms >= g_ext_src.replied_at[0]);
        }
        stop(run);
    }
    {
        // seek 被拒：结束拉流 / A refused seek ends the pull
        auto run = start(60000);
        g_ext_src.status = [](int, const ExtSourceRequest &) { return 457; };
        onPoller(run, [](RtspPlayer &p) { p.extSeekTo(10000); });
        CHECK_TRUE(waitUntil([&]() { return run.shutdown_code->load() != -1; }, 3000));
        CHECK_TRUE(run.positioned->load() == 0);
        stop(run);
    }
    {
        // 倍速被拒：结束拉流 / A refused speed ends the pull
        auto run = start(60000);
        g_ext_src.status = [](int, const ExtSourceRequest &) { return 453; };
        onPoller(run, [](RtspPlayer &p) { p.speed(2.0f); });
        CHECK_TRUE(waitUntil([&]() { return run.shutdown_code->load() != -1; }, 3000));
        auto controls = g_ext_src.controls();
        CHECK_TRUE(controls.size() == 1 && !controls.empty() && controls[0].scale == "2");
        stop(run);
    }
    {
        // seek 一直没回复：控制超时后结束拉流 / A seek never answered ends the pull at the control timeout
        auto run = start(60000);
        g_ext_src.status = [](int, const ExtSourceRequest &) { return -1; };
        onPoller(run, [](RtspPlayer &p) { p.extSeekTo(10000); });
        CHECK_TRUE(waitUntil([&]() { return run.shutdown_code->load() != -1; }, 3000));
        CHECK_TRUE(run.shutdown_code->load() == Err_timeout);
        stop(run);
    }
    {
        // seek 慢、期间保活照常：保活的 200 不算 seek 的确认，定位在源真正回复之后才报
        // A slow seek with keepalives going on meanwhile: a keepalive's 200 is not the seek's confirmation, positioned
        // is reported only after the source really answered
        auto run = start(100);
        g_ext_src.delay_ms = [](int, const ExtSourceRequest &) { return 700; };
        auto before = g_ext_src.keepalives();
        onPoller(run, [](RtspPlayer &p) { p.extSeekTo(10000); });
        CHECK_TRUE(waitUntil([&]() { return run.positioned->load() == 1; }, 3000));
        CHECK_TRUE(g_ext_src.keepalives() > before);
        CHECK_TRUE(run.positioned_early->load() == 0);
        CHECK_TRUE(run.shutdown_code->load() == -1);
        stop(run);
    }
    {
        // 慢 seek 最后被拒、期间有保活：照样结束拉流（拒绝不会被保活的回复顶掉）/ A slow seek finally refused, with
        // keepalives meanwhile: the pull still ends (the refusal is not displaced by a keepalive's answer)
        auto run = start(100);
        g_ext_src.delay_ms = [](int, const ExtSourceRequest &) { return 700; };
        g_ext_src.status = [](int, const ExtSourceRequest &) { return 457; };
        auto before = g_ext_src.keepalives();
        onPoller(run, [](RtspPlayer &p) { p.extSeekTo(10000); });
        CHECK_TRUE(waitUntil([&]() { return run.shutdown_code->load() != -1; }, 3000));
        CHECK_TRUE(g_ext_src.keepalives() > before);
        CHECK_TRUE(run.positioned->load() == 0);
        stop(run);
    }
    {
        // 保活回复慢、同时有几个没回的保活：哪个保活的回复都不算 seek 的确认
        // Slow keepalive answers with several keepalives outstanding: no keepalive's answer counts as the seek's
        // confirmation
        auto run = start(100);
        g_ext_src.keepalive_delay_ms = 250;
        g_ext_src.delay_ms = [](int, const ExtSourceRequest &) { return 650; }; // 控制超时是 800 / the control timeout is 800
        auto before = g_ext_src.keepalives();
        onPoller(run, [](RtspPlayer &p) { p.extSeekTo(10000); });
        CHECK_TRUE(waitUntil([&]() { return run.positioned->load() == 1; }, 3000));
        CHECK_TRUE(g_ext_src.keepalives() >= before + 3);
        CHECK_TRUE(run.positioned_early->load() == 0);
        CHECK_TRUE(run.shutdown_code->load() == -1);
        stop(run);
    }
    {
        // ExtPlaybackProxy：倍速没变不发控制、断开后照常重拉；seek 超出窗口返回 false、不发控制；seek 确认后广播绝对位置；
        // 发过控制之后断开不再重拉，拉流结束
        // ExtPlaybackProxy: an unchanged speed sends no control and a disconnect still re-pulls; a seek past the window
        // returns false and sends nothing; a confirmed seek broadcasts its absolute position; once a control has been
        // sent a disconnect no longer re-pulls and the pull ends
        g_ext_src.reset();
        MediaTuple tuple { DEFAULT_VHOST, "ext", "proxy_test", "" };
        auto proxy = make_shared<ExtPlaybackProxy>(tuple, ProtocolOption(), 3);
        auto &opts = static_cast<mINI &>(*proxy);
        opts[Client::kRtpType] = Rtsp::RTP_TCP;
        opts[Client::kTimeoutMS] = 800;
        opts[Client::kMediaTimeoutMS] = 60000;
        opts[Client::kBeatIntervalMS] = 60000;
        opts["ext_playback_begin"] = 1700000000;
        opts["ext_playback_end"] = 1700003600;
        opts["ext_playback_range"] = "npt";
        auto played = make_shared<atomic<bool>>(false);
        auto closed = make_shared<atomic<bool>>(false);
        auto connects = make_shared<atomic<int>>(0);
        auto close_calls = make_shared<atomic<int>>(0);
        proxy->setPlayCallbackOnce([played](const SockException &ex) { *played = !ex; });
        proxy->setOnClose([closed, close_calls](const SockException &) {
            *closed = true;
            ++*close_calls;
        });
        proxy->setOnConnect([connects](const TranslationInfo &) { ++*connects; });
        static int tag;
        auto positioned_at = make_shared<atomic<uint64_t>>(0);
        NoticeCenter::Instance().addListener(&tag, ExtPlaybackProxy::kBroadcastExtPlaybackPositioned,
            [positioned_at, tuple](const string &key, const uint64_t &position_ms) {
                if (key == tuple.shortUrl()) {
                    *positioned_at = position_ms;
                }
            });
        proxy->getPoller()->sync([&]() { proxy->play(url); });
        CHECK_TRUE(waitUntil([&]() { return played->load(); }, 3000));
        // 控制只看 sender 的 shared_ptr，不需要注册 / The controls only need the sender's shared_ptr, not a registration
        auto sender = make_shared<RtspMediaSource>(MediaTuple { DEFAULT_VHOST, "ext", "proxy_sender", "" });
        auto &event = static_cast<MediaSourceEvent &>(*proxy);

        CHECK_TRUE(event.speed(*sender, 1.0f));
        CHECK_TRUE(!event.speed(*sender, NAN) && !event.speed(*sender, INFINITY) && !event.speed(*sender, 0));
        CHECK_TRUE(!event.seekTo(*sender, 3600 * 1000));
        sleepMS(300);
        CHECK_TRUE(g_ext_src.controls().empty());
        g_ext_src.drop = true;
        // 重连期间拉流端再要一次同样的倍速：不是要送达的控制，照常重拉 / The puller asks for the same speed again while
        // reconnecting: no control to deliver, so it still re-pulls
        sleepMS(300);
        CHECK_TRUE(event.speed(*sender, 1.0f));
        CHECK_TRUE(waitUntil([&]() { return g_ext_src.count("DESCRIBE") == 2; }, 6000));
        // 重拉成功（握手完成）之后才发 seek：握手期间的控制按送不到处理 / Seek only once the re-pull has played (its
        // handshake done): a control during the handshake counts as undeliverable
        CHECK_TRUE(waitUntil([&]() { return connects->load() == 2; }, 3000));
        CHECK_TRUE(!closed->load());

        CHECK_TRUE(event.seekTo(*sender, 10000));
        CHECK_TRUE(waitUntil([&]() { return positioned_at->load() == 1700000000ull * 1000 + 10000; }, 3000));
        g_ext_src.drop = true;
        CHECK_TRUE(waitUntil([&]() { return closed->load(); }, 3000));
        // 断开后已经关闭（重试已关）：之后的控制不会再关一次 / Closed by the disconnect (retry off): a later control does
        // not close it again
        CHECK_TRUE(event.speed(*sender, 2.0f));
        CHECK_TRUE(event.pause(*sender, true));
        sleepMS(3000);
        CHECK_TRUE(close_calls->load() == 1);
        CHECK_TRUE(g_ext_src.count("DESCRIBE") == 2);
        NoticeCenter::Instance().delListener(&tag);
        proxy->getPoller()->sync([&]() { proxy = nullptr; });
    }
    {
        // 断开后等重连期间改倍速：控制送不到（旧播放器已断开），立即结束拉流且不再重拉
        // A speed change while waiting to reconnect: the control cannot be delivered (the old player is
        // disconnected), so the pull ends at once and never re-pulls
        g_ext_src.reset();
        MediaTuple tuple { DEFAULT_VHOST, "ext", "proxy_reconnect", "" };
        auto proxy = make_shared<ExtPlaybackProxy>(tuple, ProtocolOption(), 3);
        auto &opts = static_cast<mINI &>(*proxy);
        opts[Client::kRtpType] = Rtsp::RTP_TCP;
        opts[Client::kTimeoutMS] = 800;
        opts[Client::kMediaTimeoutMS] = 60000;
        opts[Client::kBeatIntervalMS] = 60000;
        opts["ext_playback_begin"] = 1700000000;
        opts["ext_playback_end"] = 1700003600;
        opts["ext_playback_range"] = "npt";
        auto played = make_shared<atomic<bool>>(false);
        auto closed = make_shared<atomic<bool>>(false);
        auto close_calls = make_shared<atomic<int>>(0);
        proxy->setPlayCallbackOnce([played](const SockException &ex) { *played = !ex; });
        proxy->setOnClose([closed, close_calls](const SockException &) {
            *closed = true;
            ++*close_calls;
        });
        proxy->getPoller()->sync([&]() { proxy->play(url); });
        CHECK_TRUE(waitUntil([&]() { return played->load(); }, 3000));
        auto sender = make_shared<RtspMediaSource>(MediaTuple { DEFAULT_VHOST, "ext", "proxy_reconnect_sender", "" });
        auto &event = static_cast<MediaSourceEvent &>(*proxy);
        g_ext_src.drop = true;
        sleepMS(400); // 断开已被发现，重连要等 2 秒 / The disconnect is seen; reconnecting waits 2 s
        {
            // 调用方的流对象随即释放（像断开时 muxer 被重置）：结束拉流不依赖它 / The caller's stream object goes away
            // right after (like the muxer reset on a disconnect): ending the pull does not depend on it
            auto gone = make_shared<RtspMediaSource>(MediaTuple { DEFAULT_VHOST, "ext", "proxy_reconnect_gone", "" });
            CHECK_TRUE(event.speed(*gone, 2.0f));
        }
        // 紧跟着又来几个控制（排在同一个 poller 上）：关闭回调只有一次 / More controls right behind it (queued on the
        // same poller): the close callback runs once
        CHECK_TRUE(event.speed(*sender, 4.0f));
        CHECK_TRUE(event.pause(*sender, true));
        CHECK_TRUE(waitUntil([&]() { return closed->load(); }, 1000));
        sleepMS(300);
        CHECK_TRUE(event.seekTo(*sender, 20000));
        sleepMS(300);
        CHECK_TRUE(close_calls->load() == 1);
        sleepMS(3000);
        CHECK_TRUE(g_ext_src.count("DESCRIBE") == 1);
        CHECK_TRUE(g_ext_src.controls().empty());
        proxy->getPoller()->sync([&]() { proxy = nullptr; });
    }
    {
        // npt 模式下时间轴起点早于 begin：早于 begin 的 seek 源到不了，拒绝且不发控制；begin 之后的照常接受
        // npt with the timeline origin before begin: a seek before begin cannot be reached by the source and is refused
        // without a control; one after begin is accepted as usual
        g_ext_src.reset();
        MediaTuple tuple { DEFAULT_VHOST, "ext", "proxy_npt_origin", "" };
        auto proxy = make_shared<ExtPlaybackProxy>(tuple, ProtocolOption(), 0);
        auto &opts = static_cast<mINI &>(*proxy);
        opts[Client::kRtpType] = Rtsp::RTP_TCP;
        opts[Client::kTimeoutMS] = 800;
        opts[Client::kMediaTimeoutMS] = 60000;
        opts[Client::kBeatIntervalMS] = 60000;
        opts["ext_playback_origin"] = 1700000000;
        opts["ext_playback_begin"] = 1700000060;
        opts["ext_playback_end"] = 1700003600;
        opts["ext_playback_range"] = "npt";
        auto played = make_shared<atomic<bool>>(false);
        proxy->setPlayCallbackOnce([played](const SockException &ex) { *played = !ex; });
        proxy->getPoller()->sync([&]() { proxy->play(url); });
        CHECK_TRUE(waitUntil([&]() { return played->load(); }, 3000));
        auto sender = make_shared<RtspMediaSource>(MediaTuple { DEFAULT_VHOST, "ext", "proxy_npt_sender", "" });
        auto &event = static_cast<MediaSourceEvent &>(*proxy);
        CHECK_TRUE(!event.seekTo(*sender, 30000));
        sleepMS(300);
        CHECK_TRUE(g_ext_src.controls().empty());
        CHECK_TRUE(event.seekTo(*sender, 90000));
        CHECK_TRUE(waitUntil([&]() { return g_ext_src.controls().size() == 1; }, 3000));
        auto controls = g_ext_src.controls();
        CHECK_TRUE(!controls.empty() && controls[0].range == "npt=30.00-");
        proxy->getPoller()->sync([&]() { proxy = nullptr; });
    }
    server = nullptr;
}

#ifdef ENABLE_MP4
// 只有回放 app 下的回放地址才打开本机录像：其他 app（如 ext）下同样形状的 stream id 按普通流查找，不进回放工厂
// Only replay urls under the replay app open local recordings: a stream id of the same shape under another app (e.g.
// ext) is looked up as an ordinary stream and never reaches the replay factory
void testReplayAppGuard(const EventPoller::Ptr &poller) {
    auto session = make_shared<DummySession>(Socket::createSocket(poller));
    GET_CONFIG(string, replay_app, Rtsp::kReplayAppName);
    const string id = "dev1/ch1/s0/b1700000000/e1700000060";
    CHECK_TRUE(RtspReplaySourceFactory::validateStreamKey(id));
    static int tag;
    auto not_found = make_shared<atomic<int>>(0);
    // 普通流查找找不到时广播 not found，这里立即结束等待 / The ordinary lookup broadcasts not found; end the wait at once
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastNotFoundStream, [not_found](BroadcastNotFoundStreamArgs) {
        ++*not_found;
        closePlayer();
    });
    auto find = [&](const string &app) {
        auto st = make_shared<FindState>();
        MediaInfo info("rtsp://127.0.0.1/" + app + "/" + id);
        poller->async([info, session, st]() {
            MediaSource::findAsync(info, session, [st](const MediaSource::Ptr &src) {
                st->result = src;
                st->done = true;
            });
        });
        return waitFound(st);
    };
    CHECK_TRUE(find("ext") == nullptr);
    CHECK_TRUE(*not_found == 1);
    // 对照：回放 app 下走回放工厂（没有录像时直接返回空），不走普通流查找 / Control: under the replay app the replay
    // factory answers (nothing without recordings) and the ordinary lookup is never used
    *not_found = 0;
    CHECK_TRUE(find(replay_app) == nullptr);
    CHECK_TRUE(*not_found == 0);
    NoticeCenter::Instance().delListener(&tag, Broadcast::kBroadcastNotFoundStream);
}
#endif


// 每个测试开始时打一行，失败时能看出是哪个测试 / One line as each test starts, so a failure shows which test it was in
#define RUN_TEST(call)                                                                                                 \
    do {                                                                                                               \
        std::fprintf(stderr, "== %s\n", #call);                                                                        \
        call;                                                                                                          \
    } while (0)

int main() {
    // 对端断开后再写不能让进程退出 / Writing after the peer closed must not kill the process
    signal(SIGPIPE, SIG_IGN);
    Logger::Instance().add(std::make_shared<ConsoleChannel>("ConsoleChannel", LError));
    // 日志交给单独的写线程，和 MediaServer 一样：不设 writer 时各线程直接写 Logger，它的“上一条日志”（重复日志过滤）
    // 没有加锁，多线程同时写会破坏堆，CI 上偶发的 `malloc(): unaligned tcache chunk detected` 就是这么来的
    // Logs go through their own writer thread, as in MediaServer: without a writer every thread writes the Logger
    // directly, and its unlocked "last log" (repeat filtering) gets corrupted by concurrent writes, which corrupted the
    // heap (the occasional `malloc(): unaligned tcache chunk detected` on CI)
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 打码流在测试期间不会因为没人 PLAY 被回收 / Masked streams are not reclaimed for lack of PLAY during the test
    setConfig(Mask::kPlayWaitSec, "60");
    setConfig(Mask::kOpenTimeoutMS, "2000");
    auto path = "/tmp/zlm_mask_test_" + to_string(getpid()) + ".sock";
    setConfig(Mask::kSocketPath, path);
    auto poller = EventPollerPool::Instance().getPoller();

    RUN_TEST(testParse());
    RUN_TEST(testProtocol());
    RUN_TEST(testRefusalStatus());
    RUN_TEST(testExtPlaybackWindow());
    RUN_TEST(testExtPlaybackControl());
    RUN_TEST(testReplaySessionNpt());
    RUN_TEST(testRtspMuxerNtp());
    RUN_TEST(testClient(poller, path));
    RUN_TEST(testMediaSinkAudio());
    RUN_TEST(testMaskSource(poller, path));
    RUN_TEST(testLiveBacklog(poller, path));
    RUN_TEST(testMaskedPlayback(poller, path));
    RUN_TEST(testReplayGap(poller, path));
    RUN_TEST(testRtspSession(path));
    RUN_TEST(testRtspAppUsers(path));
    RUN_TEST(testRtspAuthOffExt(path));
    RUN_TEST(testNoRedirect(poller));
    RUN_TEST(testExtPlaybackRtsp(poller));
    RUN_TEST(testMaskedExtPlayback(poller, path));
#ifdef ENABLE_MP4
    RUN_TEST(testReplayAppGuard(poller));
#endif

    // 结果打完就直接退出，不走静态析构：ZLToolKit 的 poller / 线程池线程这时还在跑，和静态对象的析构竞争，CI 上偶发
    // `malloc(): unaligned tcache chunk detected`（都发生在全部检查跑完之后，OK 因 stdout 缓冲没来得及输出）
    // Exit right after the result, skipping static destruction: ZLToolKit's poller / thread pool threads still run
    // then and race the static destructors (an occasional `malloc(): unaligned tcache chunk detected` on CI, always
    // after every check had run; OK was lost in the stdout buffer)
    if (g_failed) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failed);
        std::fflush(stderr);
        std::_Exit(1);
    }
    std::printf("OK\n");
    std::fflush(stdout);
    std::_Exit(0);
}

#endif // !defined(_WIN32)
