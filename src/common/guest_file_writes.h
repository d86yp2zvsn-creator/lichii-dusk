// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>

#include "common/common_types.h"

namespace Common {

/// Steady-clock time (ms) of the guest's last file write (IFile Write / SetSize / Flush,
/// IFileSystem create / delete / rename / commit). A frontend stopping the emulation waits while
/// this is recent, so a save the game writes on exit is not cut between its body and its checksum.
inline std::atomic<s64> last_guest_file_write_ms{0};

[[nodiscard]] inline s64 GuestFileWriteClockMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline void NoteGuestFileWrite() noexcept {
    last_guest_file_write_ms.store(GuestFileWriteClockMs(), std::memory_order_relaxed);
}

/// Milliseconds since the last guest file write (a large value when there was none).
[[nodiscard]] inline s64 MsSinceGuestFileWrite() noexcept {
    const s64 last = last_guest_file_write_ms.load(std::memory_order_relaxed);
    return last == 0 ? (s64{1} << 40) : GuestFileWriteClockMs() - last;
}

} // namespace Common
