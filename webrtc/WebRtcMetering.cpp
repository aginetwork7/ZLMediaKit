/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "WebRtcMetering.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <vector>
#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#endif

#include "json/json.h"
#include "Common/config.h"
#include "Thread/WorkThreadPool.h"
#include "Util/File.h"
#include "Util/logger.h"
#include "Util/onceToken.h"
#include "Util/uv_errno.h"
#include "WebRtcTransport.h"
#include "WebRtcPlayer.h"
#include "WebRtcPusher.h"
#include "MultiSourceWebRtcPusher/MultiSourceWebRtcPusher.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

namespace Metering {
#define METERING_FIELD "metering."
const string kEnable = METERING_FIELD "enable";
const string kIntervalSec = METERING_FIELD "intervalSec";
const string kRetentionDays = METERING_FIELD "retentionDays";

static onceToken token([]() {
    mINI::Instance()[kEnable] = 1;
    mINI::Instance()[kIntervalSec] = 10;
    mINI::Instance()[kRetentionDays] = 7;
});
} // namespace Metering

static constexpr uint64_t kDayMS = 24 * 3600 * 1000ULL;
// A failing write (such as on a full disk) is logged at most once a minute.
static constexpr uint64_t kErrorLogIntervalMS = 60 * 1000;
static constexpr char kFilePrefix[] = "metering-";
static constexpr char kFileSuffix[] = ".log";

// Civil date of a day since 1970-01-01 (proleptic Gregorian calendar), and back; see
// http://howardhinnant.github.io/date_algorithms.html. Unlike gmtime/timegm they are the same on every platform.
static void civilFromDays(int64_t days, int &year, unsigned &month, unsigned &day) {
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const auto doe = static_cast<unsigned>(days - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    day = doy - (153 * mp + 2) / 5 + 1;
    month = mp < 10 ? mp + 3 : mp - 9;
    year = static_cast<int>(static_cast<int64_t>(yoe) + era * 400 + (month <= 2));
}

static int64_t daysFromCivil(int year, unsigned month, unsigned day) {
    year -= month <= 2;
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const auto yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

// Day (since the epoch) of a metering-YYYYMMDD.log file name; false for any other name.
static bool parseFileDay(const string &name, int64_t &day) {
    auto prefix_len = sizeof(kFilePrefix) - 1;
    auto suffix_len = sizeof(kFileSuffix) - 1;
    if (name.size() != prefix_len + 8 + suffix_len || name.compare(0, prefix_len, kFilePrefix) != 0
        || name.compare(prefix_len + 8, suffix_len, kFileSuffix) != 0) {
        return false;
    }
    unsigned value = 0;
    for (size_t i = prefix_len; i < prefix_len + 8; ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
        value = value * 10 + (name[i] - '0');
    }
    int year = value / 10000;
    unsigned month = value / 100 % 100;
    unsigned mday = value % 100;
    if (month < 1 || month > 12 || mday < 1 || mday > 31) {
        return false;
    }
    day = daysFromCivil(year, month, mday);
    // Rejects dates such as 20260231.
    int check_year;
    unsigned check_month, check_day;
    civilFromDays(day, check_year, check_month, check_day);
    return check_year == year && check_month == month && check_day == mday;
}

std::string WebRtcMeteringRecord::toJson(const std::string &zlm_host, uint64_t now_ms) const {
    string out;
    out.reserve(512);
    auto add_key = [&out](const char *key) {
        out += out.empty() ? "{\"" : ",\"";
        out += key;
        out += "\":";
    };
    auto add_string = [&](const char *key, const string &value) {
        add_key(key);
        // Escapes quotes, control characters and non-ASCII, so the line never holds a raw '\n'.
        out += Json::valueToQuotedString(value.data(), value.size());
    };
    auto add_uint = [&](const char *key, uint64_t value) {
        add_key(key);
        out += to_string(value);
    };
    add_string("ts", MeteringLogWriter::formatTime(now_ms));
    add_string("zlm_host", zlm_host);
    add_string("conn_id", conn_id);
    add_uint("create_time", create_time);
    add_string("session_type", session_type);
    add_string("app", app);
    add_string("stream", stream);
    add_string("device_id", device_id);
    add_string("source_id", source_id);
    add_uint("send_bytes", send_bytes);
    add_uint("recv_bytes", recv_bytes);
    add_key("final");
    out += final ? "true" : "false";
    if (final) {
        add_string("reason", reason);
    }
    out += "}";
    return out;
}

////////////////////////////////////////////////////////////////////////////////////////////////////

MeteringLogWriter::MeteringLogWriter(std::string dir, Clock clock)
    : _dir(std::move(dir))
    , _clock(std::move(clock)) {
    if (!_dir.empty() && _dir.back() != '/') {
        _dir += '/';
    }
    if (!_clock) {
        _clock = []() {
            return (uint64_t)chrono::duration_cast<chrono::milliseconds>(chrono::system_clock::now().time_since_epoch()).count();
        };
    }
}

MeteringLogWriter::~MeteringLogWriter() {
    close();
}

uint64_t MeteringLogWriter::now() const {
    return _clock();
}

std::string MeteringLogWriter::fileName(uint64_t now_ms) {
    int year;
    unsigned month, day;
    civilFromDays((int64_t)(now_ms / kDayMS), year, month, day);
    char buf[64];
    snprintf(buf, sizeof(buf), "%s%04d%02u%02u%s", kFilePrefix, year, month, day, kFileSuffix);
    return buf;
}

std::string MeteringLogWriter::formatTime(uint64_t now_ms) {
    int year;
    unsigned month, day;
    civilFromDays((int64_t)(now_ms / kDayMS), year, month, day);
    auto ms_of_day = now_ms % kDayMS;
    auto hour = (unsigned)(ms_of_day / 3600000);
    auto minute = (unsigned)(ms_of_day / 60000 % 60);
    auto second = (unsigned)(ms_of_day / 1000 % 60);
    auto milli = (unsigned)(ms_of_day % 1000);
    char buf[64];
    snprintf(buf, sizeof(buf), "%04d-%02u-%02uT%02u:%02u:%02u.%03uZ", year, month, day, hour, minute, second, milli);
    return buf;
}

#if !defined(_WIN32)

bool MeteringLogWriter::write(const std::string &line, uint64_t now_ms) {
    auto day = now_ms / kDayMS;
    if (_fd < 0 || day != _day) {
        close();
        if (!open(day)) {
            return false;
        }
    }
    string buf;
    buf.reserve(line.size() + 1);
    buf.append(line).push_back('\n');
    ssize_t written;
    do {
        written = ::write(_fd, buf.data(), buf.size());
    } while (written < 0 && errno == EINTR);
    if (written == (ssize_t)buf.size()) {
        _size += buf.size();
        return true;
    }
    string err = written < 0 ? get_uv_errmsg() : "short write";
    if (written > 0 && ::ftruncate(_fd, (off_t)_size) != 0) {
        // The partial line stays; the next open() ends it with '\n' so that it does not run into the next line.
        close();
    }
    logError("write " + _path + " failed: " + err);
    return false;
}

bool MeteringLogWriter::open(uint64_t day) {
    if (!File::create_path(_dir, 0755)) {
        logError("create metering directory " + _dir + " failed: " + get_uv_errmsg());
        return false;
    }
    auto path = _dir + fileName(day * kDayMS);
    // Readable too, to check the last byte below; every write still goes to the end (O_APPEND).
    auto fd = ::open(path.data(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        logError("open " + path + " failed: " + get_uv_errmsg());
        return false;
    }
    struct stat st;
    if (::fstat(fd, &st) != 0) {
        logError("stat " + path + " failed: " + get_uv_errmsg());
        ::close(fd);
        return false;
    }
    uint64_t size = st.st_size;
    char last = '\n';
    if (size > 0 && ::pread(fd, &last, 1, (off_t)(size - 1)) == 1 && last != '\n') {
        // A partial line left by a failed write or a crash: end it, so the next line stays whole.
        if (::write(fd, "\n", 1) == 1) {
            ++size;
        }
    }
    _fd = fd;
    _path = std::move(path);
    _day = day;
    _size = size;
    InfoL << "metering file: " << _path;
    return true;
}

void MeteringLogWriter::close() {
    if (_fd >= 0) {
        ::close(_fd);
        _fd = -1;
    }
}

void MeteringLogWriter::checkFile() {
    if (_fd < 0) {
        return;
    }
    struct stat by_path, by_fd;
    if (::stat(_path.data(), &by_path) == 0 && ::fstat(_fd, &by_fd) == 0 && by_path.st_dev == by_fd.st_dev
        && by_path.st_ino == by_fd.st_ino) {
        return;
    }
    WarnL << "metering file " << _path << " was removed or replaced, it will be created again";
    close();
}

#else

// The metering log is written on Linux (and other POSIX systems) only.
bool MeteringLogWriter::write(const std::string &line, uint64_t now_ms) {
    logError("metering log is not supported on Windows");
    return false;
}

bool MeteringLogWriter::open(uint64_t day) {
    return false;
}

void MeteringLogWriter::close() {}

void MeteringLogWriter::checkFile() {}

#endif // !defined(_WIN32)

void MeteringLogWriter::removeExpired(uint64_t now_ms, uint32_t retention_days) {
    if (!retention_days || !File::is_dir(_dir)) {
        return;
    }
    auto today = (int64_t)(now_ms / kDayMS);
    vector<string> expired;
    File::scanDir(_dir, [&](const string &path, bool is_dir) {
        if (is_dir) {
            return true;
        }
        auto pos = path.find_last_of('/');
        int64_t day;
        if (parseFileDay(pos == string::npos ? path : path.substr(pos + 1), day) && day + retention_days < today) {
            expired.emplace_back(path);
        }
        return true;
    }, false);
    for (auto &path : expired) {
        if (File::delete_file(path) != 0) {
            WarnL << "delete expired metering file " << path << " failed: " << get_uv_errmsg();
        } else {
            InfoL << "deleted expired metering file " << path;
        }
    }
}

void MeteringLogWriter::logError(const std::string &msg) {
    auto now_ms = now();
    if (_last_error_ms && now_ms < _last_error_ms + kErrorLogIntervalMS) {
        ++_suppressed_errors;
        return;
    }
    if (_suppressed_errors) {
        ErrorL << msg << " (" << _suppressed_errors << " errors suppressed in the last minute)";
    } else {
        ErrorL << msg;
    }
    _last_error_ms = now_ms;
    _suppressed_errors = 0;
}

////////////////////////////////////////////////////////////////////////////////////////////////////

namespace {
// What the metering of a connection needs to know about it.
struct ConnectionInfo {
    WebRtcMeteringRecord record;
    // A WHEP player, or a WHIP single-stream or batch publisher; no other connection is metered.
    bool viewer = false;
    bool publisher = false;

    bool metered() const { return viewer || publisher; }
};
} // namespace

static constexpr char kReasonServerShutdown[] = "server shutdown";

// Reads the identity of a connection; counters and device are filled in later.
static ConnectionInfo getConnectionInfo(WebRtcTransportImp &transport) {
    using namespace WebRtcSessionNames;
    ConnectionInfo info;
    auto &record = info.record;
    record.conn_id = transport.getIdentifier();
    record.create_time = transport.getCreateTime();
    record.session_type = transport.getSessionType();
    // Only the server side transports created by /index/api/whep, /index/api/whip and
    // /index/api/whipBatch carry these session types; a transport ZLM opens itself has none.
    if (auto batch = dynamic_cast<MultiSourceWebRtcPusher *>(&transport)) {
        auto &media_info = batch->getMediaInfo();
        record.app = media_info.app;
        record.stream = media_info.stream;
        info.publisher = record.session_type == kTypeWhipBatchPublisher;
    } else if (auto player = dynamic_cast<WebRtcPlayer *>(&transport)) {
        auto media_info = player->getMediaInfo();
        record.app = media_info.app;
        record.stream = media_info.stream;
        info.viewer = record.session_type == kTypeWhepPlayer;
    } else if (auto pusher = dynamic_cast<WebRtcPusher *>(&transport)) {
        auto &media_info = pusher->getMediaInfo();
        record.app = media_info.app;
        record.stream = media_info.stream;
        info.publisher = record.session_type == kTypeWhipPublisher;
    }
    return info;
}

// Publishers of the live (not shut down) transports, for findDevice.
static unordered_map<string, WhipPublisherRef> getLivePublishers(vector<WebRtcTransportImp::Ptr> transports) {
    transports.erase(std::remove_if(transports.begin(), transports.end(), [](const WebRtcTransportImp::Ptr &transport) {
        return transport->isShutdown();
    }), transports.end());
    return getWhipPublishersByMedia(transports);
}

// Device of a viewer that plays app/stream, from the publishers of getLivePublishers.
static bool findDevice(const unordered_map<string, WhipPublisherRef> &publishers, const WebRtcMeteringRecord &record,
                       string &device_id, string &source_id) {
    auto it = publishers.find(getWebRtcMediaKey(record.app, record.stream));
    if (it == publishers.end()) {
        return false;
    }
    device_id = it->second.stream;
    source_id = record.stream;
    return true;
}

// Records the device on the state the first time it is known. Called with state.mtx held.
static void attribute(WebRtcMeteringState &state, const ConnectionInfo &info, const unordered_map<string, WhipPublisherRef> &publishers) {
    if (state.attributed) {
        return;
    }
    if (info.publisher) {
        state.device_id = info.record.stream;
        state.attributed = true;
    } else if (info.viewer) {
        state.attributed = findDevice(publishers, info.record, state.device_id, state.source_id);
    }
}

WebRtcMetering &WebRtcMetering::Instance() {
    // Never destroyed: a transport destroyed while the process exits still calls onDestroyed.
    static auto s_instance = new WebRtcMetering();
    return *s_instance;
}

void WebRtcMetering::start(const std::string &log_dir) {
    if (_started) {
        return;
    }
    auto dir = log_dir;
    if (!dir.empty() && dir.back() != '/') {
        dir += '/';
    }
    _writer.reset(new MeteringLogWriter(dir + "metering/"));
    _poller = WorkThreadPool::Instance().getPoller();
    _started = true;
    GET_CONFIG(uint32_t, interval_sec, Metering::kIntervalSec);
    _poller->doDelayTask(std::max(interval_sec, 1u) * 1000ULL, [this]() { return onTick(); });
    InfoL << "webrtc metering directory: " << _writer->dir();
}

uint64_t WebRtcMetering::onTick() {
    if (_stopped) {
        // stop() wrote the final lines; 0 ends the periodic task.
        return 0;
    }
    GET_CONFIG(bool, enable, Metering::kEnable);
    GET_CONFIG(uint32_t, interval_sec, Metering::kIntervalSec);
    GET_CONFIG(uint32_t, retention_days, Metering::kRetentionDays);
    GET_CONFIG(string, media_server_id, General::kMediaServerId);
    uint64_t next_ms = std::max(interval_sec, 1u) * 1000ULL;
    if (!enable) {
        return next_ms;
    }
    try {
        auto now_ms = _writer->now();
        auto today = now_ms / kDayMS;
        if (today != _cleanup_day) {
            _cleanup_day = today;
            _writer->removeExpired(now_ms, retention_days);
        }
        _writer->checkFile();

        auto transports = WebRtcTransportManager::Instance().getItems();
        // Built with no metering lock held, the same way as /index/api/getWebRtcConnectionList.
        auto publishers = getLivePublishers(transports);
        for (auto &transport : transports) {
            if (transport->isShutdown()) {
                // Its final line was queued when it closed.
                continue;
            }
            auto info = getConnectionInfo(*transport);
            if (!info.metered()) {
                continue;
            }
            auto &record = info.record;
            auto &state = transport->getMeteringState();
            {
                lock_guard<mutex> lck(state.mtx);
                if (state.finalized) {
                    continue;
                }
                attribute(state, info, publishers);
                record.device_id = state.device_id;
                record.source_id = state.source_id;
                record.send_bytes = transport->getSendTotalBytes();
                record.recv_bytes = transport->getRecvTotalBytes();
                if (record.send_bytes == state.reported_send_bytes && record.recv_bytes == state.reported_recv_bytes) {
                    continue;
                }
            }
            // Only this poller writes reported_*; a failed line is retried at the next tick. A final line
            // taken meanwhile is written after this one: it is queued on this poller, or written by stop()
            // on it.
            if (_writer->write(record.toJson(media_server_id, now_ms), now_ms)) {
                lock_guard<mutex> lck(state.mtx);
                state.reported_send_bytes = record.send_bytes;
                state.reported_recv_bytes = record.recv_bytes;
            }
        }
    } catch (std::exception &ex) {
        ErrorL << "webrtc metering failed: " << ex.what();
    }
    return next_ms;
}

void WebRtcMetering::stop() {
    if (!_started) {
        return;
    }
    GET_CONFIG(bool, enable, Metering::kEnable);
    GET_CONFIG(string, media_server_id, General::kMediaServerId);
    // Taken before _mtx: the last reference to a transport may be dropped with this list, and its
    // onDestory then takes _mtx.
    unordered_map<string, WhipPublisherRef> publishers;
    if (enable) {
        publishers = getLivePublishers(WebRtcTransportManager::Instance().getItems());
    }

    vector<WebRtcMeteringRecord> records;
    {
        lock_guard<mutex> lck(_mtx);
        if (_stopped) {
            return;
        }
        // From now on onClosed and onDestroyed queue nothing and the periodic task writes nothing.
        _stopped = true;
        if (!enable) {
            return;
        }
        // _transports also holds a transport whose last reference is gone but whose onDestory still waits
        // for _mtx; it is not deleted before that.
        for (auto transport : _transports) {
            auto info = getConnectionInfo(*transport);
            if (!info.metered()) {
                continue;
            }
            auto &record = info.record;
            auto &state = transport->getMeteringState();
            lock_guard<mutex> state_lck(state.mtx);
            if (state.finalized) {
                // Its final line is already queued on _poller.
                continue;
            }
            state.finalized = true;
            attribute(state, info, publishers);
            record.device_id = state.device_id;
            record.source_id = state.source_id;
            record.send_bytes = transport->getSendTotalBytes();
            record.recv_bytes = transport->getRecvTotalBytes();
            if (!record.send_bytes && !record.recv_bytes) {
                // Never carried a byte: nothing to bill, and no line was written for it.
                continue;
            }
            record.final = true;
            record.reason = kReasonServerShutdown;
            records.emplace_back(std::move(record));
        }
    }

    // Every final line queued by onClosed or onDestroyed was queued with _mtx held, before _stopped was set,
    // so it runs on _poller before this task; a periodic tick in progress finishes first as well.
    _poller->sync([&]() {
        auto now_ms = _writer->now();
        for (auto &record : records) {
            _writer->write(record.toJson(media_server_id, now_ms), now_ms);
        }
    });
    InfoL << "webrtc metering stopped, final lines written on shutdown: " << records.size();
}

void WebRtcMetering::onCreated(WebRtcTransportImp &transport) {
    if (!_started) {
        return;
    }
    lock_guard<mutex> lck(_mtx);
    _transports.emplace(&transport);
}

void WebRtcMetering::onConnected(const std::shared_ptr<WebRtcTransportImp> &transport) {
    if (!_started || _stopped) {
        return;
    }
    GET_CONFIG(bool, enable, Metering::kEnable);
    if (!enable) {
        return;
    }
    std::weak_ptr<WebRtcTransportImp> weak_transport = transport;
    _poller->async([weak_transport]() {
        auto transport = weak_transport.lock();
        if (!transport || !transport->isWhepPlayer()) {
            return;
        }
        auto info = getConnectionInfo(*transport);
        auto publishers = getLivePublishers(WebRtcTransportManager::Instance().getItems());
        lock_guard<mutex> lck(transport->getMeteringState().mtx);
        attribute(transport->getMeteringState(), info, publishers);
    }, false);
}

void WebRtcMetering::onClosed(WebRtcTransportImp &transport, const std::string &reason) {
    if (!_started) {
        return;
    }
    lock_guard<mutex> lck(_mtx);
    finalize(transport, reason);
}

void WebRtcMetering::onDestroyed(WebRtcTransportImp &transport) {
    if (!_started) {
        return;
    }
    lock_guard<mutex> lck(_mtx);
    // Removed before the transport is deleted; stop() no longer reaches it.
    _transports.erase(&transport);
    finalize(transport, "destroyed");
}

void WebRtcMetering::finalize(WebRtcTransportImp &transport, const std::string &reason) {
    if (_stopped) {
        // stop() took the final line of every metered connection, and nothing is written after it. Checked
        // before anything else: this also runs while the process exits.
        return;
    }
    GET_CONFIG(bool, enable, Metering::kEnable);
    if (!enable) {
        return;
    }
    auto info = getConnectionInfo(transport);
    if (!info.metered()) {
        return;
    }
    auto &record = info.record;
    bool find_device = false;
    {
        auto &state = transport.getMeteringState();
        lock_guard<mutex> lck(state.mtx);
        if (state.finalized) {
            return;
        }
        state.finalized = true;
        record.device_id = state.device_id;
        record.source_id = state.source_id;
        record.send_bytes = transport.getSendTotalBytes();
        record.recv_bytes = transport.getRecvTotalBytes();
        // A publisher's device is its own stream; a viewer not found yet is looked up once more below.
        if (!state.attributed) {
            if (info.publisher) {
                record.device_id = record.stream;
            }
            find_device = info.viewer;
        }
    }
    if (!record.send_bytes && !record.recv_bytes) {
        // Never carried a byte: nothing to bill, and no line was written for it.
        return;
    }
    record.final = true;
    record.reason = reason;
    // Written on the metering poller after any periodic line of the same connection, without blocking the
    // connection's thread on the file or on the publisher lookup. Queued with _mtx held, so stop() runs
    // after it.
    _poller->async([this, record, find_device]() mutable {
        if (find_device) {
            findDevice(getLivePublishers(WebRtcTransportManager::Instance().getItems()), record, record.device_id, record.source_id);
        }
        GET_CONFIG(string, media_server_id, General::kMediaServerId);
        auto now_ms = _writer->now();
        _writer->write(record.toJson(media_server_id, now_ms), now_ms);
    }, false);
}

} // namespace mediakit
