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
    bool isExtPaused() const { return _ext_paused; }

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

    // 外接回放，见 extSeekTo / External playback, see extSeekTo
    ExtPlaybackWindow _ext_window;
    uint32_t _ext_pos_ms = 0;      // 最近一次 PLAY 成功时的位置 / position of the last successful PLAY
    uint32_t _ext_pending_pos_ms = 0;
    float _ext_speed = 1.0f;
    bool _ext_playing = false;
    bool _ext_paused = false;      // 拉流端暂停了 / paused by the puller
    toolkit::Ticker _ext_play_ticker;
    // 外接回放的 PAUSE / PLAY 一次只发一个：上一个没回复时，后来的排队（只留最新的），回复后再发。
    // ZLM 的 RTSP 客户端只认最后一个请求的回复，摄像机也可能乱序处理连发的 PAUSE 和 PLAY
    // External playback sends one PAUSE / PLAY at a time: while one is unanswered the next waits (the latest
    // only) and goes once it is answered. This client only matches the last request's answer, and a camera may
    // process a PAUSE and PLAY sent back to back out of order
    // 拉流开始后的每个控制请求都要在 Client::kTimeoutMS 内得到回复，否则结束拉流（打码流随之关闭，fail-closed）
    // Every control request after the pull started must be answered within Client::kTimeoutMS, or the pull ends
    // (and the masked stream with it, fail-closed)
    bool _ext_inflight = false;
    std::shared_ptr<toolkit::Timer> _ext_reply_timer;
    std::function<void()> _ext_next;
    float _ext_next_speed = 0;     // 排队的倍速（0 表示没有）/ queued speed (0: none)
    void extControl(int type, uint32_t pos_ms);
    void extStartRequest();
    void extSendNext();
    void extFail(const std::string &what, const Parser &parser);
    void sendSpeed(float speed);
};

} /* namespace mediakit */
#endif /* SRC_RTSPPLAYER_RTSPPLAYER_H_TXT_ */
