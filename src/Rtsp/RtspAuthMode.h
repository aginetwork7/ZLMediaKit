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
// Trust boundary: off lets anyone who reaches the RTSP port play every stream,
// live and replay. Use it only where that is accepted (for example a device whose
// RTSP port only its own LAN can reach).
// ZLM_RTSP_AUTH_MODE（环境变量）决定 RTSP 播放是否要求账号：
//   on（默认，未设置或为空时也是）：与之前一样，用 rtsp.authFile 的账号（Digest），authFile 为空时由 on_rtsp_realm hook 决定。
//   off：任何来源的 RTSP 播放都不要账号，转而走通用的 on_play hook，与上游未开 RTSP 鉴权时一致。
// 其他取值启动失败。推流（ANNOUNCE）不受影响。
// off 时能连到 RTSP 端口的人都能播放所有流（实时和回放），只在接受这一点的场合使用。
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

// Reads ZLM_RTSP_AUTH_MODE for every later RTSP session; call once at startup,
// before the RTSP servers start. Throws std::invalid_argument for an invalid value.
// Only the MediaServer binary calls it (server/main.cpp). Other hosts, such as
// the C API's mk_rtsp_server_start, do not read the variable and stay on "on"
// unless they call this themselves.
void loadRtspAuthMode();

} // namespace mediakit

#endif // ZLMEDIAKIT_RTSP_AUTH_MODE_H
