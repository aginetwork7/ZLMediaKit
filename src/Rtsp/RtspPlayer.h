/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef SRC_RTSPPLAYER_RTSPPLAYER_H_TXT_
#define SRC_RTSPPLAYER_RTSPPLAYER_H_TXT_

#include <string>
#include <memory>
#include <set>
#include "Util/TimeTicker.h"
#include "Poller/Timer.h"
#include "Network/Socket.h"
#include "Player/PlayerBase.h"
#include "Network/TcpClient.h"
#include "RtspSplitter.h"
#include "RtpReceiver.h"
#include "Rtcp/RtcpContext.h"

namespace mediakit {

// 实现了rtsp播放器协议部分的功能，及数据接收功能  [AUTO-TRANSLATED:c1ed5c0f]
// Implemented the rtsp player protocol part functionality, and data receiving functionality
// 外接回放一个 RTSP 控制等回复的缺省时间（拉流选项 Client::kTimeoutMS 没设时），RtspPlayer 和 ExtPlaybackProxy 共用
// Default time one external playback RTSP control waits for its answer (when the pull option Client::kTimeoutMS is
// unset), shared by RtspPlayer and ExtPlaybackProxy
static constexpr int kExtControlTimeoutMS = 10 * 1000;

// 外接回放的时间窗口（addStreamProxy 的 ext_playback_* 参数，Unix 秒换成毫秒），ExtPlaybackProxy 和 RtspPlayer 共用
// The time window of an external playback (addStreamProxy's ext_playback_* options, Unix seconds to ms), shared by
// ExtPlaybackProxy and RtspPlayer
struct ExtPlaybackWindow {
    uint64_t origin_ms = 0; // 时间轴起点（没给或晚于 begin 时等于 begin）/ timeline origin (begin when missing or after begin)
    uint64_t begin_ms = 0;  // 开始播放的时刻，源地址的起点（npt 的 0 点）/ where playback starts, npt 0 of the source URL
    uint64_t end_ms = 0;    // 窗口终点，0 表示没有 / window end, 0 if none
    bool clock = true;      // Range 用 clock=（绝对时间），否则 npt= / clock= ranges (absolute time), else npt=

    bool valid() const { return begin_ms > 0; }
    static ExtPlaybackWindow parse(const toolkit::mINI &options);
    // 定位到 pos_ms（距时间轴起点的毫秒数）的 PLAY Range / The PLAY Range positioning at pos_ms (ms from the origin)
    std::string playRange(uint32_t pos_ms) const;
};

// 外接回放的控制状态（不涉及网络，RtspPlayer 负责发请求和计时）：
// - PAUSE / PLAY 一次只发一个：上一个没回复时，后来的排队（只留最新的一个控制和最新的倍速），回复后先发控制再发倍速。
//   ZLM 的 RTSP 客户端只认最后一个请求的回复，摄像机也可能乱序处理连发的 PAUSE 和 PLAY；
//   排队的 seek 不会被后来的暂停或恢复顶掉：暂停记在 seek 后面补发，恢复由 seek 自己的 PLAY 完成，只有新的 seek 才替换它；
// - 位置 = 最近一次 PLAY 成功时的位置 + 之后经过的时间 × 倍速，暂停时不走。
// 时间都由调用方传入（毫秒），便于测试
// Control state of an external playback (no networking; RtspPlayer sends the requests and runs the timers):
// - One PAUSE / PLAY at a time: while one is unanswered the next waits (only the latest control and the latest speed
//   are kept), and once answered the control goes first, then the speed. This client only matches the last
//   request's answer, and a camera may process a PAUSE and PLAY sent back to back out of order;
//   a queued seek is never replaced by a later pause or resume: a pause is sent after it, a resume is done by the
//   seek's own PLAY; only a newer seek replaces it;
// - The position is where the last successful PLAY started plus the time since then times the speed; it stands still
//   while paused.
// Times are passed in by the caller (ms) so it can be tested
class ExtPlaybackControl {
public:
    enum class Op { kPlay, kPause, kSeek, kSpeed };
    struct Request {
        Op op = Op::kPlay;
        uint32_t pos_ms = 0; // kPlay / kSeek：定位到的位置 / kPlay / kSeek: the position to go to
        float speed = 0;     // kSpeed
    };
    // 回复的处理结果 / What an answer means
    enum class Reply {
        kDone,   // 处理完，可以发排队的下一个 / Handled, the queued next one may go
        kFailed, // 控制失败，应结束拉流（队列已清空）/ The control failed, end the pull (the queue is cleared)
    };

    void reset(const ExtPlaybackWindow &window);
    // 拉流开始的第一个 PLAY（从注册的起点开始）/ The first PLAY of the pull (from the registered begin)
    Request start();
    // 拉流端的操作：有请求要马上发时返回 true 并填 out，正在等回复时排队并返回 false
    // Puller operations: true with out filled when a request goes now, false when queued behind an unanswered one
    bool pause(uint64_t now_ms, Request &out);
    // 恢复：从当前位置继续；没暂停过时什么都不发（拉流端每次 PLAY 都带一次恢复，seek 自己的 PLAY 已经在播）
    // Resume from the current position; nothing when not paused (every PLAY of the puller comes with one, and a seek's
    // own PLAY already plays)
    bool resume(uint64_t now_ms, Request &out);
    bool seek(uint32_t pos_ms, uint64_t now_ms, Request &out);
    // 倍速和当前（含在途、排队）的一样时什么也不发：拉流端每次 PLAY 常带 Scale: 1.0，摄像头不支持 Scale 时会白白结束拉流
    // Nothing is sent when the speed equals the current one (in flight and queued included): pullers often send
    // Scale: 1.0 with every PLAY, and a camera that rejects Scale would end the pull for nothing
    bool speed(float speed, uint64_t now_ms, Request &out);
    // 发出去的倍速生效后的值（排队的优先，其次在途的，再次当前的）/ The speed once what was sent takes effect (queued,
    // then in flight, then current)
    float effectiveSpeed() const;
    // 改成这个倍速是否要发控制（否则 speed() 什么也不发）/ Whether this speed sends a control (else speed() sends nothing)
    bool changesSpeed(float speed) const;
    // 当前请求的回复 / The answer to the request in flight
    Reply onReply(bool ok, uint64_t now_ms);
    // 回复处理完后取排队的下一个（控制优先，倍速其次）/ After an answer, the queued next one (control first, then speed)
    bool takeNext(uint64_t now_ms, Request &out);
    // 请求没有回复等原因结束拉流：清空队列 / The pull ends (an unanswered request etc.): clear the queue
    void abort();
    // 排着一个定位到指定位置的 seek：在途 seek 的确认不是最终位置 / A seek to a given position is queued: the confirmation
    // of the seek in flight is not the final position
    bool hasQueuedSeek() const;

    uint32_t position(uint64_t now_ms) const;
    bool paused() const { return _paused; }
    bool inflight() const { return _inflight; }

private:
    bool submit(Op op, uint32_t pos_ms, uint64_t now_ms, Request &out);

    uint32_t _pos_ms = 0;     // 最近一次 PLAY 成功时的位置 / position of the last successful PLAY
    uint64_t _anchor_ms = 0;  // 那一刻的时间 / the time then
    float _speed = 1.0f;
    bool _playing = false;
    bool _paused = false;     // 拉流端暂停了 / paused by the puller
    bool _inflight = false;
    Request _current;
    bool _has_next = false;
    Request _next;            // 排队的控制（只留最新的）/ the queued control (latest only)
    bool _pause_after_seek = false; // 排队的 seek 之后补发暂停 / a pause goes after the queued seek
    float _next_speed = 0;    // 排队的倍速（0 表示没有）/ queued speed (0: none)
};

class RtspPlayer : public PlayerBase, public toolkit::TcpClient, public RtspSplitter, public RtpReceiver {
public:
    using Ptr = std::shared_ptr<RtspPlayer>;

    RtspPlayer(const toolkit::EventPoller::Ptr &poller);
    ~RtspPlayer() override;

    void play(const std::string &strUrl) override;
    void pause(bool pause) override;
    void speed(float speed) override;
    void teardown() override;
    float getPacketLossRate(TrackType type) const override;

    size_t getRecvSpeed() override;
    size_t getRecvTotalBytes() override;

    // 外接回放（ExtPlaybackProxy，选项 ext_playback_*）：按“相对时间轴起点的毫秒数”定位，PLAY 的 Range 按源的要求发
    // clock=（绝对时间）或 npt=（相对源地址里的起点）；暂停后恢复也从当前位置继续
    // External playback (ExtPlaybackProxy, ext_playback_* options): positions are ms from the timeline origin; PLAY
    // sends the Range the source takes (clock= absolute time, or npt= from the start in the source URL), and a
    // resume after a pause continues from the current position
    bool isExtPlayback() const { return _ext_window.valid(); }
    // seek 到 pos_ms（距时间轴起点的毫秒数）/ Seek to pos_ms (ms from the timeline origin)
    void extSeekTo(uint32_t pos_ms);
    uint32_t getExtPositionMS() const;
    bool isExtPaused() const { return _ext.paused(); }
    // 正在播放（握手成功之后、断开之前）：只有这时控制才送得到源 / Playing (after the handshake succeeded, before a
    // disconnect): only then does a control reach the source
    bool isPlaying() const { return _playing; }
    // 外接回放改成这个倍速是否真的要发控制 / Whether changing an external playback to this speed sends a control
    bool isExtSpeedChange(float speed) const { return _ext.changesSpeed(speed); }

protected:
    // 派生类回调函数  [AUTO-TRANSLATED:61e20903]
    // Derived class callback function
    virtual bool onCheckSDP(const std::string &sdp) = 0;
    virtual void onRecvRTP(RtpPacket::Ptr rtp, const SdpTrack::Ptr &track) = 0;
    uint32_t getProgressMilliSecond() const;
    void seekToMilliSecond(uint32_t ms);

    /**
     * 收到完整的rtsp包回调，包括sdp等content数据
     * @param parser rtsp包
     * Callback for receiving a complete rtsp packet, including sdp and other content data
     * @param parser rtsp packet
     
     * [AUTO-TRANSLATED:4d3c2056]
     */
    void onWholeRtspPacket(Parser &parser) override ;

    /**
     * 收到rtp包回调
     * @param data
     * @param len
     * Callback for receiving rtp packet
     * @param data
     * @param len
     
     * [AUTO-TRANSLATED:c8f7c9bb]
     */
    void onRtpPacket(const char *data,size_t len) override ;

    /**
     * rtp数据包排序后输出
     * @param rtp rtp数据包
     * @param track_idx track索引
     * Output rtp data packets after sorting
     * @param rtp rtp data packet
     * @param track_idx track index
     
     * [AUTO-TRANSLATED:8f9ca364]
     */
    void onRtpSorted(RtpPacket::Ptr rtp, int track_idx) override;

    /**
     * 解析出rtp但还未排序
     * @param rtp rtp数据包
     * @param track_index track索引
     * Parse out rtp but not yet sorted
     * @param rtp rtp data packet
     * @param track_index track index
     
     * [AUTO-TRANSLATED:c1636911]
     */
    void onBeforeRtpSorted(const RtpPacket::Ptr &rtp, int track_index) override;

    /**
     * 收到RTCP包回调
     * @param track_idx track索引
     * @param track sdp相关信息
     * @param data rtcp内容
     * @param len rtcp内容长度
     * Callback for receiving RTCP packet
     * @param track_idx track index
     * @param track sdp related information
     * @param data rtcp content
     * @param len rtcp content length
     
     * [AUTO-TRANSLATED:1a2cfa4f]
     */
    virtual void onRtcpPacket(int track_idx, SdpTrack::Ptr &track, uint8_t *data, size_t len);

    /////////////TcpClient override/////////////
    void onConnect(const toolkit::SockException &err) override;
    void onRecv(const toolkit::Buffer::Ptr &buf) override;
    void onError(const toolkit::SockException &ex) override;

private:
    void onPlayResult_l(const toolkit::SockException &ex , bool handshake_done);

    int getTrackIndexByPT(int pt) const;
    int getTrackIndexByInterleaved(int interleaved) const;
    int getTrackIndexByTrackType(TrackType track_type) const;

    void handleResSETUP(const Parser &parser, unsigned int track_idx);
    void handleResDESCRIBE(const Parser &parser);
    bool handleAuthenticationFailure(const std::string &wwwAuthenticateParamsStr);
    void handleResPAUSE(const Parser &parser, int type);
    using send_method_handler = void (RtspPlayer::*)(void);
    bool handleResponse(const std::string &cmd, const Parser &parser, send_method_handler handler);

    void sendOptions();
    void sendSetup(unsigned int track_idx);
    void sendPause(int type , uint32_t ms);
    void sendDescribe();
    void sendTeardown();
    void sendKeepAlive();
    void sendRtspRequest(const std::string &cmd, const std::string &url ,const StrCaseMap &header = StrCaseMap());
    void sendRtspRequest(const std::string &cmd, const std::string &url ,const std::initializer_list<std::string> &header);
    void createUdpSockIfNecessary(int track_idx);

private:
    mutable bool _warned_unknown_pt = false;
    mutable bool _warned_unknown_interleaved = false;

    // 是否为性能测试模式  [AUTO-TRANSLATED:1fde8234]
    // Whether it is performance test mode
    bool _benchmark_mode = false;
    // 轮流发送rtcp与GET_PARAMETER保活  [AUTO-TRANSLATED:5b6f9c37]
    // Send rtcp and GET_PARAMETER keep-alive in turn
    bool _send_rtcp[2] = {true, true};

    // 心跳类型  [AUTO-TRANSLATED:c22abb05]
    // Heartbeat type
    uint32_t _beat_type = 0;
    // 心跳保护间隔  [AUTO-TRANSLATED:de16d9c9]
    // Heartbeat protection interval
    uint32_t _beat_interval_ms = 0;

    std::string _play_url;
    // rtsp开始倍速  [AUTO-TRANSLATED:9ab84508]
    // Rtsp start speed
    float _speed = 0.0f;
    std::vector<SdpTrack::Ptr> _sdp_track;
    std::function<void(const Parser&)> _on_response;
    std::function<void(const Parser&)> _on_keepalive_reponse;
 protected:   
    // RTP端口,trackid idx 为数组下标  [AUTO-TRANSLATED:77c186bb]
    // RTP port, trackid idx is the array subscript
    toolkit::Socket::Ptr _rtp_sock[2];
    // RTCP端口,trackid idx 为数组下标  [AUTO-TRANSLATED:446a7861]
    // RTCP port, trackid idx is the array subscript
    toolkit::Socket::Ptr _rtcp_sock[2];

private:
    // rtsp鉴权相关  [AUTO-TRANSLATED:947dc6a3]
    // Rtsp authentication related
    std::string _md5_nonce;
    std::string _realm;
    //rtsp info
    std::string _session_id;
    uint32_t _cseq_send = 1;
    // 还没回复的信令保活的 CSeq：它们的回复不会被当成正在等的请求（如外接回放的 seek）的回复
    // CSeqs of the command keepalives not answered yet: their answers are never taken as the answer of the request
    // awaited (e.g. an external playback seek)
    std::set<uint32_t> _keepalive_cseqs;
    bool _playing = false; // 见 isPlaying / see isPlaying
    std::string _content_base;
    std::string _control_url;
protected:   
    Rtsp::eRtpType _rtp_type = Rtsp::RTP_TCP;

private:
    // 起始时间戳
    uint64_t _first_stamp[2] = {0, 0};

    // 当前rtp时间戳  [AUTO-TRANSLATED:410f2691]
    // Current rtp timestamp
    uint64_t _stamp[2] = {0, 0};

    // 超时功能实现  [AUTO-TRANSLATED:1d603b3a]
    // Timeout function implementation
    toolkit::Ticker _rtp_recv_ticker;
    std::shared_ptr<toolkit::Timer> _play_check_timer;
    std::shared_ptr<toolkit::Timer> _rtp_check_timer;
    // 服务器支持的命令  [AUTO-TRANSLATED:f7f589bf]
    // Server supported commands
    std::set<std::string> _supported_cmd;
    ////////// rtcp ////////////////
    // rtcp发送时间,trackid idx 为数组下标  [AUTO-TRANSLATED:bf3248b1]
    // Rtcp send time, trackid idx is the array subscript
    toolkit::Ticker _rtcp_send_ticker[2];
    // 统计rtp并发送rtcp  [AUTO-TRANSLATED:0ac2b665]
    // Statistics rtp and send rtcp
    std::vector<RtcpContext::Ptr> _rtcp_context;
    // 用户自定义rtsp头
    StrCaseMap _custom_header;

    // 外接回放，见 extSeekTo 和 ExtPlaybackControl / External playback, see extSeekTo and ExtPlaybackControl
    ExtPlaybackWindow _ext_window;
    ExtPlaybackControl _ext;
    // 拉流开始后的每个控制请求都要在 Client::kTimeoutMS 内得到回复，否则结束拉流（打码流随之关闭，fail-closed）
    // Every control request after the pull started must be answered within Client::kTimeoutMS, or the pull ends
    // (and the masked stream with it, fail-closed)
    std::shared_ptr<toolkit::Timer> _ext_reply_timer;
    void extSend(const ExtPlaybackControl::Request &req);
    void extStartTimer();
    bool extOnReply(bool ok, const char *what, const Parser &parser);
    void sendSpeed(float speed);
};

} /* namespace mediakit */
#endif /* SRC_RTSPPLAYER_RTSPPLAYER_H_TXT_ */
