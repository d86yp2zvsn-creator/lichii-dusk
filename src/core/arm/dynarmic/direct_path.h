// SPDX-License-Identifier: GPL-3.0-or-later
// DirectPath (DIRECT_DESIGN.md): the opt-in direct path between two players' PCs for NetShare's peer
// datagrams. One UDP socket ("the direct socket") and one thread:
//  - probes the relay's rendezvous port (the relay learns this socket's public mapping),
//  - for every pair the relay offered (both players opted in), punches, keeps alive and checks the
//    path (DuskDirect::Path), every datagram tagged with the pair's secret (HMAC-SHA256),
//  - hands authenticated DATA to the deliver function as if the relay had brought it.
// NetShare::PeerSend asks Send() first; false = use the relay (no pair, not up, too big).
// Created by NetShare only when EDEN_NX2_DUSK_DIRECT=1 and the relay sent a rendezvous key.
// No GNS here; locking: callers may hold NetShare's mutex when calling in (order NetShare -> DirectPath);
// DirectPath never calls into NetShare except the deliver / log functions, with its own mutex released.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "dusk_direct.h"

namespace Core::DuskHost {

struct DirectOptions {
    std::uint32_t bind_ip = 0;         // host order; 0 = any (a real PC), 127.0.0.1 in loopback tests
    std::uint16_t bind_port = 0;       // EDEN_NX2_DUSK_DIRECT_PORT; 0 = ephemeral
    DuskDirect::PathConfig cfg;
    std::function<void(const std::string&)> log; // one line, no newline
    // Home-network candidates (SAME_HOUSE_DESIGN.md C): work out this socket's home-network address (the
    // interface the relay link uses + the socket's port) for NetShare's DirectLocal; re-checked every 10 s.
    bool lan = false;
    // tests: report this local address instead (0 = the real one; a silent port = a dead home network)
    std::uint32_t test_local_ip = 0;
    std::uint16_t test_local_port = 0;
};

struct DirectStats {
    bool socket_ok = false;
    std::uint16_t local_port = 0;
    bool rendezvous_ok = false;        // the relay answered a probe
    std::uint64_t probes_sent = 0, probes_acked = 0;
    std::uint64_t out = 0, out_bytes = 0, in = 0, in_bytes = 0;  // DATA
    std::uint64_t pings = 0, pongs = 0;
    std::uint64_t bad = 0;             // not ours / bad tag / malformed
    std::uint64_t replays = 0, own_role = 0, unknown_pair = 0;
    std::uint64_t send_errors = 0, blocked = 0;
    std::uint64_t offers = 0, stops = 0, ups = 0, punch_failed = 0, downs = 0, gave_up = 0;
    std::uint64_t offers_local = 0;    // offers with a home-network candidate (DirectOffer2)
    std::uint64_t ups_local = 0;       // a pair came up on / moved to the home-network candidate
    int pairs = 0, pairs_up = 0;
    int pairs_local = 0;               // up pairs that use the home-network candidate
    int rtt_ms = -1;                   // last measured on any pair
};

struct DirectReportMsg {
    std::uint32_t pair;
    std::uint8_t state;                // DuskDirect::Report
    std::uint32_t rtt_ms;
    bool lan = false;                  // the pair came from a DirectOffer2: the report carries `via`
    std::uint8_t via = 0;              // DuskDirect::Via
};

using DirectDeliver = std::function<void(std::uint32_t src, std::uint16_t src_port, std::uint16_t dst_port,
                                         std::string_view data)>;

class DirectPath {
public:
    DirectPath(const DirectOptions& options, DirectDeliver deliver);
    ~DirectPath(); // Stop()
    DirectPath(const DirectPath&) = delete;
    DirectPath& operator=(const DirectPath&) = delete;

    // The relay's DirectKey: opens the socket + thread the first time; later calls (reconnect) replace
    // the key and conn id and probe again at once.
    void SetRendezvous(std::uint32_t server_ip, std::uint16_t port, std::uint32_t conn_id, std::string key);
    // DirectOffer / DirectOffer2: replaces any pair for the same peer. local_ip / local_port = the peer's
    // home-network address of a DirectOffer2 (0 = none: one candidate, exactly as before).
    void Offer(std::uint32_t pair, std::uint32_t peer_vaddr, std::uint8_t role, std::string secret,
               std::uint32_t peer_ip, std::uint16_t peer_port, std::uint32_t local_ip = 0,
               std::uint16_t local_port = 0);
    // With options.lan: this socket's home-network address, when it is new for the relay (after every
    // SetRendezvous, and when it changed). True = send DirectLocal with it.
    bool TakeLocal(std::uint32_t& ip, std::uint16_t& port);
    // DirectStop: forgets the pair (address and secret).
    void StopPair(std::uint32_t pair, std::uint8_t reason);
    // One peer datagram to the peer with this virtual address. True = sent (or, under TestBlock, lost)
    // on the direct path; false = not for the direct path (the caller uses the relay).
    bool Send(std::uint32_t dst_vaddr, std::uint16_t src_port, std::uint16_t dst_port, std::string_view data);
    // Reports for the relay (NetShare sends them as DirectReport).
    std::vector<DirectReportMsg> TakeReports();
    DirectStats Stats() const;
    std::string StatsLine() const;
    void Stop(); // idempotent; joins the thread

    // ---- tests: a broken path. out: DATA / PING / PONG to peers are silently lost; in: every received
    // direct datagram is dropped (probes to / from the relay are not affected).
    void TestBlock(bool out, bool in);

    struct State;

private:
    std::shared_ptr<State> s;
};

} // namespace Core::DuskHost
