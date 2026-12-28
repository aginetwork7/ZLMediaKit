/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_RTSP_AUTH_MODE_H
#define ZLMEDIAKIT_RTSP_AUTH_MODE_H

#include <stdexcept>
#include <string>

namespace mediakit {

// ZLM_RTSP_AUTH_MODE (environment) selects whether RTSP players must log in:
//   on (default, also when unset or empty): as before, the rtsp.authFile account
//     (Digest), or the on_rtsp_realm hook when authFile is empty.
//   off: no RTSP player is asked for an account, from any address; playing falls
//     through to the generic on_play hook, as upstream does without RTSP auth.
// Any other value is rejected (startup fails). Publishing (ANNOUNCE) is not affected.
// off also makes WebRTC play and talk refuse unmasked streams of kMaskedOnlyApp. WebRTC never asks for an account,
// and on does not restrict it.
// Trust boundary: off lets anyone who reaches the RTSP port play every stream,
// live and replay, except that streams of kMaskedOnlyApp play masked only. Use it only where that is accepted (for example a device whose
// RTSP port only its own LAN can reach).
// ZLM_RTSP_AUTH_MODE（环境变量）决定 RTSP 播放是否要求账号：
//   on（默认，未设置或为空时也是）：与之前一样，用 rtsp.authFile 的账号（Digest），authFile 为空时由 on_rtsp_realm hook 决定。
//   off：任何来源的 RTSP 播放都不要账号，转而走通用的 on_play hook，与上游未开 RTSP 鉴权时一致。
// 其他取值启动失败。推流（ANNOUNCE）不受影响。
// off 时 WebRTC 播放和对讲也拒绝 kMaskedOnlyApp 下没打码的流。WebRTC 一直不要账号，on 不限制它。
// off 时能连到 RTSP 端口的人都能播放所有流（实时和回放），只有 kMaskedOnlyApp 下的流只能播打码的；只在接受这一点的场合使用。
enum class RtspAuthMode { On, Off };

inline RtspAuthMode parseRtspAuthMode(const char *value) {
    std::string mode = value ? value : "";
    if (mode.empty() || mode == "on") {
        return RtspAuthMode::On;
    }
    if (mode == "off") {
        return RtspAuthMode::Off;
    }
    throw std::invalid_argument("ZLM_RTSP_AUTH_MODE must be on or off, got '" + mode + "'");
}

// The mode before loadRtspAuthMode() runs, and when the variable is unset: the upstream behavior.
// loadRtspAuthMode() 之前、以及未设置变量时的模式：与上游一致。
constexpr RtspAuthMode kDefaultRtspAuthMode = RtspAuthMode::On;

// Whether DESCRIBE asks the player for the RTSP account (rtsp.authFile or on_rtsp_realm).
// Off goes straight to on_play.
// DESCRIBE 是否要求 RTSP 账号（rtsp.authFile 或 on_rtsp_realm）；off 时直接走 on_play。
inline bool rtspDescribeAsksAccount(RtspAuthMode mode) {
    return mode != RtspAuthMode::Off;
}

// App of the streams pulled from external devices (tinynvr's media.zlm.ext_app, same default). They must
// only be shown masked. With accounts, tinynvr hands out one limited to masked streams (app_users, mask_only);
// without accounts nothing carries that limit, so the session itself applies it.
// 外接设备的流所在的 app（tinynvr 的 media.zlm.ext_app，默认值相同），只能播打码的。要账号时靠 tinynvr 给的
// 专用账号限制（app_users 的 mask_only）；不要账号时没有东西带这个限制，由会话自己检查。
// Keep tinynvr's ext_app at this value with off. / off 时 tinynvr 的 ext_app 要保持这个值。
constexpr const char *kMaskedOnlyApp = "ext";

// Whether playing app is refused, at DESCRIBE and for WebRTC play and talk, which use the RTSP source
// without an account in either mode. masked_request is MaskRequest::parse(params).enabled.
// 是否拒绝播放 app 下的流，用于 DESCRIBE 以及 WebRTC 播放和对讲（用的也是 RTSP 源，两种模式下都不要账号）；
// masked_request 即 MaskRequest::parse(params).enabled。
inline bool rtspRefusesUnmasked(RtspAuthMode mode, const std::string &app, bool masked_request) {
    return mode == RtspAuthMode::Off && app == kMaskedOnlyApp && !masked_request;
}

// Reads ZLM_RTSP_AUTH_MODE for every later RTSP session; call once at startup,
// before the RTSP servers start. Throws std::invalid_argument for an invalid value.
// Only the MediaServer binary calls it (server/main.cpp). Other hosts, such as
// the C API's mk_rtsp_server_start, do not read the variable and stay on "on"
// unless they call this themselves.
void loadRtspAuthMode();

// The mode loadRtspAuthMode() read; kDefaultRtspAuthMode before it runs. / loadRtspAuthMode() 读到的模式，之前为默认值。
RtspAuthMode rtspAuthMode();

} // namespace mediakit

#endif // ZLMEDIAKIT_RTSP_AUTH_MODE_H
