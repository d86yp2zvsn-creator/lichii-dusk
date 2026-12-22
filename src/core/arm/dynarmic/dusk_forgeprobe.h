// SPDX-License-Identifier: GPL-3.0-or-later
// Iron-forge probe (owner 2026-12-01, T26 owner test; OURS, NOT RETAIL): READ ONLY, LOG ONLY, default off
// (EDEN_NX2_DUSK_FORGEPROBE=1). It never writes guest memory.
//
// Question (virtue/forge_icon_replace.md 6): online, a second use of the iron forge leaves TWO iron level
// SpEffect entries (two icons). Iron rows 27000-27005 have category s16 +0x12e = 10 (only iron); the add path
// 0x19dc700 does not refresh an existing category-10 entry, so a second add makes a second entry. Who adds the
// second one online is not determined (lead: another console's copy re-applies and sends 0x1b back).
//
// What it reads, for the LOCAL player only (own = [[main+0x5b3cd88]+0x1a8]):
//  - the SpEffect list L = [[own+0x20]+0x90]: buckets from L+8 (entry chain [b+0], next bucket [b+0x18]),
//    entries chained through +0x88 (walk of FUN_71017a9e40 / FUN_71019deb80); entry id s32 +0x78 (only when
//    the row [e+0x80] != 0), refcount s32 +0x74, flags u32 +0x20, row category s16 [row+0x12e];
//  - the weapon resident set S = [own+0x24e0]: its stored keys u32 x 6 at [S+0x18], and whether S+0x10 holds L.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <fmt/format.h>

namespace DuskForgeProbe {

enum class Kind { Other, Iron, Affinity };

inline Kind Classify(std::int32_t id) {
    if (id >= 27000 && id <= 27005) return Kind::Iron;
    if ((id >= 22400 && id <= 22495) || (id >= 23400 && id <= 23495) || (id >= 20400 && id <= 20495))
        return Kind::Affinity;
    return Kind::Other;
}

struct Entry {
    std::uint64_t at = 0;
    std::int32_t id = -1;
    std::int32_t refcount = 0;
    std::uint32_t flags = 0;
    std::int32_t category = -1; // s16 row +0x12e, -1 = row unreadable
};

struct Snapshot {
    bool have_chr = false;
    bool have_list = false;
    std::uint64_t list = 0;
    int total = 0;         // all entries walked
    bool truncated = false; // walk stopped at the caps
    std::vector<Entry> iron, affinity;
    bool have_set = false;
    std::uint64_t set_list = 0; // u64 at S+0x10
    std::vector<std::uint32_t> keys; // 6 stored resident keys, empty when unreadable
};

constexpr int kMaxEntries = 4096;
constexpr int kMaxBuckets = 1024;

// ok(addr, n) -> bool (address range readable); r64 / r32 read guest memory (only called after ok()).
template <class Ok, class R64, class R32>
Snapshot Read(std::uint64_t own, const Ok& ok, const R64& r64, const R32& r32) {
    Snapshot s;
    const auto p64 = [&](std::uint64_t a) -> std::uint64_t { return a != 0 && ok(a, 8) ? r64(a) : 0; };
    if (own == 0 || (own & 7) != 0 || !ok(own + 0x20, 8)) return s;
    s.have_chr = true;
    const std::uint64_t cd = p64(own + 0x20);
    const std::uint64_t list = cd ? p64(cd + 0x90) : 0;
    if (list != 0 && (list & 7) == 0 && ok(list + 8, 8)) {
        s.have_list = true;
        s.list = list;
        std::uint64_t bucket = list + 8;
        int buckets = 0;
        while (bucket != 0 && ok(bucket, 0x20)) {
            if (++buckets > kMaxBuckets) { s.truncated = true; break; }
            std::uint64_t e = r64(bucket);
            while (e != 0) {
                if ((e & 7) != 0 || !ok(e, 0x90)) { s.truncated = true; break; }
                if (++s.total > kMaxEntries) { s.truncated = true; break; }
                const std::uint64_t row = r64(e + 0x80);
                const std::int32_t id = row != 0 ? static_cast<std::int32_t>(r32(e + 0x78)) : -1;
                const Kind k = Classify(id);
                if (k != Kind::Other) {
                    Entry en;
                    en.at = e;
                    en.id = id;
                    en.refcount = static_cast<std::int32_t>(r32(e + 0x74));
                    en.flags = r32(e + 0x20);
                    if (ok(row + 0x12c, 4))
                        en.category = static_cast<std::int16_t>(static_cast<std::uint16_t>(r32(row + 0x12c) >> 16));
                    (k == Kind::Iron ? s.iron : s.affinity).push_back(en);
                }
                e = r64(e + 0x88);
            }
            if (s.truncated) break;
            bucket = r64(bucket + 0x18);
        }
    }
    const std::uint64_t set = p64(own + 0x24e0);
    if (set != 0 && (set & 7) == 0 && ok(set + 0x10, 0x10)) {
        s.have_set = true;
        s.set_list = r64(set + 0x10);
        const std::uint64_t keys = r64(set + 0x18);
        if (keys != 0 && ok(keys, 24))
            for (int i = 0; i < 6; ++i) s.keys.push_back(r32(keys + 4 * i));
    }
    return s;
}

inline std::string Entries(const std::vector<Entry>& v) {
    std::string out;
    for (const Entry& e : v)
        out += fmt::format("{}{} rc{} cat{} f{:#x} @{:#x}", out.empty() ? "" : ", ", e.id, e.refcount, e.category,
                           e.flags, e.at);
    return out;
}

// The part that decides whether a line is new (addresses left out: they do not change the answer).
inline std::string Key(const Snapshot& s) {
    std::string k = fmt::format("{}{}|", s.have_chr ? 1 : 0, s.have_list ? 1 : 0);
    for (const Entry& e : s.iron) k += fmt::format("{}:{}:{};", e.id, e.refcount, e.flags);
    k += "|";
    for (const Entry& e : s.affinity) k += fmt::format("{}:{}:{};", e.id, e.refcount, e.flags);
    k += "|";
    for (std::uint32_t x : s.keys) k += fmt::format("{},", x);
    k += s.have_set && s.set_list == s.list ? "|same" : "|diff";
    return k;
}

inline std::string Line(const Snapshot& s) {
    if (!s.have_chr) return "no own character";
    std::string keys;
    for (std::uint32_t x : s.keys) keys += fmt::format("{}{}", keys.empty() ? "" : ",", x);
    return fmt::format(
        "iron={} [{}] affinity={} [{}] entries={}{} list={:#x} rskeys=[{}] set+0x10==list: {}", s.iron.size(),
        Entries(s.iron), s.affinity.size(), Entries(s.affinity), s.total, s.truncated ? " (TRUNCATED)" : "", s.list,
        s.have_set ? (keys.empty() ? std::string{"unreadable"} : keys) : std::string{"no set"},
        !s.have_set ? std::string{"no set"}
                    : s.set_list == s.list ? std::string{"yes"} : fmt::format("NO (set+0x10 {:#x})", s.set_list));
}

} // namespace DuskForgeProbe
