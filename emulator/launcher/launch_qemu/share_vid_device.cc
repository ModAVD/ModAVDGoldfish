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

#include <utility>

namespace android::goldfish {

ShareVidDevice::ShareVidDevice(bool enabled) : Device("share_vid"), enabled_(enabled) {}

absl::Status ShareVidDevice::initialize(const EmulatorConfig& /*emulator*/) {
    return absl::OkStatus();
}

absl::flat_hash_map<std::string, std::string> ShareVidDevice::getQemuEnv(
        const EmulatorConfig& /*emulator*/) const {
    absl::flat_hash_map<std::string, std::string> env;
    if (enabled_) {
        env.emplace("ANDROID_EMU_SHARE_VID", "1");
    }
    return env;
}

}  // namespace android::goldfish
