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
#include <cmath>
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

uint32_t ExtPlaybackProxy::controlTimeoutMS() const {
    auto &opts = static_cast<const toolkit::mINI &>(*this);
    auto it = opts.find(Client::kTimeoutMS);
    auto timeout_ms = it == opts.end() ? 0 : it->second.as<int>();
    return timeout_ms > 0 ? timeout_ms : kExtControlTimeoutMS;
}

shared_ptr<RtspPlayer> ExtPlaybackProxy::rtspPlayer() const {
    // 断开后等重连期间 delegate 还是旧的、已断开的播放器，新播放器握手期间也还不能发控制：都按"源不在播放"处理
    // While waiting to reconnect the delegate is still the old, disconnected player, and a new player cannot take
    // controls during its handshake either: both count as "the source is not playing"
    auto rtsp = dynamic_pointer_cast<RtspPlayer>(getDelegate());
    return rtsp && rtsp->isExtPlayback() && rtsp->isPlaying() ? rtsp : nullptr;
}

// seek / 暂停 / 倍速在会话线程上被调用，转到代理的 poller 上执行；结果由源确认（seek）或失败时结束拉流（见 RtspPlayer）
// seek / pause / speed are called on the session's thread and run on the proxy's poller; the source confirms them
// (seek) or a failure ends the pull (see RtspPlayer)
bool ExtPlaybackProxy::seekTo(MediaSource &sender, uint32_t stamp) {
    // npt 只能从源地址里的起点（begin）往后定位：早于它的位置源到不了，按超出窗口拒绝
    // npt can only position from the start in the source URL (begin) onwards: an earlier position cannot be reached,
    // so it is refused like one past the window
    if ((_window.end_ms && _window.origin_ms + stamp >= _window.end_ms) ||
        (!_window.clock && _window.origin_ms + stamp < _window.begin_ms)) {
        WarnL << "ext playback seek beyond the window: " << _key << " position " << stamp;
        return false;
    }
    forward(sender, "seek", true, [stamp](RtspPlayer &player) {
        player.extSeekTo(stamp);
        return true;
    });
    return true;
}

bool ExtPlaybackProxy::pause(MediaSource &sender, bool pause) {
    // 没暂停时的恢复不改变什么，送不到也无妨 / A resume while not paused changes nothing, dropping it is harmless
    forward(sender, "pause", pause, [pause](RtspPlayer &player) {
        // 没暂停时的“恢复”什么也不发（拉流端每次 PLAY 都会带一次）/ A resume while not paused sends nothing (every PLAY of the puller brings one)
        bool sends = pause || player.isExtPaused();
        player.pause(pause);
        return sends;
    });
    return true;
}

bool ExtPlaybackProxy::speed(MediaSource &sender, float speed) {
    if (!std::isfinite(speed) || speed <= 0) {
        return false;
    }
    // 倍速没变就不是一个要送达的控制：源在重连时也不结束拉流 / An unchanged speed is no control to deliver: it does
    // not end the pull while the source reconnects either
    bool changes = _speed.exchange(speed) != speed;
    forward(sender, "speed", changes, [speed](RtspPlayer &player) {
        // 倍速没变时不发控制，也不关掉重拉 / An unchanged speed sends no control and keeps re-pulling enabled
        bool sends = player.isExtSpeedChange(speed);
        player.speed(speed);
        return sends;
    });
    return true;
}

void ExtPlaybackProxy::forward(MediaSource &sender, const char *what, bool must_deliver, function<bool(RtspPlayer &player)> op) {
    weak_ptr<ExtPlaybackProxy> weak_self = static_pointer_cast<ExtPlaybackProxy>(shared_from_this());
    string name = what;
    getPoller()->async([weak_self, name, must_deliver, op]() {
        auto strong_self = weak_self.lock();
        if (!strong_self || strong_self->pullEnded()) {
            // 拉流已经结束：之后的控制什么也不做 / The pull has ended: later controls do nothing
            return;
        }
        auto rtsp = strong_self->rtspPlayer();
        if (!rtsp) {
            if (!must_deliver) {
                return;
            }
            // 正在重连，控制送不到：倍速、暂停没有确认，打码流不会自己关，所以结束拉流（打码流随之关闭），不让两边对不上
            // Reconnecting, the control cannot be delivered: speed and pause are not confirmed, so the masked stream
            // would not close by itself. End the pull (the masked stream closes with it) instead of letting them disagree
            WarnL << "ext playback " << name << " dropped, the source is not playing, ending the pull: " << strong_self->_key;
            // 源流对象可能已随断开被释放，不靠它关闭 / The source object may be gone with the disconnect: not needed
            strong_self->endPull(SockException(Err_other, "ext playback " + name + " while the source is not playing"));
            return;
        }
        if (op(*rtsp)) {
            strong_self->disableRetry();
        }
    }, false);
}

} // namespace mediakit
