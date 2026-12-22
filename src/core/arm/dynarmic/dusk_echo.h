// SPDX-License-Identifier: GPL-3.0-or-later
// Echo log, receive side (EDEN_NX2_DUSK_ECHO_LOG=1; read only, log only): what one member poll of the
// movement / state streams 0x00 / 0x02 / 0x03 at 0x1cd8480 handed the game (T16, 2026-11-25).
//
// Why a classifier: T14 counted a poll as "new data" when the buffer or the time stamp out (x5) differed
// after the poll from before it. In match m6-m1795578353-6 (after a leave) that counter followed the
// PREVIOUS poll's data: a poll that starts on a buffer another entry's poll just filled, and gets nothing,
// still changes it (the game's receive writes the buffer / clears the time stamp), so it was counted as
// data - while the 0x03 apply callback 0x179e400 stayed 1:1. Now:
//   data   = the time stamp out is non-zero after the poll and buffer or time stamp changed (a delivery:
//            the receive writes the sender's game clock there, dusk_client.cpp relay path);
//   dup    = a data result whose bytes AND time stamp equal the last data result of the same type on this
//            game thread (the same datagram handed twice; `dup_of` = the entry that got it first);
//   write  = changed, but the time stamp out is 0 after it (no delivery: a cleared / rewritten buffer);
//   none   = nothing changed.
// Without a time stamp pointer (x5 = 0) a change counts as data (as T14).
// Limit (read only): the same bytes handed again into the SAME buffer with the same time stamp leave it
// unchanged and read as "none" - for 0x03 the apply callback count is the check for that case.
// Pure: no game memory, no logging (stand-alone test C:\dusk\tests\dusk_echo_test.cpp).
#pragma once

#include <array>
#include <cstdint>

namespace Core::DuskHost::Echo {

constexpr std::size_t kSnap = 32; // bytes of the receive buffer compared

struct PollSample {
    std::uint64_t key = 0;
    std::array<std::uint8_t, kSnap> before{}, after{};
    std::uint32_t n = 0;            // bytes compared (<= kSnap)
    bool has_time = false;          // x5 was a readable pointer
    std::uint32_t tbefore = 0, tafter = 0;
};

enum class PollResult { None, Data, Dup, Write };

// the last data result of one type on one game thread
struct LastData {
    bool valid = false;
    std::uint64_t key = 0;
    std::array<std::uint8_t, kSnap> bytes{};
    std::uint32_t n = 0;
    std::uint32_t time = 0;
};

// Classify one poll; updates `last` on data. `dup_of` = the entry key that got the duplicated data first.
inline PollResult Classify(const PollSample& s, LastData& last, std::uint64_t* dup_of = nullptr) {
    const bool changed = s.after != s.before || (s.has_time && s.tafter != s.tbefore);
    if (!changed) return PollResult::None;
    if (s.has_time && s.tafter == 0) return PollResult::Write;
    if (last.valid && s.has_time && last.n == s.n && last.bytes == s.after && last.time == s.tafter) {
        if (dup_of) *dup_of = last.key;
        return PollResult::Dup;
    }
    last.valid = true;
    last.key = s.key;
    last.bytes = s.after;
    last.n = s.n;
    last.time = s.has_time ? s.tafter : 0;
    return PollResult::Data;
}

constexpr int TypeIndex(std::uint8_t type) { return type == 0x00 ? 0 : type == 0x02 ? 1 : type == 0x03 ? 2 : -1; }

} // namespace Core::DuskHost::Echo
