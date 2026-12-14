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

#include "share_vid_device.h"

#include <gtest/gtest.h>

#include "gmock/gmock.h"

#include "android/status/status_matcher_macros.h"
#include "fake_emulator.h"

namespace android::goldfish::test {

using ::testing::IsEmpty;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

TEST(ShareVidDeviceTest, DisabledEmitsNothing) {
    FakeEmulator emu;
    ShareVidDevice dev(false);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()), IsEmpty());
    EXPECT_THAT(dev.getQemuEnv(emu.config()), IsEmpty());
}

TEST(ShareVidDeviceTest, EnabledForwardsTheShareVidSwitch) {
    FakeEmulator emu;
    ShareVidDevice dev(true);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                UnorderedElementsAre(Pair("ANDROID_EMU_SHARE_VID", "1")));
}

}  // namespace android::goldfish::test
