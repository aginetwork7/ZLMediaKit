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
    return ExtPlaybackWindow::parse(args).valid();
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
    _window = ExtPlaybackWindow::parse(*this);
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
        const uint64_t position_ms = strong_self->_window.origin_ms + rtsp->getExtPositionMS();
        InfoL << "ext playback positioned: " << key << " at " << position_ms;
        NoticeCenter::Instance().emitEvent(kBroadcastExtPlaybackPositioned, key, position_ms);
    });
    PlayerProxy::play(url);
}

shared_ptr<RtspPlayer> ExtPlaybackProxy::rtspPlayer() const {
    auto rtsp = dynamic_pointer_cast<RtspPlayer>(getDelegate());
    return rtsp && rtsp->isExtPlayback() ? rtsp : nullptr;
}

// seek / 暂停 / 倍速在会话线程上被调用，转到代理的 poller 上执行；结果由源确认（seek）或失败时结束拉流（见 RtspPlayer）
// seek / pause / speed are called on the session's thread and run on the proxy's poller; the source confirms them
// (seek) or a failure ends the pull (see RtspPlayer)
bool ExtPlaybackProxy::seekTo(MediaSource &sender, uint32_t stamp) {
    if (_window.end_ms && _window.origin_ms + stamp >= _window.end_ms) {
        WarnL << "ext playback seek beyond the window: " << _key << " position " << stamp;
        return false;
    }
    forward("seek", [stamp](RtspPlayer &player) {
        player.extSeekTo(stamp);
        return true;
    });
    return true;
}

bool ExtPlaybackProxy::pause(MediaSource &sender, bool pause) {
    forward("pause", [pause](RtspPlayer &player) {
        // 没暂停时的“恢复”什么也不发（拉流端每次 PLAY 都会带一次）/ A resume while not paused sends nothing (every PLAY of the puller brings one)
        bool sends = pause || player.isExtPaused();
        player.pause(pause);
        return sends;
    });
    return true;
}

bool ExtPlaybackProxy::speed(MediaSource &sender, float speed) {
    if (speed <= 0) {
        return false;
    }
    forward("speed", [speed](RtspPlayer &player) {
        // 倍速没变时不发控制，也不关掉重拉 / An unchanged speed sends no control and keeps re-pulling enabled
        bool sends = player.isExtSpeedChange(speed);
        player.speed(speed);
        return sends;
    });
    return true;
}

void ExtPlaybackProxy::forward(const char *what, function<bool(RtspPlayer &player)> op) {
    weak_ptr<ExtPlaybackProxy> weak_self = static_pointer_cast<ExtPlaybackProxy>(shared_from_this());
    string name = what;
    getPoller()->async([weak_self, name, op]() {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
        auto rtsp = strong_self->rtspPlayer();
        if (!rtsp) {
            // 正在重连：打码流等不到确认会自行关闭 / Reconnecting: the masked stream closes itself when no confirmation comes
            WarnL << "ext playback " << name << " dropped, the source is not playing: " << strong_self->_key;
            return;
        }
        if (op(*rtsp)) {
            strong_self->disableRetry();
        }
    }, false);
}

} // namespace mediakit
