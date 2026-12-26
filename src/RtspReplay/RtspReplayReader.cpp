/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifdef ENABLE_MP4

#include "RtspReplayReader.h"

#include "Common/config.h"
#include "Record/RecordFileName.h"
#include "Extension/Frame.h"
#include "Thread/WorkThreadPool.h"
#include "Util/logger.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <stdexcept>

using namespace std;
using namespace toolkit;

namespace mediakit {

// 临时文件命名规则由 MP4Recorder::createFile 决定，统一用 RecordFileName.h 判断，setup() 的 probe 回退依赖它
// The temp naming rule belongs to MP4Recorder::createFile; reuse RecordFileName.h, the probe fallback in setup() depends on it
static bool isTempReplaySegment(const string &file_path) {
    auto separator = file_path.find_last_of('/');
    auto name = separator == string::npos ? file_path : file_path.substr(separator + 1);
    time_t start_sec = 0;
    return parseTempRecordFileName(name, start_sec);
}

RtspReplayReader::RtspReplayReader(const MediaTuple &tuple, const RtspReplayCatalogResult &catalog, const ProtocolOption &option, toolkit::EventPoller::Ptr poller) {
    setup(tuple, catalog, option, std::move(poller));
}

void RtspReplayReader::setup(const MediaTuple &tuple, const RtspReplayCatalogResult &catalog, const ProtocolOption &option, toolkit::EventPoller::Ptr poller) {
    if (catalog._segments.empty()) {
        throw std::runtime_error("replay catalog is empty");
    }
    if (catalog._window_begin_at_ms >= catalog._window_end_at_ms) {
        throw std::runtime_error("invalid replay window");
    }

    if (tuple.stream.empty()) {
        return;
    }

    _catalog = catalog;
    _base_file_begin_at_ms = _catalog._segments.front()._begin_at_ms;
    _window_begin_at_ms = _catalog._window_begin_at_ms;
    _window_end_at_ms = _catalog._window_end_at_ms;
    _window_begin_offset_ms = absoluteToOffset(_window_begin_at_ms);
    _window_end_offset_ms = absoluteToOffset(_window_end_at_ms);

    // 仅作标识：replay://<shortUrl>?begin=<窗口起点epoch毫秒>&end=<窗口终点epoch毫秒>&segments=<分片数>，不可解析为文件路径。
    // Identifier only: begin/end are epoch milliseconds (not the seconds used in replay URLs); not resolvable to files.
    _origin_url = "replay://" + tuple.shortUrl() +
                  "?begin=" + std::to_string(_catalog._window_begin_at_ms) +
                  "&end=" + std::to_string(_catalog._window_end_at_ms) +
                  "&segments=" + std::to_string(_catalog._segments.size());

    _poller = poller ? std::move(poller) : WorkThreadPool::Instance().getPoller();

   
    auto replay_window_dur_sec = (_catalog._window_end_at_ms - _catalog._window_begin_at_ms) / 1000.0f;
    _muxer = std::make_shared<MultiMediaSourceMuxer>(tuple, replay_window_dur_sec, option);
    // 取覆盖窗口起点的分片，没有覆盖就退回第一个。
    size_t probe_index = 0;
    auto probe_hit = locateSegmentByAbsolute(_catalog._window_begin_at_ms);
    if (probe_hit < _catalog._segments.size() &&
        _catalog._window_begin_at_ms >= _catalog._segments[probe_hit]._begin_at_ms &&
        _catalog._window_begin_at_ms < _catalog._segments[probe_hit]._end_at_ms) {
        probe_index = probe_hit;
    }

    auto probe_open_begin = std::chrono::steady_clock::now();
    auto probe_tracks = [&](size_t index) -> std::vector<Track::Ptr> {
        const auto &segment = _catalog._segments[index];
        auto is_temp = isTempReplaySegment(segment._file_path);
        InfoL << "replay probe: index=" << index
              << ", temp=" << is_temp
              << ", file=" << segment._file_path
              << ", segment=" << segment._begin_at_ms << "-" << segment._end_at_ms
              << ", window=" << _window_begin_at_ms << "-" << _window_end_at_ms;
        auto demuxer = std::make_shared<MP4Demuxer>();
        try {
            demuxer->openMP4(segment._file_path);
        } catch (const std::exception &ex) {
            WarnL << "replay probe failed: temp=" << is_temp
                  << ", file=" << segment._file_path << ", err=" << ex.what();
            return {};
        }
        auto tracks = demuxer->getTracks(false);
        if (tracks.empty()) {
            WarnL << "replay probe found no tracks: temp=" << is_temp << ", file=" << segment._file_path;
        }
        return tracks;
    };

    auto tracks = probe_tracks(probe_index);
    // 刚切出的临时文件在首个分片写完前没有 moov，退回上一个分片取 track。
    // A freshly rotated temp file has no moov until its first fragment is written; take tracks from the previous segment.
    auto fallback_tried = tracks.empty() && probe_index > 0 && isTempReplaySegment(_catalog._segments[probe_index]._file_path);
    if (fallback_tried) {
        tracks = probe_tracks(probe_index - 1);
    }
    _perf_stats._setup_probe_open_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - probe_open_begin)
            .count();
    if (tracks.empty()) {
        throw std::runtime_error("invalid replay tracks: " + _catalog._segments[probe_index]._file_path
                                 + (fallback_tried ? ", fallback=" + _catalog._segments[probe_index - 1]._file_path : std::string())
                                 + " (see replay probe warnings for per-file cause)");
    }

    for (auto &track : tracks) {
        // 按轨道类型索引，与 remapFrameToSessionNpt() 对帧的处理一致，原因见该函数
        // Index by track type, matching what remapFrameToSessionNpt() does to every frame; see the reason there
        track->setIndex(track->getTrackType());
        _muxer->addTrack(track);
        if (track->getTrackType() == TrackVideo) {
            _have_video = true;
        }
    }
    _muxer->addTrackCompleted();
}

uint64_t RtspReplayReader::clampToWindow(uint64_t abs_ms) const {
    if (abs_ms < _window_begin_at_ms) {
        return _window_begin_at_ms;
    }
    auto window_max = _window_end_at_ms - 1;
    if (abs_ms > window_max) {
        return window_max;
    }
    return abs_ms;
}

void RtspReplayReader::onStarted(uint64_t actual_at_ms) {
    if (_started) {
        // Should never happen; guard instead of re-anchoring the already-started timeline.
        WarnL << "replay timeline already started, ignore duplicate onStarted";
        return;
    }
    _current_at_ms = clampToWindow(actual_at_ms);
    _started = true;
}

void RtspReplayReader::onProgressed(uint64_t actual_at_ms) {
    if (!_started) {
        WarnL << "replay timeline not started, ignore onProgressed";
        return;
    }
    _current_at_ms = clampToWindow(actual_at_ms);
}

void RtspReplayReader::onSeekCompleted(uint64_t actual_at_ms) {
    if (!_started) {
        WarnL << "replay timeline not started, ignore onSeekCompleted";
        return;
    }
    _current_at_ms = clampToWindow(actual_at_ms);
}

uint64_t RtspReplayReader::resolvePlayTargetFromNpt(uint32_t npt_ms) const {
    if (!_started) {
        WarnL << "replay timeline not started, clamp seek target to window begin";
        return _window_begin_at_ms;
    }
    auto target = _window_begin_at_ms + npt_ms;
    return clampToWindow(target);
}

uint32_t RtspReplayReader::currentNptMs() const {
    if (!_started || _current_at_ms < _window_begin_at_ms) {
        return 0;
    }
    auto delta = _current_at_ms - _window_begin_at_ms;
    if (delta > std::numeric_limits<uint32_t>::max()) {
        return std::numeric_limits<uint32_t>::max();
    }
    return static_cast<uint32_t>(delta);
}

bool RtspReplayReader::start() {
    lock_guard<recursive_mutex> lck(_mtx);

    if (_timer) {
        return true;
    }

    auto start_begin = std::chrono::steady_clock::now();
    int64_t demux_open_ms = 0;
    int64_t prime_track_ms = 0;

    if (!_demuxer) {
        auto demux_open_begin = std::chrono::steady_clock::now();
        if (!openSegmentByOffset((uint32_t)_window_begin_offset_ms)) {
            return false;
        }
        demux_open_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - demux_open_begin).count();
    }

    auto strong_self = shared_from_this();
    setCurrentOffset(_window_begin_offset_ms, false);

    // Mark the session as started and fix the NPT origin BEFORE priming tracks so
    // that primed frames are remapped to 0-based NPT. Otherwise primed frames carry
    // the large file-offset stamp, and the paced sender baselines on that big value,
    // forcing a dts-decrease cache flush once the first playback frame arrives.
    _paused = false;
    onStarted(offsetToAbsolute(getCurrentOffset()));

    if (_muxer) {
        auto prime_track_begin = std::chrono::steady_clock::now();
        while (!_muxer->isAllTrackReady() && readNextSample()) {
            // keep priming until tracks are ready
        }
        prime_track_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - prime_track_begin).count();
        _muxer->setMediaListener(strong_self);
    }

    // Priming repeatedly pushes the file offset into the muxer timestamp via
    // setCurrentOffset(); re-anchor the source timeline to 0 afterwards.
    if (_muxer) {
        _muxer->setRtpExtTimeBaseMS(_window_begin_at_ms);
        _muxer->setTimeStamp(0);
    }

    auto start_total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_begin).count();
    _perf_stats._start_total_ms = start_total_ms;
    _perf_stats._demux_open_ms = demux_open_ms;
    _perf_stats._prime_track_ms = prime_track_ms;

    GET_CONFIG(uint32_t, sampleMS, Record::kSampleMS);
    auto timer_sec = sampleMS / 1000.0f;

    _timer = std::make_shared<Timer>(timer_sec, [strong_self]() {
        lock_guard<recursive_mutex> lck(strong_self->_mtx);
        return strong_self->readSample();
    }, _poller);

    return true;
}

void RtspReplayReader::stop() {
    lock_guard<recursive_mutex> lck(_mtx);
    _timer = nullptr;
}

const RtspReplayReader::PerfStats &RtspReplayReader::getPerfStats() const {
    return _perf_stats;
}


bool RtspReplayReader::readSample() {
    if (_paused) {
        _seek_ticker.resetTime();
        return true;
    }

    if (_tail_parked) {
        // 目标处及之后没有可播帧，等待下一次 seek（会话无人观看时由 MediaSource 自动关闭）
        // No playable frame at or after the target; wait for the next seek (the session is closed by MediaSource once nobody watches)
        return true;
    }

    // 单个 tick 的读帧上限：超过即让出线程，保证 close/seek 能拿到锁，异常的 demuxer 也不会无限灌帧
    // Per-tick read budget: yield once exceeded so close/seek can take the lock and a misbehaving
    // demuxer can never push frames without bound
    static constexpr size_t kMaxFramesPerTick = 2048;
    static constexpr uint64_t kMaxTickMs = 200;
    // dts 连续不前进的帧数上限（同一时刻的多个 NAL/音视频交错远小于此），超过视为 demuxer 卡死
    // Max consecutive frames whose dts does not advance (NALs sharing a timestamp or A/V interleave
    // stay far below this); beyond it the demuxer is considered stuck
    static constexpr size_t kMaxStalledFrames = 64;
    toolkit::Ticker tick_ticker;
    size_t tick_frames = 0;
    // 读帧异常或 demuxer 卡死时结束会话，即使开启 fileRepeat 也不能从头重播（会反复撞上同一个坏点）
    // A demux exception or a stuck demuxer ends the session; it must not loop back even with fileRepeat
    // (it would hit the same broken spot again and again)
    bool fatal = false;

    bool keyFrame = false;
    bool eof = false;
    auto cur_offset = getCurrentOffset();
    while (!eof && _last_dts < cur_offset) {
        if (tick_frames >= kMaxFramesPerTick || tick_ticker.elapsedTime() > kMaxTickMs) {
            // 磁盘慢或高倍速时可能每个 tick 都触发，限频到每会话 10 秒一条
            // May trigger every tick on a slow disk or at high speed; rate-limit to one line per session every 10s
            if (!_budget_warned || _budget_warn_ticker.elapsedTime() > 10 * 1000) {
                _budget_warned = true;
                _budget_warn_ticker.resetTime();
                WarnL << "replay read budget exhausted this tick: frames=" << tick_frames << ", elapsed_ms=" << tick_ticker.elapsedTime()
                      << ", frame_offset_ms=" << _last_dts << ", playhead_offset_ms=" << cur_offset << ", segment_index=" << _active_segment_index;
            }
            break;
        }
        Frame::Ptr frame;
        try {
            frame = readFrameWithSegmentSwitch(keyFrame, eof);
        } catch (const std::exception &ex) {
            // libmov 在读帧时按需解析后续分片，损坏数据触发的 assert 会抛异常；Timer 会吞掉异常并在下个 tick 重读同一处，
            // 会话既不前进也不结束，这里直接结束会话
            // libmov parses later fragments lazily while reading, so corrupted data can throw from an assert; the Timer
            // would swallow it and retry the same spot every tick, so the session neither advances nor ends; stop it here
            ErrorL << "replay demux exception, stop session: segment_index=" << _active_segment_index << ", err=" << ex.what();
            _demuxer = nullptr;
            eof = true;
            fatal = true;
            break;
        }
        if (!frame) {
            // No frame available this tick (transient demuxer miss or eof). Position has not
            // advanced, so re-looping would spin on _mtx; bail out and retry next timer tick.
            break;
        }
        ++tick_frames;
        _stalled_frames = frame->dts() <= _last_dts ? _stalled_frames + 1 : 0;
        if (_stalled_frames > kMaxStalledFrames) {
            ErrorL << "replay demuxer stuck, stop session: frame_dts=" << frame->dts() << ", pts=" << frame->pts()
                   << ", size=" << frame->size() << ", track=" << frame->getTrackTypeStr() << ", playhead_offset_ms=" << cur_offset
                   << ", segment_index=" << _active_segment_index
                   << ", file=" << (_active_segment_index < _catalog._segments.size() ? _catalog._segments[_active_segment_index]._file_path : "");
            _demuxer = nullptr;
            eof = true;
            fatal = true;
            break;
        }
        _last_dts = frame->dts();
        // demuxer 远落后于播放头时，追帧会在一个 tick 内把中间所有录像灌进 muxer（内存暴涨），改为重新定位
        // When the demuxer lags far behind the playhead, catching up would push every recording in between
        // into the muxer within one tick (memory blow-up); re-seek to the playhead instead
        // 阈值 = max(下限, 若干个定时周期内按当前倍速应推进的播放时长)：
        // - sample_ms 是回放定时器周期（start() 中 Timer(sampleMS)），每个 tick 播放头推进 speed * sample_ms；
        //   允许积压 4 个 tick，读帧预算（kMaxFramesPerTick/kMaxTickMs）把某个 tick 截断留下的积压会在后续 tick 追上，不触发重定位；
        //   若读取持续跟不上（磁盘慢、超高码率倍速），积压超过阈值后跳到播放头，以丢帧换取不灌帧。
        // - 下限 5000ms 大于常见 GOP（2~4s）：seek 定位到目标之前的关键帧时，起播位置本就落后播放头最多一个 GOP，不应误判。
        // 这两个值是按上述约束选取的经验值，没有设备上的精确标定；调大会重新引入一次性灌帧，调小（低于 GOP 或预算积压）会频繁重定位。
        // Threshold = max(floor, playback a few timer ticks advance at the current speed):
        // - sample_ms is the replay timer period (Timer(sampleMS) in start()); the playhead advances speed * sample_ms per tick.
        //   A 4-tick backlog is tolerated, so a tick cut short by the read budget (kMaxFramesPerTick/kMaxTickMs) catches up on
        //   the next ticks without a re-seek; if reading keeps falling behind (slow disk, very high bitrate * speed), the backlog
        //   exceeds the threshold and we jump to the playhead, trading dropped frames for no burst.
        // - The 5000ms floor exceeds a typical GOP (2-4s): a seek starts from the key frame before the target, up to one GOP
        //   behind the playhead, which must not count as lag.
        // Both values are chosen from these constraints, not calibrated on a device. Raising them brings back the burst;
        // lowering them below a GOP or the budget backlog causes repeated re-seeks.
        static constexpr double kMinResyncLagMs = 5000;
        static constexpr double kResyncLagTicks = 4.0;
        GET_CONFIG(uint32_t, sample_ms, Record::kSampleMS);
        auto max_lag_ms = std::max<double>(kMinResyncLagMs, kResyncLagTicks * _speed * sample_ms);
        if ((double)_last_dts + max_lag_ms < cur_offset) {
            WarnL << "replay demuxer far behind playhead, resync: frame_offset_ms=" << _last_dts
                  << ", playhead_offset_ms=" << cur_offset << ", segment_index=" << _active_segment_index;
            seekToOffset(cur_offset);
            break;
        }
        if (_window_end_offset_ms > 0 && _last_dts >= _window_end_offset_ms) {
            eof = true;
            break;
        }
        // Hole-forward: a genuine recording gap leaves the next playable frame far beyond the
        // real-time playhead (its dts jumps by a whole gap, not the sub-frame overshoot of normal
        // catch-up). Snap the timeline (and paced sender) forward onto this frame instead of
        // letting getCurrentOffset() crawl through the gap in real time with no output, which would
        // stall the TCP stream long enough for the client to declare a timeout and TEARDOWN.
        // The threshold keeps normal playback (where each batch's last frame slightly overshoots
        // cur_offset) from being mistaken for a hole and triggering spurious resyncs.
        static constexpr uint32_t kHoleForwardThresholdMs = 1000;
        if (_last_dts > cur_offset + kHoleForwardThresholdMs) {
            setCurrentOffset(_last_dts, true);
            cur_offset = _last_dts;
            if (_muxer) {
                _muxer->resetPacedSender(currentNptMs());
            }
        }
        if (_muxer) {
            _muxer->inputFrame(remapFrameToSessionNpt(frame));                                                                                                                                  
        }
    }

    if (_started) {
        auto progress_offset = cur_offset;
        if ((uint64_t)progress_offset < _window_begin_offset_ms) {
            progress_offset = (uint32_t)_window_begin_offset_ms;
        }
        if (_window_end_offset_ms > 0 && (uint64_t)progress_offset >= _window_end_offset_ms) {
            progress_offset = (uint32_t)(_window_end_offset_ms - 1);
        }
        onProgressed(offsetToAbsolute(progress_offset));
    }

    GET_CONFIG(bool, file_repeat, Record::kFileRepeat);
    if (eof && file_repeat && !fatal) {
        return seekToOffset((uint32_t)_window_begin_offset_ms);
    }
    if(eof){
        _timer = nullptr;
    }
    return !eof;
}

bool RtspReplayReader::readNextSample() {
    bool keyFrame = false;
    bool eof = false;
    auto frame = readFrameWithSegmentSwitch(keyFrame, eof);
    if (!frame) {
        return false;
    }
    if (_muxer) {
        _muxer->inputFrame(remapFrameToSessionNpt(frame));
    }
    setCurrentOffset(frame->dts(), false);
    return true;
}

bool RtspReplayReader::openSegmentByIndex(size_t segment_index, uint64_t local_seek_ms) {
    if (segment_index >= _catalog._segments.size()) {
        return false;
    }

    const auto &segment = _catalog._segments[segment_index];
    auto demuxer = std::make_shared<MP4Demuxer>();
    auto segment_is_temp = isTempReplaySegment(segment._file_path);
    InfoL << "replay segment open: index=" << segment_index
          << ", temp=" << segment_is_temp
          << ", file=" << segment._file_path
          << ", segment=" << segment._begin_at_ms << "-" << segment._end_at_ms
          << ", seek_ms=" << local_seek_ms;
    try {
        demuxer->openMP4(segment._file_path);
    } catch (std::exception &ex) {
        // A corrupted/unreadable segment must not crash the timer thread; return false so the
        // caller skips it and advances to the next segment.
        WarnL << "replay: failed to open MP4 segment: temp=" << segment_is_temp
              << ", file=" << segment._file_path << ", err=" << ex.what();
        return false;
    }

    auto duration_ms = demuxer->getDurationMS();
    auto seek_ms = local_seek_ms;
    if (duration_ms > 0 && seek_ms >= duration_ms) {
        seek_ms = duration_ms - 1;
    }

    if (demuxer->seekTo((int64_t)seek_ms) == -1) {
        if (seek_ms == 0 || demuxer->seekTo(0) == -1) {
            return false;
        }
    }

    _demuxer = std::move(demuxer);
    _active_segment_index = segment_index;
    _stalled_frames = 0;
    _active_segment_begin_offset_ms = absoluteToOffset(segment._begin_at_ms);
    _active_segment_end_offset_ms = absoluteToOffset(segment._end_at_ms);
    return true;
}

size_t RtspReplayReader::locateSegmentByAbsolute(uint64_t abs_ms) const {
    // 二分搜索定位包含 abs_ms 的分片，若不存在则返回第一个起点大于 abs_ms 的分片索引。
    // 前提：_segments 按 _begin_at_ms 升序且互不重叠（由 RtspReplayCatalog::build 的排序与裁剪保证）。
    // Precondition: _segments sorted by _begin_at_ms and non-overlapping (guaranteed by RtspReplayCatalog::build).
    auto it = std::upper_bound(_catalog._segments.begin(), _catalog._segments.end(), abs_ms,
                               [](uint64_t value, const RtspReplaySegment &segment) {
                                   return value < segment._begin_at_ms;
                               });
    auto index = (size_t)(it - _catalog._segments.begin());
    if (index > 0 && abs_ms < _catalog._segments[index - 1]._end_at_ms) {
        // Inside that segment.
        return index - 1;
    }
    // Target hits a gap, or lies past the last segment: return the first segment after it, which is
    // _segments.size() when there is none.
    return index;
}

bool RtspReplayReader::openSegmentByOffset(uint32_t target_offset_ms) {
    auto target_abs_ms = offsetToAbsolute(target_offset_ms);
    auto segment_index = locateSegmentByAbsolute(target_abs_ms);
    if (segment_index >= _catalog._segments.size()) {
        return false;
    }

    const auto &segment = _catalog._segments[segment_index];
    uint64_t local_seek_ms = 0;
    if (target_abs_ms > segment._begin_at_ms) {
        local_seek_ms = target_abs_ms - segment._begin_at_ms;
    }
    return openSegmentByIndex(segment_index, local_seek_ms);
}

Frame::Ptr RtspReplayReader::readFrameWithSegmentSwitch(bool &keyFrame, bool &eof) {
    keyFrame = false;
    eof = false;

    while (_demuxer) {
        auto frame = _demuxer->readFrame(keyFrame, eof);
        if (frame) {
            auto global_dts = _active_segment_begin_offset_ms + (uint64_t)frame->dts();
            auto global_pts = _active_segment_begin_offset_ms + (uint64_t)frame->pts();
            if (global_pts < global_dts) {
                global_pts = global_dts;
            }

            if (global_dts < _window_begin_offset_ms) {
                continue;
            }
            if (_active_segment_end_offset_ms > 0 && global_dts >= _active_segment_end_offset_ms) {
                eof = true;
            } else if (_window_end_offset_ms > 0 && global_dts >= _window_end_offset_ms) {
                eof = true;
            } else {
                auto stamped = std::make_shared<FrameStamp>(frame);
                stamped->setStamp((int64_t)global_dts, (int64_t)global_pts);
                return stamped;
            }
        }

        if (!eof) {
            return nullptr;
        }

        auto prev_segment_index = _active_segment_index;
        auto prev_end_offset_ms = _active_segment_end_offset_ms;
        auto next_segment_index = _active_segment_index + 1;
        while (next_segment_index < _catalog._segments.size()) {
            const auto &next_segment = _catalog._segments[next_segment_index];
            if (_window_end_offset_ms > 0 && absoluteToOffset(next_segment._begin_at_ms) >= _window_end_offset_ms) {
                eof = true;
                return nullptr;
            }
            if (openSegmentByIndex(next_segment_index, 0)) {
                // 分片切换是时间轴上唯一的不连续点，而两侧的偏移来自不同文件名的不同字段。
                // 把交接处的三个偏移一起打出来，dts 倒退时才能直接对上是哪一对分片边界没接上，
                // 不必再去反推。
                // A segment switch is the one discontinuity on the timeline, and the offsets on
                // either side come from different fields of different file names. Logging all three
                // offsets at the hand-over makes a dts regression attributable to a specific pair of
                // segment boundaries instead of having to be reconstructed after the fact.
                DebugL << "replay segment switch: " << prev_segment_index << " -> " << next_segment_index
                       << ", prev_end_offset_ms=" << prev_end_offset_ms
                       << ", next_begin_offset_ms=" << _active_segment_begin_offset_ms
                       << ", last_frame_offset_ms=" << _last_dts;
                eof = false;
                break;
            }
            ++next_segment_index;
        }

        if (next_segment_index >= _catalog._segments.size()) {
            eof = true;
            return nullptr;
        }
    }

    eof = true;
    return nullptr;
}

uint32_t RtspReplayReader::getCurrentOffset() const {
    // Compute in double to avoid 32-bit float mantissa loss: the offset is relative to
    // the first segment start and can span many days (tens of millions of ms), well beyond
    // float's ~16.7M precise integer range, which would otherwise corrupt progress/seek.
    auto advanced = _paused ? 0.0 : (double)_speed * _seek_ticker.elapsedTime();
    auto offset = (double)_seek_to + advanced;
    // 收窄到 uint32_t 前必须 clamp：否则超出 UINT32_MAX 会回绕成更小的 offset，表现为进度倒退
    // Clamp before narrowing to uint32_t: past UINT32_MAX the cast wraps into a smaller offset,
    // which shows up as the playhead jumping backwards
    if (offset >= (double)std::numeric_limits<uint32_t>::max()) {
        return std::numeric_limits<uint32_t>::max();
    }
    return (uint32_t)offset;
}

void RtspReplayReader::setCurrentOffset(uint32_t offset_ms, bool sync_timeline) {
    auto old_offset = getCurrentOffset();
    _seek_to = offset_ms;
    _last_dts = offset_ms;
    _stalled_frames = 0;
    _seek_ticker.resetTime();

    if (old_offset != offset_ms && _muxer) {
        if (sync_timeline && _started) {
            onSeekCompleted(offsetToAbsolute(offset_ms));
            _muxer->setTimeStamp(currentNptMs());
        } else {
            _muxer->setTimeStamp(offset_ms);
        }
    }
}

bool RtspReplayReader::seekToOffset(uint32_t offset_seek_ms) {
    _tail_parked = false;
    uint64_t target_seek = offset_seek_ms;
    if (target_seek < _window_begin_offset_ms) {
        target_seek = _window_begin_offset_ms;
    }
    if (_window_end_offset_ms > 0 && target_seek >= _window_end_offset_ms) {
        target_seek = _window_end_offset_ms - 1;
    }

    auto target_abs_ms = offsetToAbsolute((uint32_t)target_seek);
    auto target_segment_index = locateSegmentByAbsolute(target_abs_ms);
    if (target_segment_index >= _catalog._segments.size()) {
        WarnL << "replay seek beyond last segment, tail fallback, target_abs_ms=" << target_abs_ms;
        return parkPlayhead(target_seek);
    }

    const auto &target_segment = _catalog._segments[target_segment_index];
    auto target_in_segment = target_abs_ms >= target_segment._begin_at_ms && target_abs_ms < target_segment._end_at_ms;

    size_t segment_index = target_segment_index;
    while (segment_index < _catalog._segments.size()) {
        const auto &segment = _catalog._segments[segment_index];
        auto prefer_before_target = segment_index == target_segment_index && target_in_segment;
        uint64_t local_target_ms = 0;
        if (segment_index == target_segment_index && target_abs_ms > segment._begin_at_ms) {
            local_target_ms = target_abs_ms - segment._begin_at_ms;
        }

        // Only reopen the demuxer when we must: no demuxer yet, or the target lies in a
        // different segment than the one currently open. Otherwise reuse it and seek in place.
        auto need_reopen = !_demuxer || _active_segment_index != segment_index;
        if (need_reopen && !openSegmentByIndex(segment_index, local_target_ms)) {
            ++segment_index;
            continue;
        }

        if (!need_reopen && _demuxer->seekTo((int64_t)local_target_ms) == -1) {
            ++segment_index;
            continue;
        }

        bool key_frame = false;
        bool eof = false;
        while (!eof) {
            auto frame = _demuxer->readFrame(key_frame, eof);
            if (!frame) {
                break;
            }

            auto playable = !_have_video || key_frame || frame->keyFrame() || frame->configFrame();
            if (!playable) {
                continue;
            }

            auto global_dts = _active_segment_begin_offset_ms + (uint64_t)frame->dts();
            auto global_pts = _active_segment_begin_offset_ms + (uint64_t)frame->pts();
            if (global_pts < global_dts) {
                global_pts = global_dts;
            }
            if (global_dts < _window_begin_offset_ms) {
                continue;
            }
            if (_window_end_offset_ms > 0 && global_dts >= _window_end_offset_ms) {
                break;
            }

            auto stamped = std::make_shared<FrameStamp>(frame);
            stamped->setStamp((int64_t)global_dts, (int64_t)global_pts);
            if (_muxer) {
                if (_started) {
                    // Re-anchor the paced sender on the actually located frame instead of the
                    // requested seek position. For hole-forward hits the playable frame is later
                    // than the request, and for in-segment hits the nearest key frame may be
                    // earlier; baselining on the request causes a dts-decrease cache flush (visible stall).
                    auto npt_actual = offsetToSessionNpt(global_dts);
                    _muxer->resetPacedSender((uint32_t)npt_actual);
                }
                _muxer->inputFrame(remapFrameToSessionNpt(stamped));
            }
            setCurrentOffset((uint32_t)global_dts, true);

            DebugL << "replay seek: target_abs_ms=" << target_abs_ms
                   << ", seek_hit_type=" << (prefer_before_target ? "in-segment" : "hole-forward")
                   << ", segment_index=" << segment_index
                   << ", actual_play_abs_ms=" << offsetToAbsolute((uint32_t)global_dts)
                   << ", delta_ms=" << ((int64_t)offsetToAbsolute((uint32_t)global_dts) - (int64_t)target_abs_ms);
            return true;
        }

        ++segment_index;
    }

    WarnL << "replay seek fallback without playable frame, target_abs_ms=" << target_abs_ms;
    return parkPlayhead(target_seek);
}

bool RtspReplayReader::parkPlayhead(uint64_t target_seek) {
    // 播放头移到目标，但 demuxer 留在旧位置，必须同时置 _tail_parked，否则节拍循环会从旧位置一路追到播放头
    // The playhead moves to the target while the demuxer stays put; _tail_parked must be set together,
    // otherwise the pacing loop catches up from the old position all the way to the playhead
    if (_muxer && _started) {
        _muxer->resetPacedSender((uint32_t)offsetToSessionNpt(target_seek));
    }
    setCurrentOffset((uint32_t)target_seek, true);
    _tail_parked = true;
    return true;
}

uint32_t RtspReplayReader::absoluteToOffset(uint64_t abs_ms) const {
    if (abs_ms <= _base_file_begin_at_ms) {
        return 0;
    }
    auto delta = abs_ms - _base_file_begin_at_ms;
    if (delta > std::numeric_limits<uint32_t>::max()) {
        return std::numeric_limits<uint32_t>::max();
    }
    return (uint32_t)delta;
}

uint64_t RtspReplayReader::offsetToAbsolute(uint32_t offset_ms) const {
    return _base_file_begin_at_ms + offset_ms;
}

uint64_t RtspReplayReader::offsetToSessionNpt(uint64_t offset_ms) const {
    return sessionNpt(_base_file_begin_at_ms, _window_begin_at_ms, offset_ms);
}

uint64_t RtspReplayReader::sessionNpt(uint64_t base_file_begin_at_ms, uint64_t window_begin_at_ms, uint64_t offset_ms) {
    // 会话 NPT 以窗口起点为原点（与 seek 目标、currentNptMs 同一时间轴）。按绝对时间算：窗口起点早于第一个分片时
    // _window_begin_offset_ms 被钳到 0，用偏移相减会让帧的 NPT 比 seek 目标少"窗口起点到第一个分片"这段时间
    // The session NPT is relative to the window begin (the timeline of seek targets and currentNptMs). Computed from
    // absolute times: when the window begins before the first segment, _window_begin_offset_ms is clamped to 0, and
    // subtracting offsets would put every frame short of the seek target by the gap before the first segment
    auto abs_ms = base_file_begin_at_ms + std::min<uint64_t>(offset_ms, std::numeric_limits<uint32_t>::max());
    return abs_ms > window_begin_at_ms ? (abs_ms - window_begin_at_ms) : 0;
}

// 所有送进 _muxer 的帧都必须经过这里
// Every frame pushed to _muxer must go through here
Frame::Ptr RtspReplayReader::remapFrameToSessionNpt(const Frame::Ptr &frame) const {
    if (!frame) {
        return frame;
    }

    auto dts = (int64_t)frame->dts();
    auto pts = (int64_t)frame->pts();
    if (_started) {
        dts = (int64_t)offsetToSessionNpt(frame->dts());
        pts = (int64_t)offsetToSessionNpt(frame->pts());
        if (pts < dts) {
            pts = dts;
        }
    }

    auto stamped = std::make_shared<FrameStamp>(frame);
    stamped->setStamp(dts, pts);
    // MP4Demuxer 以文件内的 mp4 track_id 作为帧索引，而同一路录像的不同分片里音视频的 track_id 顺序可能不同
    // （录制开始时谁先就绪谁是 1）。统一按轨道类型索引（setup() 中 track 同样如此），否则跨分片后视频帧会被送进
    // 音频的 RTP 打包器，反之亦然。
    // MP4Demuxer indexes frames by the file's mp4 track_id, and segments of the same recording may number audio/video
    // differently (whichever was ready first when recording started gets 1). Index by track type, as setup() does for
    // the tracks, otherwise after crossing such segments video frames go to the audio RTP encoder and vice versa.
    stamped->setIndex(stamped->getTrackType());
    return stamped;
}

bool RtspReplayReader::seekTo(MediaSource &sender, uint32_t stamp) {
    lock_guard<recursive_mutex> lck(_mtx);

    if (!_started) {
        if (!start()) {
            return false;
        }
    }

    // Seek implies resuming playback. Only clear the paused flag here; the timeline is
    // re-anchored by the seekToOffset() below on the actually located frame, so calling
    // pause(false) (which would setCurrentOffset on the stale position) is redundant.
    _paused = false;

    auto target_abs = resolvePlayTargetFromNpt(stamp);
    auto target_offset = absoluteToOffset(target_abs);
    TraceL << getOriginUrl(sender) << ",npt_ms:" << stamp << ",target_abs:" << target_abs << ",target_offset:" << target_offset;
    return seekToOffset(target_offset);
}

bool RtspReplayReader::pause(MediaSource &sender, bool pause_value) {
    lock_guard<recursive_mutex> lck(_mtx);

    if (!_started) {
        if (!start()) {
            return false;
        }
    }

    if (_paused == pause_value) {
        return true;
    }
    setCurrentOffset(getCurrentOffset(), true);
    _paused = pause_value;
    TraceL << getOriginUrl(sender) << ",pause:" << pause_value;
    return true;
}

bool RtspReplayReader::speed(MediaSource &sender, float speed_value) {
    lock_guard<recursive_mutex> lck(_mtx);

    if (!_started) {
        if (!start()) {
            return false;
        }
    }

    if (speed_value < 0.1f || speed_value > 20.0f) {
        WarnL << "invalid replay speed:" << speed_value;
        return false;
    }

    setCurrentOffset(getCurrentOffset(), true);
    _paused = false;
    if (_speed == speed_value) {
        return true;
    }

    _speed = speed_value;
    if (_muxer) {
        _muxer->setSpeed(speed_value);
    }
    TraceL << getOriginUrl(sender) << ",speed:" << speed_value;
    return true;
}

bool RtspReplayReader::close(MediaSource &sender) {
    lock_guard<recursive_mutex> lck(_mtx);
    _timer = nullptr;
    WarnL << "close replay media: " << sender.getUrl();
    return true;
}

MediaOriginType RtspReplayReader::getOriginType(MediaSource &sender) const {
    return MediaOriginType::mp4_vod;
}

string RtspReplayReader::getOriginUrl(MediaSource &sender) const {
    return _origin_url;
}

toolkit::EventPoller::Ptr RtspReplayReader::getOwnerPoller(MediaSource &sender) {
    return _poller;
}

} // namespace mediakit

#endif // ENABLE_MP4
