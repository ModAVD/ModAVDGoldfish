// Copyright (C) 2026 ModAVD contributors. SPDX-License-Identifier: Apache-2.0
#pragma once

namespace android::emulation::control::keyboard {

// The dispatcher still owns every stream and arbitrates shared holds.
// This gate only preserves the final virtual keyboard release across VM pause.
class EscapeReleaseGate {
  public:
    template <class Send>
    void Write(bool can_deliver, bool down, Send send) {
        if (!can_deliver) {
            if (!down && down_) pending_up_ = true;
            return;  // Do not synthesize a new press that occurred while stopped.
        }
        Flush(true, send);
        if (down || down_) {
            send(down);
            down_ = down;
        }
    }

    template <class Send>
    void Flush(bool can_deliver, Send send) {
        if (can_deliver && pending_up_) {
            pending_up_ = false;
            down_ = false;
            send(false);
        }
    }

    void Reset() {
        down_ = false;
        pending_up_ = false;
    }

  private:
    bool down_ = false;
    bool pending_up_ = false;
};

}  // namespace android::emulation::control::keyboard
