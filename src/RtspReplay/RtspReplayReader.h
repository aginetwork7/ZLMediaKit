/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef SRC_RTSPREPLAY_RTSPREPLAYREADER_H_
#define SRC_RTSPREPLAY_RTSPREPLAYREADER_H_

#ifdef ENABLE_MP4

#include <cstdint>

#include "RtspReplayTypes.h"
#include "Record/MP4Demuxer.h"
#include "Common/MultiMediaSourceMuxer.h"

namespace mediakit {

class RtspReplayReader : public std::enable_shared_from_this<RtspReplayReader>, public MediaSourceEvent {
public:
    using Ptr = std::shared_ptr<RtspReplayReader>;

    struct PerfStats {
        int64_t _setup_probe_open_ms = 0;
        int64_t _start_total_ms = 0;
        int64_t _demux_open_ms = 0;
        int64_t _prime_track_ms = 0;
    };

    RtspReplayReader(const MediaTuple &tuple, const RtspReplayCatalogResult &catalog, const ProtocolOption &option, toolkit::EventPoller::Ptr poller = nullptr);

    // 启动送流定时器并预热轨道；失败返回 false(此时未持有定时器，可直接释放)。
    // 定时器已在跑时重复调用是幂等的。
    // Start the pumping timer and prime the tracks; returns false on failure (the reader then holds no
    // timer and can be released as is). Repeated calls are idempotent while the timer is active.
    bool start();
    // 停止送流定时器并断开定时器对自身的强引用，使 reader 可被释放；可重复调用。
    // Stop the pumping timer and drop the timer's strong self-reference so the reader can be released.
    // Safe to call more than once.
    void stop();
    // 返回 setup()/start() 阶段采集的耗时统计；start() 之前各字段为 0。
    // Timing stats collected during setup()/start(); all fields are 0 before start().
    const PerfStats &getPerfStats() const;

    // 文件偏移（毫秒，相对第一个分片的起点，超过 uint32 的按 uint32 上限）换算成会话 NPT（相对窗口起点，早于窗口起点的为 0）
    // A file offset (ms from the first segment's start, clamped to uint32) as the session NPT (ms from the window
    // begin, 0 before it)
    static uint64_t sessionNpt(uint64_t base_file_begin_at_ms, uint64_t window_begin_at_ms, uint64_t offset_ms);

private:
    bool seekTo(MediaSource &sender, uint32_t stamp) override;
    bool pause(MediaSource &sender, bool pause) override;
    bool speed(MediaSource &sender, float speed) override;
    bool close(MediaSource &sender) override;
    MediaOriginType getOriginType(MediaSource &sender) const override;
    std::string getOriginUrl(MediaSource &sender) const override;
    toolkit::EventPoller::Ptr getOwnerPoller(MediaSource &sender) override;

private:
    void setup(const MediaTuple &tuple, const RtspReplayCatalogResult &catalog, const ProtocolOption &option, toolkit::EventPoller::Ptr poller);
    bool readSample();
    bool readNextSample();
    bool openSegmentByOffset(uint32_t target_offset_ms);
    bool openSegmentByIndex(size_t segment_index, uint64_t local_seek_ms);
    size_t locateSegmentByAbsolute(uint64_t abs_ms) const;
    // Read the next frame from the active segment and convert its segment-local stamps to the global
    // replay offset timebase (same space as getCurrentOffset()); frames before the window begin are skipped.
    // The result is NOT session NPT: callers must still apply remapFrameToSessionNpt() before muxing.
    // When the active segment reaches EOF, automatically opens the next playable segment and continues.
    // A null result with eof=false means the demuxer produced no frame yet; eof=true means the replay
    // window or all available segments have been exhausted.
    // @param keyFrame Set to true when the returned frame is a key frame.
    // @param eof Set to true when no further frame can be read from the replay window.
    // @return The next frame in the global offset timebase, or nullptr as described above.
    Frame::Ptr readFrameWithSegmentSwitch(bool &keyFrame, bool &eof);

    uint32_t getCurrentOffset() const;
    void setCurrentOffset(uint32_t offset_ms, bool sync_timeline);
    bool seekToOffset(uint32_t offset_seek_ms);
    bool parkPlayhead(uint64_t target_seek);

    uint32_t absoluteToOffset(uint64_t abs_ms) const;
    uint64_t offsetToAbsolute(uint32_t offset_ms) const;
    // Convert a file-relative offset(ms) to the 0-based session NPT(ms), clamped at 0.
    uint64_t offsetToSessionNpt(uint64_t offset_ms) const;
    Frame::Ptr remapFrameToSessionNpt(const Frame::Ptr &frame) const;

    uint64_t clampToWindow(uint64_t abs_ms) const;
    void onStarted(uint64_t actual_at_ms);
    void onProgressed(uint64_t actual_at_ms);
    void onSeekCompleted(uint64_t actual_at_ms);
    // Resolve a session NPT to an absolute playback timestamp.
    // NPT 0 is the beginning of this replay session's requested time window, not the MP4 file start.
    // Before the session starts, all NPTs resolve to the window beginning; values past the window end
    // resolve to the last millisecond inside the window (end - 1), since the window end is exclusive.
    // @param npt_ms Elapsed milliseconds since the replay window began.
    // @return Absolute Unix timestamp in milliseconds within the replay window.
    uint64_t resolvePlayTargetFromNpt(uint32_t npt_ms) const;
    uint32_t currentNptMs() const;

private:
    bool _have_video = false;
    bool _paused = false;
    bool _started = false;
    float _speed = 1.0f;

    uint32_t _last_dts = 0;
    uint32_t _seek_to = 0;

    uint64_t _base_file_begin_at_ms = 0;
    uint64_t _window_begin_at_ms = 0;
    uint64_t _window_end_at_ms = 0;
    uint64_t _window_begin_offset_ms = 0; // window_begin offset relative to the file start time (also the session NPT origin)
    uint64_t _window_end_offset_ms = 0; // window_end offset relative to the file start time
    uint64_t _current_at_ms = 0;
    uint64_t _active_segment_begin_offset_ms = 0;
    uint64_t _active_segment_end_offset_ms = 0;
    size_t _active_segment_index = 0;
    // seek 在目标处及之后找不到可播帧（落在最后一个分片之后，或之后的分片全部不可读，如拔盘后），
    // demuxer 仍停在旧位置，下一次 seek 之前节拍循环不能从这里追帧
    // Seek found no playable frame at or after the target (past the last segment, or every remaining segment
    // unreadable, e.g. after a disk pull); the demuxer still sits at its old position, so the pacing loop must
    // not catch up from it until the next seek
    bool _tail_parked = false;
    // 连续 dts 不前进的帧数，跨 tick 累计（读得慢时单个 tick 的时间上限内凑不满阈值），dts 前进、seek 或换分片时清零
    // Consecutive frames whose dts did not advance, accumulated across ticks (with slow reads one tick's time budget
    // never reaches the threshold); reset when dts advances, on seek or on a segment switch
    size_t _stalled_frames = 0;

    std::string _origin_url;

    RtspReplayCatalogResult _catalog;

    std::recursive_mutex _mtx;
    toolkit::Ticker _seek_ticker;
    toolkit::Ticker _budget_warn_ticker;
    bool _budget_warned = false;
    toolkit::Timer::Ptr _timer;

    MP4Demuxer::Ptr _demuxer;
    MultiMediaSourceMuxer::Ptr _muxer;
    toolkit::EventPoller::Ptr _poller;
    PerfStats _perf_stats;
};

} // namespace mediakit

#endif // ENABLE_MP4
#endif // SRC_RTSPREPLAY_RTSPREPLAYREADER_H_
