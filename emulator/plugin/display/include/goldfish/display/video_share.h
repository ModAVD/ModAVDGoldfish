// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"

#include "goldfish/async/event_loop.h"
#include "goldfish/display/display.h"
#include "goldfish/display/frame.h"

namespace goldfish::memory {
class NamedSharedMemory;
}

namespace goldfish::display {

class IMultiDisplay;
class LatestFramePump;

/**
 * @brief The 24-byte header of the classic `-share-vid` shared memory region.
 *
 * Byte-compatible with the classic emulator's `VideoFrameSharer::VideoInfo`:
 * the pixels start at offset 24 and readers depend on this layout. Do not
 * reorder, resize, or change the field types.
 *
 * The pixels are one tightly packed BGRA plane, rows top-down
 * (`stride = width * 4`). That is what the bundled screenshot library reads:
 * it documents the region as "width * height BGRA pixels" and copies the
 * bytes as is for its BGRA output.
 */
struct VideoShareInfo {
    uint32_t width = 0;         ///< Frame width in pixels.
    uint32_t height = 0;        ///< Frame height in pixels.
    uint32_t fps = 0;           ///< Target fps; bit 31 is kVideoShareSeqlockFlag.
    uint32_t frame_number = 0;  ///< Seqlock sequence number.
    uint64_t ts_us = 0;         ///< Frame timestamp in microseconds.
};

static_assert(sizeof(VideoShareInfo) == 24, "The classic header is 24 bytes");
static_assert(offsetof(VideoShareInfo, width) == 0);
static_assert(offsetof(VideoShareInfo, height) == 4);
static_assert(offsetof(VideoShareInfo, fps) == 8);
static_assert(offsetof(VideoShareInfo, frame_number) == 12);
static_assert(offsetof(VideoShareInfo, ts_us) == 16);

/// Set in bit 31 of VideoShareInfo::fps: frame_number is a seqlock sequence
/// number (odd while pixels are being written, even when complete). The
/// bundled screenshot library does not interpret this bit (it only logs the
/// field); it is kept because it is part of the classic writer's format.
inline constexpr uint32_t kVideoShareSeqlockFlag = 0x80000000u;

/// Bytes of the header before the pixels.
inline constexpr size_t kVideoShareHeaderBytes = sizeof(VideoShareInfo);

/**
 * @brief The logical handle of the classic shared memory region.
 *
 * @param console_port The emulator console (telnet) port.
 * @return `videmulator<console_port>` (the Win32 kernel object is
 *         `SHM_videmulator<console_port>`).
 */
std::string VideoShareName(int console_port);

/**
 * @brief Bytes of one tightly packed BGRA frame.
 *
 * There is no rounding: the bundled reader uses `stride = width * 4` and
 * requires `width * height * 4` pixel bytes for any non-zero width and height,
 * including odd ones.
 *
 * @param width Frame width in pixels.
 * @param height Frame height in pixels.
 */
size_t VideoShareBgraBytes(uint32_t width, uint32_t height);

/**
 * @brief Destination for one tightly packed BGRA frame.
 *
 * The bytes are `B, G, R, A` in memory order, rows top-down.
 */
struct Bgra8888Target {
    Plane plane;  ///< One plane; `stride` is normally `width * 4`.
};

/**
 * @brief Writes frames in the bundled reader's format into a named shared memory region.
 *
 * The region is created lazily on the first frame and recreated when the frame
 * no longer fits (e.g. after a resolution change). Frame writes follow the
 * classic seqlock protocol: frame_number becomes odd before the pixels are
 * written and even again once the frame and timestamp are complete.
 *
 * Thread Safety: not thread-safe; use one writer per region and call it from a
 * single thread.
 */
class VideoShareFrameWriter {
  public:
    /**
     * @brief Creates the named region for one frame size.
     *
     * On success stores the mapped region in `region` and returns Ok. On
     * failure returns the platform error and leaves `region` null; the caller
     * keeps the frame and retries later.
     */
    using RegionFactory = std::function<absl::Status(
            const std::string& name, size_t size,
            std::unique_ptr<memory::NamedSharedMemory>* region)>;

    VideoShareFrameWriter(std::string name, uint32_t fps);

    /**
     * @param name Region name.
     * @param fps Target fps.
     * @param create_region Creates the region. Tests inject one that fails to
     *        simulate a region that cannot be grown yet.
     */
    VideoShareFrameWriter(std::string name, uint32_t fps, RegionFactory create_region);
    ~VideoShareFrameWriter();

    VideoShareFrameWriter(const VideoShareFrameWriter&) = delete;
    VideoShareFrameWriter& operator=(const VideoShareFrameWriter&) = delete;

    /**
     * @brief Publishes one BGRA frame.
     *
     * @param width Frame width; any non-zero value (odd is supported).
     * @param height Frame height; any non-zero value (odd is supported).
     * @param ts_us Timestamp in microseconds.
     * @param read Fills the given BGRA target. If it returns an error, an
     *        opaque black frame is published instead so readers never see a
     *        torn frame behind an even sequence number.
     * @return Ok on success, the `read` error if it failed, or an error from
     *         creating the shared memory region.
     */
    absl::Status WriteBgra(uint32_t width, uint32_t height, uint64_t ts_us,
                           absl::FunctionRef<absl::Status(Bgra8888Target)> read);

    /// @return The value written to VideoShareInfo::fps (fps | seqlock flag).
    uint32_t fps_field() const { return fps_ | kVideoShareSeqlockFlag; }

    /// @return The last even sequence number written (0 before the first frame).
    uint32_t sequence() const { return sequence_; }

    /// @return Whether a region is currently mapped. False after a write that
    ///         could not create or grow it.
    bool has_region() const;

  private:
    absl::Status EnsureRegion(uint32_t width, uint32_t height);

    const std::string name_;
    const uint32_t fps_;
    RegionFactory create_region_;
    std::unique_ptr<memory::NamedSharedMemory> region_;
    uint32_t sequence_ = 0;
};

/**
 * @brief Runs the newest submitted action at most once per interval.
 *
 * Unlike a plain rate limiter, Submit() never drops the newest action: while
 * the interval is still running it keeps the action (an older kept action is
 * replaced) and asks `schedule` to run the task that calls RunPending() when
 * the interval ends. That is what lets the last frame of an animation reach
 * its consumer even though no further frame event arrives.
 *
 * Thread Safety: not thread-safe; call it from one thread.
 */
class LatestActionThrottle {
  public:
    /// @brief Returns the current time.
    using NowFn = std::function<absl::Time()>;
    /// @brief Arranges for RunPending() to run after the given delay.
    using ScheduleFn = std::function<void(absl::Duration delay)>;
    /// @brief The unit of work that runs at most once per interval.
    using Action = std::function<void()>;

    /**
     * @param interval Minimum time between two actions.
     * @param now Returns the current time.
     * @param schedule Schedules the task that calls RunPending().
     */
    LatestActionThrottle(absl::Duration interval, NowFn now, ScheduleFn schedule);

    /**
     * @brief Runs `action` now or keeps it for the end of the interval.
     *
     * A null action is ignored. While an action is kept, a later Submit()
     * replaces it, so only the newest action ever runs. While a retry from
     * RetryAfter() is waiting, the replacement keeps the retry delay.
     */
    void Submit(Action action);

    /**
     * @brief Runs the kept action if the interval has ended.
     *
     * Must be called by the task that `schedule` arranged, on the same thread
     * as Submit(). If the task fires early, the action is kept and scheduled
     * again for the remainder of its deadline (the interval, or the retry
     * delay set by RetryAfter()).
     */
    void RunPending();

    /**
     * @brief Keeps `action` and runs it after `delay`, bypassing the interval.
     *
     * Used to retry an action that failed (for example because the shared
     * memory region could not be grown yet). A later Submit() replaces the
     * action but keeps the retry delay.
     */
    void RetryAfter(Action action, absl::Duration delay);

    /// @brief Drops the kept action; it will never run.
    void Cancel();

    /**
     * @brief Drops the kept action and ignores all later submissions.
     *
     * Once stopped, Submit(), RetryAfter() and RunPending() do nothing. That
     * keeps a task that was already queued when the owner began tearing down
     * from arming a timer or running an action again.
     */
    void Stop();

    /// @return Whether an action is waiting to run.
    bool has_pending() const { return static_cast<bool>(pending_); }

  private:
    const absl::Duration interval_;
    NowFn now_;
    ScheduleFn schedule_;
    Action pending_;
    absl::Time deadline_ = absl::InfiniteFuture();
    absl::Time last_run_ = absl::InfinitePast();
    bool retrying_ = false;
    bool stopped_ = false;
};

/**
 * @brief Keeps the `videmulator<port>` region up to date with a display.
 *
 * Subscribes to the configured display's frames through LatestFramePump on a
 * dedicated worker thread, reads them as RGBA in their native orientation
 * (the bundled reader applies no rotation), converts them to BGRA, and feeds
 * VideoShareFrameWriter. At most `Options::fps` frames per second are
 * published. A frame that arrives while the rate limit is active is not
 * dropped: the newest one is kept and published when the window ends, even if
 * no further frame event arrives. If the region cannot be created or grown
 * yet (for example while a reader still holds the old mapping), the newest
 * frame is kept and retried after a short delay; a newer frame replaces it and
 * stopping the share cancels the retry. Frames are only captured while this
 * object is alive.
 *
 * Thread Safety: Create() and the destructor may be called from any thread;
 * all frame work runs on the internal worker thread.
 */
class VideoShareWriter {
  public:
    struct Options {
        /// Maximum frames per second written to the region.
        uint32_t fps;
        /// Display whose frames are shared.
        uint32_t display_id;
    };

    /**
     * @brief Starts sharing `display_id` into `videmulator<console_port>`.
     *
     * @param displays Display registry to capture from.
     * @param console_port Emulator console port (must be > 0).
     * @param options Capture options.
     * @return The running writer, or an error if the worker could not start.
     */
    static absl::StatusOr<std::unique_ptr<VideoShareWriter>> Create(IMultiDisplay& displays,
                                                                    int console_port,
                                                                    Options options);

    ~VideoShareWriter();

    VideoShareWriter(const VideoShareWriter&) = delete;
    VideoShareWriter& operator=(const VideoShareWriter&) = delete;

  private:
    VideoShareWriter(IMultiDisplay& displays, Options options, std::string region_name);

    void OnWorkerTick();
    void ProcessFrame(FramePtr frame);
    void PublishFrame(const FramePtr& frame);
    void SchedulePendingPublish(absl::Duration delay);

    IMultiDisplay& displays_;
    const Options options_;
    absl::Duration frame_interval_;
    std::unique_ptr<async::EventLoop> worker_;
    std::shared_ptr<LatestFramePump> pump_;
    IDisplay::ScopedFrameListener listener_;
    std::weak_ptr<IDisplay> display_;
    async::EventLoop::ScopedTimer tick_timer_;
    async::EventLoop::ScopedTimer pending_timer_;
    VideoShareFrameWriter frame_writer_;
    LatestActionThrottle throttle_;
    Dimensions last_dimensions_;
};

}  // namespace goldfish::display
