// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// EDEN_NX2_DUSK_PC_PROBE (thin client, log only; PC_PROBE_SPEC.md 2026-11-22): more function entries get the
// same PACIBSP -> BRK hook as the five message hooks. A hit is logged and the function runs on unchanged at
// pc + 4 (only the pointer signing is skipped, which the JIT does not check). No guest-memory write.
//
//   EDEN_NX2_DUSK_PC_PROBE=<entry>[!cap][@after=<entry>][;<entry>...]
//
// <entry> = main offset (hex, 0x optional) of a function entry; cap = hits logged per entry (default 20; the
// BRK stays after it, nothing more is logged); @after = logging starts only once that entry has been hit
// (an @after entry that is not in the list is added with cap 0: counted, never logged). Pure header (no
// emulator types) so a stand-alone test can include it.
//
//   @msg=<type>[:<payload hex>][+<n>s | +<n>ms]   (2026-11-22, e882: the load passes used up a plain cap)
// the entry logs only inside a window that opens when the client itself hands the game a Host message of
// that type whose payload STARTS with those bytes (no payload = any), for n seconds (default 5 s); the next
// matching message opens a new window. Hits outside a window do not count against the cap. With @after as
// well, both must hold.
//
//   @chr   (2026-11-22, trespassers vanish at any time, not only at a site open)
// a hit counts and is logged only when one of x0-x3 equals a character pointer the chr watch
// (EDEN_NX2_DUSK_CHR_WATCH) has resolved for one of its ids; every other hit costs nothing against the cap.
// Combines with @after / @msg (all must hold).

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace Core::DuskHost::PcProbe {

struct Entry {
    std::uint64_t off = 0;
    std::uint32_t cap = 20;
    std::uint64_t after = 0; // 0 = no gate
    // run time
    std::atomic<std::uint32_t> hits{0};      // hits counted once the gate is open
    std::atomic<bool> ever{false};           // hit at least once (opens gates)
    std::atomic<bool> told_skip{false};      // "not a PACIBSP entry" logged
    std::atomic<bool> told_cap{false};       // "cap reached" logged
    std::atomic<bool> told_armed{false};     // "armed" logged
    bool implicit = false;                   // added only as an @after target
    bool chr_only = false;                   // @chr: only hits naming a watched character
    // @msg arm
    int msg_type = -1;                       // -1 = no message arm
    std::string msg_data;                    // payload prefix (raw bytes)
    std::uint64_t window_ms = 5000;
    std::atomic<std::uint64_t> armed_until_ms{0}; // steady-clock ms; 0 = never armed
    std::atomic<std::uint32_t> windows{0};   // windows opened so far
};

/// Does a Host -> game message (type, payload) open this entry's window?
inline bool MsgOpens(const Entry& e, std::uint32_t type, std::string_view data) {
    if (e.msg_type < 0 || static_cast<std::uint32_t>(e.msg_type) != type) return false;
    return data.substr(0, e.msg_data.size()) == e.msg_data;
}

/// Is the entry inside an open window at now_ms? (always true without a message arm)
inline bool MsgArmed(const Entry& e, std::uint64_t now_ms) {
    if (e.msg_type < 0) return true;
    const std::uint64_t until = e.armed_until_ms.load(std::memory_order_relaxed);
    return until != 0 && now_ms <= until;
}

inline int HexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/// The text after "@msg=": type[:payload][+Ns|+Nms]; false when it does not read.
inline bool ParseMsg(std::string_view s, int& type, std::string& data, std::uint64_t& window_ms) {
    const auto plus = s.find('+');
    if (plus != std::string_view::npos) {
        std::string_view w = s.substr(plus + 1);
        s = s.substr(0, plus);
        std::uint64_t mult = 1000;
        if (w.size() > 2 && w.substr(w.size() - 2) == "ms") { mult = 1; w.remove_suffix(2); }
        else if (w.size() > 1 && w.back() == 's') w.remove_suffix(1);
        else return false;
        if (w.empty() || w.size() > 9) return false;
        std::uint64_t n = 0;
        for (const char c : w) {
            if (c < '0' || c > '9') return false;
            n = n * 10 + static_cast<std::uint64_t>(c - '0');
        }
        if (n == 0) return false;
        window_ms = n * mult;
    }
    const auto colon = s.find(':');
    std::string_view ts = s.substr(0, colon);
    const std::string_view ds = colon == std::string_view::npos ? std::string_view{} : s.substr(colon + 1);
    if (ts.size() > 2 && ts[0] == '0' && (ts[1] == 'x' || ts[1] == 'X')) ts.remove_prefix(2);
    if (ts.empty() || ts.size() > 2) return false;
    int tv = 0;
    for (const char c : ts) {
        const int d = HexDigit(c);
        if (d < 0) return false;
        tv = tv * 16 + d;
    }
    if (colon != std::string_view::npos && (ds.empty() || ds.size() % 2 != 0)) return false;
    std::string bytes;
    for (std::size_t i = 0; i < ds.size(); i += 2) {
        const int hi = HexDigit(ds[i]), lo = HexDigit(ds[i + 1]);
        if (hi < 0 || lo < 0) return false;
        bytes.push_back(static_cast<char>(hi * 16 + lo));
    }
    type = tv;
    data = std::move(bytes);
    return true;
}

inline bool ParseHex(std::string_view s, std::uint64_t& out) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s.remove_prefix(2);
    if (s.empty() || s.size() > 16) return false;
    std::uint64_t v = 0;
    for (const char c : s) {
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        v = v * 16 + static_cast<std::uint64_t>(d);
    }
    out = v;
    return true;
}

/// The entries of the option text; `bad` gets each item that did not parse. deque: Entry holds atomics.
inline void Parse(std::string_view text, std::deque<Entry>& out, std::vector<std::string>& bad) {
    const auto find = [&](std::uint64_t off) -> Entry* {
        for (auto& e : out)
            if (e.off == off) return &e;
        return nullptr;
    };
    std::vector<std::uint64_t> gates;
    while (!text.empty()) {
        const auto semi = text.find(';');
        std::string_view item = text.substr(0, semi);
        text = semi == std::string_view::npos ? std::string_view{} : text.substr(semi + 1);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.remove_prefix(1);
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t' || item.back() == '\r')) item.remove_suffix(1);
        if (item.empty()) continue;
        std::uint64_t off = 0, after = 0, cap = 20, window_ms = 5000;
        int msg_type = -1;
        std::string msg_data;
        bool chr_only = false;
        bool ok = true;
        // split into the entry, then "!cap" / "@after=x" parts in any order (also "@after x", blanks between)
        std::size_t cut = item.find_first_of("!@ ");
        ok = ParseHex(item.substr(0, cut), off);
        std::string_view rest = cut == std::string_view::npos ? std::string_view{} : item.substr(cut);
        while (ok && !rest.empty()) {
            if (rest.front() == ' ' || rest.front() == '\t') { rest.remove_prefix(1); continue; }
            const char kind = rest.front();
            rest.remove_prefix(1);
            const std::size_t next = rest.find_first_of("!@ ");
            std::string_view part = rest.substr(0, next);
            rest = next == std::string_view::npos ? std::string_view{} : rest.substr(next);
            if (kind == '!') {
                char* end = nullptr;
                const std::string p{part};
                const unsigned long c = std::strtoul(p.c_str(), &end, 10);
                ok = !p.empty() && end && *end == '\0' && c <= 1000000;
                cap = c;
            } else if (kind == '@') {
                if (part == "chr") {
                    chr_only = true;
                    continue;
                }
                if (part.substr(0, 4) == "msg=") {
                    ok = ParseMsg(part.substr(4), msg_type, msg_data, window_ms);
                    continue;
                }
                if (part.substr(0, 6) == "after=") part.remove_prefix(6);
                else if (part == "after") { // "@after 0x..." form
                    while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
                    const std::size_t n2 = rest.find_first_of("!@ ");
                    part = rest.substr(0, n2);
                    rest = n2 == std::string_view::npos ? std::string_view{} : rest.substr(n2);
                } else { ok = false; break; }
                ok = ParseHex(part, after);
            } else {
                ok = false;
            }
        }
        if (!ok || off == 0) {
            bad.emplace_back(item);
            continue;
        }
        Entry* e = find(off);
        if (!e) {
            e = &out.emplace_back();
            e->off = off;
        }
        e->implicit = false;
        e->cap = static_cast<std::uint32_t>(cap);
        e->after = after == off ? 0 : after;
        e->chr_only = chr_only;
        e->msg_type = msg_type;
        e->msg_data = msg_data;
        e->window_ms = window_ms;
        if (e->after) gates.push_back(e->after);
    }
    for (const std::uint64_t g : gates) {
        if (!find(g)) {
            Entry& e = out.emplace_back();
            e.off = g;
            e.cap = 0;
            e.implicit = true;
        }
    }
}

/// A return address as "0x<main offset>", or "?" when it is not in main [base, base + main_size).
/// Saved return addresses may carry pointer-auth bits: only the low 48 bits are used.
inline std::string MainOff(std::uint64_t addr, std::uint64_t base, std::uint64_t main_size) {
    addr &= 0x0000ffffffffffffull;
    if (addr < base || addr - base >= main_size) return "?";
    static const char* hex = "0123456789abcdef";
    std::uint64_t v = addr - base;
    std::string s;
    do { s.insert(s.begin(), hex[v & 15]); v >>= 4; } while (v);
    return "0x" + s;
}

} // namespace Core::DuskHost::PcProbe
