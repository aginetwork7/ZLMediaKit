/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_EXTPLAYBACKPROXY_H
#define ZLMEDIAKIT_EXTPLAYBACKPROXY_H

#include <string>
#include "PlayerProxy.h"

namespace mediakit {

class RtspPlayer;

// 外接回放代理：拉一路外部设备的 RTSP 回放（打码用），并支持 seek / 暂停 / 倍速。addStreamProxy 带 ext_playback_begin 时创建：
// - ext_playback_begin / ext_playback_end：开始播放的时刻、窗口终点（Unix 秒）
// - ext_playback_origin：时间轴起点（Unix 秒，默认等于 begin）；seek 的位置是距它的毫秒数，与拉流端的 npt 同一时间轴
// - ext_playback_range：源怎么定位，clock（Range: clock= 绝对时间，默认）或 npt（相对源地址里的起点 begin）
// 每次源确认了新位置（首次播放、seek、恢复）就广播 kBroadcastExtPlaybackPositioned，打码流据此丢掉旧位置的帧并对齐绝对时间。
// External playback proxy: pulls an external device's RTSP playback (for masking) with seek / pause / speed. Created
// by addStreamProxy when ext_playback_begin is given:
// - ext_playback_begin / ext_playback_end: where playback starts and the window end (Unix seconds)
// - ext_playback_origin: timeline origin (Unix seconds, defaults to begin); seek positions are ms from it, the
//   puller's npt timeline
// - ext_playback_range: how the source is positioned, clock (Range: clock= absolute time, default) or npt (from
//   the start in the source URL, begin)
// Each time the source confirms a position (first play, seek, resume) kBroadcastExtPlaybackPositioned is emitted;
// the masked stream drops frames of the old position and aligns its absolute time with it.
class ExtPlaybackProxy : public PlayerProxy {
public:
    using Ptr = std::shared_ptr<ExtPlaybackProxy>;

    // 监听者签名 / Listener signature: (const std::string &stream_key, const uint64_t &position_ms)
    // stream_key 为 vhost/app/stream，position_ms 为绝对时间（Unix 毫秒）/ position_ms is absolute (Unix ms)
    static const std::string kBroadcastExtPlaybackPositioned;

    // addStreamProxy 的参数是否要求外接回放 / Whether addStreamProxy args ask for an external playback
    static bool requested(const toolkit::mINI &args);
    // 按流找外接回放代理（vhost/app/stream），没有时为 nullptr / The proxy publishing stream key, nullptr if none
    static Ptr find(const std::string &stream_key);

    ExtPlaybackProxy(const MediaTuple &tuple, const ProtocolOption &option, int retry_count = 0);
    ~ExtPlaybackProxy() override;

    void play(const std::string &url) override;

    uint64_t originMS() const { return _origin_ms; }
    uint64_t beginMS() const { return _begin_ms; }
    uint64_t endMS() const { return _end_ms; }

private:
    bool seekTo(MediaSource &sender, uint32_t stamp) override;
    bool pause(MediaSource &sender, bool pause) override;
    bool speed(MediaSource &sender, float speed) override;

    std::shared_ptr<RtspPlayer> rtspPlayer() const;

private:
    std::string _key;
    uint64_t _origin_ms = 0;
    uint64_t _begin_ms = 0;
    uint64_t _end_ms = 0;
};

} // namespace mediakit

#endif // ZLMEDIAKIT_EXTPLAYBACKPROXY_H
