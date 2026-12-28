/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_MASKSOURCE_H
#define ZLMEDIAKIT_MASKSOURCE_H

#include <atomic>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>

#include "Common/MediaSource.h"
#include "Common/MultiMediaSourceMuxer.h"
#include "Extension/Frame.h"
#include "MaskEngineClient.h"
#include "Network/Session.h"

namespace mediakit {

// URL 里的打码参数（mask=true&fps=15&speed_fps=10&res=720）；0 表示用 edge-mask 的默认值
// Mask parameters on a play URL (mask=true&fps=15&speed_fps=10&res=720); 0 leaves the choice to edge-mask
struct MaskRequest {
    bool enabled = false;
    // fps / speed_fps / res 都在允许范围内（不在范围内的打码请求一律拒绝）
    // fps / speed_fps / res are all within range (a masked request with any out of range is refused)
    bool valid = true;
    int fps = 0;
    int speed_fps = 0;
    int res = 0;

    static constexpr int kMaxFps = 60;
    static constexpr int kMaxRes = 4320;

    static MaskRequest parse(const std::string &params);
    // 去掉打码参数（mask / fps / speed_fps / res），其余参数原样保留，用来查找源流
    // Drop the mask parameters (mask / fps / speed_fps / res) and keep the rest, for looking up the source
    static std::string stripParams(const std::string &params);
    // 打码流名后缀，同一路源流相同参数的直播打码流共享 / Suffix of the masked stream; live viewers with equal params share it
    std::string tag() const;
};

// 打码流：旁路订阅一路源流（直播源或回放会话）的帧，视频送 edge-mask 打码、音频直通，用引擎的输出生成一路
// 新的 RTSP 流。打码流只由引擎输出构成，任何失败都关闭打码流，绝不回退到原始画面（fail-closed）。
// - DESCRIBE 只生成打码流（按源流编码格式出 SDP），不连引擎；PLAY 时由 RtspSession 调用 acquire 建立引擎会话。
// - 直播打码流按（源流，打码参数）共享；回放打码流跟随回放会话一对一。
// - 最后一个观看者离开约 500 毫秒后（给 seek 重建读游标留的余量）、DESCRIBE 后一直没有 PLAY、源流消失、引擎出错时关闭。
// A masked stream: taps the frames of a source stream (live, or a replay session), sends video through
// edge-mask and passes audio through, and publishes the engine output as a new RTSP stream. It consists
// of engine output only; any failure closes it and never falls back to raw video (fail-closed).
// - DESCRIBE only creates the masked stream (SDP from the source codecs) without contacting the engine; on PLAY,
//   RtspSession calls acquire to set up the engine session.
// - Live masked streams are shared per (source stream, mask params); masked replays map one-to-one to replay sessions.
// - It closes about 500 ms after the last viewer leaves (room for a seek to re-attach its reader), when nobody
//   plays it after DESCRIBE, when the source disappears, or on an engine error.
class MaskSource : public MediaSourceEvent, public std::enable_shared_from_this<MaskSource> {
public:
    using Ptr = std::shared_ptr<MaskSource>;
    using FindCB = std::function<void(const MediaSource::Ptr &src)>;
    using AcquireCB = std::function<void(bool ok, const std::string &code)>;
    using SpeedCB = std::function<void(bool ok, const std::string &reason)>;

    // 为已找到的源流 src 找到或创建打码流；cb 在 session 线程回调，失败时为 nullptr。
    // session 在结果出来之前销毁时，cb 不会被调用（成功、失败都不会）
    // Find or create the masked stream for source src; cb runs on the session's poller, nullptr on failure.
    // cb is never called (neither success nor failure) if the session is destroyed before the result is ready
    static void findAsync(const MediaInfo &info, const MaskRequest &req, const MediaSource::Ptr &src,
                          const std::shared_ptr<toolkit::Session> &session, FindCB cb);

    enum class Acquire {
        kNotMasked,     // play_src 不是打码流，cb 不会被调用 / play_src is not masked; cb is never called
        kPending,       // 稍后在 caller 线程回调 cb / cb runs on caller later
        kUnavailable,   // 看起来是打码流，但它已经关闭或不是由打码模块生成的，cb 不会被调用（调用方按 503 拒绝）
                        // looks masked but is closed or was not made by the mask module; cb is never called (refuse with 503)
    };
    // PLAY 前调用：确保打码流的 edge-mask 会话已建立 / Called before PLAY: make sure the edge-mask session is up
    static Acquire acquire(const MediaSource &play_src, const toolkit::EventPoller::Ptr &caller, AcquireCB cb);

    // SETUP 时调用：观看端还在握手，“没人播放就回收”（playWaitSec）重新计时；play_src 不是打码流时什么都不做
    // Called at SETUP: the viewer is still shaking hands, so the never-played reclaim (playWaitSec) starts over; does
    // nothing when play_src is not a masked stream
    static void keepWaiting(const MediaSource &play_src);

    // PLAY 带 Scale / Speed 时调用：先问引擎（SPEED，等 SPEED_ACK），cb 在 caller 线程回调；ok 时调用方再执行
    // play_src->speed()，打码会话在那里切到新 epoch。play_src 不是打码流时返回 false 且不回调
    // Called when PLAY carries Scale / Speed: ask the engine first (SPEED, wait for SPEED_ACK); cb runs on caller.
    // On ok the caller then calls play_src->speed(), where the mask session switches to the new epoch. Returns
    // false (and never calls cb) when play_src is not a masked stream
    static bool requestSpeed(const MediaSource &play_src, float speed, const toolkit::EventPoller::Ptr &caller, SpeedCB cb);

    // 按流名判断是不是打码流（流名末尾是打码参数后缀）/ Whether the stream name is a masked stream's (ends in the mask tag)
    static bool isMaskedStream(const MediaSource &play_src);
    // play_src 是不是回放打码流（本机回放或外接回放，可 seek），不是打码流或是直播打码流时为 false
    // Whether play_src is a masked playback (local replay or external playback, seekable); false for live or unmasked
    static bool isPlayback(const MediaSource &play_src);
    // play_src 是不是外接回放的打码流 / Whether play_src is a masked external playback
    static bool isExtPlayback(const MediaSource &play_src);

    MaskSource(MediaSource::Ptr src, toolkit::EventPoller::Ptr poller, MediaTuple out_tuple, MaskRequest req, bool replay);
    ~MaskSource() override;

private:
    enum class State { kIdle, kOpening, kActive, kClosed };

    bool setup();
    bool setupOutput(const MediaSource::Ptr &src, const MultiMediaSourceMuxer::Ptr &src_muxer);
    void setupExtPlayback(const MediaSource::Ptr &src);
    bool ownsOutput(const MediaSource &out) const;
    bool attachSource(bool use_gop);
    void activate(const toolkit::EventPoller::Ptr &caller, AcquireCB cb);
    void onOpened(const MaskEngineClient::OpenResult &result);
    void notifyWaiters(bool ok, const std::string &code);
    void onSourceFrame(const Frame::Ptr &frame);
    void onSourceAudio(const Frame::Ptr &frame);
    // 发现 B 帧时关闭打码流，返回是否已关闭 / Close on B-frames; returns whether it closed
    bool checkBFrames(const Frame::Ptr &frame);
    void onMergedVideo(uint64_t dts, uint64_t pts, const toolkit::Buffer::Ptr &buffer, bool key_frame);
    // 输入闸门：外接回放等位置确认、seek 后等新位置的关键帧、等关键帧再送引擎，依次检查，任何一道不放行就丢帧
    // Input gates, checked in order: external playback waiting for its position, waiting for the new position's
    // keyframe after a seek, waiting for a keyframe before feeding the engine; any gate that holds drops the frame
    bool passInputGates(uint64_t dts, bool key_frame);
    void sendToEngine(uint64_t pts, const toolkit::Buffer::Ptr &buffer, bool key_frame);
    void onEngineFrame(const MaskProto::FrameInfo &frame, const toolkit::Buffer::Ptr &data);
    void checkStall();
    void askSpeed(float speed, const toolkit::EventPoller::Ptr &caller, SpeedCB cb);
    // 回放背压：引擎发送缓冲积压时暂停回放读取，排空后恢复（与用户的暂停合并）
    // Replay back-pressure: pause reading the replay while the engine send buffer is backed up (combined with user pause)
    void setBackpressure(bool on);
    void syncRtpExtTime();
    // 外接回放：源确认了新位置 / External playback: the source confirmed a new position
    void onExtPositioned(uint64_t position_ms);
    void dropOutputCache();
    // 进入新 epoch：清掉合帧缓存、关两道闸门、卡住检测重新计数。seek 还要丢掉输出缓存并让引擎 FLUSH（switchEpoch）；
    // 倍速切换不用：引擎已按新 epoch 重建，播放位置也没变
    // Enter a new epoch: clear the merger, close both gates and restart the stall count. A seek also drops the
    // output cache and has the engine FLUSH (switchEpoch); a speed change does not: the engine already rebuilt for
    // the new epoch and the position has not moved
    void enterEpoch(uint32_t epoch);
    void switchEpoch();
    bool seekExtPlayback(const MediaSource::Ptr &src, uint32_t stamp);
    bool seekLocalReplay(const MediaSource::Ptr &src, uint32_t stamp);
    void applySourcePause();
    void startPlayWaitTimer();
    // 还没人播放过时重新计时 / Starts the wait over while nobody has played it yet
    void restartPlayWaitTimer();
    void shutdown(const std::string &reason);
    Json::Value buildOpenRequest() const;

    // MediaSourceEvent
    MediaOriginType getOriginType(MediaSource &sender) const override;
    std::string getOriginUrl(MediaSource &sender) const override;
    bool seekTo(MediaSource &sender, uint32_t stamp) override;
    bool pause(MediaSource &sender, bool pause) override;
    bool speed(MediaSource &sender, float speed) override;
    bool close(MediaSource &sender) override;
    int totalReaderCount(MediaSource &sender) override;
    void onReaderChanged(MediaSource &sender, int size) override;
    toolkit::EventPoller::Ptr getOwnerPoller(MediaSource &sender) override;

private:
    bool _replay;
    // 外接回放（ExtPlaybackProxy）：像直播一样处理帧，seek / 暂停 / 倍速转给代理，绝对时间按代理确认的位置对齐
    // External playback (ExtPlaybackProxy): frames are handled like live, seek / pause / speed go to the proxy and the
    // absolute time follows the positions it confirms
    bool _ext_playback = false;
    uint32_t _ext_control_timeout_ms = 0; // 外接回放代理一个控制的超时 / the ext playback proxy's timeout of one control
    float _ext_duration_sec = 0;    // 外接回放 origin 到 end 的时长 / external playback length, origin to end
    MaskRequest _req;
    MediaTuple _out_tuple;
    std::string _origin_url;
    std::weak_ptr<MediaSource> _src;
    toolkit::EventPoller::Ptr _poller;

    State _state = State::kIdle;
    CodecId _codec = CodecInvalid;
    Track::Ptr _video_track;
    float _speed = 1.0f;
    std::atomic<bool> _user_paused { false };

    mutable std::mutex _muxer_mtx; // _muxer 在其他线程也会读取（观看人数、seek）/ _muxer is also read from other threads
    MultiMediaSourceMuxer::Ptr _muxer;
    MultiMediaSourceMuxer::RingType::RingReader::Ptr _reader;
    MaskEngineClient::Ptr _client;
    std::list<std::pair<toolkit::EventPoller::Ptr, AcquireCB>> _waiters;

    // 只在 _poller 线程访问 / Accessed on _poller only
    FrameMerger _merger { FrameMerger::h264_prefix };
    uint32_t _epoch = 0;
    // 为 true 时丢帧，直到下一个关键帧 / true: drop frames until the next keyframe
    bool _await_in_keyframe = true;   // 送引擎前 / before feeding the engine
    bool _await_out_keyframe = true;  // 分发引擎输出前 / before publishing engine output
    uint64_t _sent_since_output = 0;
    bool _backpressure = false;     // 回放背压中 / replay back-pressure active
    bool _backpressure_logged = false;  // 最近一次记下的背压状态是“开” / the last logged back-pressure state was on
    bool _rtp_ext_synced = false;   // 打码流已用回放源的绝对时间起点 / masked muxer has the replay's absolute time base
    bool _await_seek = false;       // seek 后等新位置的关键帧 / after a seek, wait for a keyframe at the new position
    uint64_t _seek_target_ms = 0;
    // seek 时最后收到的源视频时间戳（旧位置），用来认出还在路上的旧帧 / Last source video stamp at the seek (the old
    // position), which tells the old frames still in flight
    uint64_t _seek_from_ms = 0;
    bool _have_seek_from = false;
    toolkit::Ticker _seek_ticker;   // 从 seek 起计时 / since the seek
    uint64_t _last_src_video_dts = 0;
    bool _have_src_video_dts = false;
    bool _await_ext_position = false;   // 外接回放 seek 后等源确认新位置 / external playback: wait for the source to confirm the seek
    bool _ext_anchor_pending = false;   // 下一个输出关键帧按 _ext_anchor_ms 对齐绝对时间 / align the next output keyframe to _ext_anchor_ms
    uint64_t _ext_anchor_ms = 0;
    uint64_t _ext_origin_ms = 0;        // 外接回放时间轴起点（绝对毫秒）/ the ext playback's timeline origin (absolute ms)
    uint64_t _ext_seek_target_ms = 0;   // 正在等确认的 seek 的目标（绝对毫秒）/ target of the seek awaiting confirmation (absolute ms)
    toolkit::EventPoller::DelayTask::Ptr _ext_seek_timer;
    // 外接回放输出的时间戳从各轨第一帧往前 10 秒起算：源的时间戳可能是任意值（有的按 RTCP SR 换成墙钟），
    // 绝对时间的起点 = 位置 - 时间戳只能为正。音视频起点相近（同一时间轴）时共用一个偏移，保持同步（见 extShiftFirst）
    // External playback output stamps count from 10 s before each track's first frame: the source's stamps can be
    // anything (some become wall clock through RTCP SR), and the absolute time base = position - stamp must stay
    // positive. Tracks starting close together (one timeline) share one shift, keeping them in sync (see extShiftFirst)
    struct ExtShift {
        bool set = false;
        uint64_t first = 0;
        uint64_t shift = 0;
    };
    ExtShift _ext_video_shift;
    ExtShift _ext_audio_shift;
    void extShiftFirst(ExtShift &mine, const ExtShift &other, uint64_t stamp);
    static uint64_t extShifted(const ExtShift &s, uint64_t stamp) { return stamp > s.shift ? stamp - s.shift : 0; }
    float _granted_speed = 0;       // 引擎已接受、待生效的倍速 / speed accepted by the engine, not applied yet
    uint32_t _granted_epoch = 0;
    bool _played = false;           // 有过观看者（PLAY）/ has had a viewer (PLAY)
    bool _b_frames = false;         // 源流含 B 帧（按 pts != dts 判断）/ source has B-frames (pts != dts)
    uint64_t _last_audio_dts = 0;
    bool _have_audio_dts = false;
    toolkit::Ticker _last_output;
    toolkit::Ticker _live_drop_log;     // 直播丢帧告警限频 / rate limit of the live drop warning
    toolkit::Ticker _backpressure_log;  // 回放背压日志限频 / rate limit of the replay back-pressure log
    toolkit::EventPoller::DelayTask::Ptr _play_wait_timer;
    toolkit::EventPoller::DelayTask::Ptr _stall_timer;
};

} // namespace mediakit

#endif // ZLMEDIAKIT_MASKSOURCE_H
