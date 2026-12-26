/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTC_METERING_H
#define ZLMEDIAKIT_WEBRTC_METERING_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include "Poller/EventPoller.h"

namespace mediakit {

// 计量配置项目  Metering configuration
namespace Metering {
// 是否输出 WebRTC 流量计量  Whether to write the WebRTC traffic metering log
extern const std::string kEnable;
// 定时输出间隔，单位秒  Interval of the periodic output, in seconds
extern const std::string kIntervalSec;
// 计量文件保留天数  Days the metering files are kept
extern const std::string kRetentionDays;
} // namespace Metering

// Metering state of one WebRTC connection, kept on the connection (WebRtcTransport::getMeteringState).
// The metering poller, the connection's own thread and WebRtcMetering::stop() use it, under mtx.
struct WebRtcMeteringState {
    std::mutex mtx;
    // Set the first time the connection's device is known: a viewer's device_id is the stream of the
    // WHIP publisher it plays from and source_id is the played stream; a publisher's device_id is its own
    // stream. Every later line keeps them, so a viewer keeps its device after the publisher leaves.
    bool attributed = false;
    std::string device_id;
    std::string source_id;
    // Counters of the last line written.
    uint64_t reported_send_bytes = 0;
    uint64_t reported_recv_bytes = 0;
    // Set when the final line is taken (by onClosed, onDestroyed or stop); nothing is written for the
    // connection after it.
    bool finalized = false;
};

// One metering line: the cumulative counters of a connection.
struct WebRtcMeteringRecord {
    std::string conn_id;
    uint64_t create_time = 0;
    std::string session_type;
    std::string app;
    std::string stream;
    std::string device_id;
    std::string source_id;
    uint64_t send_bytes = 0;
    uint64_t recv_bytes = 0;
    bool final = false;
    // Only in the final line: why the connection closed.
    std::string reason;

    // The line without the trailing '\n': a JSON object with the fields in protocol order (reason only
    // when final). ts is now_ms as RFC3339 UTC with milliseconds.
    std::string toJson(const std::string &zlm_host, uint64_t now_ms) const;
};

// Appends lines to <dir>/metering-YYYYMMDD.log, a file per UTC day of the write, and deletes the
// files of expired days. Each line is written with a single write() to an O_APPEND fd, so a reader
// never sees half a line from a successful write; a failed write (such as on a full disk) is logged and
// its partial line removed. Not thread safe: WebRtcMetering uses it on its own poller only.
class MeteringLogWriter {
public:
    // Returns the current time in milliseconds since the epoch; tests inject their own.
    using Clock = std::function<uint64_t()>;

    // dir ends with '/' and is created on the first write.
    MeteringLogWriter(std::string dir, Clock clock = nullptr);
    ~MeteringLogWriter();

    uint64_t now() const;
    // Writes line + '\n' to the file of now_ms's UTC day. Returns false on error.
    bool write(const std::string &line, uint64_t now_ms);
    // Deletes the metering-YYYYMMDD.log files of the days before (today - retention_days), so today and
    // the retention_days days before it are kept; 0 keeps every file. Other files are left alone.
    void removeExpired(uint64_t now_ms, uint32_t retention_days);
    // Closes the current file if it was deleted or moved, so the next write creates it again.
    void checkFile();

    const std::string &dir() const { return _dir; }
    // metering-YYYYMMDD.log of now_ms's UTC day.
    static std::string fileName(uint64_t now_ms);
    // RFC3339 UTC with milliseconds, such as 2026-12-23T03:29:31.123Z.
    static std::string formatTime(uint64_t now_ms);

private:
    bool open(uint64_t day);
    void close();
    void logError(const std::string &msg);

private:
    std::string _dir;
    Clock _clock;
    int _fd = -1;
    std::string _path;
    // UTC day (days since the epoch) of the open file.
    uint64_t _day = 0;
    // Size of the open file; a failed write is truncated back to it.
    uint64_t _size = 0;
    uint64_t _last_error_ms = 0;
    size_t _suppressed_errors = 0;
};

class WebRtcTransportImp;

// Writes the cumulative send/recv bytes of the WebRTC connections our SFU uses to the metering log:
// WHEP players (whep_player) and WHIP single-stream and batch publishers (whip_publisher,
// whip_batch_publisher). Every other connection, such as a /index/api/webrtc or websocket player and
// the connections ZLM opens itself as a client (WebRtcProxyPlayer, WebRtcProxyPusher), gets no line.
// A line is written every metering.intervalSec seconds for each connection whose counters changed, and
// a final line when the connection closes or the server exits normally. Only reads the existing
// counters; the send and receive paths are untouched.
class WebRtcMetering {
public:
    static WebRtcMetering &Instance();

    // Starts the periodic output into <log_dir>/metering/. Without it nothing is written.
    void start(const std::string &log_dir);
    // Writes the final line, with reason "server shutdown", of every metered connection that has none
    // yet, after the final lines already queued by onClosed, then stops all output: no line is written
    // after it returns. Called once on a normal exit (SIGINT/SIGTERM) before the connections are destroyed;
    // blocks until the lines are written.
    void stop();
    // WebRtcTransportImp::onCreate: the connection is tracked until onDestroyed, so that stop() also
    // reaches a connection whose last reference is being released.
    void onCreated(WebRtcTransportImp &transport);
    // The connection is up: looks up its device now, so that a short session, or a viewer whose
    // publisher leaves first, keeps device_id.
    void onConnected(const std::shared_ptr<WebRtcTransportImp> &transport);
    // The connection closed: queues its final line with the reason. Only the first of onClosed,
    // onDestroyed and stop() takes the final line. Safe on any thread.
    void onClosed(WebRtcTransportImp &transport, const std::string &reason);
    // WebRtcTransportImp::onDestory: queues the final line of a connection destroyed without onClosed,
    // and stops tracking it.
    void onDestroyed(WebRtcTransportImp &transport);

private:
    WebRtcMetering() = default;
    uint64_t onTick();
    // Takes the final line of the connection and queues it on _poller. Called with _mtx held.
    void finalize(WebRtcTransportImp &transport, const std::string &reason);

private:
    std::atomic<bool> _started { false };
    // Set by stop(), with _mtx held.
    std::atomic<bool> _stopped { false };
    toolkit::EventPoller::Ptr _poller;
    // Used on _poller only.
    std::unique_ptr<MeteringLogWriter> _writer;
    uint64_t _cleanup_day = UINT64_MAX;
    // Guards _transports and the step from _stopped to queuing a final line on _poller.
    std::mutex _mtx;
    // Every WebRtcTransportImp between onCreated and onDestroyed. A transport is removed in its onDestory,
    // before it is deleted, so the pointers are valid while _mtx is held.
    std::unordered_set<WebRtcTransportImp *> _transports;
};

} // namespace mediakit

#endif // ZLMEDIAKIT_WEBRTC_METERING_H
