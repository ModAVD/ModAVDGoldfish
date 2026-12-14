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

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/time/time.h"

#include "goldfish/memory/named_shared_memory.h"

namespace goldfish::display {
namespace {

std::string UniqueName() {
    static int counter = 0;
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return "a8_share_test_" + std::to_string(now) + "_" + std::to_string(++counter);
}

absl::Status FillBgra(Bgra8888Target target) {
    uint8_t value = 0;
    for (size_t i = 0; i < target.plane.data.size(); i += 4) {
        target.plane.data[i + 0] = value++;
        target.plane.data[i + 1] = value++;
        target.plane.data[i + 2] = value++;
        target.plane.data[i + 3] = 0xFF;
    }
    return absl::OkStatus();
}

// A deterministic BGRA pattern; every byte of every pixel differs per seed.
std::vector<uint8_t> Pattern(uint32_t width, uint32_t height, uint32_t seed) {
    std::vector<uint8_t> pixels(VideoShareBgraBytes(width, height));
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const size_t i = (static_cast<size_t>(y) * width + x) * 4;
            pixels[i + 0] = static_cast<uint8_t>(x * 37 + y * 11 + seed);      // B
            pixels[i + 1] = static_cast<uint8_t>(x * 5 + y * 53 + seed * 3);  // G
            pixels[i + 2] = static_cast<uint8_t>(x * 97 + y * 7 + seed * 5);  // R
            pixels[i + 3] = static_cast<uint8_t>(x * 13 + y * 29 + seed);     // A
        }
    }
    return pixels;
}

// A region factory that creates the real region except for `failure_count`
// calls starting at the given 1-based call, where it fails like a Windows
// region that cannot be grown because a reader still holds the old mapping.
VideoShareFrameWriter::RegionFactory FailingRegionFactory(int first_failure, int failure_count) {
    auto calls = std::make_shared<int>(0);
    return [calls, first_failure, failure_count](const std::string& name, size_t size,
                                                 std::unique_ptr<memory::NamedSharedMemory>* region)
                   -> absl::Status {
        const int call = ++*calls;
        if (call >= first_failure && call < first_failure + failure_count) {
            return absl::UnavailableError("the old region is still held");
        }
        auto created = std::make_unique<memory::NamedSharedMemory>(name, size);
        if (absl::Status status = created->Create(); !status.ok()) {
            return status;
        }
        *region = std::move(created);
        return absl::OkStatus();
    };
}

VideoShareFrameWriter::RegionFactory FailingRegionFactory(int fail_on_call) {
    return FailingRegionFactory(fail_on_call, 1);
}

// ---- the bundled reader, rewritten ----
//
// This mirrors mx_copy_frame() in the bundled screenshot library
// (ref/reader/core.c in the task reference); that library is another project's
// code, so it is not copied into this repo. Constants and behavior follow:
//   - MX_HEADER_SIZE = 24, MX_MAX_COPY_ATTEMPTS = 3 (ref/reader/mx_internal.h)
//   - mx_video_info { width, height, fps, frame_number, ts_us }
//   - a tightly packed BGRA row copy (ref/reader/core.c, convert_row)
//   - the size check against the mapping, always at 4 bytes per pixel
//   - "copy again while frame_number changed", at most three attempts

constexpr size_t kReaderHeaderBytes = 24;
constexpr int kReaderMaxCopyAttempts = 3;

enum ReaderResult {
    kReaderOk = 0,
    kReaderNotReady = -3,  // MODAVD_E_NOT_READY
    kReaderResized = -4,   // MODAVD_E_RESIZED: close and reopen
};

struct ReaderFrame {
    std::vector<uint8_t> bgra;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frame_number = 0;
    uint64_t ts_us = 0;
};

ReaderResult ReadLikeBundledReader(const memory::NamedSharedMemory& memory, size_t region_size,
                                   ReaderFrame* out) {
    const auto* info = static_cast<const volatile VideoShareInfo*>(memory.Get());
    const uint32_t width = info->width;
    const uint32_t height = info->height;
    out->width = width;
    out->height = height;
    out->frame_number = info->frame_number;
    out->ts_us = info->ts_us;
    if (width == 0 || height == 0) {
        return kReaderNotReady;
    }
    if (kReaderHeaderBytes + static_cast<uint64_t>(width) * height * 4 > region_size) {
        return kReaderResized;
    }
    out->bgra.resize(static_cast<size_t>(width) * height * 4);
    const uint8_t* src = static_cast<const uint8_t*>(memory.Get()) + kReaderHeaderBytes;
    // Rows are tightly packed (stride = width * 4), so one memcpy is the same
    // bytes as the reader's per-row convert_row() copy for its BGRA output.
    for (int attempt = 0; attempt < kReaderMaxCopyAttempts; ++attempt) {
        const uint32_t before = info->frame_number;
        std::memcpy(out->bgra.data(), src, out->bgra.size());
        const uint32_t after = info->frame_number;
        out->frame_number = after;
        out->ts_us = info->ts_us;
        if (after == before) {
            break;
        }
    }
    return kReaderOk;
}

TEST(VideoShareTest, HeaderLayoutMatchesTheBundledReader) {
    EXPECT_EQ(sizeof(VideoShareInfo), 24U);
    EXPECT_EQ(offsetof(VideoShareInfo, width), 0U);
    EXPECT_EQ(offsetof(VideoShareInfo, height), 4U);
    EXPECT_EQ(offsetof(VideoShareInfo, fps), 8U);
    EXPECT_EQ(offsetof(VideoShareInfo, frame_number), 12U);
    EXPECT_EQ(offsetof(VideoShareInfo, ts_us), 16U);
    EXPECT_EQ(kVideoShareHeaderBytes, 24U);
}

TEST(VideoShareTest, NameMatchesTheBundledReader) {
    EXPECT_EQ(VideoShareName(5554), "videmulator5554");
    EXPECT_EQ(VideoShareName(6000), "videmulator6000");

    memory::NamedSharedMemory memory(VideoShareName(5554), 1);
#ifdef _WIN32
    EXPECT_EQ(memory.ObjectName(), "SHM_videmulator5554");
#else
    EXPECT_EQ(memory.ObjectName(), "/videmulator5554");
#endif
}

TEST(VideoShareTest, BgraSizeIsWidthTimesHeightTimesFour) {
    EXPECT_EQ(VideoShareBgraBytes(1, 1), 4U);
    EXPECT_EQ(VideoShareBgraBytes(3, 3), 36U);
    EXPECT_EQ(VideoShareBgraBytes(5, 3), 60U);
    EXPECT_EQ(VideoShareBgraBytes(640, 480), 640U * 480U * 4);
    EXPECT_EQ(VideoShareBgraBytes(1920, 1080), 1920U * 1080U * 4);
}

TEST(VideoShareTest, FrameNumberIncrementsByTwoAndFpsCarriesTheSeqlockFlag) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);
    ASSERT_TRUE(writer.WriteBgra(4, 2, 111, FillBgra).ok());
    EXPECT_EQ(writer.sequence(), 2U);

    memory::NamedSharedMemory memory(name, kVideoShareHeaderBytes + VideoShareBgraBytes(4, 2));
    ASSERT_TRUE(memory.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    const auto* info = static_cast<const VideoShareInfo*>(memory.Get());
    EXPECT_EQ(info->width, 4U);
    EXPECT_EQ(info->height, 2U);
    // The bundled reader ignores the flag; it stays part of the classic format.
    EXPECT_EQ(info->fps & kVideoShareSeqlockFlag, kVideoShareSeqlockFlag);
    EXPECT_EQ(info->fps & ~kVideoShareSeqlockFlag, 30U);
    EXPECT_EQ(info->frame_number, 2U);
    EXPECT_EQ(info->ts_us, 111U);

    ASSERT_TRUE(writer.WriteBgra(4, 2, 222, FillBgra).ok());
    EXPECT_EQ(writer.sequence(), 4U);
    EXPECT_EQ(info->frame_number, 4U);
    EXPECT_EQ(info->ts_us, 222U);
}

// The point of this test: write known images with our writer, then read them
// back with the bundled reader's algorithm and compare every byte.
TEST(VideoShareTest, BundledReaderLogicReadsWriterOutputPixelExact) {
    struct Case {
        uint32_t width;
        uint32_t height;
        const char* label;
    };
    const Case cases[] = {
            {8, 4, "landscape"},
            {4, 8, "portrait"},
            {5, 3, "odd width and height"},
    };
    for (const Case& test_case : cases) {
        SCOPED_TRACE(test_case.label);
        const std::string name = UniqueName();
        VideoShareFrameWriter writer(name, 30);
        std::unique_ptr<memory::NamedSharedMemory> reader;
        for (uint32_t frame_index = 1; frame_index <= 3; ++frame_index) {
            const std::vector<uint8_t> original =
                    Pattern(test_case.width, test_case.height, frame_index);
            const uint64_t ts_us = 1000 + frame_index;
            ASSERT_TRUE(writer
                                .WriteBgra(test_case.width, test_case.height, ts_us,
                                           [&](Bgra8888Target target) {
                                               EXPECT_EQ(target.plane.stride,
                                                         static_cast<size_t>(test_case.width) * 4);
                                               EXPECT_EQ(target.plane.data.size(),
                                                         original.size());
                                               std::memcpy(target.plane.data.data(),
                                                           original.data(), original.size());
                                               return absl::OkStatus();
                                           })
                                .ok());
            if (!reader) {
                reader = std::make_unique<memory::NamedSharedMemory>(
                        name, kVideoShareHeaderBytes + VideoShareBgraBytes(test_case.width,
                                                                           test_case.height));
                ASSERT_TRUE(
                        reader->Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
            }
            ReaderFrame read;
            ASSERT_EQ(ReadLikeBundledReader(*reader, reader->Size(), &read), kReaderOk);
            EXPECT_EQ(read.width, test_case.width);
            EXPECT_EQ(read.height, test_case.height);
            EXPECT_EQ(read.frame_number, frame_index * 2);
            EXPECT_EQ(read.ts_us, ts_us);
            ASSERT_EQ(read.bgra.size(), original.size());
            size_t mismatches = 0;
            for (size_t i = 0; i < original.size(); ++i) {
                mismatches += read.bgra[i] != original[i] ? 1 : 0;
            }
            EXPECT_EQ(mismatches, 0U);
        }
    }
}

TEST(VideoShareTest, FailedReadPublishesOpaqueBlackAndCompletesTheSequence) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);
    const absl::Status status =
            writer.WriteBgra(3, 3, 7, [](Bgra8888Target) { return absl::InternalError("no frame"); });
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(writer.sequence(), 2U);

    memory::NamedSharedMemory memory(name, kVideoShareHeaderBytes + VideoShareBgraBytes(3, 3));
    ASSERT_TRUE(memory.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ReaderFrame read;
    ASSERT_EQ(ReadLikeBundledReader(memory, memory.Size(), &read), kReaderOk);
    EXPECT_EQ(read.frame_number, 2U);
    EXPECT_EQ(read.ts_us, 7U);
    ASSERT_EQ(read.bgra.size(), VideoShareBgraBytes(3, 3));
    for (size_t i = 0; i < read.bgra.size(); i += 4) {
        EXPECT_EQ(read.bgra[i + 0], 0U) << i;
        EXPECT_EQ(read.bgra[i + 1], 0U) << i;
        EXPECT_EQ(read.bgra[i + 2], 0U) << i;
        EXPECT_EQ(read.bgra[i + 3], 0xFFU) << i;
    }
}

TEST(VideoShareTest, RegionGrowsWhenTheResolutionChanges) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);
    ASSERT_TRUE(writer.WriteBgra(2, 2, 1, FillBgra).ok());
    ASSERT_TRUE(writer.WriteBgra(8, 4, 2, FillBgra).ok());

    memory::NamedSharedMemory memory(name, kVideoShareHeaderBytes + VideoShareBgraBytes(8, 4));
    ASSERT_TRUE(memory.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ReaderFrame read;
    ASSERT_EQ(ReadLikeBundledReader(memory, memory.Size(), &read), kReaderOk);
    EXPECT_EQ(read.width, 8U);
    EXPECT_EQ(read.height, 4U);
    EXPECT_EQ(read.frame_number, writer.sequence());
}

TEST(VideoShareTest, GrowingRegionTellsAttachedReadersToReopen) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);
    ASSERT_TRUE(writer.WriteBgra(2, 2, 1, FillBgra).ok());

    memory::NamedSharedMemory reader(
            name, kVideoShareHeaderBytes + VideoShareBgraBytes(2, 2));
    ASSERT_TRUE(reader.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ReaderFrame frame;
    ASSERT_EQ(ReadLikeBundledReader(reader, reader.Size(), &frame), kReaderOk);
    EXPECT_EQ(frame.width, 2U);

    // On Windows the attached reader keeps the old, smaller object alive, so
    // the writer cannot create the bigger one yet. On POSIX the same shm object
    // is grown in place. Either way the old mapping must learn the new size.
    const absl::Status grew = writer.WriteBgra(8, 4, 2, FillBgra);
    ASSERT_EQ(ReadLikeBundledReader(reader, reader.Size(), &frame), kReaderResized);
    reader.Close();

    if (!grew.ok()) {
        ASSERT_TRUE(writer.WriteBgra(8, 4, 2, FillBgra).ok());
    }
    memory::NamedSharedMemory reopened(name,
                                       kVideoShareHeaderBytes + VideoShareBgraBytes(8, 4));
    ASSERT_TRUE(reopened.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ASSERT_EQ(ReadLikeBundledReader(reopened, reopened.Size(), &frame), kReaderOk);
    EXPECT_EQ(frame.width, 8U);
    EXPECT_EQ(frame.height, 4U);
}

TEST(VideoShareTest, CreatingASmallerRegionAgainFailsOnWindows) {
    const std::string name = UniqueName();
    memory::NamedSharedMemory small(name, 4096);
    ASSERT_TRUE(small.Create().ok());

    memory::NamedSharedMemory large(name, 8192);
    const absl::Status status = large.Create();
#ifdef _WIN32
    // The existing object cannot hold the requested size; never treat the
    // old, smaller mapping as the new region.
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), absl::StatusCode::kOutOfRange);
    EXPECT_FALSE(large.IsOpen());
#else
    // POSIX grows the same shm object in place.
    EXPECT_TRUE(status.ok()) << status;
    EXPECT_TRUE(large.IsOpen());
#endif
}

TEST(VideoShareTest, FailedRegionGrowthKeepsTheFrameAndRetries) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30, FailingRegionFactory(2));

    const std::vector<uint8_t> small = Pattern(2, 2, 11);
    ASSERT_TRUE(writer
                        .WriteBgra(2, 2, 100,
                                   [&small](Bgra8888Target target) {
                                       std::memcpy(target.plane.data.data(), small.data(),
                                                   small.size());
                                       return absl::OkStatus();
                                   })
                        .ok());
    memory::NamedSharedMemory old_reader(name, kVideoShareHeaderBytes + VideoShareBgraBytes(2, 2));
    ASSERT_TRUE(old_reader.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());

    absl::Time now = absl::FromUnixSeconds(5000);
    absl::Duration scheduled_delay = absl::InfiniteDuration();
    LatestActionThrottle throttle(absl::Milliseconds(33), [&now] { return now; },
                                  [&](absl::Duration delay) { scheduled_delay = delay; });

    const std::vector<uint8_t> large = Pattern(8, 4, 12);
    std::function<void()> publish;
    publish = [&] {
        const absl::Status status =
                writer.WriteBgra(8, 4, 200, [&large](Bgra8888Target target) {
                    std::memcpy(target.plane.data.data(), large.data(), large.size());
                    return absl::OkStatus();
                });
        if (!status.ok()) {
            throttle.RetryAfter(publish, absl::Milliseconds(300));
        }
    };
    throttle.Submit(publish);

    // The grow failed: the frame is kept, a retry is armed, no new region.
    ASSERT_TRUE(throttle.has_pending());
    EXPECT_EQ(scheduled_delay, absl::Milliseconds(300));
    EXPECT_FALSE(writer.has_region());

    // The old region only learned the new dimensions; its pixels are intact.
    const auto* old_info = static_cast<const VideoShareInfo*>(old_reader.Get());
    EXPECT_EQ(old_info->width, 8U);
    EXPECT_EQ(old_info->height, 4U);
    const auto* old_pixels =
            static_cast<const uint8_t*>(old_reader.Get()) + kVideoShareHeaderBytes;
    EXPECT_EQ(std::memcmp(old_pixels, small.data(), small.size()), 0);

    now += absl::Milliseconds(300);
    throttle.RunPending();
    EXPECT_FALSE(throttle.has_pending());

    memory::NamedSharedMemory reader(name, kVideoShareHeaderBytes + VideoShareBgraBytes(8, 4));
    ASSERT_TRUE(reader.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ReaderFrame read;
    ASSERT_EQ(ReadLikeBundledReader(reader, reader.Size(), &read), kReaderOk);
    ASSERT_EQ(read.bgra.size(), large.size());
    EXPECT_EQ(std::memcmp(read.bgra.data(), large.data(), large.size()), 0);
}

TEST(VideoShareTest, NewerFrameReplacesTheRegionRetry) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30, FailingRegionFactory(2));
    ASSERT_TRUE(writer.WriteBgra(2, 2, 1, FillBgra).ok());

    absl::Time now = absl::FromUnixSeconds(6000);
    LatestActionThrottle throttle(absl::Milliseconds(33), [&now] { return now; },
                                  [](absl::Duration) {});

    const std::vector<uint8_t> older = Pattern(8, 4, 21);
    const std::vector<uint8_t> newer = Pattern(8, 4, 22);
    std::function<void()> publish_older;
    publish_older = [&] {
        const absl::Status status =
                writer.WriteBgra(8, 4, 100, [&older](Bgra8888Target target) {
                    std::memcpy(target.plane.data.data(), older.data(), older.size());
                    return absl::OkStatus();
                });
        if (!status.ok()) {
            throttle.RetryAfter(publish_older, absl::Milliseconds(300));
        }
    };
    throttle.Submit(publish_older);
    ASSERT_TRUE(throttle.has_pending());

    // A newer frame arrives while the retry waits; it replaces the retry but
    // keeps the retry delay instead of shortening it to the frame interval.
    now += absl::Milliseconds(100);
    throttle.Submit([&] {
        EXPECT_TRUE(writer
                            .WriteBgra(8, 4, 200,
                                       [&newer](Bgra8888Target target) {
                                           std::memcpy(target.plane.data.data(), newer.data(),
                                                       newer.size());
                                           return absl::OkStatus();
                                       })
                            .ok());
    });
    EXPECT_TRUE(throttle.has_pending());

    now += absl::Milliseconds(200);
    throttle.RunPending();
    EXPECT_FALSE(throttle.has_pending());

    // The replaced retry must not run later.
    now += absl::Milliseconds(300);
    throttle.RunPending();

    memory::NamedSharedMemory reader(name, kVideoShareHeaderBytes + VideoShareBgraBytes(8, 4));
    ASSERT_TRUE(reader.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ReaderFrame read;
    ASSERT_EQ(ReadLikeBundledReader(reader, reader.Size(), &read), kReaderOk);
    ASSERT_EQ(read.bgra.size(), newer.size());
    EXPECT_EQ(std::memcmp(read.bgra.data(), newer.data(), newer.size()), 0);
}

// ---- the rate limiter that keeps the last frame ----

// Submits one BGRA frame through `throttle`; the write happens when the
// throttle runs the action (immediately or at the end of the window).
void SubmitPattern(LatestActionThrottle& throttle, VideoShareFrameWriter& writer,
                   const std::vector<uint8_t>& pixels, uint32_t width, uint32_t height,
                   uint64_t ts_us) {
    throttle.Submit([&writer, pixels, width, height, ts_us] {
        EXPECT_TRUE(writer
                            .WriteBgra(width, height, ts_us,
                                       [&pixels](Bgra8888Target target) {
                                           EXPECT_EQ(target.plane.data.size(), pixels.size());
                                           std::memcpy(target.plane.data.data(), pixels.data(),
                                                       pixels.size());
                                           return absl::OkStatus();
                                       })
                            .ok());
    });
}

TEST(VideoShareTest, ThrottledFrameIsPublishedWhenTheRateLimitWindowEnds) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);

    absl::Time now = absl::FromUnixSeconds(1000);
    absl::Duration scheduled_delay = absl::InfiniteDuration();
    int schedule_calls = 0;
    LatestActionThrottle throttle(
            absl::Milliseconds(33), [&now] { return now; },
            [&](absl::Duration delay) {
                scheduled_delay = delay;
                ++schedule_calls;
            });

    const std::vector<uint8_t> first = Pattern(4, 2, 1);
    const std::vector<uint8_t> second = Pattern(4, 2, 2);

    SubmitPattern(throttle, writer, first, 4, 2, 111);
    EXPECT_FALSE(throttle.has_pending());
    EXPECT_EQ(writer.sequence(), 2U);

    now += absl::Milliseconds(5);
    SubmitPattern(throttle, writer, second, 4, 2, 222);
    EXPECT_TRUE(throttle.has_pending());
    ASSERT_EQ(schedule_calls, 1);
    EXPECT_EQ(scheduled_delay, absl::Milliseconds(28));
    // The frame inside the window is only kept, not written yet.
    EXPECT_EQ(writer.sequence(), 2U);

    // No further frame event arrives: the scheduled task alone must publish it.
    now += scheduled_delay;
    throttle.RunPending();
    EXPECT_FALSE(throttle.has_pending());
    EXPECT_EQ(writer.sequence(), 4U);

    memory::NamedSharedMemory memory(name, kVideoShareHeaderBytes + VideoShareBgraBytes(4, 2));
    ASSERT_TRUE(memory.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ReaderFrame read;
    ASSERT_EQ(ReadLikeBundledReader(memory, memory.Size(), &read), kReaderOk);
    EXPECT_EQ(read.ts_us, 222U);
    ASSERT_EQ(read.bgra.size(), second.size());
    EXPECT_EQ(std::memcmp(read.bgra.data(), second.data(), second.size()), 0);
}

TEST(VideoShareTest, OnlyTheNewestThrottledFrameIsKept) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);

    absl::Time now = absl::FromUnixSeconds(2000);
    absl::Duration scheduled_delay = absl::InfiniteDuration();
    LatestActionThrottle throttle(absl::Milliseconds(33), [&now] { return now; },
                                  [&](absl::Duration delay) { scheduled_delay = delay; });

    const std::vector<uint8_t> first = Pattern(4, 2, 3);
    const std::vector<uint8_t> second = Pattern(4, 2, 4);
    const std::vector<uint8_t> third = Pattern(4, 2, 5);

    SubmitPattern(throttle, writer, first, 4, 2, 1);
    now += absl::Milliseconds(5);
    SubmitPattern(throttle, writer, second, 4, 2, 2);
    now += absl::Milliseconds(5);
    SubmitPattern(throttle, writer, third, 4, 2, 3);
    EXPECT_TRUE(throttle.has_pending());
    // The second frame was replaced, so the deadline is still the first one's.
    EXPECT_EQ(scheduled_delay, absl::Milliseconds(23));

    now += scheduled_delay;
    throttle.RunPending();
    EXPECT_FALSE(throttle.has_pending());
    EXPECT_EQ(writer.sequence(), 4U);

    memory::NamedSharedMemory memory(name, kVideoShareHeaderBytes + VideoShareBgraBytes(4, 2));
    ASSERT_TRUE(memory.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ReaderFrame read;
    ASSERT_EQ(ReadLikeBundledReader(memory, memory.Size(), &read), kReaderOk);
    EXPECT_EQ(read.ts_us, 3U);
    ASSERT_EQ(read.bgra.size(), third.size());
    EXPECT_EQ(std::memcmp(read.bgra.data(), third.data(), third.size()), 0);
}

TEST(VideoShareTest, EarlyTimerKeepsThePendingFrame) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);

    absl::Time now = absl::FromUnixSeconds(3000);
    absl::Duration scheduled_delay = absl::InfiniteDuration();
    LatestActionThrottle throttle(absl::Milliseconds(33), [&now] { return now; },
                                  [&](absl::Duration delay) { scheduled_delay = delay; });

    const std::vector<uint8_t> first = Pattern(4, 2, 6);
    const std::vector<uint8_t> second = Pattern(4, 2, 7);

    SubmitPattern(throttle, writer, first, 4, 2, 1);
    now += absl::Milliseconds(5);
    SubmitPattern(throttle, writer, second, 4, 2, 2);

    // The timer fires before the window ended (millisecond timer resolution).
    now += absl::Milliseconds(20);
    throttle.RunPending();
    EXPECT_TRUE(throttle.has_pending());
    EXPECT_EQ(scheduled_delay, absl::Milliseconds(8));
    EXPECT_EQ(writer.sequence(), 2U);

    now += scheduled_delay;
    throttle.RunPending();
    EXPECT_FALSE(throttle.has_pending());
    EXPECT_EQ(writer.sequence(), 4U);
}

TEST(VideoShareTest, StoppedShareDoesNotPublishThePendingFrame) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);

    absl::Time now = absl::FromUnixSeconds(4000);
    absl::Duration scheduled_delay = absl::InfiniteDuration();
    LatestActionThrottle throttle(absl::Milliseconds(33), [&now] { return now; },
                                  [&](absl::Duration delay) { scheduled_delay = delay; });

    const std::vector<uint8_t> first = Pattern(4, 2, 8);
    const std::vector<uint8_t> second = Pattern(4, 2, 9);

    SubmitPattern(throttle, writer, first, 4, 2, 333);
    now += absl::Milliseconds(1);
    SubmitPattern(throttle, writer, second, 4, 2, 444);
    ASSERT_TRUE(throttle.has_pending());

    // Stopping the share drops the kept frame (VideoShareWriter's destructor).
    throttle.Cancel();
    EXPECT_FALSE(throttle.has_pending());

    // Even if the already scheduled task runs, nothing may be written.
    now += scheduled_delay;
    throttle.RunPending();
    EXPECT_EQ(writer.sequence(), 2U);

    memory::NamedSharedMemory memory(name, kVideoShareHeaderBytes + VideoShareBgraBytes(4, 2));
    ASSERT_TRUE(memory.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ReaderFrame read;
    ASSERT_EQ(ReadLikeBundledReader(memory, memory.Size(), &read), kReaderOk);
    EXPECT_EQ(read.ts_us, 333U);
    ASSERT_EQ(read.bgra.size(), first.size());
    EXPECT_EQ(std::memcmp(read.bgra.data(), first.data(), first.size()), 0);
}

TEST(VideoShareTest, StoppedShareDropsLaterFramesWithoutArmingTheTimer) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);

    absl::Time now = absl::FromUnixSeconds(8000);
    int schedule_calls = 0;
    LatestActionThrottle throttle(absl::Milliseconds(33), [&now] { return now; },
                                  [&](absl::Duration) { ++schedule_calls; });

    throttle.Stop();
    throttle.Submit([&] { EXPECT_TRUE(writer.WriteBgra(4, 2, 1, FillBgra).ok()); });
    EXPECT_EQ(schedule_calls, 0);
    EXPECT_FALSE(throttle.has_pending());

    now += absl::Milliseconds(33);
    throttle.RunPending();
    EXPECT_EQ(writer.sequence(), 0U);
}

TEST(VideoShareTest, StoppingBeforeAQueuedFrameRunsDoesNotReviveTheTimer) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30);

    absl::Time now = absl::FromUnixSeconds(9000);
    absl::Duration scheduled_delay = absl::InfiniteDuration();
    int schedule_calls = 0;
    LatestActionThrottle throttle(absl::Milliseconds(33), [&now] { return now; },
                                  [&](absl::Duration delay) {
                                      scheduled_delay = delay;
                                      ++schedule_calls;
                                  });

    const std::vector<uint8_t> first = Pattern(4, 2, 31);
    const std::vector<uint8_t> second = Pattern(4, 2, 32);
    auto write = [&](const std::vector<uint8_t>& pixels, uint64_t ts_us) {
        EXPECT_TRUE(writer
                            .WriteBgra(4, 2, ts_us,
                                       [&pixels](Bgra8888Target target) {
                                           std::memcpy(target.plane.data.data(), pixels.data(),
                                                       pixels.size());
                                           return absl::OkStatus();
                                       })
                            .ok());
    };

    throttle.Submit([&] { write(first, 1); });
    now += absl::Milliseconds(1);
    throttle.Submit([&] { write(second, 2); });
    ASSERT_TRUE(throttle.has_pending());
    const int calls_before_stop = schedule_calls;

    // The share starts tearing down while the second frame is still queued.
    throttle.Stop();
    now += scheduled_delay;
    throttle.RunPending();

    // The queued frame neither ran nor re-armed the timer.
    EXPECT_EQ(schedule_calls, calls_before_stop);
    EXPECT_EQ(writer.sequence(), 2U);

    memory::NamedSharedMemory memory(name, kVideoShareHeaderBytes + VideoShareBgraBytes(4, 2));
    ASSERT_TRUE(memory.Open(memory::NamedSharedMemory::AccessMode::kReadOnly).ok());
    ReaderFrame read;
    ASSERT_EQ(ReadLikeBundledReader(memory, memory.Size(), &read), kReaderOk);
    EXPECT_EQ(read.ts_us, 1U);
    ASSERT_EQ(read.bgra.size(), first.size());
    EXPECT_EQ(std::memcmp(read.bgra.data(), first.data(), first.size()), 0);
}

TEST(VideoShareTest, StoppingCancelsTheRegionRetry) {
    const std::string name = UniqueName();
    VideoShareFrameWriter writer(name, 30, FailingRegionFactory(2, 100));
    ASSERT_TRUE(writer.WriteBgra(2, 2, 1, FillBgra).ok());

    absl::Time now = absl::FromUnixSeconds(7000);
    int schedule_calls = 0;
    LatestActionThrottle throttle(absl::Milliseconds(33), [&now] { return now; },
                                  [&](absl::Duration) { ++schedule_calls; });

    int publish_attempts = 0;
    std::function<void()> publish;
    publish = [&] {
        ++publish_attempts;
        const absl::Status status = writer.WriteBgra(8, 4, 2, FillBgra);
        if (!status.ok()) {
            throttle.RetryAfter(publish, absl::Milliseconds(300));
        }
    };
    throttle.Submit(publish);
    EXPECT_EQ(publish_attempts, 1);
    ASSERT_TRUE(throttle.has_pending());

    // The retry fails again and arms another one.
    now += absl::Milliseconds(300);
    throttle.RunPending();
    EXPECT_EQ(publish_attempts, 2);
    ASSERT_TRUE(throttle.has_pending());
    const int calls_before_stop = schedule_calls;

    throttle.Stop();
    EXPECT_FALSE(throttle.has_pending());
    now += absl::Seconds(10);
    throttle.RunPending();
    EXPECT_EQ(publish_attempts, 2);
    EXPECT_EQ(schedule_calls, calls_before_stop);
}

}  // namespace
}  // namespace goldfish::display
