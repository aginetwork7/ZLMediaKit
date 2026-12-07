/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "ExtPlaybackProxy.h"
#include <mutex>
#include <unordered_map>
#include "Rtsp/RtspPlayer.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

const string ExtPlaybackProxy::kBroadcastExtPlaybackPositioned = "kBroadcastExtPlaybackPositioned";

static mutex s_mtx;
static unordered_map<string, weak_ptr<ExtPlaybackProxy>> s_proxies;

bool ExtPlaybackProxy::requested(const mINI &args) {
    auto it = args.find("ext_playback_begin");
    return it != args.end() && it->second.as<uint64_t>() > 0;
}

ExtPlaybackProxy::Ptr ExtPlaybackProxy::find(const string &stream_key) {
    lock_guard<mutex> lck(s_mtx);
    auto it = s_proxies.find(stream_key);
    return it == s_proxies.end() ? nullptr : it->second.lock();
}

ExtPlaybackProxy::ExtPlaybackProxy(const MediaTuple &tuple, const ProtocolOption &option, int retry_count)
    : PlayerProxy(tuple, option, retry_count), _key(tuple.shortUrl()) {}

ExtPlaybackProxy::~ExtPlaybackProxy() {
    lock_guard<mutex> lck(s_mtx);
    auto it = s_proxies.find(_key);
    if (it != s_proxies.end() && it->second.expired()) {
        s_proxies.erase(it);
    }
}

void ExtPlaybackProxy::play(const string &url) {
    _begin_ms = (*this)["ext_playback_begin"].as<uint64_t>() * 1000;
    _origin_ms = (*this)["ext_playback_origin"].as<uint64_t>() * 1000;
    if (!_origin_ms || _origin_ms > _begin_ms) {
        _origin_ms = _begin_ms;
    }
    _end_ms = (*this)["ext_playback_end"].as<uint64_t>() * 1000;
    {
        lock_guard<mutex> lck(s_mtx);
        s_proxies[_key] = static_pointer_cast<ExtPlaybackProxy>(shared_from_this());
    }
    weak_ptr<ExtPlaybackProxy> weak_self = static_pointer_cast<ExtPlaybackProxy>(shared_from_this());
    // 源确认了新位置（seek / 恢复成功）/ The source confirmed a new position (seek / resume succeeded)
    setOnResume([weak_self]() {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
        auto rtsp = strong_self->rtspPlayer();
        if (!rtsp) {
            return;
        }
        // 参数类型与监听者完全一致（const 左值引用）/ Argument types match the listeners exactly (const lvalue refs)
        const string &key = strong_self->_key;
        const uint64_t position_ms = strong_self->_origin_ms + rtsp->getExtPositionMS();
        InfoL << "ext playback positioned: " << key << " at " << position_ms;
        NoticeCenter::Instance().emitEvent(kBroadcastExtPlaybackPositioned, key, position_ms);
    });
    PlayerProxy::play(url);
}

shared_ptr<RtspPlayer> ExtPlaybackProxy::rtspPlayer() const {
    auto rtsp = dynamic_pointer_cast<RtspPlayer>(getDelegate());
    return rtsp && rtsp->isExtPlayback() ? rtsp : nullptr;
}

bool ExtPlaybackProxy::seekTo(MediaSource &sender, uint32_t stamp) {
    auto rtsp = rtspPlayer();
    if (!rtsp) {
        return false;
    }
    if (_end_ms && _origin_ms + stamp >= _end_ms) {
        WarnL << "ext playback seek beyond the window: " << _key << " position " << stamp;
        return false;
    }
    weak_ptr<RtspPlayer> weak_rtsp = rtsp;
    getPoller()->async([weak_rtsp, stamp]() {
        if (auto strong_rtsp = weak_rtsp.lock()) {
            strong_rtsp->seekToPosition(stamp);
        }
    }, false);
    return true;
}

bool ExtPlaybackProxy::pause(MediaSource &sender, bool pause) {
    auto rtsp = rtspPlayer();
    if (!rtsp) {
        return false;
    }
    weak_ptr<RtspPlayer> weak_rtsp = rtsp;
    getPoller()->async([weak_rtsp, pause]() {
        if (auto strong_rtsp = weak_rtsp.lock()) {
            strong_rtsp->pause(pause);
        }
    }, false);
    return true;
}

bool ExtPlaybackProxy::speed(MediaSource &sender, float speed) {
    auto rtsp = rtspPlayer();
    if (!rtsp || speed <= 0) {
        return false;
    }
    weak_ptr<RtspPlayer> weak_rtsp = rtsp;
    getPoller()->async([weak_rtsp, speed]() {
        if (auto strong_rtsp = weak_rtsp.lock()) {
            strong_rtsp->speed(speed);
        }
    }, false);
    return true;
}

} // namespace mediakit
