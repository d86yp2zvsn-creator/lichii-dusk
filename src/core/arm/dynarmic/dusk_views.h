// SPDX-License-Identifier: GPL-3.0-or-later
// The thin client's fixed guest-memory views V1..V13 (SERVER_SPLIT_DESIGN.md 1.3, 2.1 point 5).
//
// Each view is ONE compiled-in read-only walk of the game's memory with a fixed byte layout.
// The server can only choose WHICH view it wants attached and WHEN (TypePolicy view masks,
// ViewAsk); it never sends an address. Nothing here writes guest memory.
//
// Pure header: no emulator and no feature header. The readers take any memory object M with
//   bool Valid(u64 address, u64 size); u8 R8(u64); u16 R16(u64); u32 R32(u64); u64 R64(u64)
// (the emulator glue adapts Core::Memory::Memory; the stand-alone test uses a fake), so the
// address chains themselves are tested. The Decode* functions are for the server (dusk-hostd):
// they turn a reading back into the values the Host read today (dusk_host.cpp ReadCountdown,
// ReadMembers, ReadOwnKey, ReadLevelView / ReadSiteView self part, ReadLocalPose, ReadPlayerChr,
// ReadSiteView / ReadAwardView sites, ReadHandleCounts, the "=3ally" kin keys, ReadBotViews /
// ReadAwardView CPU part / ReadCpuSkills, ReadStrikeView + RefreshStrikeLayout, the struggle3
// map 3 bounds, the "final clock" event object).
//
// Byte layouts (all little-endian, byte by byte; f32 = its IEEE bits as u32):
//  V1  countdown   f32 seconds left                               (Unreadable = the old -1)
//  V2  members     u8 n (<= 16) | n x (u64 key | u8 slot | u8 e0 | u8 e4 | u8 e8)
//  V3  own key     u64 ([[[main+0x5b3ce08]+0x12a0]+0xb78]; 0 = not readable, as today)
//  V4  own player  u8 flags (PlayerFlag) | s32 id | u8 slot | u8 cls | u8 level | u8 max_level |
//                  s32 cap | u32 above | u32 progress | u8 base      (fields 0 where a flag is clear)
//  V5  own pose    f32 x | f32 y | f32 z | u32 map
//  V6  players     u8 n (<= 101) | n x (u8 source 0 own / 1 table / 2 group | s32 id | u8 slot |
//                  f32 x | f32 y | f32 z | u32 map)   in the walk order of ReadPlayerChr
//  V7  sites       u8 flags (SiteFlag) | u8 n (<= 3) | n x (u8 region | u8 open byte +0x188 |
//                  u64 inside mask +0x20) | 12 x u8 per-slot S+0x520 | u8 S+0x750
//  V8  handles     16 x s32 ([main+0x59e92a8])
//  V9  kin keys    u64 key [[main+0x5b44e48]+0xc8]+0xb78 | u64 pointer [main+0x59e0030]
//  V10 bots        u8 n (<= 40) | n x (u8 index | u8 flags (BotFlag) | s32 id | u8 slot | u8 cls |
//                  u8 status +0x46b0 | u8 level | u8 max_level | u32 above | u32 progress |
//                  s32 cap | u8 base | u8 skills (0 / 1) [| 10 x (s32 row | u64 counters)])
//  V11 strike      u8 layout_valid | 16 x s32 handle max | 4 x (3 x f32 lo | 3 x f32 hi | u8 mode_on)
//                  | u8 has_default | 3 x f32 default | u8 ok | u8 has_pos | 3 x f32 pos |
//                  u8 nz (<= 64) | nz x (u16 handle | u8 flag38 | u8 has_pos | 3 x f32) |
//                  u8 nt (<= 64) | nt x (s32 player | u16 chosen | u8 active)
//  V12 map 3       u8 valid | 3 x f32 lo | 3 x f32 hi
//  V13 final obj   f32 countdown | u8 final event object [stage+0x3388] != 0
//  V14 own skills  u8 flags (SkillFlag) | s32 id P+0xd0 | s32 soul level P+0x6c | 10 x u64 skill counters
//                  P+0xbe0 + s x 8 (byte c = category c, stored, without the draw's bonus)   (fields 0 where a
//                  flag is clear; P as V4). For the Bloodsac draw (C088 B5.1, 2026-11-22): the category-2 level
//                  test reads SoulLv (s32 P+0x6c, FUN_7100e94320), NOT V4's byte P+0x4649 (the Goldblood stake
//                  count), and the caps test the console's own counters. An older client answers NotBuilt.
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "dusk_wire.h"

namespace DuskViews {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using DuskWire::Host::Reading;
using DuskWire::Host::ReadStatus;

enum View : u8 {
    Countdown = 1, Members = 2, OwnKey = 3, OwnPlayer = 4, OwnPose = 5, Players = 6, Sites = 7,
    Handles = 8, KinKeys = 9, Bots = 10, Strike = 11, Map3Bounds = 12, FinalObject = 13, OwnSkills = 14,
    LastView = 14,
};
constexpr u32 Bit(View v) { return 1u << v; }
constexpr u32 kKnownViews = ((1u << (LastView + 1)) - 1) & ~1u; // bits 1..14

inline const char* ViewName(u8 v) {
    switch (v) {
    case Countdown: return "V1 countdown";
    case Members: return "V2 members";
    case OwnKey: return "V3 own key";
    case OwnPlayer: return "V4 own player";
    case OwnPose: return "V5 own pose";
    case Players: return "V6 players";
    case Sites: return "V7 sites";
    case Handles: return "V8 handle counts";
    case KinKeys: return "V9 kin keys";
    case Bots: return "V10 bots";
    case Strike: return "V11 strike";
    case Map3Bounds: return "V12 map 3 bounds";
    case FinalObject: return "V13 final object";
    case OwnSkills: return "V14 own skills";
    default: return "unknown view";
    }
}

// game addresses (main offsets, build 14925E87E1ACD4D5E9D071AFEED230A1D4569F98; the same as
// dusk_host.cpp's reads)
constexpr u64 kWorldChrMan = 0x5b3cd88;
constexpr u64 kStage = 0x5b3cdf8;
constexpr u64 kSites = 0x5b3cdb0;
constexpr u64 kNet = 0x5b3ce08;
constexpr u64 kHandleTable = 0x59e92a8;
constexpr u64 kBounds = 0x59e0e98;
constexpr u64 kKinNet = 0x5b44e48;
constexpr u64 kKinVt = 0x59e0030;
constexpr u64 kPlayerTable = 0x5b57eb8;
constexpr u64 kStrikeDefault = 0x6b23850;
constexpr int kSiteSlots = 12;   // dusk_awards.h Awards::Slots
constexpr int kSkillSlots = 10;  // dusk_crystal.h Items::SkillSlots
constexpr std::size_t kMaxMembers = 16;

enum PlayerFlag : u8 {
    PlayerFound = 1,   // the pointer chain gave a player record pointer
    PlayerAligned4 = 2, // (P & 3) == 0
    PlayerAligned8 = 4, // (P & 7) == 0
    PlayerSmall = 8,    // P .. P+0x108 readable: id / slot
    PlayerLevels = 16,  // P .. P+0x4650 readable: cls / level / above / progress / base
    PlayerLimits = 32,  // P .. P+0x4784 readable: max_level / cap
};
enum SkillFlag : u8 {
    SkillsFound = 1,    // P != 0 and (P & 3) == 0
    SkillsSmall = 2,    // P .. P+0x108 readable: id
    SkillsLevel = 4,    // P .. P+0x70 readable: soul level
    SkillsCounters = 8, // P .. P+0xc30 readable: the ten counters
};
enum SiteFlag : u8 {
    SitesFound = 1,    // [main+0x5b3cdb0] != 0 and 8-aligned
    SitesSmall = 2,    // 0x500 bytes readable (ReadSiteView)
    SitesBig = 4,      // 0x758 bytes readable (ReadAwardView: per-slot bytes, S+0x750)
    SitesCountOk = 8,  // count +0x4f8 <= 3 (the entries follow)
};
enum BotFlag : u8 {
    BotSmall = 1,      // P .. P+0x108 readable (id / slot)
    BotStatus = 2,     // P .. P+0x46b8 readable (ReadBotViews: cls / status / level / ...)
    BotLimits = 4,     // P .. P+0x4784 readable (max_level / cap)
};

// ---------------------------------------------------------------- byte writer / reader
class W {
public:
    void U8(u8 v) { s.push_back(static_cast<char>(v)); }
    void U16(u16 v) { Le(v, 2); }
    void U32(u32 v) { Le(v, 4); }
    void U64(u64 v) { Le(v, 8); }
    void S32(s32 v) { Le(static_cast<u32>(v), 4); }
    void F32(float f) {
        u32 b;
        std::memcpy(&b, &f, 4);
        U32(b);
    }
    std::string s;

private:
    void Le(u64 v, int n) {
        for (int i = 0; i < n; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
    }
};
class R {
public:
    explicit R(std::string_view d) : d{d} {}
    bool U8(u8& v) { return Le(v, 1); }
    bool U16(u16& v) { return Le(v, 2); }
    bool U32(u32& v) { return Le(v, 4); }
    bool U64(u64& v) { return Le(v, 8); }
    bool S32(s32& v) {
        u32 x;
        if (!Le(x, 4)) return false;
        v = static_cast<s32>(x);
        return true;
    }
    bool F32(float& f) {
        u32 b;
        if (!Le(b, 4)) return false;
        std::memcpy(&f, &b, 4);
        return true;
    }
    bool End() const { return at == d.size(); }

private:
    template <typename T>
    bool Le(T& v, int n) {
        if (d.size() - at < static_cast<std::size_t>(n)) return false;
        u64 x = 0;
        for (int i = 0; i < n; ++i) x |= static_cast<u64>(static_cast<u8>(d[at + i])) << (8 * i);
        at += static_cast<std::size_t>(n);
        v = static_cast<T>(x);
        return true;
    }
    std::string_view d;
    std::size_t at = 0;
};

inline Reading Ok(u8 view, std::string data) { return Reading{view, ReadStatus::Ok, std::move(data)}; }
inline Reading Unreadable(u8 view) { return Reading{view, ReadStatus::Unreadable, {}}; }

// ---------------------------------------------------------------- the readers
template <typename M>
class Reader {
public:
    Reader(M& m, u64 base) : m{m}, base{base} {}

    // the pointer at an 8-aligned readable address, else 0 (the hooks' `pointer` lambda)
    u64 Ptr(u64 address) {
        if (address == 0 || (address & 7) != 0 || !m.Valid(address, 8)) return 0;
        return m.R64(address);
    }
    // as Ptr, and the value itself must be 8-aligned (ReadPlayerChr's lambda)
    u64 PtrA(u64 address) {
        const u64 v = Ptr(address);
        return (v & 7) == 0 ? v : 0;
    }
    float F(u64 address) {
        const u32 b = m.R32(address);
        float f;
        std::memcpy(&f, &b, 4);
        return f;
    }

    // V1: stage [main+0x5b3cdf8], timer +0x120, f32 +8 (ReadCountdown)
    std::optional<float> CountdownValue() {
        if (!m.Valid(base + kStage, 8)) return std::nullopt;
        const u64 stage = m.R64(base + kStage);
        if (stage == 0 || (stage & 7) != 0 || !m.Valid(stage + 0x120, 8)) return std::nullopt;
        const u64 timer = m.R64(stage + 0x120);
        if (timer == 0 || !m.Valid(timer + 8, 4)) return std::nullopt;
        const float left = F(timer + 8);
        if (!std::isfinite(left)) return std::nullopt;
        return left;
    }
    Reading ReadCountdown() {
        const auto left = CountdownValue();
        if (!left) return Unreadable(Countdown);
        W w;
        w.F32(*left);
        return Ok(Countdown, std::move(w.s));
    }

    // V2: [main+0x5b3ce08] entries [+0x1248, +0x1250), stride 0xf8 (ReadMembers / FindPeerEntry)
    Reading ReadMembers() {
        if (!m.Valid(base + kNet, 8)) return Unreadable(Members);
        const u64 b = m.R64(base + kNet);
        if (b == 0 || (b & 7) != 0 || !m.Valid(b + 0x1248, 16)) return Unreadable(Members);
        const u64 begin = m.R64(b + 0x1248), end = m.R64(b + 0x1250);
        W body;
        u8 n = 0;
        for (u64 e = begin; e < end && e - begin < 0xf8 * kMaxMembers; e += 0xf8) {
            if (!m.Valid(e, 0xf8)) break;
            body.U64(m.R64(e + 0x10));
            body.U8(m.R8(e + 0xd1));
            body.U8(m.R8(e + 0xe0));
            body.U8(m.R8(e + 0xe4));
            body.U8(m.R8(e + 0xe8));
            ++n;
        }
        W w;
        w.U8(n);
        w.s += body.s;
        return Ok(Members, std::move(w.s));
    }

    // V3: [[[main+0x5b3ce08]+0x12a0]+0xb78] (ReadOwnKey)
    Reading ReadOwnKey() {
        const u64 net = Ptr(base + kNet);
        const u64 account = net != 0 ? Ptr(net + 0x12a0) : 0;
        W w;
        w.U64(account != 0 ? Ptr(account + 0xb78) : 0);
        return Ok(OwnKey, std::move(w.s));
    }

    // the local player's character and its player record
    u64 LocalChr() {
        const u64 manager = Ptr(base + kWorldChrMan);
        return manager != 0 ? Ptr(manager + 0x1a8) : 0;
    }
    u64 LocalPlayer() {
        const u64 chr = LocalChr();
        const u64 data = chr != 0 ? Ptr(chr + 0x20) : 0;
        return data != 0 ? Ptr(data + 0x1d0) : 0;
    }

    // V4: P = [[[WorldChrMan]+0x1a8]+0x20]+0x1d0 (ReadLevelView, ReadSiteView / ReadAwardView self)
    Reading ReadOwnPlayer() {
        const u64 p = LocalPlayer();
        u8 flags = 0;
        s32 id = 0, cap = 0;
        u8 slot = 0, cls = 0, level = 0, max_level = 0, pbase = 0;
        u32 above = 0, progress = 0;
        if (p != 0) {
            flags |= PlayerFound;
            if ((p & 3) == 0) flags |= PlayerAligned4;
            if ((p & 7) == 0) flags |= PlayerAligned8;
            if (m.Valid(p, 0x108)) {
                flags |= PlayerSmall;
                id = static_cast<s32>(m.R32(p + 0xd0));
                slot = m.R8(p + 0x104);
            }
            if (m.Valid(p, 0x4650)) {
                flags |= PlayerLevels;
                cls = m.R8(p + 0x40d0);
                level = m.R8(p + 0x4649);
                above = m.R32(p + 0x78);
                progress = m.R32(p + 0x7c);
                pbase = m.R8(p + 0x110);
            }
            if (m.Valid(p, 0x4784)) {
                flags |= PlayerLimits;
                max_level = m.R8(p + 0x4648);
                cap = static_cast<s32>(m.R32(p + 0x4780));
            }
        }
        W w;
        w.U8(flags);
        w.S32(id);
        w.U8(slot);
        w.U8(cls);
        w.U8(level);
        w.U8(max_level);
        w.S32(cap);
        w.U32(above);
        w.U32(progress);
        w.U8(pbase);
        return Ok(OwnPlayer, std::move(w.s));
    }

    // V5: [[[chr+0x2470]+0xe8]+0x70] xyz, map chr+0x13b4 (ReadLocalPose)
    bool ChrPose(u64 chr, float out[3], u32& map, bool aligned_values) {
        auto p = [&](u64 a) { return aligned_values ? PtrA(a) : Ptr(a); };
        const u64 modules = chr != 0 ? p(chr + 0x2470) : 0;
        const u64 physics = modules != 0 ? p(modules + 0xe8) : 0;
        if (physics == 0 || !m.Valid(physics + 0x70, 12)) return false;
        for (int i = 0; i < 3; ++i) {
            out[i] = F(physics + 0x70 + 4 * static_cast<u64>(i));
            if (!std::isfinite(out[i]) || std::abs(out[i]) > 1.0e6f) return false;
        }
        map = m.R32(chr + 0x13b4);
        return true;
    }
    Reading ReadOwnPose() {
        const u64 chr = LocalChr();
        float pos[3];
        u32 map = 0;
        if (chr == 0 || !m.Valid(chr + 0x13b4, 4) || !ChrPose(chr, pos, map, false)) return Unreadable(OwnPose);
        W w;
        for (float f : pos) w.F32(f);
        w.U32(map);
        return Ok(OwnPose, std::move(w.s));
    }

    // V6: every player character ReadPlayerChr would look at, in its order
    Reading ReadPlayers() {
        const u64 manager = PtrA(base + kWorldChrMan);
        if (manager == 0) return Unreadable(Players);
        W body;
        u8 n = 0;
        auto look = [&](u64 chr, u8 source) {
            if (chr == 0 || !m.Valid(chr + 0x13b4, 4)) return;
            const u64 data = PtrA(chr + 0x20);
            const u64 player = data != 0 ? PtrA(data + 0x1d0) : 0;
            if (player == 0 || !m.Valid(player + 0xd0, 0x38)) return;
            float pos[3];
            u32 map = 0;
            if (!ChrPose(chr, pos, map, true)) return;
            body.U8(source);
            body.S32(static_cast<s32>(m.R32(player + 0xd0)));
            body.U8(m.R8(player + 0x104));
            for (float f : pos) body.F32(f);
            body.U32(map);
            ++n;
        };
        look(PtrA(manager + 0x1a8), 0);
        if (m.Valid(manager + 0x28, 4)) {
            const s32 count = static_cast<s32>(m.R32(manager + 0x28));
            const u64 table = PtrA(manager + 0x30);
            const int c = count < 0 ? 0 : (count > 64 ? 64 : count);
            for (int i = 0; table != 0 && i < c; ++i) look(PtrA(table + static_cast<u64>(i) * 0x38), 1);
        }
        if (m.Valid(manager + 0xe8, 4) && static_cast<s32>(m.R32(manager + 0xe8)) > 0) {
            const u64 table = PtrA(manager + 0xf0);
            for (int i = 0; table != 0 && i < 36; ++i) look(PtrA(table + static_cast<u64>(i) * 0x38), 2);
        }
        W w;
        w.U8(n);
        w.s += body.s;
        return Ok(Players, std::move(w.s));
    }

    // V7: the shelter manager [main+0x5b3cdb0] (ReadSiteView / ReadAwardView)
    Reading ReadSites() {
        const u64 sites = Ptr(base + kSites);
        u8 flags = 0;
        W body;
        u8 n = 0;
        if (sites != 0 && (sites & 7) == 0) {
            flags |= SitesFound;
            const bool small = m.Valid(sites, 0x500), big = m.Valid(sites, 0x758);
            if (small) flags |= SitesSmall;
            if (big) flags |= SitesBig;
            if (small) {
                const u64 count = m.R64(sites + 0x4f8);
                if (count <= 3) {
                    flags |= SitesCountOk;
                    for (u64 i = 0; i < count; ++i) {
                        const u64 entry = sites + 0x10 + i * 0x1a0;
                        body.U8(m.R8(entry));
                        body.U8(m.R8(entry + 0x188));
                        body.U64(m.R64(entry + 0x20));
                        ++n;
                    }
                }
            }
        }
        W w;
        w.U8(flags);
        w.U8(n);
        w.s += body.s;
        const bool big = (flags & SitesBig) != 0;
        for (int s = 0; s < kSiteSlots; ++s) w.U8(big ? m.R8(sites + 0x520 + static_cast<u64>(s)) : 0);
        w.U8(big ? m.R8(sites + 0x750) : 0);
        return Ok(Sites, std::move(w.s));
    }

    // V8: [main+0x59e92a8] 16 x s32 (ReadHandleCounts)
    std::optional<std::array<s32, 16>> HandleValues() {
        const u64 h = m.Valid(base + kHandleTable, 8) ? m.R64(base + kHandleTable) : 0;
        if (h == 0 || (h & 3) != 0 || !m.Valid(h, 16 * 4)) return std::nullopt;
        std::array<s32, 16> c{};
        for (std::size_t i = 0; i < 16; ++i) c[i] = static_cast<s32>(m.R32(h + 4 * i));
        return c;
    }
    Reading ReadHandles() {
        const auto c = HandleValues();
        if (!c) return Unreadable(Handles);
        W w;
        for (s32 v : *c) w.S32(v);
        return Ok(Handles, std::move(w.s));
    }

    // V9: the "=3ally" keys
    Reading ReadKinKeys() {
        const u64 net = Ptr(base + kKinNet);
        const u64 holder = net != 0 ? Ptr(net + 0xc8) : 0;
        W w;
        w.U64(holder != 0 ? Ptr(holder + 0xb78) : 0);
        w.U64(Ptr(base + kKinVt));
        return Ok(KinKeys, std::move(w.s));
    }

    // V10: [[main+0x5b57eb8]+0x58] 40 pointers (ReadBotViews, ReadAwardView CPU part, ReadCpuSkills)
    Reading ReadBots() {
        const u64 m2 = Ptr(base + kPlayerTable);
        const u64 table = m2 != 0 ? Ptr(m2 + 0x58) : 0;
        if (table == 0) return Unreadable(Bots);
        W body;
        u8 n = 0;
        for (int i = 0; i < 40; ++i) {
            const u64 p = Ptr(table + 8 * static_cast<u64>(i));
            if (p == 0 || !m.Valid(p, 0x108)) continue;
            u8 flags = BotSmall;
            const bool status = m.Valid(p, 0x46b8), limits = m.Valid(p, 0x4784);
            if (status) flags |= BotStatus;
            if (limits) flags |= BotLimits;
            const s32 id = static_cast<s32>(m.R32(p + 0xd0));
            body.U8(static_cast<u8>(i));
            body.U8(flags);
            body.S32(id);
            body.U8(m.R8(p + 0x104));
            body.U8(status ? m.R8(p + 0x40d0) : 0);
            body.U8(status ? m.R8(p + 0x46b0) : 0);
            body.U8(status ? m.R8(p + 0x4649) : 0);
            body.U8(limits ? m.R8(p + 0x4648) : 0);
            body.U32(status ? m.R32(p + 0x78) : 0);
            body.U32(status ? m.R32(p + 0x7c) : 0);
            body.S32(limits ? static_cast<s32>(m.R32(p + 0x4780)) : 0);
            body.U8(status ? m.R8(p + 0x110) : 0);
            // ReadCpuSkills: only a CPU record (class 4) has its skills read
            bool skills = false;
            std::array<s32, kSkillSlots> rows{};
            std::array<u64, kSkillSlots> counters{};
            rows.fill(-1);
            if (status && m.R8(p + 0x40d0) == 4) {
                const u64 over = Ptr(p + 0x5a8);
                const u64 a = over != 0 ? over : p + 0x430;
                const u64 entries = Ptr(a + 0x168);
                if (entries != 0 && m.Valid(entries + 12 * 0x50, 10 * 0x50)) {
                    skills = true;
                    for (int sl = 0; sl < kSkillSlots; ++sl) {
                        const u64 e = entries + static_cast<u64>(12 + sl) * 0x50;
                        if (m.R8(e + 0x48) == 0) continue;
                        const u64 row = Ptr(e + 8);
                        if (row != 0 && m.Valid(row + 0x288, 4)) {
                            rows[static_cast<std::size_t>(sl)] = static_cast<s32>(m.R32(row + 0x288));
                        }
                        counters[static_cast<std::size_t>(sl)] = m.R64(p + 0xbe0 + 8 * static_cast<u64>(sl));
                    }
                }
            }
            body.U8(skills ? 1 : 0);
            if (skills) {
                for (int sl = 0; sl < kSkillSlots; ++sl) {
                    body.S32(rows[static_cast<std::size_t>(sl)]);
                    body.U64(counters[static_cast<std::size_t>(sl)]);
                }
            }
            ++n;
        }
        W w;
        w.U8(n);
        w.s += body.s;
        return Ok(Bots, std::move(w.s));
    }

    // V11: RefreshStrikeLayout + ReadStrikeView
    Reading ReadStrike() {
        W w;
        // layout
        {
            const u64 handles = m.Valid(base + kHandleTable, 8) ? m.R64(base + kHandleTable) : 0;
            const u64 bp = m.Valid(base + kBounds, 8) ? m.R64(base + kBounds) : 0;
            const u64 bounds = bp != 0 && m.Valid(bp, 8) ? m.R64(bp) : 0;
            const bool valid = handles != 0 && bounds != 0 && m.Valid(handles, 16 * 4) &&
                               m.Valid(bounds + 0x1b20, 4 * 0x50);
            w.U8(valid ? 1 : 0);
            for (int c = 0; c < 16; ++c) w.S32(valid ? static_cast<s32>(m.R32(handles + 4 * static_cast<u64>(c))) : 0);
            for (int k = 0; k < 4; ++k) {
                const u64 e = bounds + static_cast<u64>(k) * 0x50 + 0x1b20;
                for (int axis = 0; axis < 3; ++axis) w.F32(valid ? F(e + 4 * static_cast<u64>(axis)) : 0.f);
                for (int axis = 0; axis < 3; ++axis) w.F32(valid ? F(e + 0x10 + 4 * static_cast<u64>(axis)) : 0.f);
                w.U8(valid && m.R8(e + 0x40) != 0 ? 1 : 0);
            }
        }
        // the default vector
        float d[3] = {0, 0, 0};
        bool has_default = false;
        if (m.Valid(base + kStrikeDefault, 12)) {
            for (int i = 0; i < 3; ++i) d[i] = F(base + kStrikeDefault + 4 * static_cast<u64>(i));
            has_default = std::isfinite(d[0]) && std::isfinite(d[1]) && std::isfinite(d[2]);
        }
        w.U8(has_default ? 1 : 0);
        for (float f : d) w.F32(f);
        auto position = [&](u64 chr, float& x, float& y, float& z) {
            const u64 modules = chr != 0 ? Ptr(chr + 0x2470) : 0;
            const u64 physics = modules != 0 ? Ptr(modules + 0xe8) : 0;
            if (physics == 0 || !m.Valid(physics + 0x70, 12)) return false;
            x = F(physics + 0x70);
            y = F(physics + 0x74);
            z = F(physics + 0x78);
            return std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
        };
        const u64 stage = Ptr(base + kStage);
        const u64 event = stage != 0 ? Ptr(stage + 0x2c0) : 0;
        bool ok = event != 0 && m.Valid(event, 0x148) && m.R8(event + 8) == 0x0a;
        const u64 manager = Ptr(base + kWorldChrMan);
        u64 zb = 0, ze = 0, tb = 0, te = 0;
        float px = 0, py = 0, pz = 0;
        bool has_pos = false;
        if (ok) {
            has_pos = manager != 0 && position(Ptr(manager + 0x1a8), px, py, pz);
            zb = m.R64(event + 0xf0);
            ze = m.R64(event + 0xf8);
            tb = m.R64(event + 0x130);
            te = m.R64(event + 0x138);
            if (ze < zb || (ze - zb) % 0x40 != 0 || (ze - zb) / 0x40 > 64 || te < tb || (te - tb) % 0x20 != 0 ||
                (te - tb) / 0x20 > 64 || (ze > zb && !m.Valid(zb, ze - zb)) || (te > tb && !m.Valid(tb, te - tb))) {
                ok = false;
            }
        }
        W zs, ts;
        u8 nz = 0, nt = 0;
        if (ok) {
            const u64 wcm8 = manager != 0 ? Ptr(manager + 8) : 0;
            const long long player_group = wcm8 != 0 && m.Valid(wcm8 + 8, 4)
                                               ? static_cast<long long>(static_cast<s32>(m.R32(wcm8 + 8))) + 2
                                               : -1;
            for (u64 e = zb; e < ze; e += 0x40) {
                const u16 handle = m.R16(e);
                const bool flag38 = m.R8(e + 0x38) != 0;
                const u32 group = handle >> 12, index = handle & 0xfff;
                float x = 0, y = 0, z = 0;
                bool zpos = false;
                if (manager != 0 && handle != 0xffff && static_cast<long long>(group) != player_group) {
                    const u64 table = Ptr(manager + 0x4a0 + 8 * static_cast<u64>(group));
                    if (table != 0 && m.Valid(table, 0x10) && static_cast<s32>(index) < static_cast<s32>(m.R32(table))) {
                        const u64 entries = Ptr(table + 8);
                        const u64 chr = entries != 0 ? Ptr(entries + index * 0x38) : 0;
                        zpos = position(chr, x, y, z);
                    }
                }
                zs.U16(handle);
                zs.U8(flag38 ? 1 : 0);
                zs.U8(zpos ? 1 : 0);
                zs.F32(x);
                zs.F32(y);
                zs.F32(z);
                ++nz;
            }
            for (u64 e = tb; e < te; e += 0x20) {
                ts.S32(static_cast<s32>(m.R32(e)));
                ts.U16(m.R16(e + 0x18));
                ts.U8(m.R8(e + 0x1c) != 0 ? 1 : 0);
                ++nt;
            }
        }
        w.U8(ok ? 1 : 0);
        w.U8(has_pos ? 1 : 0);
        w.F32(px);
        w.F32(py);
        w.F32(pz);
        w.U8(nz);
        w.s += zs.s;
        w.U8(nt);
        w.s += ts.s;
        return Ok(Strike, std::move(w.s));
    }

    // V12: [[main+0x59e0e98]] + 3 x 0x50 + 0x1b40 / 0x1b50, valid byte +0x1b60 (ReadAwardView)
    Reading ReadMap3Bounds() {
        const u64 bounds = Ptr(Ptr(base + kBounds));
        W w;
        bool valid = false;
        float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
        if (bounds != 0) {
            const u64 e = bounds + 3 * 0x50;
            if (m.Valid(e + 0x1b40, 0x21) && m.R8(e + 0x1b60) != 0) {
                valid = true;
                for (int axis = 0; axis < 3; ++axis) {
                    lo[axis] = F(e + 0x1b40 + 4 * static_cast<u64>(axis));
                    hi[axis] = F(e + 0x1b50 + 4 * static_cast<u64>(axis));
                }
            }
        }
        w.U8(valid ? 1 : 0);
        for (float f : lo) w.F32(f);
        for (float f : hi) w.F32(f);
        return Ok(Map3Bounds, std::move(w.s));
    }

    // V13: the "final clock" look: the countdown and [stage+0x3388] != 0
    Reading ReadFinalObject() {
        const u64 stage = m.Valid(base + kStage, 8) ? m.R64(base + kStage) : 0;
        const u64 timer = stage != 0 && m.Valid(stage + 0x120, 8) ? m.R64(stage + 0x120) : 0;
        if (timer == 0 || !m.Valid(timer + 8, 4) || !m.Valid(stage + 0x3388, 8)) return Unreadable(FinalObject);
        W w;
        w.F32(F(timer + 8));
        w.U8(m.R64(stage + 0x3388) != 0 ? 1 : 0);
        return Ok(FinalObject, std::move(w.s));
    }

    // V14: P as V4; SoulLv s32 P+0x6c, counters u64 P+0xbe0 + s x 8 (C088 B5.1)
    Reading ReadOwnSkills() {
        const u64 p = LocalPlayer();
        u8 flags = 0;
        s32 id = 0, soul = 0;
        std::array<u64, kSkillSlots> counters{};
        if (p != 0 && (p & 3) == 0) {
            flags |= SkillsFound;
            if (m.Valid(p, 0x108)) {
                flags |= SkillsSmall;
                id = static_cast<s32>(m.R32(p + 0xd0));
            }
            if (m.Valid(p, 0x70)) {
                flags |= SkillsLevel;
                soul = static_cast<s32>(m.R32(p + 0x6c));
            }
            if (m.Valid(p, 0xbe0 + 8 * kSkillSlots)) {
                flags |= SkillsCounters;
                for (int s = 0; s < kSkillSlots; ++s) {
                    const u64 at = p + 0xbe0 + 8 * static_cast<u64>(s);
                    counters[static_cast<std::size_t>(s)] =
                        static_cast<u64>(m.R32(at)) | static_cast<u64>(m.R32(at + 4)) << 32;
                }
            }
        }
        W w;
        w.U8(flags);
        w.S32(id);
        w.S32(soul);
        for (const u64 c : counters) {
            w.U32(static_cast<u32>(c));
            w.U32(static_cast<u32>(c >> 32));
        }
        return Ok(OwnSkills, std::move(w.s));
    }
    Reading Read(u8 view) {
        switch (view) {
        case Countdown: return ReadCountdown();
        case Members: return ReadMembers();
        case OwnKey: return ReadOwnKey();
        case OwnPlayer: return ReadOwnPlayer();
        case OwnPose: return ReadOwnPose();
        case Players: return ReadPlayers();
        case Sites: return ReadSites();
        case Handles: return ReadHandles();
        case KinKeys: return ReadKinKeys();
        case Bots: return ReadBots();
        case Strike: return ReadStrike();
        case Map3Bounds: return ReadMap3Bounds();
        case FinalObject: return ReadFinalObject();
        case OwnSkills: return ReadOwnSkills();
        default: return Reading{view, ReadStatus::NotBuilt, {}};
        }
    }
    // the views of a mask, in id order (unknown bits -> NotBuilt readings; bit 0 ignored);
    // at most DuskWire::Host::kMaxReadings, a reading over kMaxReadingBytes -> Unreadable
    DuskWire::Host::Readings ReadMask(u32 mask) {
        DuskWire::Host::Readings out;
        std::size_t total = 0;
        for (u8 v = 1; v <= DuskWire::Host::kMaxView && out.size() < DuskWire::Host::kMaxReadings; ++v) {
            if (!(mask & (1u << v))) continue;
            Reading r = Read(v);
            if (r.data.size() > DuskWire::Host::kMaxReadingBytes ||
                total + r.data.size() > DuskWire::Host::kMaxReadingsTotal) {
                r = Unreadable(v);
            }
            total += r.data.size();
            out.push_back(std::move(r));
        }
        return out;
    }

private:
    M& m;
    u64 base;
};

// ---------------------------------------------------------------- decoders (server side)
struct Member {
    u64 key = 0;
    u8 slot = 0, e0 = 0, e4 = 0, e8 = 0;
};
struct OwnPlayerView {
    u8 flags = 0;
    s32 id = 0, cap = 0;
    u8 slot = 0, cls = 0, level = 0, max_level = 0, base = 0;
    u32 above = 0, progress = 0;
};
struct OwnSkillsView {
    u8 flags = 0;
    s32 id = 0, soul_level = 0;
    std::array<std::array<u8, 8>, kSkillSlots> counters{}; // [slot][category]
};
struct Pose {
    float x = 0, y = 0, z = 0;
    u32 map = 0;
};
struct PlayerRec {
    u8 source = 0;
    s32 id = 0;
    u8 slot = 0;
    Pose pose;
};
struct Site {
    u8 region = 0, open_byte = 0;
    u64 inside = 0;
};
struct SitesView {
    u8 flags = 0;
    std::vector<Site> sites;
    std::array<u8, kSiteSlots> per_slot{};
    u8 s750 = 0;
};
struct Bot {
    u8 index = 0, flags = 0;
    s32 id = 0;
    u8 slot = 0, cls = 0, status = 0, level = 0, max_level = 0, base = 0;
    u32 above = 0, progress = 0;
    s32 cap = 0;
    bool skills = false;
    std::array<s32, kSkillSlots> rows{};
    std::array<u64, kSkillSlots> counters{};
};
struct StrikeView {
    bool layout_valid = false;
    std::array<s32, 16> handle_max{};
    float lo[4][3]{}, hi[4][3]{};
    bool mode_on[4]{};
    bool has_default = false;
    float dx = 0, dy = 0, dz = 0;
    bool ok = false, has_pos = false;
    float x = 0, y = 0, z = 0;
    struct Zep {
        u16 handle = 0;
        bool flag38 = false, has_pos = false;
        float x = 0, y = 0, z = 0;
    };
    struct Target {
        s32 player = 0;
        u16 chosen = 0;
        bool active = false;
    };
    std::vector<Zep> zeps;
    std::vector<Target> targets;
};
struct Map3View {
    bool valid = false;
    float lo[3]{}, hi[3]{};
};
struct FinalObjectView {
    float left = 0;
    bool exists = false;
};

inline bool Usable(const Reading& r, u8 view) { return r.view == view && r.status == ReadStatus::Ok; }

inline std::optional<float> DecodeCountdown(const Reading& r) {
    if (!Usable(r, Countdown)) return std::nullopt;
    R d{r.data};
    float f;
    if (!d.F32(f) || !d.End()) return std::nullopt;
    return f;
}
inline std::optional<std::vector<Member>> DecodeMembers(const Reading& r) {
    if (!Usable(r, Members)) return std::nullopt;
    R d{r.data};
    u8 n;
    if (!d.U8(n) || n > kMaxMembers) return std::nullopt;
    std::vector<Member> out(n);
    for (Member& m : out) {
        if (!d.U64(m.key) || !d.U8(m.slot) || !d.U8(m.e0) || !d.U8(m.e4) || !d.U8(m.e8)) return std::nullopt;
    }
    if (!d.End()) return std::nullopt;
    return out;
}
inline std::optional<u64> DecodeOwnKey(const Reading& r) {
    if (!Usable(r, OwnKey)) return std::nullopt;
    R d{r.data};
    u64 k;
    if (!d.U64(k) || !d.End()) return std::nullopt;
    return k;
}
inline std::optional<OwnPlayerView> DecodeOwnPlayer(const Reading& r) {
    if (!Usable(r, OwnPlayer)) return std::nullopt;
    R d{r.data};
    OwnPlayerView v;
    if (!d.U8(v.flags) || !d.S32(v.id) || !d.U8(v.slot) || !d.U8(v.cls) || !d.U8(v.level) || !d.U8(v.max_level) ||
        !d.S32(v.cap) || !d.U32(v.above) || !d.U32(v.progress) || !d.U8(v.base) || !d.End()) {
        return std::nullopt;
    }
    return v;
}
inline std::optional<OwnSkillsView> DecodeOwnSkills(const Reading& r) {
    if (!Usable(r, OwnSkills)) return std::nullopt;
    R d{r.data};
    OwnSkillsView v;
    if (!d.U8(v.flags) || !d.S32(v.id) || !d.S32(v.soul_level)) return std::nullopt;
    for (auto& slot : v.counters) {
        for (u8& c : slot) {
            if (!d.U8(c)) return std::nullopt;
        }
    }
    if (!d.End()) return std::nullopt;
    return v;
}
inline bool DecodePoseBody(R& d, Pose& p) { return d.F32(p.x) && d.F32(p.y) && d.F32(p.z) && d.U32(p.map); }
inline std::optional<Pose> DecodeOwnPose(const Reading& r) {
    if (!Usable(r, OwnPose)) return std::nullopt;
    R d{r.data};
    Pose p;
    if (!DecodePoseBody(d, p) || !d.End()) return std::nullopt;
    return p;
}
inline std::optional<std::vector<PlayerRec>> DecodePlayers(const Reading& r) {
    if (!Usable(r, Players)) return std::nullopt;
    R d{r.data};
    u8 n;
    if (!d.U8(n)) return std::nullopt;
    std::vector<PlayerRec> out(n);
    for (PlayerRec& p : out) {
        if (!d.U8(p.source) || p.source > 2 || !d.S32(p.id) || !d.U8(p.slot) || !DecodePoseBody(d, p.pose)) {
            return std::nullopt;
        }
    }
    if (!d.End()) return std::nullopt;
    return out;
}
// ReadPlayerChr(id): the first record of that id
inline const PlayerRec* FindPlayer(const std::vector<PlayerRec>& v, s32 id) {
    for (const PlayerRec& p : v) {
        if (p.id == id) return &p;
    }
    return nullptr;
}
inline std::optional<SitesView> DecodeSites(const Reading& r) {
    if (!Usable(r, Sites)) return std::nullopt;
    R d{r.data};
    SitesView v;
    u8 n;
    if (!d.U8(v.flags) || !d.U8(n) || n > 3) return std::nullopt;
    v.sites.resize(n);
    for (Site& s : v.sites) {
        if (!d.U8(s.region) || !d.U8(s.open_byte) || !d.U64(s.inside)) return std::nullopt;
    }
    for (u8& b : v.per_slot) {
        if (!d.U8(b)) return std::nullopt;
    }
    if (!d.U8(v.s750) || !d.End()) return std::nullopt;
    return v;
}
inline std::optional<std::array<s32, 16>> DecodeHandles(const Reading& r) {
    if (!Usable(r, Handles)) return std::nullopt;
    R d{r.data};
    std::array<s32, 16> c{};
    for (s32& v : c) {
        if (!d.S32(v)) return std::nullopt;
    }
    if (!d.End()) return std::nullopt;
    return c;
}
struct KinKeyView {
    u64 key = 0, vt = 0;
};
inline std::optional<KinKeyView> DecodeKinKeys(const Reading& r) {
    if (!Usable(r, KinKeys)) return std::nullopt;
    R d{r.data};
    KinKeyView k;
    if (!d.U64(k.key) || !d.U64(k.vt) || !d.End()) return std::nullopt;
    return k;
}
inline std::optional<std::vector<Bot>> DecodeBots(const Reading& r) {
    if (!Usable(r, Bots)) return std::nullopt;
    R d{r.data};
    u8 n;
    if (!d.U8(n) || n > 40) return std::nullopt;
    std::vector<Bot> out(n);
    for (Bot& b : out) {
        u8 sk;
        if (!d.U8(b.index) || !d.U8(b.flags) || !d.S32(b.id) || !d.U8(b.slot) || !d.U8(b.cls) || !d.U8(b.status) ||
            !d.U8(b.level) || !d.U8(b.max_level) || !d.U32(b.above) || !d.U32(b.progress) || !d.S32(b.cap) ||
            !d.U8(b.base) || !d.U8(sk) || sk > 1) {
            return std::nullopt;
        }
        b.skills = sk == 1;
        b.rows.fill(-1);
        if (b.skills) {
            for (int sl = 0; sl < kSkillSlots; ++sl) {
                if (!d.S32(b.rows[static_cast<std::size_t>(sl)]) || !d.U64(b.counters[static_cast<std::size_t>(sl)])) {
                    return std::nullopt;
                }
            }
        }
    }
    if (!d.End()) return std::nullopt;
    return out;
}
inline std::optional<StrikeView> DecodeStrike(const Reading& r) {
    if (!Usable(r, Strike)) return std::nullopt;
    R d{r.data};
    StrikeView v;
    u8 b;
    if (!d.U8(b) || b > 1) return std::nullopt;
    v.layout_valid = b == 1;
    for (s32& h : v.handle_max) {
        if (!d.S32(h)) return std::nullopt;
    }
    for (int k = 0; k < 4; ++k) {
        for (int a = 0; a < 3; ++a) {
            if (!d.F32(v.lo[k][a])) return std::nullopt;
        }
        for (int a = 0; a < 3; ++a) {
            if (!d.F32(v.hi[k][a])) return std::nullopt;
        }
        if (!d.U8(b) || b > 1) return std::nullopt;
        v.mode_on[k] = b == 1;
    }
    if (!d.U8(b) || b > 1) return std::nullopt;
    v.has_default = b == 1;
    if (!d.F32(v.dx) || !d.F32(v.dy) || !d.F32(v.dz)) return std::nullopt;
    if (!d.U8(b) || b > 1) return std::nullopt;
    v.ok = b == 1;
    if (!d.U8(b) || b > 1) return std::nullopt;
    v.has_pos = b == 1;
    if (!d.F32(v.x) || !d.F32(v.y) || !d.F32(v.z)) return std::nullopt;
    u8 n;
    if (!d.U8(n) || n > 64) return std::nullopt;
    v.zeps.resize(n);
    for (auto& z : v.zeps) {
        u8 f, p;
        if (!d.U16(z.handle) || !d.U8(f) || !d.U8(p) || f > 1 || p > 1 || !d.F32(z.x) || !d.F32(z.y) || !d.F32(z.z)) {
            return std::nullopt;
        }
        z.flag38 = f == 1;
        z.has_pos = p == 1;
    }
    if (!d.U8(n) || n > 64) return std::nullopt;
    v.targets.resize(n);
    for (auto& t : v.targets) {
        u8 a;
        if (!d.S32(t.player) || !d.U16(t.chosen) || !d.U8(a) || a > 1) return std::nullopt;
        t.active = a == 1;
    }
    if (!d.End()) return std::nullopt;
    return v;
}
inline std::optional<Map3View> DecodeMap3Bounds(const Reading& r) {
    if (!Usable(r, Map3Bounds)) return std::nullopt;
    R d{r.data};
    Map3View v;
    u8 b;
    if (!d.U8(b) || b > 1) return std::nullopt;
    v.valid = b == 1;
    for (float& f : v.lo) {
        if (!d.F32(f)) return std::nullopt;
    }
    for (float& f : v.hi) {
        if (!d.F32(f)) return std::nullopt;
    }
    if (!d.End()) return std::nullopt;
    return v;
}
inline std::optional<FinalObjectView> DecodeFinalObject(const Reading& r) {
    if (!Usable(r, FinalObject)) return std::nullopt;
    R d{r.data};
    FinalObjectView v;
    u8 b;
    if (!d.F32(v.left) || !d.U8(b) || b > 1 || !d.End()) return std::nullopt;
    v.exists = b == 1;
    return v;
}
// the reading of a view in a list (nullptr = not attached)
inline const Reading* Find(const DuskWire::Host::Readings& rs, u8 view) {
    for (const Reading& r : rs) {
        if (r.view == view) return &r;
    }
    return nullptr;
}

} // namespace DuskViews
