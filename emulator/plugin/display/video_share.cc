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

#include "goldfish/display/video_share.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/types/span.h"

#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/display/abstract_multi_display.h"
#include "goldfish/display/latest_frame_pump.h"
#include "goldfish/memory/named_shared_memory.h"

namespace goldfish::display {
namespace {

// How often the service retries attaching to a display that does not exist
// yet (displays are created after the AVD universe during QEMU startup).
constexpr absl::Duration kAttachRetryInterval = absl::Milliseconds(100);

// How often a frame is retried when the shared memory region could not be
// created or grown (on Windows a reader may still hold the old, smaller
// mapping). Long enough not to spin, short enough to recover quickly.
constexpr absl::Duration kRegionRetryInterval = absl::Milliseconds(300);

absl::Status CreateNamedRegion(const std::string& name, size_t size,
                               std::unique_ptr<memory::NamedSharedMemory>* region) {
    auto created = std::make_unique<memory::NamedSharedMemory>(name, size);
    if (absl::Status status = created->Create(); !status.ok()) {
        return status;
    }
    *region = std::move(created);
    return absl::OkStatus();
}

}  // namespace

std::string VideoShareName(int console_port) {
    return absl::StrCat("videmulator", console_port);
}

size_t VideoShareBgraBytes(uint32_t width, uint32_t height) {
    return static_cast<size_t>(width) * height * 4;
}

VideoShareFrameWriter::VideoShareFrameWriter(std::string name, uint32_t fps)
        : VideoShareFrameWriter(std::move(name), fps, CreateNamedRegion) {}

VideoShareFrameWriter::VideoShareFrameWriter(std::string name, uint32_t fps,
                                             RegionFactory create_region)
        : name_(std::move(name)), fps_(fps), create_region_(std::move(create_region)) {}

VideoShareFrameWriter::~VideoShareFrameWriter() = default;

bool VideoShareFrameWriter::has_region() const {
    return region_ && region_->IsOpen();
}

absl::Status VideoShareFrameWriter::EnsureRegion(uint32_t width, uint32_t height) {
    const size_t needed = kVideoShareHeaderBytes + VideoShareBgraBytes(width, height);
    if (region_ && region_->IsOpen()) {
        if (region_->Size() >= needed) {
            return absl::OkStatus();
        }
        // The old region is too small. Publish the new dimensions in it first:
        // the bundled reader checks the header against the size of its mapping
        // and returns MODAVD_E_RESIZED, so its caller closes the old region and
        // we can create the bigger one. On Windows CreateFileMapping would
        // otherwise attach to the smaller object; if a reader still holds it,
        // Create() below fails and the next frame retries.
        auto* info = static_cast<VideoShareInfo*>(region_->Get());
        auto sequence = std::atomic_ref<uint32_t>(info->frame_number);
        const uint32_t previous = sequence.load(std::memory_order_acquire);
        sequence.store(previous + 1, std::memory_order_release);
        info->width = width;
        info->height = height;
        sequence.store(previous + 2, std::memory_order_release);
        sequence_ = previous + 2;
        region_.reset();
    }

    std::unique_ptr<memory::NamedSharedMemory> region;
    if (absl::Status status = create_region_(name_, needed, &region); !status.ok()) {
        return status;
    }
    if (!region) {
        return absl::InternalError(
                absl::StrCat("The region factory returned no shared memory for '", name_, "'"));
    }
    // Continue the sequence across a region change (readers compare it for
    // "increased"), and adopt the existing sequence if we attached to a region
    // left behind by an earlier run.
    auto* info = static_cast<VideoShareInfo*>(region->Get());
    auto existing_sequence = std::atomic_ref<uint32_t>(info->frame_number);
    sequence_ = std::max(sequence_, existing_sequence.load(std::memory_order_acquire) & ~1U);
    existing_sequence.store(sequence_, std::memory_order_release);
    region_ = std::move(region);
    return absl::OkStatus();
}

absl::Status VideoShareFrameWriter::WriteBgra(uint32_t width, uint32_t height, uint64_t ts_us,
                                              absl::FunctionRef<absl::Status(Bgra8888Target)> read) {
    if (width == 0 || height == 0) {
        return absl::InvalidArgumentError(
                absl::StrCat("BGRA frames must have non-zero dimensions, got ", width, "x", height));
    }
    if (absl::Status status = EnsureRegion(width, height); !status.ok()) {
        return status;
    }

    auto* info = static_cast<VideoShareInfo*>(region_->Get());
    auto* pixels = static_cast<uint8_t*>(region_->Get()) + kVideoShareHeaderBytes;
    const size_t pixel_bytes = VideoShareBgraBytes(width, height);

    auto sequence = std::atomic_ref<uint32_t>(info->frame_number);
    // Odd: a write is in progress and readers must not copy the pixels.
    sequence.store(sequence_ + 1, std::memory_order_release);
    info->width = width;
    info->height = height;
    info->fps = fps_field();

    const Bgra8888Target target{
        .plane = Plane{.data = absl::MakeSpan(pixels, pixel_bytes),
                       .stride = static_cast<size_t>(width) * 4},
    };
    const absl::Status read_status = read(target);
    if (!read_status.ok()) {
        // Never leave a torn frame behind an even sequence number: publish
        // opaque black instead.
        std::memset(pixels, 0, pixel_bytes);
        for (size_t i = 3; i < pixel_bytes; i += 4) {
            pixels[i] = 0xFF;
        }
    }
    info->ts_us = ts_us;
    // Even: the frame is complete.
    sequence_ += 2;
    sequence.store(sequence_, std::memory_order_release);
    return read_status;
}

LatestActionThrottle::LatestActionThrottle(absl::Duration interval, NowFn now,
                                           ScheduleFn schedule)
        : interval_(interval), now_(std::move(now)), schedule_(std::move(schedule)) {}

void LatestActionThrottle::Submit(Action action) {
    if (stopped_ || !action) {
        return;
    }
    const absl::Time now = now_();
    if (!retrying_ && (last_run_ == absl::InfinitePast() || now - last_run_ >= interval_)) {
        // The interval has ended: run the newest action and supersede an older
        // one that may still be waiting.
        pending_ = nullptr;
        last_run_ = now;
        action();
        return;
    }
    pending_ = std::move(action);
    if (retrying_) {
        // A newer frame replaces the retrying one, but it must not make the
        // region retries more frequent than the retry delay.
        schedule_(deadline_ > now ? deadline_ - now : absl::ZeroDuration());
        return;
    }
    deadline_ = last_run_ + interval_;
    schedule_(deadline_ - now);
}

void LatestActionThrottle::RunPending() {
    if (stopped_ || !pending_) {
        return;
    }
    const absl::Time now = now_();
    if (now < deadline_) {
        // The timer fired early (timer resolution): keep the action and wait
        // for the rest of its deadline.
        schedule_(deadline_ - now);
        return;
    }
    Action action = std::move(pending_);
    pending_ = nullptr;
    retrying_ = false;
    deadline_ = absl::InfiniteFuture();
    last_run_ = now;
    action();
}

void LatestActionThrottle::RetryAfter(Action action, absl::Duration delay) {
    if (stopped_ || !action) {
        return;
    }
    pending_ = std::move(action);
    retrying_ = true;
    deadline_ = now_() + delay;
    schedule_(delay);
}

void LatestActionThrottle::Cancel() {
    pending_ = nullptr;
    retrying_ = false;
    deadline_ = absl::InfiniteFuture();
}

void LatestActionThrottle::Stop() {
    stopped_ = true;
    Cancel();
}

VideoShareWriter::VideoShareWriter(IMultiDisplay& displays, Options options,
                                   std::string region_name)
        : displays_(displays)
        , options_(options)
        , frame_interval_(absl::Microseconds(1000000 / options.fps))
        , frame_writer_(std::move(region_name), options.fps)
        , throttle_(frame_interval_, [] { return absl::Now(); },
                    [this](absl::Duration delay) { SchedulePendingPublish(delay); }) {}

VideoShareWriter::~VideoShareWriter() {
    // Stop producing new work first: the repeating tick must not attach a new
    // frame listener after the one below is removed. Timer::Cancel is a
    // blocking post, so no tick callback is running afterwards.
    tick_timer_.reset();
    // Unregister the frame source. This waits for an in-flight listener
    // callback; frames already queued in the worker may still be delivered,
    // but they see the stopped throttle once the cleanup below has run.
    listener_.reset();
    display_.reset();
    // Let the worker run everything that was queued before this point and
    // then clean up the publish state and its timer on the worker thread
    // itself. Doing it there is what keeps a queued frame from arming a timer
    // after the share has stopped: all of these run serially on one thread.
    if (worker_) {
        auto cleanup = [this] {
            throttle_.Stop();
            pending_timer_.reset();
        };
        if (worker_->IsOnLoopThread()) {
            cleanup();
        } else {
            worker_->PostAndWait(cleanup).IgnoreError();
        }
    }
    // Stops and joins the worker; pending pump drains are cancelled afterwards.
    worker_.reset();
    pump_.reset();
    // frame_writer_ is destroyed after this body, once no task can write.
}

absl::StatusOr<std::unique_ptr<VideoShareWriter>> VideoShareWriter::Create(IMultiDisplay& displays,
                                                                           int console_port,
                                                                           Options options) {
    if (console_port <= 0) {
        return absl::InvalidArgumentError(
                absl::StrCat("Invalid console port for video sharing: ", console_port));
    }
    if (options.fps == 0) {
        return absl::InvalidArgumentError("Video sharing fps must be greater than 0");
    }

    auto writer = std::unique_ptr<VideoShareWriter>(
            new VideoShareWriter(displays, options, VideoShareName(console_port)));
    writer->worker_ = async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create());
    if (!writer->worker_) {
        return absl::InternalError("Failed to start the video share worker thread");
    }

    writer->pump_ = std::make_shared<LatestFramePump>(
            [&displays = displays, id = options.display_id]() -> std::shared_ptr<IDisplay> {
                auto display = displays.GetDisplay(id);
                if (!display.ok()) {
                    return nullptr;
                }
                return display->lock();
            },
            writer->worker_.get(),
            [writer_ptr = writer.get()](FramePtr frame) {
                writer_ptr->ProcessFrame(std::move(frame));
            });

    writer->tick_timer_ = writer->worker_->ScheduleRepeating(
            [writer_ptr = writer.get()]() {
                writer_ptr->OnWorkerTick();
                return true;
            },
            absl::ZeroDuration(), kAttachRetryInterval);
    if (!writer->tick_timer_) {
        return absl::InternalError("Failed to schedule the video share worker tick");
    }
    return writer;
}

void VideoShareWriter::OnWorkerTick() {
    if (listener_) {
        auto locked = display_.lock();
        if (locked && !locked->AcquireLatestFrame().removed) {
            return;
        }
        // The display went away (e.g. it was recreated): detach and retry.
        listener_.reset();
        display_.reset();
    }

    auto display = displays_.GetDisplay(options_.display_id);
    if (!display.ok()) {
        return;
    }
    auto locked = display->lock();
    if (!locked) {
        return;
    }
    listener_ = locked->AddFrameListener(
            [pump = pump_](const FrameEvent& event) { pump->OnEvent(event); });
    display_ = locked;
    if (auto latest = locked->AcquireLatestFrame(); latest.frame) {
        pump_->OnEvent(latest.frame->event());
    }
}

void VideoShareWriter::ProcessFrame(FramePtr frame) {
    if (!frame) {
        return;
    }
    const Dimensions dimensions = frame->dimensions();
    if (dimensions.width == 0 || dimensions.height == 0) {
        return;
    }
    if (dimensions != last_dimensions_) {
        // The next write rebuilds the region for the new size. A frame kept for
        // the old region must not be written after it was replaced.
        throttle_.Cancel();
        last_dimensions_ = dimensions;
    }
    throttle_.Submit([this, frame = std::move(frame)] { PublishFrame(frame); });
}

void VideoShareWriter::PublishFrame(const FramePtr& frame) {
    const Dimensions dimensions = frame->dimensions();
    const uint32_t width = dimensions.width;
    const uint32_t height = dimensions.height;

    const absl::Time capture_time = frame->event().capture_time;
    const uint64_t ts_us = absl::ToUnixMicros(
            capture_time == absl::InfinitePast() ? absl::Now() : capture_time);

    const absl::Status status = frame_writer_.WriteBgra(
            width, height, ts_us, [&frame, width, height](Bgra8888Target target) -> absl::Status {
                // The bundled reader wants the pixels as BGRA, rows top-down, in
                // the display's native orientation (it does not rotate). The
                // pipeline hands us RGBA, which is the same 4 bytes per pixel
                // with R and B swapped.
                const ReadRequest request{
                    .rotation = ImageRotation::kRotation0,
                    .output = {0, 0},
                };
                auto result = frame->ReadInto(
                        request, [&](const ReadLayout& layout) -> absl::StatusOr<Rgba8888Target> {
                            if (layout.dimensions.width != width ||
                                layout.dimensions.height != height) {
                                return absl::InternalError(absl::StrCat(
                                        "Unexpected RGBA layout ", layout.dimensions.width, "x",
                                        layout.dimensions.height, ", expected ", width, "x",
                                        height));
                            }
                            return Rgba8888Target{.plane = target.plane};
                        });
                if (!result.ok()) {
                    return result.status();
                }
                uint8_t* pixels = target.plane.data.data();
                for (size_t i = 0; i + 3 < target.plane.data.size(); i += 4) {
                    std::swap(pixels[i], pixels[i + 2]);
                }
                return absl::OkStatus();
            });
    if (!status.ok()) {
        LOG(WARNING) << "Failed to share display frame: " << status;
        // Keep the frame when the region could not be created or grown (for
        // example because a Windows reader still holds the old, smaller
        // mapping). Retry on the same timer mechanism: a newer frame replaces
        // this one and stopping the share cancels it. A failed frame read is
        // not retried: it was already replaced by opaque black.
        if (!frame_writer_.has_region()) {
            throttle_.RetryAfter([this, frame] { PublishFrame(frame); }, kRegionRetryInterval);
        }
    }
}

void VideoShareWriter::SchedulePendingPublish(absl::Duration delay) {
    // libuv timers have millisecond resolution; a sub-millisecond remainder
    // would turn into a zero-delay timer that fires early again and again.
    if (delay <= absl::ZeroDuration()) {
        delay = absl::Milliseconds(1);
    }
    if (!pending_timer_) {
        pending_timer_ = worker_->CreateTimer([this] {
            throttle_.RunPending();
            return false;
        });
    }
    pending_timer_->Schedule(delay);
}

}  // namespace goldfish::display
