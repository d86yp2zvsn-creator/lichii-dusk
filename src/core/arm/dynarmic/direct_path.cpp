// SPDX-License-Identifier: GPL-3.0-or-later
// DirectPath (see direct_path.h, DIRECT_DESIGN.md).
//
// SECURITY GATE: DirectPath is compiled OUT of dusk_plugin / DUSK_THIN_CLIENT builds.
// TODO(security) before DirectPath can ever be enabled in production builds:
//   1. Replace HMAC-only framing with AEAD payload encryption (e.g., ChaCha20-Poly1305 / AES-GCM)
//      using per-pair ephemeral keys (current DuskDirect::Seal authenticates but does not encrypt).
//   2. Keep strict UDP peer/port validation and bogon/loopback/multicast filtering enabled.
//   3. Keep LAN address disclosure opt-in only and restricted to RFC1918 private addresses.
//   4. Enforce per-source and global auth-failure rate caps and max packet size before crypto.
#if defined(DUSK_PLUGIN) || defined(DUSK_THIN_CLIENT)
#error "DirectPath must NOT be compiled into dusk_plugin / DUSK_THIN_CLIENT builds (relay-only; unhardened)."
#endif
#ifndef DUSK_ALLOW_UNHARDENED_DIRECT_PATH
#error "DirectPath is disabled by default; define DUSK_ALLOW_UNHARDENED_DIRECT_PATH only in isolated test builds."
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "direct_path.h"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>

namespace Core::DuskHost {

namespace {

#ifdef _WIN32
using Sock = SOCKET;
constexpr Sock kNoSock = INVALID_SOCKET;
void CloseSock(Sock s) { closesocket(s); }
int LastError() { return WSAGetLastError(); }
#else
using Sock = int;
constexpr Sock kNoSock = -1;
void CloseSock(Sock s) { close(s); }
int LastError() { return errno; }
#endif

std::int64_t SteadyUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

sockaddr_in SockAddr(std::uint32_t ip, std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip);
    a.sin_port = htons(port);
    return a;
}

} // namespace

struct DirectPath::State {
    DirectOptions o;
    DirectDeliver deliver;
    mutable std::mutex mu;
    Sock sock = kNoSock;
    std::thread th;
    std::atomic<bool> stop{false};
    bool started = false;

    // rendezvous
    std::uint32_t rv_ip = 0;
    std::uint16_t rv_port = 0;
    std::uint32_t rv_conn = 0;
    std::string rv_key;
    std::uint64_t rv_seq = 0;
    std::int64_t rv_next = 0;
    int rv_unanswered = 0;

    // this socket's home-network address (options.lan; SAME_HOUSE_DESIGN.md C)
    std::uint32_t local_ip = 0;
    std::uint16_t local_port = 0;
    bool local_dirty = false;      // not yet given to the relay of this link
    std::int64_t local_next = 0;   // next re-check

    struct Pair {
        std::uint32_t id = 0, vaddr = 0;
        std::uint8_t role = 0;
        std::string secret;
        DuskDirect::Candidates cand; // public (+ home network for a DirectOffer2)
        bool lan = false;            // from a DirectOffer2: reports carry `via`
        DuskDirect::Path path;
        std::uint64_t tx_seq = 0;
        DuskDirect::ReplayWindow win;
        std::int64_t offered_us = 0;
    };
    std::map<std::uint32_t, Pair> pairs;          // by pair id
    std::map<std::uint32_t, std::uint32_t> by_vaddr;
    static constexpr std::size_t kMaxPairs = 32;
    static constexpr std::size_t kMaxUdpPacketBytes = 2048;
    static constexpr std::uint32_t kMaxAuthFailsPerSec = 64;
    std::int64_t auth_fail_window_us = 0;
    std::uint32_t auth_fails_in_window = 0;
    std::vector<DirectReportMsg> reports;
    DirectStats st;
    bool block_out = false, block_in = false;

    bool IsPrivateRfc1918(std::uint32_t ip) const {
        const std::uint8_t a = static_cast<std::uint8_t>(ip >> 24);
        const std::uint8_t b = static_cast<std::uint8_t>((ip >> 16) & 0xff);
        return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
    }
    bool IsValidPeerEndpoint(std::uint32_t ip, std::uint16_t port) const {
        if (ip == 0 || port == 0 || ip == 0xffffffffu) return false;
        const std::uint8_t a = static_cast<std::uint8_t>(ip >> 24);
        if (a >= 224) return false; // multicast / reserved
        if (a == 127 && (o.bind_ip >> 24) != 127) return false; // loopback only in loopback tests
        return true;
    }
    bool AllowAuthCheck(std::int64_t now) { // mu held
        if (now - auth_fail_window_us >= 1'000'000) {
            auth_fail_window_us = now;
            auth_fails_in_window = 0;
        }
        return auth_fails_in_window < kMaxAuthFailsPerSec;
    }
    void NoteAuthFail(std::int64_t now) { // mu held
        if (now - auth_fail_window_us >= 1'000'000) {
            auth_fail_window_us = now;
            auth_fails_in_window = 0;
        }
        ++auth_fails_in_window;
        st.bad++;
    }

    struct Out {
        std::uint32_t ip;
        std::uint16_t port;
        std::string bytes;
        bool to_peer;
    };

    void Log(const char* fmt, ...) const {
        char buf[600];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
        if (o.log) {
            o.log(buf);
        } else {
            std::fprintf(stderr, "[DirectPath] %s\n", buf);
        }
    }

    bool OpenSocket() { // mu held
        Sock k = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (k == kNoSock) return false;
#ifdef _WIN32
        u_long nb = 1;
        ioctlsocket(k, FIONBIO, &nb);
        BOOL reset = FALSE; // an ICMP port unreachable must not break the next receive
        DWORD got = 0;
        WSAIoctl(k, SIO_UDP_CONNRESET, &reset, sizeof reset, nullptr, 0, &got, nullptr, nullptr);
#else
        fcntl(k, F_SETFL, fcntl(k, F_GETFL, 0) | O_NONBLOCK);
#endif
        const sockaddr_in a = SockAddr(o.bind_ip, o.bind_port);
        if (bind(k, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
            Log("cannot open the direct socket on port %u (error %d); relay only", o.bind_port, LastError());
            CloseSock(k);
            return false;
        }
        sockaddr_in got_addr{};
        socklen_t len = sizeof got_addr;
        getsockname(k, reinterpret_cast<sockaddr*>(&got_addr), &len);
        st.local_port = ntohs(got_addr.sin_port);
        st.socket_ok = true;
        sock = k;
        return true;
    }

    // The home-network address of this socket: the interface the OS would use towards the relay (a UDP
    // socket connected there, getsockname) and the direct socket's port. 0 = not known. No lock needed.
    std::uint32_t ComputeLocal(std::uint32_t to_ip, std::uint16_t to_port, std::uint16_t my_port) const {
        if (o.test_local_port) return o.test_local_ip ? o.test_local_ip : o.bind_ip;
        if (o.bind_ip) return o.bind_ip; // bound to one address: that is it
        if (to_ip == 0 || to_port == 0 || my_port == 0) return 0;
        Sock k = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (k == kNoSock) return 0;
        const sockaddr_in to = SockAddr(to_ip, to_port);
        std::uint32_t ip = 0;
        if (connect(k, reinterpret_cast<const sockaddr*>(&to), sizeof to) == 0) { // sends nothing
            sockaddr_in me{};
            socklen_t len = sizeof me;
            if (getsockname(k, reinterpret_cast<sockaddr*>(&me), &len) == 0) ip = ntohl(me.sin_addr.s_addr);
        }
        CloseSock(k);
        return ip;
    }
    // Re-check (thread, every 10 s, at once after SetRendezvous): a new address -> local_dirty (NetShare
    // then sends DirectLocal).
    void CheckLocal(std::int64_t now) {
        std::uint32_t to_ip;
        std::uint16_t to_port, my_port;
        {
            std::lock_guard lk{mu};
            if (!o.lan || now < local_next) return;
            local_next = now + 10'000'000;
            to_ip = rv_ip;
            to_port = rv_port;
            my_port = st.local_port;
        }
        const std::uint32_t ip = ComputeLocal(to_ip, to_port, my_port);
        const std::uint16_t port = o.test_local_port ? o.test_local_port : my_port;
        std::lock_guard lk{mu};
        if (ip == 0 || port == 0 || (ip == local_ip && port == local_port)) return;
        if (local_port != 0) {
            Log("this socket's home-network address changed (now %s); telling the relay",
                DuskDirect::Masked(ip, port).c_str());
        }
        local_ip = ip;
        local_port = port;
        local_dirty = true;
    }

    // PINGs to the candidates the pair is punching / keeping (mu held). The candidate goes in the clock's
    // lowest bit and comes back in the PONG (DuskDirect::TagClock).
    void PingAll(Pair& p, std::int64_t now, std::vector<Out>& outs) {
        const unsigned mask = p.cand.PingMask();
        for (int c = 0; c < 2; ++c) {
            if (!(mask & (1u << c))) continue;
            outs.push_back({p.cand.ip[c], p.cand.port[c],
                            Seal(p, DuskDirect::Ping, DuskDirect::ClockBody(DuskDirect::TagClock(now, c))), true});
        }
    }
    // Path not up (left UP, punching anew, off): every candidate is tried again.
    static void SyncCand(Pair& p) {
        if (!p.path.UseDirect() && p.cand.active >= 0) p.cand.Reset();
    }

    void Report(Pair& p, std::uint8_t state, std::int64_t now) { // mu held
        const int rtt = st.rtt_ms < 0 ? 0 : st.rtt_ms;
        const bool via_local = state == DuskDirect::RepUp && p.cand.ViaLocal();
        reports.push_back({p.id, state, static_cast<std::uint32_t>(rtt), p.lan,
                           static_cast<std::uint8_t>(via_local ? DuskDirect::ViaLocal : DuskDirect::ViaPublic)});
        switch (state) {
        case DuskDirect::RepUp:
            st.ups++;
            if (via_local) {
                st.ups_local++;
                Log("pair #%u UP via the home network after %lld ms (rtt %d ms): game datagrams to %s go direct",
                    p.id, static_cast<long long>((now - p.offered_us) / 1000), rtt,
                    DuskPeer::AddrText(p.vaddr).c_str());
            } else {
                Log("pair #%u UP after %lld ms (rtt %d ms): game datagrams to %s go direct", p.id,
                    static_cast<long long>((now - p.offered_us) / 1000), rtt, DuskPeer::AddrText(p.vaddr).c_str());
            }
            break;
        case DuskDirect::RepPunchFailed:
            st.punch_failed++;
            Log("pair #%u: no direct path after %d ms (try %d); relay meanwhile, retry in %lld s", p.id,
                o.cfg.punch_ms, p.path.Tries(), static_cast<long long>((p.path.RetryAt() - now) / 1000000));
            break;
        case DuskDirect::RepDown:
            st.downs++;
            Log("pair #%u DOWN (nothing from the peer for %d ms); back on the relay, retry in %lld s", p.id,
                o.cfg.dead_ms, static_cast<long long>((p.path.RetryAt() - now) / 1000000));
            break;
        case DuskDirect::RepGaveUp:
            st.gave_up++;
            Log("pair #%u: no direct path after %d tries; relay only for this peer", p.id, p.path.Tries());
            break;
        }
    }

    std::string Seal(Pair& p, std::uint8_t type, std::string_view body) { // mu held
        DuskDirect::Header h;
        h.type = type;
        h.role = p.role;
        h.pair = p.id;
        h.seq = ++p.tx_seq;
        return DuskDirect::Seal(p.secret, h, body);
    }

    void SendAll(std::vector<Out>& outs) {
        bool blocked;
        {
            std::lock_guard lk{mu};
            blocked = block_out;
        }
        for (const Out& x : outs) {
            if (x.to_peer && blocked) continue;
            const sockaddr_in to = SockAddr(x.ip, x.port);
            const auto n = sendto(sock, x.bytes.data(), static_cast<int>(x.bytes.size()), 0,
                                  reinterpret_cast<const sockaddr*>(&to), sizeof to);
            if (n < 0) {
                std::lock_guard lk{mu};
                st.send_errors++;
            }
        }
        outs.clear();
    }

    struct In {
        std::uint32_t src;
        std::uint16_t sport, dport;
        std::string data;
    };

    // One received datagram (thread). Fills outs (answers) and ins (DATA for the guest).
    void OnDatagram(std::uint32_t ip, std::uint16_t port, std::string_view d, std::int64_t now, std::vector<Out>& outs,
                    std::vector<In>& ins) {
        std::lock_guard lk{mu};
        if (d.size() > kMaxUdpPacketBytes || !IsValidPeerEndpoint(ip, port)) {
            st.bad++;
            return;
        }
        if (!AllowAuthCheck(now)) {
            st.bad++;
            return;
        }
        std::uint8_t ptype;
        std::uint32_t pconn;
        std::uint64_t pseq;
        if (DuskDirect::ProbePeek(d, ptype, pconn, pseq)) { // the relay's answer to a probe
            if (ptype == DuskDirect::ProbeAck && ip == rv_ip && port == rv_port && pconn == rv_conn &&
                DuskDirect::ProbeOk(rv_key, d)) {
                st.probes_acked++;
                rv_unanswered = 0;
                if (!st.rendezvous_ok) Log("rendezvous answered: the relay knows this console's direct socket");
                st.rendezvous_ok = true;
            } else {
                NoteAuthFail(now);
            }
            return;
        }
        if (block_in) {
            st.blocked++;
            return;
        }
        DuskDirect::Header h;
        if (!DuskDirect::Peek(d, h)) {
            NoteAuthFail(now);
            return;
        }
        const auto it = pairs.find(h.pair);
        if (it == pairs.end()) {
            st.unknown_pair++;
            return;
        }
        Pair& p = it->second;
        std::string_view body;
        if (!DuskDirect::Open(p.secret, d, body)) {
            NoteAuthFail(now);
            return;
        }
        if (h.role == p.role) { // our own datagram reflected back
            st.own_role++;
            return;
        }
        if (!p.win.Fresh(h.seq)) {
            st.replays++;
            return;
        }
        p.win.Mark(h.seq);
        if (h.type == DuskDirect::Ping || h.type == DuskDirect::Pong) {
            std::int64_t clk = 0;
            if (!DuskDirect::ParseClock(body, clk)) {
                st.bad++;
                return;
            }
            DuskDirect::Candidates& c = p.cand;
            if (h.type == DuskDirect::Ping) {
                if (c.Match(ip, port) < 0) { // peer-reflexive: authenticated, from another mapping
                    Log("pair #%u: the peer answers from %s (offered %s); using that", p.id,
                        DuskDirect::Masked(ip, port).c_str(),
                        DuskDirect::Masked(c.ip[c.kPublic], c.port[c.kPublic]).c_str());
                    c.ip[c.kPublic] = ip;
                    c.port[c.kPublic] = port;
                }
                st.pings++;
                outs.push_back({ip, port, Seal(p, DuskDirect::Pong, DuskDirect::ClockBody(clk)), true});
                const DuskDirect::Path::Step step = p.path.OnAuth(h.type, now);
                SyncCand(p);
                if (step.ping) PingAll(p, now, outs);
                if (step.report) Report(p, static_cast<std::uint8_t>(step.report), now);
                return;
            }
            // a PONG: the echoed clock says which candidate's PING got through
            st.pongs++;
            const std::int64_t rtt = now - clk;
            if (rtt >= 0 && rtt < 60'000'000) st.rtt_ms = static_cast<int>(rtt / 1000);
            const int which = c.CandOf(clk);
            if (ip != c.ip[which] || port != c.port[which]) { // peer-reflexive for that candidate
                Log("pair #%u: the peer answers from %s (offered %s); using that", p.id,
                    DuskDirect::Masked(ip, port).c_str(), DuskDirect::Masked(c.ip[which], c.port[which]).c_str());
                c.ip[which] = ip;
                c.port[which] = port;
            }
            const DuskDirect::Candidates::PongResult r = c.OnPong(which);
            if (!r.counts) return; // the other candidate while this one carries the pair
            const DuskDirect::Path::Step step = p.path.OnAuth(h.type, now);
            if (step.report) Report(p, static_cast<std::uint8_t>(step.report), now);
            if (r.switched && p.path.UseDirect()) {
                st.ups_local++;
                Log("pair #%u now via the home network (rtt %d ms)", p.id, st.rtt_ms);
                reports.push_back({p.id, DuskDirect::RepUp, static_cast<std::uint32_t>(st.rtt_ms < 0 ? 0 : st.rtt_ms),
                                   p.lan, DuskDirect::ViaLocal});
            }
            SyncCand(p);
            if (step.ping) PingAll(p, now, outs);
            return;
        }
        std::uint16_t sport, dport;
        std::string_view payload;
        if (!DuskDirect::ParseData(body, sport, dport, payload) || sport == 0 || dport == 0) {
            st.bad++;
            return;
        }
        p.path.OnAuth(h.type, now);
        st.in++;
        st.in_bytes += payload.size();
        ins.push_back({p.vaddr, sport, dport, std::string{payload}});
    }

    void Loop() {
        std::vector<char> buf(65536);
        std::vector<Out> outs;
        std::vector<In> ins;
        std::int64_t next_stats = SteadyUs() + 60'000'000;
        std::string last_stats;
        while (!stop) {
            const std::int64_t now = SteadyUs();
            CheckLocal(now); // home-network address (options.lan), every 10 s
            {
                std::lock_guard lk{mu};
                if (rv_port != 0 && rv_ip != 0 && now >= rv_next) { // probe: 1 s until answered, then 15 s
                    outs.push_back({rv_ip, rv_port,
                                    DuskDirect::Probe(rv_key, DuskDirect::ProbeReq, rv_conn, ++rv_seq), false});
                    st.probes_sent++;
                    if (++rv_unanswered == 10) {
                        Log("the relay's rendezvous port %u does not answer (forwarder in the way, or blocked); "
                            "relay only until it does",
                            rv_port);
                    }
                    rv_next = now + (st.rendezvous_ok || rv_unanswered > 10 ? 15'000'000 : 1'000'000);
                }
                int up = 0, up_local = 0;
                for (auto& [id, p] : pairs) {
                    const DuskDirect::Path::Step step = p.path.Tick(now);
                    SyncCand(p);
                    if (step.ping) PingAll(p, now, outs);
                    if (step.report) Report(p, static_cast<std::uint8_t>(step.report), now);
                    if (p.path.UseDirect()) {
                        ++up;
                        if (p.cand.ViaLocal()) ++up_local;
                    }
                }
                st.pairs = static_cast<int>(pairs.size());
                st.pairs_up = up;
                st.pairs_local = up_local;
                if (now >= next_stats) {
                    next_stats = now + 60'000'000;
                    std::string line = StatsLineLocked();
                    if (line != last_stats) {
                        last_stats = line;
                        Log("%s", line.c_str());
                    }
                }
            }
            SendAll(outs);
#ifdef _WIN32
            WSAPOLLFD fd{};
            fd.fd = sock;
            fd.events = POLLIN;
            const int ready = WSAPoll(&fd, 1, 5);
#else
            pollfd fd{};
            fd.fd = sock;
            fd.events = POLLIN;
            const int ready = poll(&fd, 1, 5);
#endif
            if (ready <= 0) {
                if (ready < 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            for (int round = 0; round < 64 && !stop; ++round) {
                sockaddr_in from{};
                socklen_t len = sizeof from;
                const auto n = recvfrom(sock, buf.data(), static_cast<int>(buf.size()), 0,
                                        reinterpret_cast<sockaddr*>(&from), &len);
                if (n < 0) break;
                OnDatagram(ntohl(from.sin_addr.s_addr), ntohs(from.sin_port),
                           std::string_view{buf.data(), static_cast<std::size_t>(n)}, SteadyUs(), outs, ins);
            }
            SendAll(outs);
            if (!ins.empty() && deliver) { // outside the mutex
                for (const In& x : ins) deliver(x.src, x.sport, x.dport, x.data);
            }
            ins.clear();
        }
    }

    std::string StatsLineLocked() const {
        char b[600];
        std::snprintf(b, sizeof b,
                      "counters: %d pair(s), %d up (%d on the home network); data out %llu (%llu B), in %llu (%llu B); pings %llu, pongs %llu; "
                      "ups %llu, punch failed %llu, downs %llu, gave up %llu; dropped: bad %llu, replay %llu, "
                      "own %llu, unknown pair %llu; probes %llu / answered %llu; rtt %d ms",
                      st.pairs, st.pairs_up, st.pairs_local, static_cast<unsigned long long>(st.out),
                      static_cast<unsigned long long>(st.out_bytes), static_cast<unsigned long long>(st.in),
                      static_cast<unsigned long long>(st.in_bytes), static_cast<unsigned long long>(st.pings),
                      static_cast<unsigned long long>(st.pongs), static_cast<unsigned long long>(st.ups),
                      static_cast<unsigned long long>(st.punch_failed), static_cast<unsigned long long>(st.downs),
                      static_cast<unsigned long long>(st.gave_up), static_cast<unsigned long long>(st.bad),
                      static_cast<unsigned long long>(st.replays), static_cast<unsigned long long>(st.own_role),
                      static_cast<unsigned long long>(st.unknown_pair),
                      static_cast<unsigned long long>(st.probes_sent),
                      static_cast<unsigned long long>(st.probes_acked), st.rtt_ms);
        return b;
    }
};

DirectPath::DirectPath(const DirectOptions& options, DirectDeliver deliver) : s{std::make_shared<State>()} {
    s->o = options;
    s->deliver = std::move(deliver);
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
}

DirectPath::~DirectPath() { Stop(); }

void DirectPath::SetRendezvous(std::uint32_t server_ip, std::uint16_t port, std::uint32_t conn_id, std::string key) {
    std::lock_guard lk{s->mu};
    if (s->stop) return;
    if (!s->started) {
        s->started = true;
        if (!s->OpenSocket()) return;
        s->th = std::thread([st = s.get()] { st->Loop(); });
        s->Log("on: direct socket on port %u; probing the relay's rendezvous port %u", s->st.local_port, port);
    }
    s->rv_ip = server_ip;
    s->rv_port = port;
    s->rv_conn = conn_id;
    s->rv_key = std::move(key);
    s->rv_next = 0;
    s->rv_unanswered = 0;
    s->st.rendezvous_ok = false;
    if (s->o.lan && s->sock != kNoSock) {
        // a new link: tell its relay the home-network address at once (before the first probe is
        // answered, so the relay can offer the home network with the first pair); re-checked every 10 s
        const std::uint32_t ip = s->ComputeLocal(server_ip, port, s->st.local_port);
        const std::uint16_t lport = s->o.test_local_port ? s->o.test_local_port : s->st.local_port;
        if (ip != 0 && lport != 0) {
            s->local_ip = ip;
            s->local_port = lport;
        }
        s->local_dirty = s->local_port != 0;
        s->local_next = SteadyUs() + 10'000'000;
    }
}

bool DirectPath::TakeLocal(std::uint32_t& ip, std::uint16_t& port) {
    std::lock_guard lk{s->mu};
    if (!s->o.lan || !s->local_dirty || s->local_port == 0) return false;
    s->local_dirty = false;
    ip = s->local_ip;
    port = s->local_port;
    return true;
}

void DirectPath::Offer(std::uint32_t pair, std::uint32_t peer_vaddr, std::uint8_t role, std::string secret,
                       std::uint32_t peer_ip, std::uint16_t peer_port, std::uint32_t local_ip,
                       std::uint16_t local_port) {
    std::lock_guard lk{s->mu};
    if (s->stop || s->sock == kNoSock || secret.size() < 16 || role > 1) return;
    if (!s->IsValidPeerEndpoint(peer_ip, peer_port)) return;
    if (local_ip != 0 && !s->IsPrivateRfc1918(local_ip) && (s->o.bind_ip >> 24) != 127) {
        local_ip = 0;
        local_port = 0;
    }
    if (const auto old = s->by_vaddr.find(peer_vaddr); old != s->by_vaddr.end()) s->pairs.erase(old->second);
    if (s->pairs.find(pair) == s->pairs.end() && s->pairs.size() >= State::kMaxPairs) return;
    State::Pair& p = s->pairs[pair];
    p = State::Pair{};
    p.id = pair;
    p.vaddr = peer_vaddr;
    p.role = role;
    p.secret = std::move(secret);
    p.cand.Set(peer_ip, peer_port, local_ip, local_port);
    p.lan = p.cand.has_local;
    p.offered_us = SteadyUs();
    p.path.Start(s->o.cfg, p.offered_us);
    s->by_vaddr[peer_vaddr] = pair;
    s->st.offers++;
    if (p.lan) {
        s->st.offers_local++;
        s->Log("pair #%u offered: peer %s at %s and on the home network at %s; punching both", pair,
               DuskPeer::AddrText(peer_vaddr).c_str(), DuskDirect::Masked(peer_ip, peer_port).c_str(),
               DuskDirect::Masked(local_ip, local_port).c_str());
    } else {
        s->Log("pair #%u offered: peer %s at %s; punching", pair, DuskPeer::AddrText(peer_vaddr).c_str(),
               DuskDirect::Masked(peer_ip, peer_port).c_str());
    }
}

void DirectPath::StopPair(std::uint32_t pair, std::uint8_t reason) {
    std::lock_guard lk{s->mu};
    const auto it = s->pairs.find(pair);
    if (it == s->pairs.end()) return;
    const auto v = s->by_vaddr.find(it->second.vaddr);
    if (v != s->by_vaddr.end() && v->second == pair) s->by_vaddr.erase(v);
    s->Log("pair #%u stopped by the relay (%s)%s", pair, DuskDirect::StopText(reason),
           it->second.path.UseDirect() ? "; back on the relay" : "");
    s->pairs.erase(it);
    s->st.stops++;
}

bool DirectPath::Send(std::uint32_t dst_vaddr, std::uint16_t src_port, std::uint16_t dst_port, std::string_view data) {
    std::lock_guard lk{s->mu};
    if (data.size() > DuskDirect::kMaxPayload || s->sock == kNoSock) return false;
    const auto v = s->by_vaddr.find(dst_vaddr);
    if (v == s->by_vaddr.end()) return false;
    const auto it = s->pairs.find(v->second);
    if (it == s->pairs.end() || !it->second.path.UseDirect()) return false;
    State::Pair& p = it->second;
    const std::string d = s->Seal(p, DuskDirect::Data, DuskDirect::DataBody(src_port, dst_port, data));
    s->st.out++;
    s->st.out_bytes += data.size();
    if (s->block_out) {
        s->st.blocked++;
        return true; // lost on the way (test)
    }
    const int c = p.cand.Use();
    const sockaddr_in to = SockAddr(p.cand.ip[c], p.cand.port[c]);
    if (sendto(s->sock, d.data(), static_cast<int>(d.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to) <
        0) {
        s->st.send_errors++;
        s->st.out--;
        s->st.out_bytes -= data.size();
        return false; // this one through the relay
    }
    return true;
}

std::vector<DirectReportMsg> DirectPath::TakeReports() {
    std::lock_guard lk{s->mu};
    std::vector<DirectReportMsg> r;
    r.swap(s->reports);
    return r;
}

DirectStats DirectPath::Stats() const {
    std::lock_guard lk{s->mu};
    DirectStats r = s->st;
    r.pairs = static_cast<int>(s->pairs.size());
    r.pairs_up = 0;
    r.pairs_local = 0;
    for (const auto& [id, p] : s->pairs) {
        r.pairs_up += p.path.UseDirect() ? 1 : 0;
        r.pairs_local += p.path.UseDirect() && p.cand.ViaLocal() ? 1 : 0;
    }
    return r;
}

std::string DirectPath::StatsLine() const {
    std::lock_guard lk{s->mu};
    return s->StatsLineLocked();
}

void DirectPath::Stop() {
    {
        std::lock_guard lk{s->mu};
        if (s->stop) return;
        s->stop = true;
    }
    if (s->th.joinable()) s->th.join();
    std::lock_guard lk{s->mu};
    if (s->started && s->sock != kNoSock) s->Log("%s (stopped)", s->StatsLineLocked().c_str());
    if (s->sock != kNoSock) CloseSock(s->sock);
    s->sock = kNoSock;
    s->pairs.clear();
    s->by_vaddr.clear();
}

void DirectPath::TestBlock(bool out, bool in) {
    std::lock_guard lk{s->mu};
    s->block_out = out;
    s->block_in = in;
}

} // namespace Core::DuskHost
