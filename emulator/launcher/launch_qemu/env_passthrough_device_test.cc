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

#include "env_passthrough_device.h"

#include <gtest/gtest.h>

#include "gmock/gmock.h"

#include "android/base/testing/test_system.h"
#include "android/status/status_matcher_macros.h"
#include "fake_emulator.h"

namespace android::goldfish::test {

using ::testing::IsEmpty;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

TEST(EnvPassthroughDeviceTest, EmptyWhenNoAllowedVarsSet) {
    base::TestSystem sys("");
    FakeEmulator emu;

    EnvPassthroughDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()), IsEmpty());
    EXPECT_THAT(dev.getQemuEnv(emu.config()), IsEmpty());
}

TEST(EnvPassthroughDeviceTest, PassesThroughAllowedVarsAndIgnoresDisallowedVars) {
    base::TestSystem sys("");
    sys.EnvSet("PATH", "/usr/bin:/bin");
    sys.EnvSet("XDG_RUNTIME_DIR", "/run/user/1000");
    sys.EnvSet("PULSE_RUNTIME_PATH", "/run/user/cat/audio");
    sys.EnvSet("HOME", "/home/user");
    sys.EnvSet("AEMU_UPLOAD_CONSENT", "never");
    sys.EnvSet("TMPDIR", "/host/tmpdir");
    sys.EnvSet("TEMP", "/host/temp");
    sys.EnvSet("TMP", "/host/tmp");
    sys.EnvSet("UNALLOWED_SECRET_VAR", "should_not_be_passed");

    FakeEmulator emu;

    EnvPassthroughDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                UnorderedElementsAre(
                        Pair("PATH", "/usr/bin:/bin"), Pair("XDG_RUNTIME_DIR", "/run/user/1000"),
                        Pair("PULSE_RUNTIME_PATH", "/run/user/cat/audio"),
                        Pair("HOME", "/home/user"), Pair("AEMU_UPLOAD_CONSENT", "never")));
}

TEST(EnvPassthroughDeviceTest, WindowsVulkanOverlaySwitchesKeepTheirValues) {
    base::TestSystem sys("");
    sys.EnvSet("DISABLE_RTSS_LAYER", "1");
    sys.EnvSet("DISABLE_VULKAN_OBS_CAPTURE", "1");
    sys.EnvSet("HEYBOX_OVERLAY_VK_DISABLE", "0");
    sys.EnvSet("DISABLE_VK_LAYER_TENCENT_wegame_cross_overlay_1", "1");
    sys.EnvSet("EOS_OVERLAY_DISABLE_VULKAN_WIN64", "1");
    sys.EnvSet("DISABLE_VK_LAYER_VALVE_steam_overlay_1", "1");
    sys.EnvSet("VK_INSTANCE_LAYERS", "unrelated");
    FakeEmulator emu;
    EnvPassthroughDevice dev;

    EXPECT_OK(dev.initialize(emu.config()));
#ifdef _WIN32
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                UnorderedElementsAre(
                        Pair("DISABLE_RTSS_LAYER", "1"), Pair("DISABLE_VULKAN_OBS_CAPTURE", "1"),
                        Pair("HEYBOX_OVERLAY_VK_DISABLE", "0"),
                        Pair("DISABLE_VK_LAYER_TENCENT_wegame_cross_overlay_1", "1"),
                        Pair("EOS_OVERLAY_DISABLE_VULKAN_WIN64", "1"),
                        Pair("DISABLE_VK_LAYER_VALVE_steam_overlay_1", "1")));
#else
    EXPECT_THAT(dev.getQemuEnv(emu.config()), IsEmpty());
#endif
}

TEST(EnvPassthroughDeviceTest, DoesNotAddEmptyOrUnsetVulkanOverlaySwitches) {
    base::TestSystem sys("");
    sys.EnvSet("DISABLE_RTSS_LAYER", "");
    sys.EnvSet("HEYBOX_OVERLAY_VK_DISABLE", "");
    sys.EnvSet("VK_INSTANCE_LAYERS", "unrelated");
    sys.EnvSet("PATH", "/example");
    FakeEmulator emu;
    EnvPassthroughDevice dev;

    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuEnv(emu.config()), UnorderedElementsAre(Pair("PATH", "/example")));
}

}  // namespace android::goldfish::test
