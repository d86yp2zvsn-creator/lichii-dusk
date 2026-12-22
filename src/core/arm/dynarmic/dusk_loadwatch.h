// SPDX-License-Identifier: GPL-3.0-or-later
// Load watch (2026-11-22, T10, log only; e891 / e893: some consoles stay on the map loading screen after the
// start list 0x51 + go 0x47 01 and never send their own character update 0x94). Pure parts here (no emulator
// types), so a stand-alone test can check them:
//  - PairCounts / PairText: the peer tunnel's per remote endpoint counters and their log text;
//  - Timer: started at each Host -> game 0x51 hand-over, a line every 5 s until the game sends its own 0x94
//    ("load done after X s") or 120 s pass ("no own 0x94 after 120 s");
//  - PlayerEntry / PlayersText: the player table snapshot (which player data has a character).
#pragma once

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace Core::DuskHost::DuskLoad {

struct PairCounts {
    std::uint64_t in = 0, in_bytes = 0;   // relay -> guest (from this remote endpoint)
    std::uint64_t out = 0, out_bytes = 0; // guest -> relay (to it)
    std::int64_t last_in_us = 0, last_out_us = 0; // 0 = never
    std::int64_t opened_us = 0;           // when its proxy was (last) opened
    bool open = false;                    // a proxy exists now
};

inline std::string AddrText(std::uint32_t ip) {
    char b[20];
    std::snprintf(b, sizeof b, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 0xff, (ip >> 8) & 0xff, ip & 0xff);
    return b;
}

inline std::string SizeText(std::uint64_t bytes) {
    char b[32];
    if (bytes < 1024) {
        std::snprintf(b, sizeof b, "%llu B", static_cast<unsigned long long>(bytes));
    } else {
        std::snprintf(b, sizeof b, "%llu KB", static_cast<unsigned long long>((bytes + 512) / 1024));
    }
    return b;
}

inline std::string AgoText(std::int64_t then_us, std::int64_t now_us) {
    if (then_us == 0) return "never";
    char b[32];
    const std::int64_t ms = now_us >= then_us ? (now_us - then_us) / 1000 : 0;
    std::snprintf(b, sizeof b, "%lld ms", static_cast<long long>(ms));
    return b;
}

// "198.18.135.17:60355 in 812/41 KB last 40 ms out 790/38 KB last 12 ms proxy 31 s" (proxy "closed" when none)
inline std::string PairText(std::uint32_t ip, std::uint16_t port, const PairCounts& c, std::int64_t now_us) {
    std::string s = AddrText(ip) + ":" + std::to_string(port);
    s += " in " + std::to_string(c.in) + "/" + SizeText(c.in_bytes) + " last " + AgoText(c.last_in_us, now_us);
    s += " out " + std::to_string(c.out) + "/" + SizeText(c.out_bytes) + " last " + AgoText(c.last_out_us, now_us);
    if (!c.open) {
        s += " proxy closed";
    } else {
        char b[32];
        const std::int64_t sec = now_us >= c.opened_us ? (now_us - c.opened_us) / 1000000 : 0;
        std::snprintf(b, sizeof b, " proxy %lld s", static_cast<long long>(sec));
        s += b;
    }
    return s;
}

// The load timer. All times in ms (any steady clock).
class Timer {
public:
    static constexpr long long kEveryMs = 5000;
    static constexpr long long kLimitMs = 120000;
    enum class Tick { None, Log, Expired };

    // A 0x51 was handed: (re)start. Returns the ms the previous watch had run when it was still open.
    std::optional<long long> Start(long long now_ms) {
        std::optional<long long> prev;
        if (running_) prev = now_ms - start_ms_;
        running_ = true;
        start_ms_ = now_ms;
        next_ms_ = now_ms + kEveryMs;
        return prev;
    }
    // The game sent its own 0x94: the elapsed ms when a watch was open (it closes).
    std::optional<long long> Seen94(long long now_ms) {
        if (!running_) return std::nullopt;
        running_ = false;
        return now_ms - start_ms_;
    }
    Tick Poll(long long now_ms) {
        if (!running_) return Tick::None;
        if (now_ms - start_ms_ >= kLimitMs) {
            running_ = false;
            return Tick::Expired;
        }
        if (now_ms < next_ms_) return Tick::None;
        while (next_ms_ <= now_ms) next_ms_ += kEveryMs;
        return Tick::Log;
    }
    bool Running() const { return running_; }
    long long Elapsed(long long now_ms) const { return running_ ? now_ms - start_ms_ : 0; }

private:
    bool running_ = false;
    long long start_ms_ = 0, next_ms_ = 0;
};

inline std::string SecondsText(long long ms) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f s", static_cast<double>(ms) / 1000.0);
    return b;
}

// One used entry of the player-data slots.
struct PlayerEntry {
    std::int32_t id = -1;
    int slot = -1;       // u8 +0x104, -1 when unreadable
    bool local = false;  // the local player data ([M2+0x20])
    int chr = 0;         // 0: no character links to it, 1: a character in the table does, 2: the own character does
};

// "local=2003; 2001@s0 chr, 2002@s1 NO-CHR, *2003@s2 own" (* = the local player data)
inline std::string PlayersText(std::int32_t local_id, const std::vector<PlayerEntry>& v) {
    std::string s = "local=" + (local_id == -1 ? std::string{"?"} : std::to_string(local_id)) + ";";
    if (v.empty()) return s + " no used slot";
    bool first = true;
    for (const PlayerEntry& e : v) {
        s += first ? " " : ", ";
        first = false;
        if (e.local) s += "*";
        s += std::to_string(e.id) + "@s" + (e.slot < 0 ? std::string{"?"} : std::to_string(e.slot));
        s += e.chr == 2 ? " own" : e.chr == 1 ? " chr" : " NO-CHR";
    }
    return s;
}

// Member messages (T12, 2026-11-22, e895: a pair's player slot P+0x104 never applied). Types watched from the
// first 0x32 join to the end of the load watch; per member entry (key) counts and first times of what was
// received from it and sent to it.
inline bool MemberType(std::uint32_t type) {
    return type == 0x05 || type == 0x07 || type == 0x08 || type == 0x09 || type == 0x9a || type == 0xc0;
}

class MemberTally {
public:
    static constexpr std::size_t kMaxPeers = 16;
    static constexpr std::uint32_t kLinesPerKind = 12; // log lines per (peer, type, direction)
    struct Count {
        std::uint32_t n = 0;
        long long first_ms = -1; // since the window start
    };
    struct Peer {
        std::uint64_t key = 0;
        int slot = -1;
        Count got[6], sent[6];
    };
    static int Index(std::uint32_t type) {
        switch (type) {
        case 0x05: return 0;
        case 0x07: return 1;
        case 0x08: return 2;
        case 0x09: return 3;
        case 0x9a: return 4;
        case 0xc0: return 5;
        default: return -1;
        }
    }
    static constexpr std::uint32_t kTypes[6] = {0x05, 0x07, 0x08, 0x09, 0x9a, 0xc0};

    void Start(long long now_ms) {
        peers_.clear();
        start_ms_ = now_ms;
        open_ = true;
    }
    void Stop() { open_ = false; }
    bool Open() const { return open_; }
    long long Since(long long now_ms) const { return now_ms - start_ms_; }
    // Counts one message; true when it should get its own log line (the first kLinesPerKind of its kind).
    bool Note(bool received, std::uint64_t key, int slot, std::uint32_t type, long long now_ms) {
        const int i = Index(type);
        if (!open_ || i < 0) return false;
        Peer* p = nullptr;
        for (Peer& q : peers_) if (q.key == key) p = &q;
        if (!p) {
            if (peers_.size() >= kMaxPeers) return false;
            peers_.push_back({});
            p = &peers_.back();
            p->key = key;
        }
        if (slot >= 0) p->slot = slot;
        Count& c = received ? p->got[i] : p->sent[i];
        if (c.n++ == 0) c.first_ms = now_ms - start_ms_;
        return c.n <= kLinesPerKind;
    }
    // "entry 0x1234 slot 2: got 05 1 first 3.2 s, 09 1 first 3.4 s, 07 0; sent 05 1 first 2.9 s, ..."
    std::string Summary() const {
        if (peers_.empty()) return "no member entry seen";
        std::string s;
        for (const Peer& p : peers_) {
            if (!s.empty()) s += " | ";
            char b[64];
            std::snprintf(b, sizeof b, "entry %#llx slot %s:", static_cast<unsigned long long>(p.key),
                          p.slot < 0 ? "?" : std::to_string(p.slot).c_str());
            s += b;
            for (int dir = 0; dir < 2; ++dir) {
                s += dir == 0 ? " got" : "; sent";
                for (int i = 0; i < 6; ++i) {
                    const Count& c = dir == 0 ? p.got[i] : p.sent[i];
                    std::snprintf(b, sizeof b, "%s %02x %u", i ? "," : "", kTypes[i], c.n);
                    s += b;
                    if (c.n) s += " first " + SecondsText(c.first_ms);
                }
            }
        }
        return s;
    }

private:
    std::vector<Peer> peers_;
    long long start_ms_ = 0;
    bool open_ = false;
};

} // namespace Core::DuskHost::DuskLoad
