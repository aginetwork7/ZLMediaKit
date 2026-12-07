/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "MaskSource.h"

#include <cstdlib>
#include <mutex>
#include <unordered_map>

#include "Common/Parser.h"
#include "Common/config.h"
#include "Common/macros.h"
#include "Extension/Factory.h"
#include "Player/ExtPlaybackProxy.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

namespace {

// 打码流注册表：输出流 shortUrl -> MaskSource。注册表持有打码流，关闭（shutdown）时移除
// Masked streams by output shortUrl. The registry owns them until shutdown removes them
mutex s_mtx;
unordered_map<string, MaskSource::Ptr> s_sources;

MaskSource::Ptr lookup(const string &key) {
    lock_guard<mutex> lck(s_mtx);
    auto it = s_sources.find(key);
    return it == s_sources.end() ? nullptr : it->second;
}

// 已知含 B 帧的源流：会话中途发现 B 帧时记下，观看端重连后 OPEN 带 b_frames=true。
// 本机回放每次重连都是新的回放会话（流名末尾 /sid_<随机串>），按去掉会话后缀的流名记，同一路录像才认得出来；
// 键是设备通道这一级，条目数不超过设备通道数
// Sources known to carry B-frames: remembered when found mid-session, so the next OPEN after the viewer reconnects
// says b_frames=true. A local replay is a new replay session at every reconnect (stream name ending in
// /sid_<random>), so it is keyed without that suffix to recognize the same recording; keys are per device channel,
// so the entries never outnumber the channels
mutex s_bframe_mtx;
unordered_map<string, bool> s_bframe_sources;

string bframeKey(const MediaTuple &tuple, bool replay) {
    auto key = tuple.shortUrl();
    if (replay) {
        auto pos = key.rfind("/sid_");
        if (pos != string::npos) {
            key.erase(pos);
        }
    }
    return key;
}

// mask 参数：空或明确的否定值（0/false/no/off）不打码，其他任何值都按打码处理，认不出的值不会退回原始流
// The mask parameter: empty or an explicit negative (0/false/no/off) means unmasked; any other value means masked,
// so an unrecognized value never falls back to the raw stream
bool maskEnabled(const string &v) {
    if (v.empty()) {
        return false;
    }
    for (auto off : { "0", "false", "no", "off" }) {
        if (strcasecmp(v.data(), off) == 0) {
            return false;
        }
    }
    return true;
}

// 等打码流注册完成（muxer 在 addTrackCompleted 后注册 RTSP 源）/ Wait for the masked stream to be registered
void waitRegistered(const MediaTuple &tuple, const EventPoller::Ptr &poller, int remain_ms, const MaskSource::FindCB &cb) {
    if (auto src = MediaSource::find(RTSP_SCHEMA, tuple.vhost, tuple.app, tuple.stream, false)) {
        cb(src);
        return;
    }
    if (remain_ms <= 0) {
        WarnL << "mask: masked stream not registered in time: " << tuple.shortUrl();
        cb(nullptr);
        return;
    }
    poller->doDelayTask(20, [tuple, poller, remain_ms, cb]() {
        waitRegistered(tuple, poller, remain_ms - 20, cb);
        return 0;
    });
}

// 等源流的视频 track 就绪再建打码流：按需拉流（ext 代理等）在 SDP 解析完就注册，此时音频已就绪而视频还要等第一个
// 关键帧带上参数集，直接建会报“没有视频”。源流根本没有视频 track 时不等
// Wait for the source's video track before creating the masked stream: an on-demand pull (ext proxies etc.)
// registers once its SDP is parsed, when audio is ready but video still waits for the parameter sets of the first
// key frame, and creating right away fails with "no video". A source with no video track at all is not waited for
bool hasVideo(const MediaSource::Ptr &src, bool ready) {
    auto muxer = src ? src->getMuxer() : nullptr;
    if (!muxer) {
        return false;
    }
    for (auto &track : muxer->getTracks(ready)) {
        if (track->getTrackType() == TrackVideo) {
            return true;
        }
    }
    return false;
}

void waitSourceVideo(const weak_ptr<MediaSource> &weak_src, const EventPoller::Ptr &poller, int remain_ms, const function<void()> &done) {
    auto src = weak_src.lock();
    if (!src || hasVideo(src, true) || !hasVideo(src, false) || remain_ms <= 0) {
        done();
        return;
    }
    poller->doDelayTask(20, [weak_src, poller, remain_ms, done]() {
        waitSourceVideo(weak_src, poller, remain_ms - 20, done);
        return 0;
    });
}

} // namespace

MaskRequest MaskRequest::parse(const string &params) {
    MaskRequest req;
    if (params.empty()) {
        return req;
    }
    auto args = Parser::parseArgs(params);
    req.enabled = maskEnabled(args["mask"]);
    req.fps = atoi(args["fps"].data());
    req.speed_fps = atoi(args["speed_fps"].data());
    req.res = atoi(args["res"].data());
    return req;
}

string MaskRequest::tag() const {
    return StrPrinter << "mask_f" << fps << "_s" << speed_fps << "_r" << res;
}

void MaskSource::findAsync(const MediaInfo &info, const MaskRequest &req, const MediaSource::Ptr &src,
                           const shared_ptr<Session> &session, FindCB cb) {
    auto session_poller = session->getPoller();
    weak_ptr<Session> weak_session = session;
    auto reply = [session_poller, weak_session, cb](const MediaSource::Ptr &result) {
        session_poller->async([weak_session, cb, result]() {
            if (weak_session.lock()) {
                cb(result);
            }
        }, false);
    };
    // 打码流只提供 RTSP（edgebox 只用 RTSP 拉打码流）/ Masked streams are RTSP only
    if (info.schema != RTSP_SCHEMA) {
        WarnL << "mask: only rtsp is supported, schema=" << info.schema << ", url=" << info.getUrl();
        reply(nullptr);
        return;
    }

    GET_CONFIG(string, replay_app, Rtsp::kReplayAppName);
    const auto &src_tuple = src->getMediaTuple();
    bool replay = src_tuple.app == replay_app;
    MediaTuple out { src_tuple.vhost, src_tuple.app, src_tuple.stream + "/" + req.tag() };

    EventPoller::Ptr src_poller;
    try {
        src_poller = src->getOwnerPoller();
    } catch (std::exception &ex) {
        WarnL << "mask: source has no owner poller: " << src_tuple.shortUrl() << ", " << ex.what();
        reply(nullptr);
        return;
    }
    src_poller->async([src, src_poller, out, req, replay, session_poller, reply]() {
        auto create = [src, src_poller, out, req, replay, session_poller, reply]() {
            auto mask = lookup(out.shortUrl());
            if (mask && mask->_state == State::kClosed) {
                // 正在关闭（打码流还没注销），这次请求失败，观看端重试即可 / Closing (not yet unregistered): fail this request, the client retries
                reply(nullptr);
                return;
            }
            if (!mask) {
                mask = make_shared<MaskSource>(src, src_poller, out, req, replay);
                if (!mask->setup()) {
                    reply(nullptr);
                    return;
                }
                lock_guard<mutex> lck(s_mtx);
                s_sources[out.shortUrl()] = mask;
            }
            // 打码流在源流全部 track 就绪后才注册：回放源要读到关键帧才就绪，GOP 长（实测 30 秒）的摄像头会超过 3 秒，
            // 所以按普通流的等待上限 general.maxStreamWaitMS 等
            // The masked stream registers once the source's tracks are ready; a replay source needs a key frame first,
            // which can take over 3 s with long-GOP cameras, so wait as long as for a normal stream (general.maxStreamWaitMS)
            GET_CONFIG(int, wait_ms, General::kMaxStreamWaitTimeMS);
            session_poller->async([out, session_poller, reply]() { waitRegistered(out, session_poller, wait_ms, reply); }, false);
        };
        if (lookup(out.shortUrl())) {
            create();
            return;
        }
        GET_CONFIG(int, wait_ms, General::kMaxStreamWaitTimeMS);
        waitSourceVideo(src, src_poller, wait_ms, create);
    });
}

bool MaskSource::acquire(const MediaSource &play_src, const EventPoller::Ptr &caller, AcquireCB cb) {
    auto mask = lookup(play_src.getMediaTuple().shortUrl());
    if (!mask) {
        return false;
    }
    mask->_poller->async([mask, caller, cb]() { mask->activate(caller, cb); });
    return true;
}

bool MaskSource::requestSpeed(const MediaSource &play_src, float speed, const EventPoller::Ptr &caller, SpeedCB cb) {
    auto mask = lookup(play_src.getMediaTuple().shortUrl());
    if (!mask) {
        return false;
    }
    mask->_poller->async([mask, speed, caller, cb]() { mask->askSpeed(speed, caller, cb); });
    return true;
}

bool MaskSource::isPlayback(const MediaSource &play_src) {
    auto mask = lookup(play_src.getMediaTuple().shortUrl());
    return mask && (mask->_replay || mask->_ext_playback);
}

MaskSource::MaskSource(MediaSource::Ptr src, EventPoller::Ptr poller, MediaTuple out_tuple, MaskRequest req, bool replay)
    : _replay(replay), _req(req), _out_tuple(std::move(out_tuple)), _origin_url(src->getUrl()), _src(src), _poller(std::move(poller)) {}

MaskSource::~MaskSource() {
    NoticeCenter::Instance().delListener(this, ExtPlaybackProxy::kBroadcastExtPlaybackPositioned);
    if (_client) {
        _client->close();
    }
}

bool MaskSource::setup() {
    auto src = _src.lock();
    auto src_muxer = src ? src->getMuxer() : nullptr;
    if (!src_muxer) {
        WarnL << "mask: source has no muxer: " << _origin_url;
        return false;
    }
    ProtocolOption option;
    option.enable_rtsp = true;
    option.enable_rtmp = false;
    option.enable_hls = false;
    option.enable_hls_fmp4 = false;
    option.enable_mp4 = false;
    option.enable_ts = false;
    option.enable_fmp4 = false;
    option.enable_audio = true;
    option.add_mute_audio = false;
    option.auto_close = false;
    // 源流的帧已经处理过时间戳并按节奏送出，打码流原样使用 / Source frames are already stamped and paced
    option.modify_stamp = ProtocolOption::kModifyStampOff;
    option.paced_sender_ms = 0;

    if (!_replay) {
        if (auto ext = ExtPlaybackProxy::find(src->getMediaTuple().shortUrl())) {
            _ext_playback = true;
            // 第一个输出关键帧就是注册的起点 / The first output keyframe is the registered begin
            _ext_anchor_ms = ext->beginMS();
            _ext_anchor_pending = true;
            weak_ptr<MaskSource> weak_self = shared_from_this();
            auto src_key = src->getMediaTuple().shortUrl();
            auto poller = _poller;
            NoticeCenter::Instance().addListener(this, ExtPlaybackProxy::kBroadcastExtPlaybackPositioned,
                [weak_self, src_key, poller](const string &key, const uint64_t &position_ms) {
                    if (key != src_key) {
                        return;
                    }
                    poller->async([weak_self, position_ms]() {
                        if (auto strong_self = weak_self.lock()) {
                            strong_self->onExtPositioned(position_ms);
                        }
                    }, false);
                });
        }
    }
    float duration = 0;
    if (_replay) {
        duration = src_muxer->getDuration();
    } else if (_ext_playback) {
        auto ext = ExtPlaybackProxy::find(src->getMediaTuple().shortUrl());
        if (ext && ext->endMS() > ext->originMS()) {
            duration = (ext->endMS() - ext->originMS()) / 1000.0f;
        }
    }
    {
        lock_guard<mutex> lck(_muxer_mtx);
        // 回放打码流（本机回放、外接回放）都是点播：RTP 绝对时间 = 起点 + 帧时间戳（直播按墙钟算，不能用），
        // 本机回放的时长、起点沿用回放会话（syncRtpExtTime），外接回放的时长是 origin 到 end，起点在输出关键帧上对齐
        // Masked playbacks (local replay, external playback) are VOD: RTP absolute time = base + frame stamp (live
        // ones run on the wall clock). A local replay takes duration and base from its session (syncRtpExtTime);
        // an external playback lasts origin to end and its base is aligned on an output keyframe
        _muxer = make_shared<MultiMediaSourceMuxer>(_out_tuple, duration, option);
    }
    syncRtpExtTime();
    // 视频经引擎晚到、音频直通，两者时间戳本来就在源流的同一时间轴上：RTCP SR 按时间戳换算，不再对齐音视频，
    // 否则视频比音频晚超过 300 毫秒时（Jetson 上常见）开头约 5 秒处画面跳一下
    // Video comes late through the engine and audio passes through, both already on the source timeline: SR times
    // follow the stamps instead of aligning the tracks, which made the picture jump once about 5 s in whenever
    // video lagged audio by more than 300 ms (common on Jetson)
    if (!_replay) {
        _muxer->setRtspNtpFollowStamp(true);
    }
    _muxer->setMediaListener(shared_from_this());
    for (auto &track : src_muxer->getTracks(true)) {
        if (track->getTrackType() == TrackVideo) {
            if (track->getCodecId() != CodecH264 && track->getCodecId() != CodecH265) {
                WarnL << "mask: unsupported video codec " << track->getCodecName() << ": " << _origin_url;
                return false;
            }
            _codec = track->getCodecId();
            _video_track = track;
        }
        // SDP 按源流编码格式生成；打码后的 SPS/PPS 由编码器带在每个 IDR 前
        // The SDP follows the source codec; the encoder's SPS/PPS travel in-band before every IDR
        _muxer->addTrack(track->clone());
    }
    if (!_video_track) {
        WarnL << "mask: source has no video: " << _origin_url;
        return false;
    }
    _muxer->addTrackCompleted();
    {
        lock_guard<mutex> lck(s_bframe_mtx);
        _b_frames = s_bframe_sources.count(bframeKey(src->getMediaTuple(), _replay)) > 0;
    }
    // 打码流在 DESCRIBE 时就要能找到，而画面要到 PLAY 建立引擎会话后才有：先送视频的 SPS/PPS（不含画面）让视频
    // track 就绪，音频直通（音频不打码）；纯视频源直接注册
    // The masked stream must be findable at DESCRIBE while its video only starts after PLAY: feed the video
    // SPS/PPS (no picture) so the video track gets ready and pass audio through (audio is not masked);
    // a video-only source is registered right away
    if (auto video = dynamic_pointer_cast<VideoTrack>(_video_track)) {
        for (auto &frame : video->getConfigFrames()) {
            _muxer->inputFrame(frame);
        }
    }
    if (!attachSource(false)) {
        return false;
    }
    _muxer->registRtspWithoutData();
    // DESCRIBE 后一直没有 PLAY 的打码流（如探测连接）超时回收
    // A masked stream described but never played (e.g. a probe connection) is reclaimed after a timeout
    startPlayWaitTimer();
    InfoL << "mask: created " << _out_tuple.shortUrl() << " for " << _origin_url;
    return true;
}

Json::Value MaskSource::buildOpenRequest() const {
    Json::Value req;
    req["stream"] = _out_tuple.shortUrl();
    req["trace_id"] = _origin_url;
    req["epoch"] = _epoch;
    Json::Value source;
    source["codec"] = _codec == CodecH264 ? "h264" : "h265";
    if (auto video = dynamic_pointer_cast<VideoTrack>(_video_track)) {
        source["width"] = video->getVideoWidth();
        source["height"] = video->getVideoHeight();
        source["fps"] = video->getVideoFps();
    }
    // 码率未知时为 0（引擎按输出档位表取码率，不受原始码率限制）/ 0 when unknown (the engine then uses its tier table)
    source["bitrate_kbps"] = _video_track->getBitRate() / 1000;
    // B 帧按 pts != dts 判断（DESCRIBE 后已经在看源流的帧）。没看到时按无 B 帧：摄像头一般是 IPPP；
    // 会话中途发现 B 帧时关闭打码流并记下，重连后的 OPEN 带 true（见 onSourceFrame）
    // B-frames are detected by pts != dts (frames have been seen since DESCRIBE). None seen means no B-frames
    // (cameras are usually IPPP); finding them mid-session closes the stream and remembers it (see onSourceFrame)
    source["b_frames"] = _b_frames;
    req["source"] = source;
    Json::Value params;
    params["fps"] = _req.fps;
    params["speed_fps"] = _req.speed_fps;
    params["res"] = _req.res;
    params["speed"] = _speed;
    req["params"] = params;
    return req;
}

bool MaskSource::attachSource(bool use_gop) {
    auto src = _src.lock();
    auto src_muxer = src ? src->getMuxer() : nullptr;
    if (!src_muxer) {
        return false;
    }
    weak_ptr<MaskSource> weak_self = shared_from_this();
    // 订阅者计入源流观看人数，让源流（含按需拉流的 ext 代理、回放会话）保持运行
    // The reader counts as a viewer of the source, keeping it (on-demand ext proxies, replay sessions) alive
    _reader = src_muxer->getFrameRing(1)->attach(_poller, use_gop);
    _reader->setReadCB([weak_self](const Frame::Ptr &frame) {
        if (auto strong_self = weak_self.lock()) {
            strong_self->onSourceFrame(frame);
        }
    });
    _reader->setDetachCB([weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            strong_self->shutdown("source closed");
        }
    });
    return true;
}

void MaskSource::activate(const EventPoller::Ptr &caller, AcquireCB cb) {
    switch (_state) {
        case State::kActive:
            caller->async([cb]() { cb(true, ""); });
            return;
        case State::kClosed:
            caller->async([cb]() { cb(false, "closed"); });
            return;
        case State::kOpening:
            _waiters.emplace_back(caller, std::move(cb));
            return;
        case State::kIdle:
            break;
    }
    _waiters.emplace_back(caller, std::move(cb));
    _state = State::kOpening;
    GET_CONFIG(string, socket_path, Mask::kSocketPath);
    GET_CONFIG(int, open_timeout_ms, Mask::kOpenTimeoutMS);
    _client = make_shared<MaskEngineClient>(_poller);
    weak_ptr<MaskSource> weak_self = shared_from_this();
    _client->open(socket_path, buildOpenRequest(), open_timeout_ms, [weak_self](const MaskEngineClient::OpenResult &result) {
        if (auto strong_self = weak_self.lock()) {
            strong_self->onOpened(result);
        }
    });
}

void MaskSource::onOpened(const MaskEngineClient::OpenResult &result) {
    if (_state != State::kOpening) {
        return;
    }
    if (!result.ok) {
        WarnL << "mask: edge-mask rejected " << _out_tuple.shortUrl() << ": " << result.code << " " << result.message;
        auto waiters = std::move(_waiters);
        _waiters.clear();
        for (auto &w : waiters) {
            auto cb = w.second;
            auto code = result.code;
            w.first->async([cb, code]() { cb(false, code); });
        }
        shutdown("open failed: " + result.code);
        return;
    }

    _state = State::kActive;
    InfoL << "mask: session opened " << _out_tuple.shortUrl() << ", output " << Json::FastWriter().write(result.ack);
    weak_ptr<MaskSource> weak_self = shared_from_this();
    _client->setOnFrame([weak_self](const MaskProto::FrameInfo &frame) {
        if (auto strong_self = weak_self.lock()) {
            strong_self->onEngineFrame(frame);
        }
    });
    _client->setOnError([weak_self](const string &reason) {
        if (auto strong_self = weak_self.lock()) {
            strong_self->shutdown("edge-mask: " + reason);
        }
    });
    _client->setOnDrain([weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            strong_self->setBackpressure(false);
        }
    });
    // 重新订阅，从最近的 GOP 开始送引擎，加快出画面 / Re-attach from the latest GOP so the first masked picture comes sooner
    if (!attachSource(true)) {
        shutdown("source closed before open");
        return;
    }
    _last_output.resetTime();
    _stall_timer = _poller->doDelayTask(1000, [weak_self]() -> uint64_t {
        auto strong_self = weak_self.lock();
        if (!strong_self || strong_self->_state != State::kActive) {
            return 0;
        }
        strong_self->checkStall();
        return 1000;
    });

    auto waiters = std::move(_waiters);
    _waiters.clear();
    for (auto &w : waiters) {
        auto cb = w.second;
        w.first->async([cb]() { cb(true, ""); });
    }
}

void MaskSource::onSourceFrame(const Frame::Ptr &frame) {
    if (_state == State::kClosed) {
        return;
    }
    if (frame->getTrackType() == TrackAudio) {
        if (_await_seek) {
            // 回放 seek 后、新位置的关键帧之前到达的音频属于旧位置（回放从关键帧读起，新位置的第一帧是视频关键帧）
            // After a replay seek, audio before the keyframe at the new position belongs to the old one (the replay
            // reads from a keyframe, so the new position starts with a video keyframe)
            return;
        }
        // 音频不进引擎，直通；重新订阅时 GOP 缓存里的音频会再来一遍，按时间戳去重（seek 时重新开始）
        // Audio bypasses the engine; re-attaching replays the GOP cache, so drop audio already passed through
        // (restarted at a seek)
        if (_have_audio_dts && frame->dts() <= _last_audio_dts) {
            return;
        }
        _have_audio_dts = true;
        _last_audio_dts = frame->dts();
        if (_ext_playback) {
            extShiftFirst(_ext_audio_shift, _ext_video_shift, frame->dts());
            auto shifted = std::make_shared<FrameStamp>(frame);
            shifted->setStamp(extShifted(_ext_audio_shift, frame->dts()), extShifted(_ext_audio_shift, frame->pts()));
            _muxer->inputFrame(shifted);
            return;
        }
        _muxer->inputFrame(frame);
        return;
    }
    if (frame->getTrackType() != TrackVideo) {
        return;
    }
    if (_ext_playback) {
        extShiftFirst(_ext_video_shift, _ext_audio_shift, frame->dts());
    }
    _last_src_video_dts = frame->dts();
    _have_src_video_dts = true;
    if (!_b_frames && frame->pts() != frame->dts()) {
        // 发现 B 帧：引擎按无 B 帧做了低延迟解码，继续送画面会出错。记下后关闭（会话已建立时），观看端重连后按 B 帧重新开
        // B-frames found: the engine decodes in low-latency mode assuming none, so pictures would break. Remember it
        // and close (if the session is up); the viewer reconnects and the next OPEN declares B-frames
        _b_frames = true;
        if (auto src = _src.lock()) {
            lock_guard<mutex> lck(s_bframe_mtx);
            s_bframe_sources[bframeKey(src->getMediaTuple(), _replay)] = true;
        }
        if (_state == State::kActive) {
            shutdown("source has B-frames, reopen with b_frames=true");
            return;
        }
    }
    if (_state != State::kActive) {
        // 引擎会话建立前不处理视频 / No video before the engine session is up
        return;
    }
    // 把同一时间戳的 SPS/PPS/切片合成一个访问单元 / Merge SPS/PPS/slices of one timestamp into an access unit
    _merger.inputFrame(frame, [this](uint64_t dts, uint64_t pts, const Buffer::Ptr &buffer, bool key_frame) {
        if (_await_ext_position) {
            // 外接回放 seek 后、源确认新位置前的帧都属于旧位置（源的时间戳是连续的，不能按时间戳判断）
            // After an external playback seek, frames before the source confirms the position belong to the old one
            // (the source's stamps run on continuously, so stamps cannot tell)
            return;
        }
        if (_await_seek) {
            // seek 后在新位置的关键帧之前，丢掉旧位置还在路上的帧（时间戳是会话 npt，与 seek 目标同一时间轴）。
            // 新位置的关键帧：靠近 seek 目标，或者离开了旧位置（回放会退到 GOP 起点、遇到录像空洞会跳到下一个分片，
            // 落点可能离目标很远）。两者都分不清时（落点离目标远、又靠近旧位置），旧帧早已处理完，过一会儿接受下一个关键帧
            // After a seek, drop frames of the old position still in flight until a keyframe of the new position
            // (stamps are session npt, the same timeline as the seek target): one near the target, or one away from
            // the old position (the replay backs up to a GOP start or skips a recording gap to the next segment, so it
            // can land far from the target). When neither tells (landed far from the target but near the old
            // position), the old frames are long gone after a moment, so the next keyframe is taken
            static constexpr int64_t kSeekToleranceMS = 10 * 1000;
            static constexpr uint64_t kSeekSettleMS = 2000;
            if (!key_frame) {
                return;
            }
            auto near = [&](uint64_t at) { return std::llabs((int64_t)dts - (int64_t)at) <= kSeekToleranceMS; };
            if (!near(_seek_target_ms) && (!_have_seek_from || near(_seek_from_ms)) && _seek_ticker.elapsedTime() < kSeekSettleMS) {
                return;
            }
            _await_seek = false;
        }
        if (_in_gate) {
            if (!key_frame) {
                return;
            }
            _in_gate = false;
        }
        GET_CONFIG(size_t, max_pending, Mask::kMaxPendingFrames);
        if (_replay) {
            // 回放不丢帧（下载生成文件不能缺内容）：积压超过阈值时暂停回放读取，引擎发送缓冲排空后恢复
            // Replays never drop frames (generated downloads must be complete): pause reading the replay when the
            // backlog exceeds the threshold, resume when the engine send buffer drains
            _client->sendFrame(_epoch, key_frame, pts, buffer->data(), buffer->size());
            ++_sent_since_output;
            if (!_backpressure && _client->pendingMessages() > max_pending) {
                setBackpressure(true);
            }
            return;
        }
        if (_client->pendingMessages() > max_pending) {
            // 直播：引擎处理不过来时丢到下一个关键帧，绝不送出未打码的帧 / Live: engine overloaded, drop to the next keyframe
            _in_gate = true;
            if (_drop_log.elapsedTime() > 5000) {
                _drop_log.resetTime();
                WarnL << "mask: edge-mask backlog, dropping to next keyframe: " << _out_tuple.shortUrl();
            }
            return;
        }
        _client->sendFrame(_epoch, key_frame, pts, buffer->data(), buffer->size());
        ++_sent_since_output;
    });
}

// 回放源在 RTP 扩展头里带每帧的绝对时间（窗口起点 + 会话 NPT），拉流端（edgebox）用它显示和定位播放进度；
// 打码流的时间戳就是回放会话的 NPT（引擎原样带回），用同一个起点算出同样的绝对时间，seek 后进度条才会跳到新位置。
// 回放源在开始读录像后才设置起点，打码流建立时可能还没有，取不到时在出帧时再取
// The replay source carries each frame's absolute time in an RTP header extension (window start + session NPT);
// the puller (edgebox) shows and positions playback with it. The masked stream's stamps are the replay session
// NPT (echoed by the engine), so the same start gives the same absolute time and the progress bar follows a seek.
// The replay sets its start only after it begins reading, so retry when frames come out if it is not set yet
void MaskSource::syncRtpExtTime() {
    if (!_replay || _rtp_ext_synced) {
        return;
    }
    auto src = _src.lock();
    auto src_muxer = src ? src->getMuxer() : nullptr;
    auto base_ms = src_muxer ? src_muxer->getRtpExtTimeBaseMS() : 0;
    if (!base_ms) {
        return;
    }
    lock_guard<mutex> lck(_muxer_mtx);
    if (_muxer) {
        _muxer->setRtpExtTimeBaseMS(base_ms);
        _rtp_ext_synced = true;
    }
}

void MaskSource::setBackpressure(bool on) {
    if (_backpressure == on || _state == State::kClosed) {
        return;
    }
    _backpressure = on;
    if (_drop_log.elapsedTime() > 5000) {
        _drop_log.resetTime();
        InfoL << "mask: replay back-pressure " << (on ? "on" : "off") << ": " << _out_tuple.shortUrl();
    }
    applySourcePause();
}

void MaskSource::applySourcePause() {
    if (!_replay) {
        return;
    }
    if (auto src = _src.lock()) {
        src->pause(_user_paused || _backpressure);
    }
}

void MaskSource::onEngineFrame(const MaskProto::FrameInfo &frame) {
    if (_state != State::kActive || frame.epoch != _epoch) {
        // seek 前的残帧 / Leftovers from before a seek
        return;
    }
    if (_out_gate) {
        if (!frame.keyFrame()) {
            return;
        }
        _out_gate = false;
    }
    if (_replay && !_rtp_ext_synced) {
        syncRtpExtTime();
    }
    // 引擎带回输入的 pts（微秒），换回毫秒；输出没有 B 帧，dts = pts
    // The engine echoes the input pts (microseconds); back to ms. The output has no B-frames, so dts = pts
    uint64_t pts_ms = frame.pts_us > 0 ? static_cast<uint64_t>(frame.pts_us / 1000) : 0;
    if (_ext_playback) {
        pts_ms = extShifted(_ext_video_shift, pts_ms);
    }
    if (_ext_playback && _ext_anchor_pending && frame.keyFrame()) {
        // 外接回放的绝对时间 = 起点 + 时间戳：让这个关键帧落在源确认的位置上（拉流端据此显示和定位进度）
        // External playback absolute time = base + stamp: put this keyframe at the position the source confirmed
        // (the puller shows and positions playback with it)
        _ext_anchor_pending = false;
        if (_ext_anchor_ms > pts_ms) {
            InfoL << "mask: external playback at " << _ext_anchor_ms << " on stamp " << pts_ms << ": " << _out_tuple.shortUrl();
            lock_guard<mutex> lck(_muxer_mtx);
            if (_muxer) {
                _muxer->setRtpExtTimeBaseMS(_ext_anchor_ms - pts_ms);
            }
        } else {
            WarnL << "mask: external playback stamp " << pts_ms << " is past its position " << _ext_anchor_ms
                  << ", no absolute time: " << _out_tuple.shortUrl();
        }
    }
    auto out = Factory::getFrameFromPtr(_codec, frame.data, frame.size, pts_ms, pts_ms);
    if (!out) {
        return;
    }
    // 负载在回调返回后就失效，muxer 可能缓存帧，必须拷贝 / The payload dies after this callback and the muxer may cache frames
    _muxer->inputFrame(Frame::getCacheAbleFrame(out));
    _sent_since_output = 0;
    _last_output.resetTime();
}

void MaskSource::checkStall() {
    if (_user_paused) {
        // 暂停期间不送帧、引擎也不出帧，不算卡住；恢复后重新计时
        // Paused: no frames in and none out is no stall; the clock restarts after the resume
        _last_output.resetTime();
        return;
    }
    GET_CONFIG(uint32_t, stall_ms, Mask::kStallTimeoutMS);
    if (_sent_since_output > 0 && _last_output.elapsedTime() > stall_ms) {
        shutdown("edge-mask produced no output for " + to_string(_last_output.elapsedTime()) + "ms");
    }
}

void MaskSource::startPlayWaitTimer() {
    if (_play_wait_timer) {
        _play_wait_timer->cancel();
    }
    GET_CONFIG(int, wait_sec, Mask::kPlayWaitSec);
    weak_ptr<MaskSource> weak_self = shared_from_this();
    _play_wait_timer = _poller->doDelayTask(wait_sec * 1000, [weak_self]() {
        auto strong_self = weak_self.lock();
        if (strong_self && strong_self->_muxer && strong_self->_muxer->totalReaderCount() == 0) {
            strong_self->shutdown("never played");
        }
        return 0;
    });
}

void MaskSource::shutdown(const string &reason) {
    if (_state == State::kClosed) {
        return;
    }
    InfoL << "mask: close " << _out_tuple.shortUrl() << ", reason: " << reason;
    _state = State::kClosed;
    // 从注册表移除放到最后（异步）：注册表持有本对象，移除后它可能立即析构
    // Remove from the registry last (async): the registry owns this object, which may die right after
    auto waiters = std::move(_waiters);
    _waiters.clear();
    for (auto &w : waiters) {
        auto cb = w.second;
        w.first->async([cb]() { cb(false, "closed"); });
    }
    if (_play_wait_timer) {
        _play_wait_timer->cancel();
        _play_wait_timer = nullptr;
    }
    if (_stall_timer) {
        _stall_timer->cancel();
        _stall_timer = nullptr;
    }
    if (_ext_seek_timer) {
        _ext_seek_timer->cancel();
        _ext_seek_timer = nullptr;
    }
    NoticeCenter::Instance().delListener(this, ExtPlaybackProxy::kBroadcastExtPlaybackPositioned);
    if (_client) {
        _client->close();
        _client = nullptr;
    }
    _reader = nullptr;
    // 注销打码流会断开所有观看者；可能处在 muxer 自己的调用栈里，延后释放
    // Dropping the muxer unregisters the masked stream and disconnects its viewers; we may be inside the
    // muxer's own call stack, so release it later
    shared_ptr<MultiMediaSourceMuxer> muxer;
    {
        lock_guard<mutex> lck(_muxer_mtx);
        muxer = std::move(_muxer);
    }
    auto key = _out_tuple.shortUrl();
    auto self = shared_from_this();
    _poller->async([muxer, key, self]() mutable {
        muxer = nullptr;
        {
            lock_guard<mutex> lck(s_mtx);
            auto it = s_sources.find(key);
            if (it != s_sources.end() && it->second == self) {
                s_sources.erase(it);
            }
        }
        self = nullptr;
    }, false);
}

void MaskSource::onExtPositioned(uint64_t position_ms) {
    if (_state == State::kClosed) {
        return;
    }
    // 新位置的帧从现在起到达；从关键帧开始送引擎（seek 时已关闸门），输出的第一个关键帧对齐到这个位置
    // Frames of the new position arrive from now on; they reach the engine from a keyframe (the gates closed at the
    // seek) and the first output keyframe is aligned to this position
    _await_ext_position = false;
    if (_ext_seek_timer) {
        _ext_seek_timer->cancel();
        _ext_seek_timer = nullptr;
    }
    _ext_anchor_ms = position_ms;
    _ext_anchor_pending = true;
}

void MaskSource::extShiftFirst(ExtShift &mine, const ExtShift &other, uint64_t stamp) {
    if (mine.set) {
        return;
    }
    static constexpr uint64_t kMarginMS = 10 * 1000;
    static constexpr uint64_t kSameTimelineMS = 30 * 1000;
    mine.set = true;
    mine.first = stamp;
    auto gap = stamp > other.first ? stamp - other.first : other.first - stamp;
    if (other.set && gap < kSameTimelineMS) {
        mine.shift = other.shift;
    } else {
        mine.shift = stamp > kMarginMS ? stamp - kMarginMS : 0;
    }
}

// seek 时丢掉输出流里旧位置的缓存（GOP）：观看者的读游标在 seek 后重建，否则会先收到旧位置的画面，
// 再停在那里等新位置的第一个关键帧
// Drop the output's cache (GOP) of the old position at a seek: the viewer's reader is re-attached after the
// seek and would otherwise get the old position's frames first, then sit there until the new first keyframe
void MaskSource::dropOutputCache() {
    lock_guard<mutex> lck(_muxer_mtx);
    if (_muxer) {
        _muxer->resetPacedSender(0);
    }
}

MediaOriginType MaskSource::getOriginType(MediaSource &sender) const {
    return MediaOriginType::unknown;
}

string MaskSource::getOriginUrl(MediaSource &sender) const {
    return _origin_url;
}

// seek / 暂停 / 倍速只对回放打码流有效：转给源流（回放会话或外接回放代理），同步返回结果（RtspSession 立即读取时间戳），
// 打码会话的状态切换在 _poller 上完成。状态切换用 async 投递到 _poller：它排在源流 seek 之后产生的新帧前面
// （源流的帧也是按顺序投递到 _poller），顺序有保证，又不会阻塞调用线程
// seek / pause / speed apply to masked playbacks only: forwarded to the source (replay session or external playback
// proxy) synchronously (RtspSession reads the timestamp right away); the mask session's own state changes run on
// _poller. They are posted with async: they queue ahead of every frame the source's seek produces (the source's
// frames are posted to _poller in order too), which keeps the order without blocking the calling thread
bool MaskSource::seekTo(MediaSource &sender, uint32_t stamp) {
    auto src = _src.lock();
    if (_ext_playback && src) {
        // 第一次 PLAY 从注册的位置开始：拉流端的第一次 PLAY 常带 npt=0（gortsplib 总是带），不是 seek
        // The first PLAY starts where the playback was registered: a puller's first PLAY often carries npt=0
        // (gortsplib always does), which is not a seek
        if (!_played) {
            return true;
        }
        // 外接回放：切到新 epoch、关闸门、清空引擎，再让代理向源发 seek；源确认新位置前的帧全部丢掉（onExtPositioned）。
        // 源拒绝时代理结束拉流，打码流随之关闭，拉流端会按目标位置重新注册
        // External playback: new epoch, gates closed, engine flushed, then the proxy seeks the source; every frame
        // before the source confirms the position is dropped (onExtPositioned). A refusal ends the pull and this
        // masked stream with it; the puller registers again at the target
        auto self = shared_from_this();
        _poller->async([self]() {
            if (self->_state == State::kClosed) {
                return;
            }
            self->switchEpoch();
            self->_await_ext_position = true;
            // 源一直不确认时关闭，不让画面停在旧位置 / Close if the source never confirms, never staying at the old position
            if (self->_ext_seek_timer) {
                self->_ext_seek_timer->cancel();
            }
            GET_CONFIG(int, open_timeout_ms, Mask::kOpenTimeoutMS);
            weak_ptr<MaskSource> weak_self = self;
            self->_ext_seek_timer = self->_poller->doDelayTask(open_timeout_ms, [weak_self]() -> uint64_t {
                auto strong_self = weak_self.lock();
                if (strong_self && strong_self->_await_ext_position) {
                    strong_self->shutdown("external playback seek not confirmed");
                }
                return 0;
            });
        });
        if (!src->seekTo(stamp)) {
            _poller->async([self]() {
                self->_await_ext_position = false;
                if (self->_ext_seek_timer) {
                    self->_ext_seek_timer->cancel();
                    self->_ext_seek_timer = nullptr;
                }
            });
            return false;
        }
        return true;
    }
    if (!_replay || !src) {
        return false;
    }
    // 先切到新 epoch、关闸门、发 FLUSH，再让回放会话 seek：新位置的帧到达时一定已经属于新 epoch；
    // 旧位置还在路上的帧由 _await_seek 丢掉（见 onSourceFrame）
    // Switch to the new epoch, close the gates and send FLUSH first, then seek the replay: frames of the new
    // position always arrive under the new epoch; old frames still in flight are dropped by _await_seek (see
    // onSourceFrame)
    auto self = shared_from_this();
    _poller->async([self, stamp]() {
        if (self->_state == State::kClosed) {
            return;
        }
        self->switchEpoch();
        self->_await_seek = true;
        self->_seek_target_ms = stamp;
        self->_seek_from_ms = self->_last_src_video_dts;
        self->_have_seek_from = self->_have_src_video_dts;
        self->_seek_ticker.resetTime();
        // 新位置的时间戳可能比已直通的音频小（向后 seek、PLAY 的 npt=0），音频去重从头开始
        // Stamps at the new position can be below the audio already passed (backward seek, npt=0 at PLAY)
        self->_have_audio_dts = false;
    });
    if (!src->seekTo(stamp)) {
        // 回放没动，旧位置的帧照常到来：不再等新位置，从下一个关键帧继续
        // The replay did not move and frames of the old position keep coming: stop waiting, go on from the next keyframe
        _poller->async([self]() { self->_await_seek = false; });
        return false;
    }
    // 在 _poller 上改 muxer（引擎输出、音频直通也在 _poller 上写 muxer），同步执行：RtspSession 随后读取时间戳、
    // 重建读游标。本机回放的源流在 WorkThreadPool 的线程上，RTSP 会话在 EventPollerPool 的线程上，
    // 而 WorkThreadPool 的线程不会反过来同步等待会话线程，不会互等
    // Change the muxer on _poller (engine output and audio pass-through write it there), synchronously: RtspSession
    // reads the timestamp and re-attaches its reader right after. A local replay source runs on a WorkThreadPool
    // thread and RTSP sessions on EventPollerPool threads, and a WorkThreadPool thread never waits on a session
    // thread in turn, so the two cannot wait on each other
    _poller->sync([self, src, stamp]() {
        lock_guard<mutex> lck(self->_muxer_mtx);
        if (self->_muxer) {
            // 丢掉 seek 前已缓存的打码帧，时间轴对齐到回放会话的新位置
            // Drop masked frames cached before the seek and align to the replay's new position
            self->_muxer->resetPacedSender(stamp);
            self->_muxer->setTimeStamp(src->getTimeStamp(TrackInvalid));
        }
    });
    return true;
}

// 切到新 epoch：清掉合帧缓存、关两道闸门、丢掉输出缓存，让引擎丢弃旧 epoch 的帧；卡住检测从这里重新计数
// Switch to a new epoch: clear the merger, close both gates, drop the output cache and have the engine drop the
// old epoch's frames; the stall check counts again from here
void MaskSource::switchEpoch() {
    ++_epoch;
    _merger.clear();
    _in_gate = true;
    _out_gate = true;
    dropOutputCache();
    _sent_since_output = 0;
    _last_output.resetTime();
    if (_state == State::kActive) {
        _client->flush(_epoch);
    }
}

bool MaskSource::pause(MediaSource &sender, bool pause) {
    auto src = _src.lock();
    if (_ext_playback && src) {
        // 外接回放：暂停 / 恢复转给代理（恢复从暂停的位置继续，源确认后重新对齐绝对时间）
        // External playback: pause / resume go to the proxy (resume continues from the paused position; the absolute
        // time is aligned again once the source confirms)
        _user_paused = pause;
        return src->pause(pause);
    }
    if (!_replay || !src) {
        return false;
    }
    _user_paused = pause;
    // 背压暂停中时，用户的“恢复”不真正恢复读取，等引擎排空 / While back-pressured, a user resume waits for the drain
    weak_ptr<MaskSource> weak_self = shared_from_this();
    _poller->async([weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            strong_self->applySourcePause();
        }
    });
    return true;
}

void MaskSource::askSpeed(float speed, const EventPoller::Ptr &caller, SpeedCB cb) {
    // 直播打码流、引擎会话还没建立、倍速没变：不用问引擎，交给 speed() 处理
    // Live masked stream, engine session not up, or unchanged speed: nothing to ask, speed() handles it
    if (!(_replay || _ext_playback) || _state != State::kActive || speed == _speed) {
        _granted_speed = speed;
        _granted_epoch = _epoch;
        caller->async([cb]() { cb(true, ""); });
        return;
    }
    GET_CONFIG(int, open_timeout_ms, Mask::kOpenTimeoutMS);
    const uint32_t epoch = _epoch + 1;
    weak_ptr<MaskSource> weak_self = shared_from_this();
    _client->requestSpeed(speed, epoch, open_timeout_ms, [weak_self, speed, epoch, caller, cb](bool ok, const string &reason) {
        auto strong_self = weak_self.lock();
        if (!strong_self || strong_self->_state != State::kActive) {
            caller->async([cb]() { cb(false, "closed"); });
            return;
        }
        if (ok) {
            // 引擎已按新倍速重建分支；等调用方执行 speed() 时再切 epoch（届时回放会话才真正改倍速）
            // The engine rebuilt the branch for the new speed; the epoch switches when the caller runs speed()
            strong_self->_granted_speed = speed;
            strong_self->_granted_epoch = epoch;
        } else {
            WarnL << "mask: edge-mask refused speed " << speed << " for " << strong_self->_out_tuple.shortUrl() << ": " << reason;
        }
        caller->async([cb, ok, reason]() { cb(ok, reason); });
    });
}

bool MaskSource::speed(MediaSource &sender, float speed) {
    auto src = _src.lock();
    if (!(_replay || _ext_playback) || !src || !src->speed(speed)) {
        return false;
    }
    weak_ptr<MaskSource> weak_self = shared_from_this();
    _poller->async([weak_self, speed]() {
        auto strong_self = weak_self.lock();
        if (!strong_self || strong_self->_state == State::kClosed) {
            return;
        }
        strong_self->_speed = speed;
        if (strong_self->_state == State::kActive && strong_self->_granted_speed == speed &&
            strong_self->_granted_epoch != strong_self->_epoch) {
            // 引擎已确认：从新倍速的关键帧开始、用新 epoch 送帧；旧 epoch 的输出不再分发
            // Confirmed by the engine: send from a keyframe at the new speed under the new epoch; old output is dropped
            strong_self->_epoch = strong_self->_granted_epoch;
            strong_self->_merger.clear();
            strong_self->_in_gate = true;
            strong_self->_out_gate = true;
            strong_self->_sent_since_output = 0;
            strong_self->_last_output.resetTime();
        }
        strong_self->_granted_speed = 0;
    });
    return true;
}

bool MaskSource::close(MediaSource &sender) {
    weak_ptr<MaskSource> weak_self = shared_from_this();
    _poller->async([weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            strong_self->shutdown("closed by api");
        }
    });
    return true;
}

int MaskSource::totalReaderCount(MediaSource &sender) {
    lock_guard<mutex> lck(_muxer_mtx);
    return _muxer ? _muxer->totalReaderCount() : 0;
}

void MaskSource::onReaderChanged(MediaSource &sender, int size) {
    weak_ptr<MaskSource> weak_self = shared_from_this();
    _poller->async([weak_self, size]() {
        auto strong_self = weak_self.lock();
        if (!strong_self || strong_self->_state == State::kClosed) {
            return;
        }
        if (size > 0) {
            strong_self->_played = true;
            if (strong_self->_play_wait_timer) {
                strong_self->_play_wait_timer->cancel();
                strong_self->_play_wait_timer = nullptr;
            }
        } else if (strong_self->_played) {
            // 最后一个观看者离开：关闭，归还 edge-mask 的资源（保留策略在上游）。注册时（DESCRIBE 阶段）也会报
            // 0 人，那时还没人播放过，交给 playWaitSec 回收，否则正在 DESCRIBE 的会话会拿到已关闭的流。
            // seek 时 RtspSession 会重建读游标，人数短暂为 0：稍后仍为 0 才关闭
            // The last viewer left: close and give the edge-mask resources back (keeping is the upstream's call).
            // Registration (at DESCRIBE) reports 0 too, before anyone played: playWaitSec reclaims that case, or
            // the session still in DESCRIBE would get a closed stream. A seek makes RtspSession re-attach its
            // reader, a moment at 0: close only if still 0 a little later
            static constexpr int kReaderGoneMS = 500;
            strong_self->_poller->doDelayTask(kReaderGoneMS, [weak_self]() -> uint64_t {
                auto strong_self = weak_self.lock();
                if (!strong_self || strong_self->_state == State::kClosed) {
                    return 0;
                }
                int readers = 0;
                {
                    lock_guard<mutex> lck(strong_self->_muxer_mtx);
                    readers = strong_self->_muxer ? strong_self->_muxer->totalReaderCount() : 0;
                }
                if (readers == 0) {
                    strong_self->shutdown("no viewer");
                }
                return 0;
            });
        }
    });
}

EventPoller::Ptr MaskSource::getOwnerPoller(MediaSource &sender) {
    return _poller;
}

} // namespace mediakit
