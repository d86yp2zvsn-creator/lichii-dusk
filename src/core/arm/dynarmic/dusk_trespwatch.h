// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Thin client, log only (T7 trespasser log, 2026-11-22): decode of the struggle message 0x59 for the log line
// "Dusk host: tresp 0x59 ...". Layout from the Server program (dusk_struggle.h head comment + dusk_awards.h
// PutChr, READ), bits LSB first:
//   4 bits subtype; 5 bits (phase counter low half, clamped -1..15) + 1; the trespasser id = 4 bits group + 1
//   (0 = none) then index + 1 in IndexBits(count[group]) bits (count = the game's handle count table, V8
//   [main+0x59e92a8], 16 x s32); then the subtype's body (cancel 0: 2 bits reason).
// Pure header (no emulator types) so a stand-alone test can include it.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace Core::DuskHost::TrespWatch {

struct Bits {
    std::string_view d;
    std::size_t at = 0;
    bool ok = true;
    std::uint32_t Get(int n) {
        std::uint32_t v = 0;
        for (int i = 0; i < n; ++i, ++at) {
            if (at / 8 >= d.size()) {
                ok = false;
                return v;
            }
            v |= static_cast<std::uint32_t>((static_cast<unsigned char>(d[at / 8]) >> (at % 8)) & 1u) << i;
        }
        return v;
    }
};

// 0x14fc020..0x14fc050: the count is clamped to 1..0xffe (0 or less, or more: 0xffe) (dusk_awards.h).
inline int IndexBits(std::int32_t count) {
    std::uint32_t c = count < 0 ? 0u : static_cast<std::uint32_t>(count);
    if (c - 1 >= 0xffe) c = 0xffe;
    int n = 0;
    for (std::uint32_t v = c + 1; v != 0; v >>= 1) ++n;
    return n;
}

inline const char* SubtypeName(std::uint32_t s) {
    switch (s) {
    case 0x0: return "cancel";
    case 0x1: return "result list";
    case 0x3: return "join request";
    case 0x4: return "accept / activate";
    case 0x5: return "member left";
    case 0x6: return "member dead";
    case 0xb: case 0xd: case 0xe: return "after-result";
    case 0xf: return "target (console, 1/s)";
    default: return "?";
    }
}

struct Decoded {
    bool ok = false;
    std::uint32_t subtype = 0;
    int phase = 0;                       // the 5-bit field - 1
    std::optional<std::uint16_t> chr;    // nullopt = no id (group 0) or unreadable
    bool chr_none = false;               // group field 0
    int reason = -1;                     // subtype 0: 2 bits
};

/// counts = the 16 handle counts, or nullptr when they could not be read (then no id is decoded).
inline Decoded Decode59(std::string_view payload, const std::int32_t* counts) {
    Decoded out;
    Bits b{payload};
    out.subtype = b.Get(4);
    out.phase = static_cast<int>(b.Get(5)) - 1;
    if (!b.ok) return out;
    out.ok = true;
    const std::uint32_t g = b.Get(4);
    if (!b.ok) return out;
    if (g == 0) {
        out.chr_none = true;
        b.Get(IndexBits(-1));
    } else if (counts && g <= 15) {
        const std::uint32_t v = b.Get(IndexBits(counts[g - 1]));
        if (b.ok && v != 0) out.chr = static_cast<std::uint16_t>((g - 1) << 12 | ((v - 1) & 0xfff));
    } else {
        return out; // id width unknown: stop here
    }
    if (out.subtype == 0 && b.ok) {
        const std::uint32_t r = b.Get(2);
        if (b.ok) out.reason = static_cast<int>(r);
    }
    return out;
}

} // namespace Core::DuskHost::TrespWatch
