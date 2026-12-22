// SPDX-License-Identifier: GPL-3.0-or-later
// The Duskbloods Network Test stand-in Host: the "netclock on" rule (master list J008, message 0x39).
//
// READ (2026-11-18, helper small_c, Ghidra copy w4; session update code 0x1cd1fa0..0x1cd2640, no
// Ghidra function there - read from the disassembly):
// - 0x1cd21d8..0x1cd2208: when the flag byte [session+0x168c] is set and a net-stats value is non
//   zero, the console sends 0x39 (4 bytes, all zero) to the HOST ENTRY (iface vtable +0x48) and
//   clears the flag (our runs: one 0x39 per console, lr 0x1cd2208, data 00000000).
// - 0x1cd24e8..0x1cd2570: every update it polls 0x39 (iface vtable +0x58, 4 bytes) and takes an
//   answer ONLY from the Host entry (from == [session+0x678]); then [session+0x14d4] = the 4 bytes
//   (used as f32), [session+0x14e0] = the tick count now, [session+0x14e8] = 0.
// - 0x1cd1fdc..0x1cd2020: each update [session+0x14e8] = seconds since that answer and the global
//   f32 [main+0x5b79314] (GOT 0x59e4428) = [+0x14d4] + those seconds = THE SERVER'S CLOCK.
// - FUN_710182e560 (0x182ec3c..): with at least one member and that clock > 0, the game clock
//   f32 [main+0x5b79310] (GOT 0x59e08e0, ~100 readers: message timestamps 0x6e / 0x2f senders,
//   the start list 0x10f3500, ...) is pulled to the server clock (1 % a frame, a jump when they
//   differ by 1/30 s or more) and the byte [GOT 0x59e4438] = 1; without an answer the clock stays
//   0 and every console runs its own game clock (what all our runs did).
// - Nothing in this code closes a session when no answer comes (the miss path only goes on with
//   the update) -> 0x39 is NOT the cause of the survivor closing after a leave (J008 question).
// So the original server answered 0x39 with its own time in seconds (f32). That is what this rule
// does.
//
// TEMPORARY STAND-IN: the EPOCH of the server clock. The original server's clock origin is not in
// the console code. The consoles of one test run on one PC, so the stand-in uses the PC's wall
// clock: seconds since local unix time modulo Period, plus Offset (always > 0; the game treats
// <= 0 as "no answer"). f32 keeps ~4 ms at these values. A match that spans the wrap (once every
// 11 h) gives two consoles answered on either side of it clocks 40000 s apart.
//
// This header has no emulator dependency, so a stand-alone test runs exactly this logic.

#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace Core::DuskHost::NetClock {

inline constexpr std::uint8_t Type = 0x39;
inline constexpr double Period = 40000.0; // TEMPORARY STAND-IN (see above)
inline constexpr double Offset = 1000.0;  // TEMPORARY STAND-IN: keeps the value > 0

// The server clock value (seconds, f32) for a wall-clock time in milliseconds since the epoch.
inline float ServerSeconds(long long wall_ms) {
    const long long period_ms = static_cast<long long>(Period * 1000.0);
    long long m = wall_ms % period_ms;
    if (m < 0) {
        m += period_ms;
    }
    return static_cast<float>(Offset + static_cast<double>(m) / 1000.0);
}

// The 0x39 answer: the f32 little-endian (the console copies the 4 bytes to [session+0x14d4]).
inline std::vector<std::uint8_t> Answer(long long wall_ms) {
    const float f = ServerSeconds(wall_ms);
    std::uint32_t u{};
    std::memcpy(&u, &f, 4);
    return {static_cast<std::uint8_t>(u), static_cast<std::uint8_t>(u >> 8),
            static_cast<std::uint8_t>(u >> 16), static_cast<std::uint8_t>(u >> 24)};
}

// The console's request is 4 bytes (all zero in every run); anything else is still answered (the
// console ignores the request content: it only waits for an answer from the Host entry).
inline bool IsRequest(std::uint8_t type) {
    return type == Type;
}

} // namespace Core::DuskHost::NetClock
