/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "RtspPlayer.h"
#include "Common/config.h"
#include "Rtcp/Rtcp.h"
#include "Rtcp/RtcpContext.h"
#include "RtspDemuxer.h"
#include "RtspMediaSource.h"
#include "RtspPlayerImp.h"
#include "Util/MD5.h"
#include "Util/base64.h"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <set>

using namespace toolkit;
using namespace std;

namespace mediakit {

enum PlayType { type_play = 0, type_pause, type_seek, type_speed };

// 外接回放控制的位置参数：当前位置（发送时取）/ Position argument of an external playback control: the current
// position, taken when sent
static constexpr uint32_t kExtCurrentPosition = (uint32_t)-1;
enum class BeatType : uint32_t { both = 0, rtcp, cmd  };

RtspPlayer::RtspPlayer(const EventPoller::Ptr &poller)
    : TcpClient(poller) {}

RtspPlayer::~RtspPlayer(void) {
    DebugL;
}

void RtspPlayer::sendTeardown() {
    if (alive()) {
        if (!_control_url.empty()) {
            sendRtspRequest("TEARDOWN", _control_url);
        }
        shutdown(SockException(Err_shutdown, "teardown"));
    }
}

void RtspPlayer::teardown() {
    _playing = false;
    sendTeardown();
    _warned_unknown_pt = false;
    _warned_unknown_interleaved = false;
    _md5_nonce.clear();
    _realm.clear();
    _sdp_track.clear();
    _session_id.clear();
    _content_base.clear();
    RtpReceiver::clear();
    _rtcp_context.clear();

    CLEAR_ARR(_rtp_sock);
    CLEAR_ARR(_rtcp_sock);

    _play_check_timer.reset();
    _rtp_check_timer.reset();
    _cseq_send = 1;
    _keepalive_cseqs.clear();
    _on_response = nullptr;
}

void RtspPlayer::play(const string &strUrl) {
    RtspUrl url;
    try {
        url.parse(strUrl);
    } catch (std::exception &ex) {
        onPlayResult_l(SockException(Err_other, StrPrinter << "illegal rtsp url:" << ex.what()), false);
        return;
    }

    teardown();

    if (url._user.size()) {
        (*this)[Client::kRtspUser] = url._user;
    }
    if (url._passwd.size()) {
        (*this)[Client::kRtspPwd] = url._passwd;
        (*this)[Client::kRtspPwdIsMD5] = false;
    }

    _play_url = url._url;
    _rtp_type = (Rtsp::eRtpType)(int)(*this)[Client::kRtpType];
    _beat_type = (*this)[Client::kRtspBeatType].as<int>();
    _beat_interval_ms = (*this)[Client::kBeatIntervalMS].as<int>();
    _speed = (*this)[Client::kRtspSpeed].as<float>();
    _ext_window = ExtPlaybackWindow::parse(*this);
    if (_ext_window.valid()) {
        _ext.reset(_ext_window);
        _ext_reply_timer = nullptr;
    }
    DebugL << url._url << " " << (url._user.size() ? url._user : "null") << " " << (url._passwd.size() ? url._passwd : "null") << " " << _rtp_type;

    weak_ptr<RtspPlayer> weak_self = static_pointer_cast<RtspPlayer>(shared_from_this());
    float playTimeOutSec = (*this)[Client::kTimeoutMS].as<int>() / 1000.0f;
    _play_check_timer.reset(new Timer(playTimeOutSec,[weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            strong_self->onPlayResult_l(SockException(Err_timeout, "play rtsp timeout"), false);
        }
        return false;
    }, getPoller()));

    auto &adapter = (*this)[Client::kNetAdapter];
    if (!adapter.empty()) {
        setNetAdapter(std::move(adapter));
    }
    auto &custom_header = (*this)[Client::kCustomHeader];
    if (!custom_header.empty()) {
        _custom_header = mediakit::Parser::parseArgs(custom_header);
    }
    startConnect(url._host, url._port, playTimeOutSec);
}

void RtspPlayer::onConnect(const SockException &err) {
    if (err.getErrCode() != Err_success) {
        onPlayResult_l(err, false);
        return;
    }
    sendOptions();
}

void RtspPlayer::onRecv(const Buffer::Ptr &buf) {
    if (_benchmark_mode && !_play_check_timer) {
        // 在性能测试模式下，如果rtsp握手完毕后，不再解析rtp包  [AUTO-TRANSLATED:747b5399]
        // In performance test mode, if the RTSP handshake is complete, no RTP packets will be parsed
        _rtp_recv_ticker.resetTime();
        return;
    }
    try {
        input(buf->data(), buf->size());
    } catch (exception &e) {
        SockException ex(Err_other, e.what());
        onPlayResult_l(ex, !_play_check_timer);
    }
}

void RtspPlayer::onError(const SockException &ex) {
    // 定时器_pPlayTimer为空后表明握手结束了  [AUTO-TRANSLATED:06a369c2]
    // After the timer _pPlayTimer is empty, it indicates that the handshake is complete
    onPlayResult_l(ex, !_play_check_timer);
}

// from live555
bool RtspPlayer::handleAuthenticationFailure(const string &paramsStr) {
    if (!_realm.empty()) {
        // 已经认证过了  [AUTO-TRANSLATED:f2db5f9c]
        // It has been authenticated
        return false;
    }

    char *realm = new char[paramsStr.size()];
    char *nonce = new char[paramsStr.size()];
    char *stale = new char[paramsStr.size()];
    onceToken token(nullptr, [&]() {
        delete[] realm;
        delete[] nonce;
        delete[] stale;
    });

    if (sscanf(paramsStr.data(), "Digest realm=\"%[^\"]\", nonce=\"%[^\"]\", stale=%[a-zA-Z]", realm, nonce, stale) == 3) {
        _realm = (const char *)realm;
        _md5_nonce = (const char *)nonce;
        return true;
    }
    if (sscanf(paramsStr.data(), "Digest realm=\"%[^\"]\", nonce=\"%[^\"]\"", realm, nonce) == 2) {
        _realm = (const char *)realm;
        _md5_nonce = (const char *)nonce;
        return true;
    }
    if (sscanf(paramsStr.data(), "Basic realm=\"%[^\"]\"", realm) == 1) {
        _realm = (const char *)realm;
        return true;
    }
    return false;
}

bool RtspPlayer::handleResponse(const std::string &cmd, const Parser &parser, send_method_handler handler) {
    string authInfo = parser["WWW-Authenticate"];
    // 发送DESCRIBE命令后的回复  [AUTO-TRANSLATED:39629cf0]
    // The response after sending the DESCRIBE command
    if ((parser.status() == "401") && handleAuthenticationFailure(authInfo)) {
        (this->*handler)();
        return false;
    }
    if (parser.status() == "302" || parser.status() == "301") {
        auto newUrl = parser["Location"];
        if (newUrl.empty()) {
            throw std::runtime_error("未找到Location字段(跳转url)");
        }
        if ((*this)[Client::kNoRedirect].as<bool>()) {
            // 外接设备拉流不跟随跳转（Client::kNoRedirect）
            // External-device pulls do not follow redirects (Client::kNoRedirect)
            throw std::runtime_error(StrPrinter << cmd << ":" << parser.status() << " redirect refused");
        }
        play(newUrl);
        return false;
    }
    if (parser.status() != "200") {
        throw std::runtime_error(StrPrinter << cmd << ":" << parser.status() << " " << parser.statusStr() << endl);
    }
    return true;
}

void RtspPlayer::handleResDESCRIBE(const Parser &parser) {
    if (!handleResponse("DESCRIBE", parser, &RtspPlayer::sendDescribe)) {
        return;
    }
    _content_base = parser["Content-Base"];
    if (_content_base.empty()) {
        _content_base = _play_url;
    }
    if (_content_base.back() == '/') {
        _content_base.pop_back();
    }

    // 解析sdp  [AUTO-TRANSLATED:ed3f07fe]
    // Parse SDP
    SdpParser sdpParser(parser.content());

    _control_url = sdpParser.getControlUrl(_content_base);

    string sdp;
    auto play_track = (TrackType)((int)(*this)[Client::kPlayTrack] - 1);
    if (play_track != TrackInvalid) {
        auto track = sdpParser.getTrack(play_track);
        _sdp_track.emplace_back(track);
        auto title_track = sdpParser.getTrack(TrackTitle);
        sdp = (title_track ? title_track->toString() : "") + track->toString();
    } else {
        _sdp_track = sdpParser.getAvailableTrack();
        sdp = sdpParser.toString();
    }

    if (_sdp_track.empty()) {
        throw std::runtime_error("无有效的Sdp Track");
    }
    if (!onCheckSDP(sdp)) {
        throw std::runtime_error("onCheckSDP faied");
    }
    _rtcp_context.clear();
    for (auto &track : _sdp_track) {
        if (track->_pt != 0xff) {
            setPayloadType(_rtcp_context.size(), track->_pt);
        }
        _rtcp_context.emplace_back(std::make_shared<RtcpContextForRecv>());
    }
    sendSetup(0);
}

// 有必要的情况下创建udp端口  [AUTO-TRANSLATED:651202fc]
// Create UDP port if necessary
void RtspPlayer::createUdpSockIfNecessary(int track_idx) {
    auto &rtpSockRef = _rtp_sock[track_idx];
    auto &rtcpSockRef = _rtcp_sock[track_idx];
    if (!rtpSockRef || !rtcpSockRef) {
        std::pair<Socket::Ptr, Socket::Ptr> pr = std::make_pair(createSocket(), createSocket());
        makeSockPair(pr, get_local_ip());
        rtpSockRef = pr.first;
        rtcpSockRef = pr.second;
    }
}

// 发送SETUP命令  [AUTO-TRANSLATED:68a7ca33]
// Send SETUP command
void RtspPlayer::sendSetup(unsigned int track_idx) {
    _on_response = std::bind(&RtspPlayer::handleResSETUP, this, placeholders::_1, track_idx);
    auto &track = _sdp_track[track_idx];
    auto control_url = track->getControlUrl(_content_base);
    switch (_rtp_type) {
        case Rtsp::RTP_TCP: {
            sendRtspRequest(
                "SETUP", control_url,
                { "Transport", StrPrinter << "RTP/AVP/TCP;unicast;interleaved=" << track_idx * 2 << "-" << track_idx * 2 + 1 << ";mode=play" });
        } break;
        case Rtsp::RTP_MULTICAST: {
            sendRtspRequest("SETUP", control_url, { "Transport", "RTP/AVP;multicast;mode=play" });
        } break;
        case Rtsp::RTP_UDP: {
            createUdpSockIfNecessary(track_idx);
            sendRtspRequest(
                "SETUP", control_url,
                { "Transport",
                  StrPrinter << "RTP/AVP;unicast;client_port=" << _rtp_sock[track_idx]->get_local_port() << "-" << _rtcp_sock[track_idx]->get_local_port()
                             << ";mode=play" });
        } break;
        default: break;
    }
}

void RtspPlayer::handleResSETUP(const Parser &parser, unsigned int track_idx) {
    if (parser.status() != "200") {
        throw std::runtime_error(StrPrinter << "SETUP:" << parser.status() << " " << parser.statusStr() << endl);
    }
    if (track_idx == 0) {
        _session_id = parser["Session"];
        _session_id.append(";");
        _session_id = findSubString(_session_id.data(), nullptr, ";");
    }

    auto strTransport = parser["Transport"];
    if (strTransport.find("TCP") != string::npos || strTransport.find("interleaved") != string::npos) {
        _rtp_type = Rtsp::RTP_TCP;
    } else if (strTransport.find("multicast") != string::npos) {
        _rtp_type = Rtsp::RTP_MULTICAST;
    } else {
        _rtp_type = Rtsp::RTP_UDP;
    }
    auto transport_map = Parser::parseArgs(strTransport, ";", "=");
    RtspSplitter::enableRecvRtp(_rtp_type == Rtsp::RTP_TCP);
    string ssrc = transport_map["ssrc"];
    if (!ssrc.empty()) {
        sscanf(ssrc.data(), "%x", &_sdp_track[track_idx]->_ssrc);
    } else {
        _sdp_track[track_idx]->_ssrc = 0;
    }

    if (_rtp_type == Rtsp::RTP_TCP) {
        int interleaved_rtp, interleaved_rtcp;
        sscanf(transport_map["interleaved"].data(), "%d-%d", &interleaved_rtp, &interleaved_rtcp);
        _sdp_track[track_idx]->_interleaved = interleaved_rtp;
    } else {
        auto port_str = transport_map[(_rtp_type == Rtsp::RTP_MULTICAST ? "port" : "server_port")];
        int rtp_port, rtcp_port;
        sscanf(port_str.data(), "%d-%d", &rtp_port, &rtcp_port);
        auto &pRtpSockRef = _rtp_sock[track_idx];
        auto &pRtcpSockRef = _rtcp_sock[track_idx];

        if (_rtp_type == Rtsp::RTP_MULTICAST) {
            // udp组播  [AUTO-TRANSLATED:ccc90d1f]
            // UDP multicast
            auto multiAddr = transport_map["destination"];
            pRtpSockRef = createSocket();
            // 目前组播仅支持ipv4  [AUTO-TRANSLATED:8215bfd2]
            // Currently, multicast only supports IPv4
            if (!pRtpSockRef->bindUdpSock(rtp_port, "0.0.0.0")) {
                pRtpSockRef.reset();
                throw std::runtime_error("open udp sock err");
            }
            auto fd = pRtpSockRef->rawFD();
            if (-1 == SockUtil::joinMultiAddrFilter(fd, multiAddr.data(), get_peer_ip().data(), get_local_ip().data())) {
                SockUtil::joinMultiAddr(fd, multiAddr.data(), get_local_ip().data());
            }

            // 设置rtcp发送端口  [AUTO-TRANSLATED:f39b07bd]
            // Set RTCP send port
            pRtcpSockRef = createSocket();
            // 目前组播仅支持ipv4  [AUTO-TRANSLATED:8215bfd2]
            // Currently, multicast only supports IPv4
            if (!pRtcpSockRef->bindUdpSock(0, "0.0.0.0")) {
                // 分配端口失败  [AUTO-TRANSLATED:59ecd25d]
                // Port allocation failed
                throw runtime_error("open udp socket failed");
            }

            // 设置发送地址和发送端口  [AUTO-TRANSLATED:67e1cb6e]
            // Set send address and send port
            auto dst = SockUtil::make_sockaddr(get_peer_ip().data(), rtcp_port);
            pRtcpSockRef->bindPeerAddr((struct sockaddr *)&(dst));
        } else {
            createUdpSockIfNecessary(track_idx);
            // udp单播  [AUTO-TRANSLATED:7d16a875]
            // UDP unicast
            auto dst = SockUtil::make_sockaddr(get_peer_ip().data(), rtp_port);
            pRtpSockRef->bindPeerAddr((struct sockaddr *)&(dst));
            // 发送rtp打洞包  [AUTO-TRANSLATED:9a79d94f]
            // Send RTP hole punching packet
            pRtpSockRef->send("\xce\xfa\xed\xfe", 4);

            dst = SockUtil::make_sockaddr(get_peer_ip().data(), rtcp_port);
            // 设置rtcp发送目标，为后续发送rtcp做准备  [AUTO-TRANSLATED:70929b8e]
            // Set RTCP send target, prepare for subsequent RTCP sending
            pRtcpSockRef->bindPeerAddr((struct sockaddr *)&(dst));
        }

        auto peer_ip = get_peer_ip();
        weak_ptr<RtspPlayer> weakSelf = static_pointer_cast<RtspPlayer>(shared_from_this());
        // 设置rtp over udp接收回调处理函数  [AUTO-TRANSLATED:6e74b593]
        // Set RTP over UDP receive callback handler
        pRtpSockRef->setOnRead([peer_ip, track_idx, weakSelf](const Buffer::Ptr &buf, struct sockaddr *addr, int addr_len) {
            auto strongSelf = weakSelf.lock();
            if (!strongSelf) {
                return;
            }
            if (SockUtil::inet_ntoa(addr) != peer_ip) {
                WarnL << "收到其他地址的rtp数据:" << SockUtil::inet_ntoa(addr);
                return;
            }
            strongSelf->handleOneRtp(
                track_idx, strongSelf->_sdp_track[track_idx]->_type, strongSelf->_sdp_track[track_idx]->_samplerate, (uint8_t *)buf->data(), buf->size());
        });

        if (pRtcpSockRef) {
            // 设置rtcp over udp接收回调处理函数  [AUTO-TRANSLATED:eed55b8e]
            // Set RTCP over UDP receive callback handler
            pRtcpSockRef->setOnRead([peer_ip, track_idx, weakSelf](const Buffer::Ptr &buf, struct sockaddr *addr, int addr_len) {
                auto strongSelf = weakSelf.lock();
                if (!strongSelf) {
                    return;
                }
                if (SockUtil::inet_ntoa(addr) != peer_ip) {
                    WarnL << "收到其他地址的rtcp数据:" << SockUtil::inet_ntoa(addr);
                    return;
                }
                strongSelf->onRtcpPacket(track_idx, strongSelf->_sdp_track[track_idx], (uint8_t *)buf->data(), buf->size());
            });
        }
    }

    if (track_idx < _sdp_track.size() - 1) {
        // 需要继续发送SETUP命令  [AUTO-TRANSLATED:d7ea1a7a]
        // Need to continue sending SETUP command
        sendSetup(track_idx + 1);
        return;
    }
    // 所有setup命令发送完毕  [AUTO-TRANSLATED:be499080]
    // All SETUP commands have been sent
    // 发送play命令  [AUTO-TRANSLATED:47a826d1]
    // Send PLAY command
    if (_speed == 0.0f) {
        sendPause(type_play, 0);
    } else {
        sendPause(type_speed, 0);
    }
}

void RtspPlayer::sendDescribe() {
    // 发送DESCRIBE命令后处理函数:handleResDESCRIBE  [AUTO-TRANSLATED:3c2b0ffe]
    // Handle the response to the DESCRIBE command: handleResDESCRIBE
    _on_response = std::bind(&RtspPlayer::handleResDESCRIBE, this, placeholders::_1);
    sendRtspRequest("DESCRIBE", _play_url, { "Accept", "application/sdp" });
}

void RtspPlayer::sendOptions() {
    _on_response = [this](const Parser &parser) {
        if (!handleResponse("OPTIONS", parser, &RtspPlayer::sendOptions)) {
            return;
        }
        // 获取服务器支持的命令  [AUTO-TRANSLATED:8a6a12f1]
        // Get the commands supported by the server
        _supported_cmd.clear();
        auto public_val = split(parser["Public"], ",");
        for (auto &cmd : public_val) {
            trim(cmd);
            _supported_cmd.emplace(cmd);
        }
        // 发送Describe请求，获取sdp  [AUTO-TRANSLATED:f2e291d1]
        // Send Describe request to get SDP
        sendDescribe();
    };
    sendRtspRequest("OPTIONS", _play_url);
}

void RtspPlayer::sendKeepAlive() {
    if (_play_check_timer)
    {
        WarnL << "receive RTP packet before handleResPAUSE";
    }
    _on_keepalive_reponse = [](const Parser &parser) {};
    // 一直没回复的保活不会无限累积：只记最近的几个 / Keepalives never answered do not pile up: only the latest few are kept
    if (_keepalive_cseqs.size() >= 16) {
        _keepalive_cseqs.erase(_keepalive_cseqs.begin());
    }
    _keepalive_cseqs.emplace(_cseq_send);
    if (_supported_cmd.find("GET_PARAMETER") != _supported_cmd.end()) {
        // 支持GET_PARAMETER，用此命令保活  [AUTO-TRANSLATED:b45cd737]
        // Support GET_PARAMETER, use this command to keep alive
        sendRtspRequest("GET_PARAMETER", _control_url);
    } else {
        // 不支持GET_PARAMETER，用OPTIONS命令保活  [AUTO-TRANSLATED:3391350c]
        // Do not support GET_PARAMETER, use OPTIONS command to keep alive
        sendRtspRequest("OPTIONS", _play_url);
    }
}

void RtspPlayer::sendPause(int type, uint32_t seekMS) {
    if (isExtPlayback() && type == type_play) {
        // 首次 PLAY 从注册的起点开始 / The first PLAY starts at the registered begin
        extSend(_ext.start());
        return;
    }
    _on_response = std::bind(&RtspPlayer::handleResPAUSE, this, placeholders::_1, type);
    // 开启或暂停rtsp  [AUTO-TRANSLATED:8ba5b594]
    // Start or pause RTSP
    switch (type) {
        case type_pause: sendRtspRequest("PAUSE", _control_url, {}); break;
        case type_play:
        case type_seek:
            sendRtspRequest("PLAY", _control_url, { "Range", StrPrinter << "npt=" << setiosflags(ios::fixed) << setprecision(2) << seekMS / 1000.0 << "-" });
            break;
        case type_speed: sendSpeed(_speed); break;
        default:
            WarnL << "unknown type : " << type;
            _on_response = nullptr;
            break;
    }
}

void RtspPlayer::pause(bool bPause) {
    if (isExtPlayback()) {
        // 恢复时从暂停的位置继续（源的 RTP 时间戳不一定反映回放位置）/ Resume from where it paused (the source's RTP
        // stamps need not follow the position)
        ExtPlaybackControl::Request req;
        if (bPause ? _ext.pause(getCurrentMillisecond(), req) : _ext.resume(getCurrentMillisecond(), req)) {
            extSend(req);
        }
        return;
    }
    sendPause(bPause ? type_pause : type_seek, getProgressMilliSecond());
}

void RtspPlayer::speed(float speed) {
    if (isExtPlayback() && speed > 0) {
        // 倍速的 PLAY 也排队：它和 seek / 暂停的 PLAY、PAUSE 一次只发一个，否则它的回复会被当成 seek 的确认
        // The speed PLAY queues as well: one at a time with the PLAY / PAUSE of seeks and pauses, or its answer
        // would be taken as the seek's confirmation
        ExtPlaybackControl::Request req;
        if (_ext.speed(speed, getCurrentMillisecond(), req)) {
            extSend(req);
        }
        return;
    }
    sendSpeed(speed);
}

void RtspPlayer::sendSpeed(float speed) {
    sendRtspRequest("PLAY", _control_url, { "Scale", StrPrinter << speed });
}

void RtspPlayer::extSeekTo(uint32_t pos_ms) {
    ExtPlaybackControl::Request req;
    if (_ext.seek(pos_ms, getCurrentMillisecond(), req)) {
        extSend(req);
    }
}

void RtspPlayer::extSend(const ExtPlaybackControl::Request &req) {
    using Op = ExtPlaybackControl::Op;
    switch (req.op) {
        case Op::kPause:
            _on_response = std::bind(&RtspPlayer::handleResPAUSE, this, placeholders::_1, type_pause);
            sendRtspRequest("PAUSE", _control_url, {});
            break;
        case Op::kPlay:
        case Op::kSeek:
            _on_response = std::bind(&RtspPlayer::handleResPAUSE, this, placeholders::_1, req.op == Op::kPlay ? type_play : type_seek);
            sendRtspRequest("PLAY", _control_url, { "Range", _ext_window.playRange(req.pos_ms) });
            break;
        case Op::kSpeed:
            _on_response = [this](const Parser &parser) {
                // 源没按新倍速走，而打码流和拉流端已经按新倍速了：结束拉流（打码流随之关闭），不让两边对不上
                // The source did not take the speed while the masked stream and the puller already did: end the pull
                // (the masked stream closes with it) instead of letting them disagree
                extOnReply(parser.status() == "200", "speed", parser);
            };
            sendSpeed(req.speed);
            break;
    }
    // 首次 PLAY 由拉流的超时兜底 / The first PLAY is covered by the play timeout
    if (req.op != Op::kPlay) {
        extStartTimer();
    }
}

void RtspPlayer::extStartTimer() {
    auto timeout_ms = (*this)[Client::kTimeoutMS].as<int>();
    if (timeout_ms <= 0) {
        timeout_ms = kExtControlTimeoutMS;
    }
    weak_ptr<RtspPlayer> weak_self = static_pointer_cast<RtspPlayer>(shared_from_this());
    _ext_reply_timer = std::make_shared<Timer>(timeout_ms / 1000.0f, [weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            WarnL << "ext playback control not answered, ending the pull";
            strong_self->_ext_reply_timer = nullptr;
            strong_self->_ext.abort();
            strong_self->onPlayResult_l(SockException(Err_timeout, "ext playback control not answered"), true);
        }
        return false;
    }, getPoller());
}

// 外接回放控制的回复。控制失败（seek / 倍速）时结束拉流，打码流随之关闭，拉流端按需要的位置重新注册（不会停在对不上的
// 状态），返回 false；否则排队的下一个在这个回复处理完后发
// The answer to an external playback control. A failed control (seek / speed) ends the pull: the masked stream closes
// with it and the puller registers again where it needs to be (never staying in a mismatched state); returns false.
// Otherwise the queued next one goes after this answer is handled
bool RtspPlayer::extOnReply(bool ok, const char *what, const Parser &parser) {
    _ext_reply_timer = nullptr;
    auto now = getCurrentMillisecond();
    if (_ext.onReply(ok, now) == ExtPlaybackControl::Reply::kFailed) {
        WarnL << "ext playback " << what << " failed: " << parser.status() << " " << parser.statusStr();
        onPlayResult_l(SockException(Err_other, StrPrinter << "rtsp " << what << " failed:" << parser.status() << " " << parser.statusStr()), true);
        return false;
    }
    ExtPlaybackControl::Request next;
    if (_ext.takeNext(now, next)) {
        weak_ptr<RtspPlayer> weak_self = static_pointer_cast<RtspPlayer>(shared_from_this());
        getPoller()->async([weak_self, next]() {
            if (auto strong_self = weak_self.lock()) {
                strong_self->extSend(next);
            }
        }, false);
    }
    return true;
}

uint32_t RtspPlayer::getExtPositionMS() const {
    return _ext.position(getCurrentMillisecond());
}

void ExtPlaybackControl::reset(const ExtPlaybackWindow &window) {
    *this = ExtPlaybackControl();
    _pos_ms = (uint32_t)(window.begin_ms - window.origin_ms);
}

ExtPlaybackControl::Request ExtPlaybackControl::start() {
    _inflight = true;
    _current = Request();
    _current.op = Op::kPlay;
    _current.pos_ms = _pos_ms;
    return _current;
}

bool ExtPlaybackControl::pause(uint64_t now_ms, Request &out) {
    _paused = true;
    return submit(Op::kPause, 0, now_ms, out);
}

bool ExtPlaybackControl::resume(uint64_t now_ms, Request &out) {
    if (!_paused) {
        return false;
    }
    _paused = false;
    return submit(Op::kSeek, kExtCurrentPosition, now_ms, out);
}

bool ExtPlaybackControl::seek(uint32_t pos_ms, uint64_t now_ms, Request &out) {
    _paused = false;
    return submit(Op::kSeek, pos_ms, now_ms, out);
}

float ExtPlaybackControl::effectiveSpeed() const {
    if (_next_speed > 0) {
        return _next_speed;
    }
    if (_inflight && _current.op == Op::kSpeed) {
        return _current.speed;
    }
    return _speed;
}

bool ExtPlaybackControl::changesSpeed(float speed) const {
    // 和排队的一样，或和在途的一样（这时撤掉排队的就行）都不用发 / Equal to the queued one, or to the one in flight
    // (dropping the queued one is enough), sends nothing
    return speed != effectiveSpeed() && !(_inflight && _current.op == Op::kSpeed && speed == _current.speed);
}

bool ExtPlaybackControl::speed(float speed, uint64_t now_ms, Request &out) {
    if (_inflight && _current.op == Op::kSpeed && speed == _current.speed) {
        // 改回在途的倍速：撤掉排队的另一个就行 / Back to the speed in flight: dropping the queued one is enough
        _next_speed = 0;
        return false;
    }
    if (!changesSpeed(speed)) {
        // 和排队的（或当前的）一样：什么也不动，排队的照常在回复后发出（拉流端每个 PLAY 都带当前倍速）
        // Equal to the queued (or current) one: nothing changes, a queued speed is still sent after the answer
        // (pullers send the current speed with every PLAY)
        return false;
    }
    if (_inflight) {
        _next_speed = speed;
        return false;
    }
    _inflight = true;
    _current = Request();
    _current.op = Op::kSpeed;
    _current.speed = speed;
    out = _current;
    return true;
}

// pos_ms 为 kExtCurrentPosition 表示发送时的当前位置（恢复）/ pos_ms kExtCurrentPosition means the position when it is sent (resume)
bool ExtPlaybackControl::submit(Op op, uint32_t pos_ms, uint64_t now_ms, Request &out) {
    if (_inflight) {
        if (hasQueuedSeek() && !(op == Op::kSeek && pos_ms != kExtCurrentPosition)) {
            // 排队的 seek 留着：暂停在它之后补发，恢复由它的 PLAY 完成（顺带撤掉补发的暂停）
            // Keep the queued seek: a pause goes after it, a resume is its own PLAY (dropping a pause queued after it)
            _pause_after_seek = op == Op::kPause;
            return false;
        }
        _has_next = true;
        _pause_after_seek = false;
        _next = Request();
        _next.op = op;
        _next.pos_ms = pos_ms;
        return false;
    }
    _inflight = true;
    _current = Request();
    _current.op = op;
    _current.pos_ms = pos_ms == kExtCurrentPosition ? position(now_ms) : pos_ms;
    out = _current;
    return true;
}

ExtPlaybackControl::Reply ExtPlaybackControl::onReply(bool ok, uint64_t now_ms) {
    _inflight = false;
    switch (_current.op) {
        case Op::kPlay:
        case Op::kSeek:
            if (ok) {
                _pos_ms = _current.pos_ms;
                _anchor_ms = now_ms;
                _playing = true;
                return Reply::kDone;
            }
            // 首次 PLAY 失败按普通拉流失败处理；定位（seek / 恢复）不了就结束拉流（不会停在旧位置）
            // A failed first PLAY is an ordinary pull failure; a failed positioning (seek / resume) ends the pull
            // (never staying at the old position)
            if (_current.op == Op::kSeek) {
                abort();
                return Reply::kFailed;
            }
            return Reply::kDone;
        case Op::kPause:
            if (ok) {
                _pos_ms = position(now_ms);
                _playing = false;
            }
            return Reply::kDone;
        case Op::kSpeed:
            if (!ok) {
                abort();
                return Reply::kFailed;
            }
            // 源从现在起按新倍速走 / The source runs at the new speed from now on
            _pos_ms = position(now_ms);
            _anchor_ms = now_ms;
            _speed = _current.speed;
            return Reply::kDone;
    }
    return Reply::kDone;
}

bool ExtPlaybackControl::takeNext(uint64_t now_ms, Request &out) {
    if (_inflight) {
        return false;
    }
    if (_has_next) {
        _has_next = false;
        auto next = _next;
        auto pause_after = _pause_after_seek;
        _pause_after_seek = false;
        auto sent = submit(next.op, next.pos_ms, now_ms, out);
        if (sent && pause_after) {
            // seek 回复后再暂停 / Pause once the seek is answered
            _has_next = true;
            _next = Request();
            _next.op = Op::kPause;
        }
        return sent;
    }
    if (_next_speed > 0) {
        auto next_speed = _next_speed;
        _next_speed = 0;
        return speed(next_speed, now_ms, out);
    }
    return false;
}

void ExtPlaybackControl::abort() {
    _inflight = false;
    _has_next = false;
    _pause_after_seek = false;
    _next_speed = 0;
}

bool ExtPlaybackControl::hasQueuedSeek() const {
    return _has_next && _next.op == Op::kSeek && _next.pos_ms != kExtCurrentPosition;
}

uint32_t ExtPlaybackControl::position(uint64_t now_ms) const {
    if (!_playing || now_ms <= _anchor_ms) {
        return _pos_ms;
    }
    return _pos_ms + (uint32_t)((now_ms - _anchor_ms) * _speed);
}

static string extClockTime(uint64_t ms) {
    time_t sec = (time_t)(ms / 1000);
    struct tm tm_utc;
#if defined(_WIN32)
    gmtime_s(&tm_utc, &sec);
#else
    gmtime_r(&sec, &tm_utc);
#endif
    char buf[32];
    strftime(buf, sizeof(buf), "%Y%m%dT%H%M%SZ", &tm_utc);
    return buf;
}

string ExtPlaybackWindow::playRange(uint32_t pos_ms) const {
    auto at_ms = origin_ms + pos_ms;
    if (clock) {
        return "clock=" + extClockTime(at_ms) + "-" + (end_ms ? extClockTime(end_ms) : "");
    }
    auto npt_ms = at_ms > begin_ms ? at_ms - begin_ms : 0;
    return StrPrinter << "npt=" << setiosflags(ios::fixed) << setprecision(2) << npt_ms / 1000.0 << "-";
}

ExtPlaybackWindow ExtPlaybackWindow::parse(const mINI &options) {
    ExtPlaybackWindow window;
    auto get = [&options](const char *key) -> uint64_t {
        auto it = options.find(key);
        return it == options.end() ? 0 : it->second.as<uint64_t>() * 1000;
    };
    window.begin_ms = get("ext_playback_begin");
    if (!window.begin_ms) {
        return window;
    }
    window.origin_ms = get("ext_playback_origin");
    if (!window.origin_ms || window.origin_ms > window.begin_ms) {
        window.origin_ms = window.begin_ms;
    }
    window.end_ms = get("ext_playback_end");
    auto it = options.find("ext_playback_range");
    window.clock = it == options.end() || it->second != "npt";
    return window;
}

void RtspPlayer::handleResPAUSE(const Parser &parser, int type) {
    // 后面还排着一个 seek 时，这次的确认不是最终位置，不报“已定位”（打码流等后面那个 seek 的确认）
    // With another seek queued behind, this confirmation is not the final position: it is not reported as positioned
    // (the masked stream waits for that seek's confirmation)
    const bool superseded = isExtPlayback() && type == type_seek && _ext.hasQueuedSeek();
    if (isExtPlayback() && !extOnReply(parser.status() == "200", type == type_pause ? "pause" : "seek", parser)) {
        return;
    }
    if (superseded && parser.status() == "200") {
        return;
    }
    if (parser.status() != "200") {
        switch (type) {
            case type_pause: WarnL << "Pause failed:" << parser.status() << " " << parser.statusStr(); break;
            case type_play:
                WarnL << "Play failed:" << parser.status() << " " << parser.statusStr();
                onPlayResult_l(SockException(Err_other, StrPrinter << "rtsp play failed:" << parser.status() << " " << parser.statusStr()), !_play_check_timer);
                break;
            case type_seek: WarnL << "Seek failed:" << parser.status() << " " << parser.statusStr(); break;
        }
        return;
    }

    if (type == type_pause) {
        // 暂停成功！  [AUTO-TRANSLATED:782cea77]
        // Pause successfully!
        _rtp_check_timer.reset();
        return;
    }

    // play或seek成功  [AUTO-TRANSLATED:ba7b0da3]
    // Play or seek successfully
    uint32_t iSeekTo = 0;
    // 修正时间轴  [AUTO-TRANSLATED:5ab341f9]
    // Correct the timeline
    auto strRange = parser["Range"];
    if (strRange.size()) {
        auto strStart = findSubString(strRange.data(), "npt=", "-");
        if (strStart == "now") {
            strStart = "0";
        }
        iSeekTo = (uint32_t)(1000 * atof(strStart.data()));
        DebugL << "seekTo(ms):" << iSeekTo;
    }

    onPlayResult_l(SockException(Err_success, type == type_seek ? "resume rtsp success" : "rtsp play success"), !_play_check_timer);
}

void RtspPlayer::onWholeRtspPacket(Parser &parser) {
    if (!start_with(parser.method(), "RTSP")) {
        // 不是rtsp回复，忽略  [AUTO-TRANSLATED:1dca8f64]
        // Not an RTSP response, ignore
        WarnL << "Not rtsp response: " << parser.method();
        return;
    }
    try {
        decltype(_on_response) func;
        // 保活的回复只交给保活：不然它会被当成正在等的请求（如外接回放的 seek / 倍速）的回复，真正的回复反而被丢掉
        // A keepalive's answer goes to the keepalive only: otherwise it would be taken as the answer of the request
        // awaited (e.g. an external playback seek / speed) and the real answer dropped
        auto keepalive = _keepalive_cseqs.erase((uint32_t)atoi(parser["CSeq"].data())) > 0;
        if (!keepalive) {
            _on_response.swap(func);
        }
        if (!func)
        {
            _on_keepalive_reponse.swap(func);
        }
        if (func) {
            func(parser);
        }
        parser.clear();
    } catch (std::exception &err) {
        // 定时器_pPlayTimer为空后表明握手结束了  [AUTO-TRANSLATED:06a369c2]
        // _pPlayTimer is empty after handshake ends
        onPlayResult_l(SockException(Err_other, err.what()), !_play_check_timer);
    }
}

void RtspPlayer::onRtpPacket(const char *data, size_t len) {
    int trackIdx = -1;
    uint8_t interleaved = data[1];
    if (interleaved % 2 == 0) {
        CHECK(len > RtpPacket::kRtpHeaderSize + RtpPacket::kRtpTcpHeaderSize);
        RtpHeader *header = (RtpHeader *)(data + RtpPacket::kRtpTcpHeaderSize);
        trackIdx = getTrackIndexByPT(header->pt);
        if (trackIdx == -1) {
            return;
        }
        handleOneRtp(
            trackIdx, _sdp_track[trackIdx]->_type, _sdp_track[trackIdx]->_samplerate, (uint8_t *)data + RtpPacket::kRtpTcpHeaderSize,
            len - RtpPacket::kRtpTcpHeaderSize);
    } else {
        trackIdx = getTrackIndexByInterleaved(interleaved - 1);
        if (trackIdx == -1) {
            return;
        }
        onRtcpPacket(trackIdx, _sdp_track[trackIdx], (uint8_t *)data + RtpPacket::kRtpTcpHeaderSize, len - RtpPacket::kRtpTcpHeaderSize);
    }
}

// 此处预留rtcp处理函数  [AUTO-TRANSLATED:30c3afa8]
// Reserved for RTCP processing function
void RtspPlayer::onRtcpPacket(int track_idx, SdpTrack::Ptr &track, uint8_t *data, size_t len) {
    auto rtcp_arr = RtcpHeader::loadFromBytes((char *)data, len);
    for (auto &rtcp : rtcp_arr) {
        _rtcp_context[track_idx]->onRtcp(rtcp);
        if ((RtcpType)rtcp->pt == RtcpType::RTCP_SR) {
            auto sr = (RtcpSR *)(rtcp);
            // 设置rtp时间戳与ntp时间戳的对应关系  [AUTO-TRANSLATED:e92f4749]
            // Set the correspondence between RTP timestamp and NTP timestamp
            setNtpStamp(track_idx, sr->rtpts, sr->getNtpUnixStampMS());
        }
    }
}

void RtspPlayer::onRtpSorted(RtpPacket::Ptr rtppt, int trackidx) {
    _stamp[trackidx] = rtppt->getStampMS();
    if (!_first_stamp[trackidx]) {
        _first_stamp[trackidx] = _stamp[trackidx];
    }
    _rtp_recv_ticker.resetTime();
    onRecvRTP(std::move(rtppt), _sdp_track[trackidx]);
}

float RtspPlayer::getPacketLossRate(TrackType type) const {
    size_t lost = 0, expected = 0;
    try {
        auto track_idx = getTrackIndexByTrackType(type);
        if (_rtcp_context.empty()) {
            return 0;
        }
        auto ctx = _rtcp_context[track_idx];
        lost = ctx->getLost();
        expected = ctx->getExpectedPackets();
    } catch (...) {
        for (auto &ctx : _rtcp_context) {
            lost += ctx->getLost();
            expected += ctx->getExpectedPackets();
        }
    }
    if (!expected) {
        return 0;
    }
    return (float)(double(lost) / double(expected));
}

uint32_t RtspPlayer::getProgressMilliSecond() const {
    return MAX(_stamp[0] - _first_stamp[0], _stamp[1] - _first_stamp[1]);
}

void RtspPlayer::seekToMilliSecond(uint32_t ms) {
    sendPause(type_seek, ms);
}

void RtspPlayer::sendRtspRequest(const string &cmd, const string &url, const std::initializer_list<string> &header) {
    string key;
    StrCaseMap header_map;
    int i = 0;
    for (auto &val : header) {
        if (++i % 2 == 0) {
            header_map.emplace(key, val);
        } else {
            key = val;
        }
    }
    sendRtspRequest(cmd, url, header_map);
}

void RtspPlayer::sendRtspRequest(const string &cmd, const string &url, const StrCaseMap &header_const) {
    auto header = header_const;
    header.emplace("CSeq", StrPrinter << _cseq_send++);
    header.emplace("User-Agent", kServerName);

    if (!_session_id.empty()) {
        header.emplace("Session", _session_id);
    }

    if (!_realm.empty() && !(*this)[Client::kRtspUser].empty()) {
        if (!_md5_nonce.empty()) {
            // MD5认证  [AUTO-TRANSLATED:0640fa6a]
            // MD5 authentication
            /*
            response计算方法如下：
            RTSP客户端应该使用username + password并计算response如下:
            (1)当password为MD5编码,则
                response = md5( password:nonce:md5(public_method:url)  );
            (2)当password为ANSI字符串,则
                response= md5( md5(username:realm:password):nonce:md5(public_method:url) );
             /*
             The response calculation method is as follows:
             The RTSP client should use username + password and calculate the response as follows:
             (1) When password is MD5 encoded, then
             response = md5( password:nonce:md5(public_method:url)  );
             (2) When password is ANSI string, then
             response= md5( md5(username:realm:password):nonce:md5(public_method:url) );
             
             * [AUTO-TRANSLATED:7858b67d]
             */
            string encrypted_pwd = (*this)[Client::kRtspPwd];
            if (!(*this)[Client::kRtspPwdIsMD5].as<bool>()) {
                encrypted_pwd = MD5((*this)[Client::kRtspUser] + ":" + _realm + ":" + encrypted_pwd).hexdigest();
            }
            auto response = MD5(encrypted_pwd + ":" + _md5_nonce + ":" + MD5(cmd + ":" + url).hexdigest()).hexdigest();
            _StrPrinter printer;
            printer << "Digest ";
            printer << "username=\"" << (*this)[Client::kRtspUser] << "\", ";
            printer << "realm=\"" << _realm << "\", ";
            printer << "nonce=\"" << _md5_nonce << "\", ";
            printer << "uri=\"" << url << "\", ";
            printer << "response=\"" << response << "\"";
            header.emplace("Authorization", printer);
        } else if (!(*this)[Client::kRtspPwdIsMD5].as<bool>()) {
            // base64认证  [AUTO-TRANSLATED:06d26447]
            // Base64 authentication
            auto authStrBase64 = encodeBase64((*this)[Client::kRtspUser] + ":" + (*this)[Client::kRtspPwd]);
            header.emplace("Authorization", StrPrinter << "Basic " << authStrBase64);
        }
    }

    _StrPrinter printer;
    printer << cmd << " " << url << " RTSP/1.0\r\n";

    TraceL << cmd << " "<< url;

    if (cmd == "PLAY") {
        // play命令时支持覆盖更新rtsp头，用于onvif点播等场景
        for (auto &pr : _custom_header) {
            header[pr.first] = pr.second;
        }
    }

    for (auto &pr : header) {
        printer << pr.first << ": " << pr.second << "\r\n";
    }

    printer << "\r\n";
    SockSender::send(std::move(printer));
}

void RtspPlayer::onBeforeRtpSorted(const RtpPacket::Ptr &rtp, int track_idx) {
    auto &rtcp_ctx = _rtcp_context[track_idx];
    rtcp_ctx->onRtp(rtp->getSeq(), rtp->getStamp(), rtp->ntp_stamp, rtp->sample_rate, rtp->size() - RtpPacket::kRtpTcpHeaderSize);

    auto &ticker = _rtcp_send_ticker[track_idx];
    if (ticker.elapsedTime() < _beat_interval_ms) {
        // 心跳时间未到  [AUTO-TRANSLATED:265d4e62]
        // Heartbeat time not reached
        return;
    }

    // 有些rtsp服务器需要rtcp保活，有些需要发送信令保活; rtcp与rtsp信令轮流心跳，该特性用于兼容issue:#642  [AUTO-TRANSLATED:a36070c5]
    // Some RTSP servers require RTCP keep-alive, some require sending signaling keep-alive; RTCP and RTSP signaling alternate heartbeat, this feature is used to be compatible with issue:#642
    auto &rtcp_flag = _send_rtcp[track_idx];
    ticker.resetTime();

    switch ((BeatType)_beat_type) {
        case BeatType::cmd: rtcp_flag = false; break;
        case BeatType::rtcp: rtcp_flag = true; break;
        case BeatType::both:
        default: rtcp_flag = !rtcp_flag; break;
    }

    // 发送信令保活  [AUTO-TRANSLATED:0ef0747e]
    // Send signaling keep-alive
    if (!rtcp_flag) {
        if (track_idx == 0) {
            // 两个track无需同时触发发送信令保活  [AUTO-TRANSLATED:7dde4aec]
            // Two tracks do not need to trigger sending signaling keep-alive at the same time
            sendKeepAlive();
        }
        return;
    }

    // 发送rtcp  [AUTO-TRANSLATED:5c7aad87]
    // Send RTCP
    static auto send_rtcp = [](RtspPlayer *thiz, int index, Buffer::Ptr ptr) {
        if (thiz->_rtp_type == Rtsp::RTP_TCP) {
            auto &track = thiz->_sdp_track[index];
            thiz->send(makeRtpOverTcpPrefix((uint16_t)(ptr->size()), track->_interleaved + 1));
            thiz->send(std::move(ptr));
        } else {
            thiz->_rtcp_sock[index]->send(std::move(ptr));
        }
    };

    auto ssrc = rtp->getSSRC();
    auto rtcp = rtcp_ctx->createRtcpRR(ssrc + 1, ssrc);
    auto rtcp_sdes = RtcpSdes::create({ kServerName });
    rtcp_sdes->chunks.type = (uint8_t)SdesType::RTCP_SDES_CNAME;
    rtcp_sdes->chunks.ssrc = htonl(ssrc);
    send_rtcp(this, track_idx, std::move(rtcp));
    send_rtcp(this, track_idx, RtcpHeader::toBuffer(rtcp_sdes));
}

void RtspPlayer::onPlayResult_l(const SockException &ex, bool handshake_done) {
    if (ex.getErrCode() == Err_shutdown) {
        // 主动shutdown的，不触发回调  [AUTO-TRANSLATED:21f9c396]
        // Active shutdown, do not trigger callback
        return;
    }

    WarnL << ex.getErrCode() << " " << ex.what();
    _playing = !ex;
    if (!handshake_done) {
        // 开始播放阶段  [AUTO-TRANSLATED:7ef385fc]
        // Start playback stage
        _play_check_timer.reset();
        onPlayResult(ex);
        // 是否为性能测试模式  [AUTO-TRANSLATED:871a0e65]
        // Whether it is performance test mode
        _benchmark_mode = (*this)[Client::kBenchmarkMode].as<int>();
    } else if (ex) {
        // 播放成功后异常断开回调  [AUTO-TRANSLATED:3fe28e4f]
        // Callback for abnormal disconnection after successful playback
        onShutdown(ex);
    } else {
        // 恢复播放  [AUTO-TRANSLATED:7a99afd6]
        // Resume playback
        onResume();
    }

    if (!ex) {
        // 播放成功，恢复rtp接收超时定时器  [AUTO-TRANSLATED:0ebefcb5]
        // Playback successful, restore RTP receive timeout timer
        _rtp_recv_ticker.resetTime();
        auto timeoutMS = (*this)[Client::kMediaTimeoutMS].as<uint64_t>();
        weak_ptr<RtspPlayer> weakSelf = static_pointer_cast<RtspPlayer>(shared_from_this());
        auto lam = [weakSelf, timeoutMS]() {
            auto strongSelf = weakSelf.lock();
            if (!strongSelf) {
                return false;
            }
            if (strongSelf->_rtp_recv_ticker.elapsedTime() > timeoutMS) {
                // 接收rtp媒体数据包超时  [AUTO-TRANSLATED:601b8c0c]
                // Receive RTP media data packet timeout
                strongSelf->onPlayResult_l(SockException(Err_timeout, "receive rtp timeout"), true);
                return false;
            }
            return true;
        };
        // 创建rtp数据接收超时检测定时器  [AUTO-TRANSLATED:edbffc19]
        // Create RTP data receive timeout detection timer
        _rtp_check_timer = std::make_shared<Timer>(timeoutMS / 2000.0f, std::move(lam), getPoller());
    } else {
        sendTeardown();
    }
}

int RtspPlayer::getTrackIndexByPT(int pt) const {
    for (size_t i = 0; i < _sdp_track.size(); ++i) {
        if (_sdp_track[i]->_pt == pt) {
            return i;
        }
    }
    if (_sdp_track.size() == 1) {
        return 0;
    }
    if (!_warned_unknown_pt) {
        _warned_unknown_pt = true;
        WarnL << "no such track with pt:" << pt << ", url=" << _play_url;
    }
    return -1;
}

int RtspPlayer::getTrackIndexByInterleaved(int interleaved) const {
    for (size_t i = 0; i < _sdp_track.size(); ++i) {
        if (_sdp_track[i]->_interleaved == interleaved) {
            return i;
        }
    }
    if (_sdp_track.size() == 1) {
        return 0;
    }
    if (!_warned_unknown_interleaved) {
        _warned_unknown_interleaved = true;
        WarnL << "no such track with interleaved:" << interleaved << ", url=" << _play_url;
    }
    return -1;
}

int RtspPlayer::getTrackIndexByTrackType(TrackType track_type) const {
    for (size_t i = 0; i < _sdp_track.size(); ++i) {
        if (_sdp_track[i]->_type == track_type) {
            return i;
        }
    }
    if (_sdp_track.size() == 1) {
        return 0;
    }
    throw SockException(Err_other, StrPrinter << "no such track with type:" << getTrackString(track_type));
}

size_t RtspPlayer::getRecvSpeed() {
    size_t ret = TcpClient::getRecvSpeed();
    for (auto &rtp : _rtp_sock) {
        if (rtp) {
            ret += rtp->getRecvSpeed();
        }
    }
    for (auto &rtcp : _rtcp_sock) {
        if (rtcp) {
            ret += rtcp->getRecvSpeed();
        }
    }
    return ret;
}

size_t RtspPlayer::getRecvTotalBytes() {
    size_t ret = TcpClient::getRecvTotalBytes();
    for (auto &rtp : _rtp_sock) {
        if (rtp) {
            ret += rtp->getRecvTotalBytes();
        }
    }
    for (auto &rtcp : _rtcp_sock) {
        if (rtcp) {
            ret += rtcp->getRecvTotalBytes();
        }
    }
    return ret;
}

///////////////////////////////////////////////////
// RtspPlayerImp
float RtspPlayerImp::getDuration() const {
    return _demuxer ? _demuxer->getDuration() : 0;
}

void RtspPlayerImp::onPlayResult(const toolkit::SockException &ex) {
    if (!(*this)[Client::kWaitTrackReady].as<bool>() || ex) {
        Super::onPlayResult(ex);
        return;
    }
}

void RtspPlayerImp::addTrackCompleted() {
    if ((*this)[Client::kWaitTrackReady].as<bool>()) {
        Super::onPlayResult(toolkit::SockException(toolkit::Err_success, "play success"));
    }
}

std::vector<Track::Ptr> RtspPlayerImp::getTracks(bool ready /*= true*/) const {
    return _demuxer ? _demuxer->getTracks(ready) : Super::getTracks(ready);
}

bool RtspPlayerImp::onCheckSDP(const std::string &sdp) {
    _rtsp_media_src = std::dynamic_pointer_cast<RtspMediaSource>(_media_src);
    if (_rtsp_media_src) {
        _rtsp_media_src->setSdp(sdp);
    }
    _demuxer = std::make_shared<RtspDemuxer>();
    _demuxer->setTrackListener(this, (*this)[Client::kWaitTrackReady].as<bool>());
    _demuxer->loadSdp(sdp);
    return true;
}

void RtspPlayerImp::onRecvRTP(RtpPacket::Ptr rtp, const SdpTrack::Ptr &track) {
    // rtp解复用时可以判断是否为关键帧起始位置  [AUTO-TRANSLATED:fb7d9b6e]
    // When demultiplexing RTP, it can be determined whether it is the starting position of the key frame
    auto key_pos = _demuxer->inputRtp(rtp);
    if (_rtsp_media_src) {
        _rtsp_media_src->onWrite(std::move(rtp), key_pos);
    }
}

} /* namespace mediakit */
