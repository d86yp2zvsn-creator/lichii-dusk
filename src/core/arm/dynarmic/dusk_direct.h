// dusk-relay opt-in direct path (DIRECT_DESIGN.md): the probe datagram (client direct socket -> relay
// rendezvous port), the direct datagram between two PCs (HMAC-SHA256 tagged, replay window), the masked
// address text for logs, and the client's punch / keepalive / fallback state machine (Path). Shared by
// dusk-relay, NetShare's DirectPath and the tests. No GNS, no sockets, no emulator dependency.
#pragma once

#include "dusk_peer.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace DuskDirect {

constexpr std::uint32_t kMagicData = 0x31444B44;  // "DKD1"
constexpr std::uint32_t kMagicProbe = 0x31504B44; // "DKP1"
constexpr std::size_t kTag = 16;
constexpr std::size_t kHead = 20;                 // magic | type | role | u16 0 | pair | seq
constexpr std::size_t kDataOverhead = kHead + 4 + kTag;
constexpr std::size_t kMaxPayload = 1472 - kDataOverhead; // larger payloads take the relay
constexpr std::size_t kProbeBytes = 20 + kTag;
constexpr std::size_t kKeyBytes = 32;
constexpr std::uint16_t kDefaultPort = 27021;     // the relay's rendezvous UDP port

enum Type : std::uint8_t { Ping = 1, Pong = 2, Data = 3 };
enum ProbeType : std::uint8_t { ProbeReq = 1, ProbeAck = 2 };
// DirectReport's optional trailing byte (sent only for a pair that came from a DirectOffer2, i.e. to a
// relay that knows it): which candidate carries the pair
enum Via : std::uint8_t { ViaPublic = 0, ViaLocal = 1 };
// DirectReport states (client -> relay) and DirectStop reasons (relay -> client)
enum Report : std::uint8_t { RepUp = 1, RepPunchFailed = 2, RepDown = 3, RepGaveUp = 4 };
enum StopReason : std::uint8_t { StopPeerLeft = 1, StopOptOut = 2, StopMoved = 3, StopAlias = 4, StopShutdown = 5 };
inline const char* ReportText(std::uint8_t r) {
    switch (r) {
    case RepUp: return "up";
    case RepPunchFailed: return "punch failed";
    case RepDown: return "down";
    case RepGaveUp: return "gave up";
    }
    return "?";
}
inline const char* StopText(std::uint8_t r) {
    switch (r) {
    case StopPeerLeft: return "the peer left";
    case StopOptOut: return "opt-in withdrawn";
    case StopMoved: return "an address changed";
    case StopAlias: return "the pair uses the relay's address alias";
    case StopShutdown: return "relay stopping";
    }
    return "?";
}

// "a.x.x.x:port": a public address as logs may show it (first octet only).
inline std::string Masked(std::uint32_t ip, std::uint16_t port) {
    return std::to_string(ip >> 24) + ".x.x.x:" + std::to_string(port);
}

inline std::array<std::uint8_t, kTag> Tag(std::string_view key, std::string_view msg) {
    const auto h = DuskPeer::HmacSha256(key, msg);
    std::array<std::uint8_t, kTag> t{};
    std::memcpy(t.data(), h.data(), kTag);
    return t;
}
inline bool TagOk(std::string_view key, std::string_view msg, std::string_view tag) {
    if (tag.size() != kTag) return false;
    const auto want = Tag(key, msg);
    unsigned diff = 0;
    for (std::size_t i = 0; i < kTag; ++i) diff |= want[i] ^ static_cast<std::uint8_t>(tag[i]);
    return diff == 0;
}

// ---------------------------------------------------------------- probe (little-endian)
inline std::string Probe(std::string_view key, std::uint8_t type, std::uint32_t conn_id, std::uint64_t seq) {
    std::string p(20, '\0');
    std::memcpy(p.data(), &kMagicProbe, 4);
    p[4] = static_cast<char>(type);
    std::memcpy(p.data() + 8, &conn_id, 4);
    std::memcpy(p.data() + 12, &seq, 8);
    const auto t = Tag(key, p);
    p.append(reinterpret_cast<const char*>(t.data()), kTag);
    return p;
}
// The unauthenticated part (to find the key); then ProbeOk.
inline bool ProbePeek(std::string_view d, std::uint8_t& type, std::uint32_t& conn_id, std::uint64_t& seq) {
    if (d.size() != kProbeBytes) return false;
    std::uint32_t magic;
    std::memcpy(&magic, d.data(), 4);
    if (magic != kMagicProbe || d[5] || d[6] || d[7]) return false;
    type = static_cast<std::uint8_t>(d[4]);
    std::memcpy(&conn_id, d.data() + 8, 4);
    std::memcpy(&seq, d.data() + 12, 8);
    return type == ProbeReq || type == ProbeAck;
}
inline bool ProbeOk(std::string_view key, std::string_view d) {
    return d.size() == kProbeBytes && TagOk(key, d.substr(0, 20), d.substr(20));
}

// ---------------------------------------------------------------- direct datagram
struct Header {
    std::uint8_t type = 0, role = 0;
    std::uint32_t pair = 0;
    std::uint64_t seq = 0;
};
inline std::string Seal(std::string_view key, const Header& h, std::string_view body) {
    std::string p(kHead, '\0');
    std::memcpy(p.data(), &kMagicData, 4);
    p[4] = static_cast<char>(h.type);
    p[5] = static_cast<char>(h.role);
    std::memcpy(p.data() + 8, &h.pair, 4);
    std::memcpy(p.data() + 12, &h.seq, 8);
    p.append(body.data(), body.size());
    const auto t = Tag(key, p);
    p.append(reinterpret_cast<const char*>(t.data()), kTag);
    return p;
}
// The unauthenticated header (to find the pair's key). False: not a direct datagram.
inline bool Peek(std::string_view d, Header& h) {
    if (d.size() < kHead + kTag) return false;
    std::uint32_t magic;
    std::memcpy(&magic, d.data(), 4);
    if (magic != kMagicData || d[6] || d[7]) return false;
    h.type = static_cast<std::uint8_t>(d[4]);
    h.role = static_cast<std::uint8_t>(d[5]);
    std::memcpy(&h.pair, d.data() + 8, 4);
    std::memcpy(&h.seq, d.data() + 12, 8);
    return h.type >= Ping && h.type <= Data && h.role <= 1;
}
// Tag check; body = what lies between the header and the tag.
inline bool Open(std::string_view key, std::string_view d, std::string_view& body) {
    if (d.size() < kHead + kTag) return false;
    if (!TagOk(key, d.substr(0, d.size() - kTag), d.substr(d.size() - kTag))) return false;
    body = d.substr(kHead, d.size() - kHead - kTag);
    return true;
}
inline std::string DataBody(std::uint16_t src_port, std::uint16_t dst_port, std::string_view payload) {
    std::string b(4, '\0');
    std::memcpy(b.data(), &src_port, 2);
    std::memcpy(b.data() + 2, &dst_port, 2);
    b.append(payload.data(), payload.size());
    return b;
}
inline bool ParseData(std::string_view body, std::uint16_t& src_port, std::uint16_t& dst_port,
                      std::string_view& payload) {
    if (body.size() < 4) return false;
    std::memcpy(&src_port, body.data(), 2);
    std::memcpy(&dst_port, body.data() + 2, 2);
    payload = body.substr(4);
    return true;
}
inline std::string ClockBody(std::int64_t us) { return std::string(reinterpret_cast<const char*>(&us), 8); }
inline bool ParseClock(std::string_view body, std::int64_t& us) {
    if (body.size() != 8) return false;
    std::memcpy(&us, body.data(), 8);
    return true;
}

// Sliding window of the last 64 sequence numbers (IPsec style). seq 0 is never valid.
struct ReplayWindow {
    std::uint64_t top = 0;  // highest accepted
    std::uint64_t bits = 0; // bit i = top - i accepted
    bool Fresh(std::uint64_t seq) const {
        if (seq == 0) return false;
        if (seq > top) return true;
        const std::uint64_t back = top - seq;
        return back < 64 && !((bits >> back) & 1);
    }
    void Mark(std::uint64_t seq) {
        if (seq > top) {
            const std::uint64_t shift = seq - top;
            bits = shift >= 64 ? 0 : bits << shift;
            bits |= 1;
            top = seq;
        } else {
            bits |= std::uint64_t{1} << (top - seq);
        }
    }
};

// ---------------------------------------------------------------- the client's state machine
struct PathConfig {
    int punch_ms = 5000;       // PUNCHING gives up after this
    int punch_ping_ms = 200;   // PING interval while punching
    int keepalive_ms = 1000;   // PING interval while up
    int dead_ms = 5000;        // up and no PONG (answer to our PINGs) this long -> down
    int retry_ms = 30000;      // first retry after a failure (doubles), and after a down
    int max_tries = 3;         // punch attempts per offer before OFF
};

class Path {
public:
    enum class State { Punching, Up, Waiting, Off };
    struct Step {
        bool ping = false;     // send a PING now
        int report = 0;        // a DirectReport state to send (0 = none)
    };

    void Start(const PathConfig& c, std::int64_t now_us) {
        cfg = c;
        tries = 1;
        Enter(State::Punching, now_us);
    }
    State Now() const { return state; }
    bool UseDirect() const { return state == State::Up; }
    int Tries() const { return tries; }
    std::int64_t RetryAt() const { return retry_at; }
    std::int64_t Since() const { return since; }
    std::int64_t LastRx() const { return last_rx; }

    // An authenticated datagram from the peer (type = Ping / Pong / Data). Only a PONG proves that OUR
    // datagrams reach the peer, so only a PONG keeps an up path alive (a one-way path goes down).
    Step OnAuth(std::uint8_t type, std::int64_t now_us) {
        Step s;
        if (type == Pong) last_rx = now_us;
        if (type == Pong && state == State::Punching) {
            Enter(State::Up, now_us);
            tries = 0;
            s.report = RepUp;
        } else if (type == Ping && state == State::Waiting) { // the peer retries: join it now
            ++tries;
            Enter(State::Punching, now_us);
            s.ping = true;
            last_ping = now_us;
        }
        return s;
    }
    // Timers; call often (every few ms).
    Step Tick(std::int64_t now_us) {
        Step s;
        switch (state) {
        case State::Punching:
            if (now_us - since >= cfg.punch_ms * 1000LL) {
                if (tries >= cfg.max_tries) {
                    Enter(State::Off, now_us);
                    s.report = RepGaveUp;
                } else {
                    retry_at = now_us + (static_cast<std::int64_t>(cfg.retry_ms) << (tries - 1)) * 1000;
                    Enter(State::Waiting, now_us);
                    s.report = RepPunchFailed;
                }
            } else if (now_us - last_ping >= cfg.punch_ping_ms * 1000LL) {
                s.ping = true;
                last_ping = now_us;
            }
            break;
        case State::Up:
            if (now_us - last_rx >= cfg.dead_ms * 1000LL) {
                retry_at = now_us + cfg.retry_ms * 1000LL;
                Enter(State::Waiting, now_us);
                s.report = RepDown;
            } else if (now_us - last_ping >= cfg.keepalive_ms * 1000LL) {
                s.ping = true;
                last_ping = now_us;
            }
            break;
        case State::Waiting:
            if (now_us >= retry_at) {
                ++tries;
                Enter(State::Punching, now_us);
                s.ping = true;
                last_ping = now_us;
            }
            break;
        case State::Off: break;
        }
        return s;
    }

private:
    void Enter(State st, std::int64_t now_us) {
        state = st;
        since = now_us;
        if (st == State::Up) last_rx = now_us;
        if (st == State::Punching) last_ping = now_us - cfg.punch_ping_ms * 1000LL; // ping at once
    }
    PathConfig cfg;
    State state = State::Off;
    int tries = 0;
    std::int64_t since = 0, last_rx = 0, last_ping = 0, retry_at = 0;
};

// ---------------------------------------------------------------- home-network candidates (SAME_HOUSE C)
// The relay offers a pair's home-network (LAN) addresses only when both public endpoints have the SAME IP,
// both clients said "lan=1" and both reported a local address (DirectLocal). The one decision function,
// used by dusk-relay's MakePair (and unit-tested): anything else gets the old DirectOffer.
inline bool OfferLocal(std::uint32_t a_ip, bool a_lan, std::uint32_t a_lip, std::uint16_t a_lport,
                       std::uint32_t b_ip, bool b_lan, std::uint32_t b_lip, std::uint16_t b_lport) {
    return a_ip != 0 && a_ip == b_ip && a_lan && b_lan && a_lip != 0 && a_lport != 0 && b_lip != 0 && b_lport != 0;
}

// Which candidate a PING went to travels in the lowest bit of its clock (the peer echoes the clock in its
// PONG verbatim, old clients too), so a PONG names the candidate that got through whatever address it
// comes back from (hairpinning routers, several interfaces). Costs 1 us of RTT accuracy.
inline std::int64_t TagClock(std::int64_t now_us, int cand) { return (now_us & ~std::int64_t{1}) | (cand & 1); }
inline int ClockCand(std::int64_t clk) { return static_cast<int>(clk & 1); }

// The two endpoints of a pair (public = the offered public mapping, local = the home-network address of a
// DirectOffer2) and which of them carries the pair. Pure; DirectPath drives it next to Path:
//  - while no candidate answered (punching): PINGs go to both;
//  - the first candidate whose PONG arrives carries the pair (Path goes UP with that PONG);
//  - the local one is preferred: while the public one carries the pair, the local one keeps getting PINGs
//    until it answers, and its first PONG moves the pair there (switched);
//  - while up, only PONGs of the active candidate keep the path alive (Path::OnAuth);
//  - Path leaving UP / a new punch round: Reset (both again).
// Without a local candidate (an old DirectOffer) it behaves exactly as the single endpoint before.
struct Candidates {
    static constexpr int kPublic = 0, kLocal = 1;
    std::uint32_t ip[2]{};
    std::uint16_t port[2]{};
    bool has_local = false;
    int active = -1; // -1 = none answered yet
    bool answered[2]{};

    void Set(std::uint32_t pub_ip, std::uint16_t pub_port, std::uint32_t loc_ip, std::uint16_t loc_port) {
        ip[kPublic] = pub_ip;
        port[kPublic] = pub_port;
        ip[kLocal] = loc_ip;
        port[kLocal] = loc_port;
        has_local = loc_ip != 0 && loc_port != 0;
        Reset();
    }
    void Reset() {
        active = -1;
        answered[0] = answered[1] = false;
    }
    // bit 0 = PING the public candidate, bit 1 = PING the local one
    unsigned PingMask() const {
        if (active == kLocal) return 2;
        if (active == kPublic) return 1u | (has_local && !answered[kLocal] ? 2u : 0u);
        return 1u | (has_local ? 2u : 0u);
    }
    // the candidate data goes to (only meaningful while the path is up)
    int Use() const { return active < 0 ? kPublic : active; }
    bool ViaLocal() const { return has_local && active == kLocal; }
    // Which candidate an authenticated PONG with this echoed clock answers (a local tag without a local
    // candidate cannot be ours: counted as public).
    int CandOf(std::int64_t clk) const { return has_local ? ClockCand(clk) : kPublic; }
    struct PongResult {
        bool counts = false;   // pass it on to Path::OnAuth(Pong) (makes / keeps the path up)
        bool switched = false; // the pair moved from the public to the local candidate
    };
    PongResult OnPong(int cand) {
        PongResult r;
        if (cand != kLocal || !has_local) cand = kPublic;
        answered[cand] = true;
        if (active < 0) {
            active = cand;
            r.counts = true;
        } else if (cand == active) {
            r.counts = true;
        } else if (cand == kLocal && active == kPublic) {
            active = kLocal;
            r.counts = true;
            r.switched = true;
        }
        return r;
    }
    // Which candidate an endpoint is (-1 = neither; the local one first when both are the same address).
    int Match(std::uint32_t from_ip, std::uint16_t from_port) const {
        if (has_local && from_ip == ip[kLocal] && from_port == port[kLocal]) return kLocal;
        if (from_ip == ip[kPublic] && from_port == port[kPublic]) return kPublic;
        return -1;
    }
};

} // namespace DuskDirect
