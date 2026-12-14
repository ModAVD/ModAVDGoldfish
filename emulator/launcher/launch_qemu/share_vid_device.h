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

#include <string>

#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"

#include "device.h"

namespace android::goldfish {

// Forwards the -share-vid switch to the QEMU/plugin process as an environment
// variable (ANDROID_EMU_SHARE_VID=1).
class ShareVidDevice : public Device {
  public:
    explicit ShareVidDevice(bool enabled);
    absl::Status initialize(const EmulatorConfig& emulator) override;
    absl::flat_hash_map<std::string, std::string> getQemuEnv(
            const EmulatorConfig& emulator) const override;

  private:
    const bool enabled_;
};

}  // namespace android::goldfish
