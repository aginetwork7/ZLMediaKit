/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_API_AUTH_H
#define ZLMEDIAKIT_API_AUTH_H

#include <stdexcept>
#include <string>

namespace mediakit {

// ZLM_API_AUTH_MODE (environment) selects when the HTTP API asks for the secret:
//   on (default, also when unset or empty): always (cookie login or secret), as upstream.
//   loopback: a caller whose socket peer is a loopback address (127.0.0.0/8, ::1) is let
//     through without it; every other caller still needs it.
//   off: no caller needs it (development only; logged as a warning at startup).
// Any other value is rejected (startup fails). The ip whitelist (http.allow_ip_range)
// applies in every mode.
// Trust boundary: loopback trusts every process on the host, not only the ai-box gateway
// (other host-network containers, any same-host reverse proxy, anything that can be made
// to send a local request). Enable it only where the gateway, which logs its own users in,
// is the only thing that forwards remote requests to ZLMediaKit over loopback.
// The gateway must also stop cross-site requests: with the secret skipped, its session alone
// authorizes every API, and the APIs accept GET. ai-box's gateway uses a SameSite=Strict session
// cookie and lets only admins reach /index/api/; requests from pages on other ports of the same
// device are not covered by this; see ai-box design item S20.
// ZLM_API_AUTH_MODE（环境变量）决定 HTTP API 何时要求 secret：
//   on（默认，未设置或为空时也是）：始终要求（cookie 登录或 secret），与上游一致。
//   loopback：socket 对端是回环地址（127.0.0.0/8、::1）时免 secret，其他来源照旧要求。
//   off：所有来源都不要 secret（只用于开发，启动时打警告）。
// 其他取值启动失败。三种模式下 ip 白名单（http.allow_ip_range）都照常生效。loopback 信任本机所有进程（host 网络的容器、本机的反向代理等），
// 只在唯一经回环转发远程请求的是自带登录的 ai-box 网关时开启。
// 网关还必须自己防跨站：免 secret 后只靠网关会话就能调所有接口，而接口接受 GET。ai-box 网关的会话 cookie
// 是 SameSite=Strict，/index/api/ 只放管理员；同一设备其他端口上的页面见 ai-box 设计文档 S20。
enum class ApiAuthMode { On, Loopback, Off };

inline ApiAuthMode parseApiAuthMode(const char *value) {
    std::string mode = value ? value : "";
    if (mode.empty() || mode == "on") {
        return ApiAuthMode::On;
    }
    if (mode == "loopback") {
        return ApiAuthMode::Loopback;
    }
    if (mode == "off") {
        return ApiAuthMode::Off;
    }
    throw std::invalid_argument("ZLM_API_AUTH_MODE must be on, loopback or off, got '" + mode + "'");
}

// ip is the socket's own peer address as text; IPv4-mapped IPv6 loopback counts too.
inline bool isLoopbackPeer(const std::string &ip) {
    return ip.rfind("127.", 0) == 0 || ip == "::1" || ip.rfind("::ffff:127.", 0) == 0;
}

// Whether check_secret lets the caller through without the secret (after the ip whitelist).
// socket_peer_ip must be the socket's own peer address, never the http.forwarded_ip_header
// value, which any client can send.
// check_secret 是否对该请求免 secret（ip 白名单之后）。socket_peer_ip 必须是 socket 的原始对端地址，
// 不能是 http.forwarded_ip_header 的值（客户端可以伪造）。
inline bool apiSecretExempt(ApiAuthMode mode, const std::string &socket_peer_ip) {
    switch (mode) {
    case ApiAuthMode::Off: return true;
    case ApiAuthMode::Loopback: return isLoopbackPeer(socket_peer_ip);
    default: return false;
    }
}

} // namespace mediakit

#endif // ZLMEDIAKIT_API_AUTH_H
