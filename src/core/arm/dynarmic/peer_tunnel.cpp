// SPDX-License-Identifier: GPL-3.0-or-later
// PeerTunnel (see peer_tunnel.h): proxies on local_ip for the guest's virtual peers, pumped to and
// from dusk-relay through NetShare's peer datagrams.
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

#include "peer_tunnel.h"

#include "dusk_loadwatch.h"
#include "dusk_peer.h"
#include "net_share.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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

std::mutex g_log_mu;
std::function<void(const std::string&)> g_log_fn;

void TLog(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::lock_guard lk{g_log_mu};
    if (g_log_fn) {
        g_log_fn(buf);
    } else {
        std::fprintf(stderr, "[PeerTunnel] %s\n", buf);
    }
}

// EDEN_NX2_DUSK_ECHO_LOG=1 (log only): self-loop counters per (guest source port, destination port) + sizes,
// read and reset every 10 s by the thin client's "Dusk echo:" summary (dusk_client.cpp).
bool EchoLogOn() {
#ifdef DUSK_LIGHT
    return false; // T21 light: no echo counters on the datagram path
#endif
    static const bool on = [] {
        const char* v = std::getenv("EDEN_NX2_DUSK_ECHO_LOG");
        return v != nullptr && v[0] == '1';
    }();
    return on;
}
constexpr int kEchoBuckets = 6; // sizes < 32, < 64, < 128, < 256, < 512, >= 512 bytes
int EchoBucket(std::size_t n) {
    return n < 32 ? 0 : n < 64 ? 1 : n < 128 ? 2 : n < 256 ? 3 : n < 512 ? 4 : 5;
}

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

// A non-blocking UDP socket bound to ip:0; its port in *port. kNoSock on failure.
Sock OpenProxySocket(std::uint32_t ip, std::uint16_t* port) {
    Sock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kNoSock) return kNoSock;
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    // A datagram to a local port nobody listens on must not make the next receive fail
    // (WSAECONNRESET from the ICMP port unreachable).
    BOOL reset = FALSE;
    DWORD got = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &reset, sizeof reset, nullptr, 0, &got, nullptr, nullptr);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    const sockaddr_in a = SockAddr(ip, 0);
    if (bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
        CloseSock(s);
        return kNoSock;
    }
    sockaddr_in got_addr{};
    socklen_t len = sizeof got_addr;
    if (getsockname(s, reinterpret_cast<sockaddr*>(&got_addr), &len) != 0) {
        CloseSock(s);
        return kNoSock;
    }
    *port = ntohs(got_addr.sin_port);
    return s;
}

constexpr std::uint64_t Key(std::uint32_t ip, std::uint16_t port) { return (std::uint64_t{ip} << 16) | port; }

} // namespace

// ================================================================= State
struct PeerTunnel::State {
    PeerTunnelOptions o;
    mutable std::mutex mu;
    NetShare* share = nullptr; // set by Attach; cleared by Stop after the thread ended
    std::atomic<std::uint32_t> self{0};
    std::atomic<std::uint32_t> net{0};
    std::atomic<int> bits{0};

    struct Proxy {
        Sock s = kNoSock;
        std::uint32_t vip = 0;
        std::uint16_t vport = 0;
        std::uint16_t lport = 0;
        std::int64_t last_us = 0;
        bool guest_initiated = false;
    };
    std::map<std::uint64_t, std::unique_ptr<Proxy>> by_remote;
    std::unordered_map<std::uint16_t, Proxy*> by_lport;
    std::vector<Sock> graveyard; // closed by the thread (it may be polling them)
    // Per-peer and global proxy-creation timestamps (sliding 10 s window) to block port-churn DoS.
    std::deque<std::int64_t> global_churn;
    std::unordered_map<std::uint32_t, std::deque<std::int64_t>> peer_churn;
    // Game-owned local UDP sockets/ports (mu held). Delivery to any other local UDP port is refused.
    std::unordered_map<std::uint64_t, std::uint16_t> guest_sock_port; // socket_id -> bound port (0 = ephemeral)
    std::unordered_map<std::uint16_t, std::size_t> guest_port_refs;   // port -> refcount of bound sockets
    std::size_t ephemeral_udp_sockets = 0;                            // sockets bound to port 0 without getsockname
    std::unordered_map<std::uint16_t, std::int64_t> learned_ephemeral_ports; // port -> expiry_us (TTL 120 s)
    static constexpr std::int64_t kEphemeralPortTtlUs = 120'000'000;
    static constexpr std::size_t kMaxLearnedEphemeralPorts = 64;
    mutable PeerTunnelStats st;
    // per remote endpoint, never erased (T10 load watch; at most kMaxPairs entries)
    std::map<std::uint64_t, DuskLoad::PairCounts> pairs;
    static constexpr std::size_t kMaxPairs = 256;
    // echo log (EDEN_NX2_DUSK_ECHO_LOG): self loops since the last EchoLoopsLine(), key from_port << 16 | vport
    struct EchoLoop {
        std::uint64_t n = 0, bytes = 0;
        std::uint64_t sizes[kEchoBuckets] = {};
    };
    std::map<std::uint32_t, EchoLoop> echo_loops;
    std::int64_t echo_since_us = 0;
    DuskLoad::PairCounts* Pair(std::uint32_t ip, std::uint16_t port) { // mu held
        const auto k = Key(ip, port);
        if (const auto it = pairs.find(k); it != pairs.end()) return &it->second;
        if (pairs.size() >= kMaxPairs) return nullptr;
        return &pairs[k];
    }

    std::thread th;
    std::atomic<bool> stop{false};
    bool attached = false;
    Sock stun[2] = {kNoSock, kNoSock}; // the STUN answerer's sockets (opened by the thread)
    std::atomic<bool> stun_open[2] = {false, false}; // read by MapStun / MapIncoming from socket calls
    static constexpr std::uint64_t kStunKey = ~std::uint64_t{0} - 1; // poll item keys for them: kStunKey - i

    // ------------------------------------------------------------ guest port ownership (mu held)
    bool IsOwnTunnelPortLocked(std::uint16_t port) const {
        if (port == 0) return true;
        if (by_lport.count(port) != 0) return true;
        for (int k = 0; k < 2; ++k) {
            if (o.stun_ports[k] != 0 && port == o.stun_ports[k] && stun_open[k].load()) return true;
        }
        return false;
    }
    void NoteLearnedEphemeralLocked(std::uint16_t port, std::int64_t now) {
        if (ephemeral_udp_sockets == 0 || port < 1024 || IsOwnTunnelPortLocked(port)) return;
        for (auto it = learned_ephemeral_ports.begin(); it != learned_ephemeral_ports.end();) {
            if (now >= it->second) it = learned_ephemeral_ports.erase(it);
            else ++it;
        }
        if (learned_ephemeral_ports.count(port) == 0 && learned_ephemeral_ports.size() >= kMaxLearnedEphemeralPorts) {
            return;
        }
        learned_ephemeral_ports[port] = now + kEphemeralPortTtlUs;
    }
    bool IsAllowedGuestPortLocked(std::uint16_t host_port, std::int64_t now) {
        if (host_port == 0 || IsOwnTunnelPortLocked(host_port)) return false;
        if (!o.restrict_guest_ports) return true;
        if (guest_port_refs.count(host_port) != 0) return true;
        if (o.map_host_port != 0 && host_port == o.map_host_port && guest_port_refs.count(o.map_guest_port) != 0) {
            return true;
        }
        if (const auto it = learned_ephemeral_ports.find(host_port); it != learned_ephemeral_ports.end()) {
            if (now < it->second) return true;
            learned_ephemeral_ports.erase(it);
        }
        return false;
    }

    // ------------------------------------------------------------ STUN answerer (thread only)
    void OpenStun() {
        if (o.stun_ip == 0) return;
        for (int i = 0; i < 2; ++i) {
            if (o.stun_ports[i] == 0) continue;
            Sock sk = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (sk == kNoSock) continue;
#ifdef _WIN32
            u_long nb = 1;
            ioctlsocket(sk, FIONBIO, &nb);
            BOOL reset = FALSE;
            DWORD got = 0;
            WSAIoctl(sk, SIO_UDP_CONNRESET, &reset, sizeof reset, nullptr, 0, &got, nullptr, nullptr);
#else
            fcntl(sk, F_SETFL, fcntl(sk, F_GETFL, 0) | O_NONBLOCK);
#endif
            const sockaddr_in a = SockAddr(o.stun_ip, o.stun_ports[i]);
            if (bind(sk, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
                TLog("stun: cannot listen on %s:%u (error %d; another emulator on this PC?) - the game's ICE "
                     "server there stays unanswered",
                     DuskPeer::AddrText(o.stun_ip).c_str(), o.stun_ports[i], LastError());
                CloseSock(sk);
                continue;
            }
            stun[i] = sk;
            stun_open[i] = true;
            TLog("stun: answering STUN Binding on %s:%u with this console's virtual address",
                 DuskPeer::AddrText(o.stun_ip).c_str(), o.stun_ports[i]);
        }
    }
    // A datagram to the answerer: the stub's ice_server rules (npln_stub.py), mapped address virtual.
    void Stun(Sock sk, std::uint32_t from_ip, std::uint16_t from_port, std::string_view d) {
        {
            std::lock_guard lk{mu};
            if (from_ip != o.local_ip) {
                st.drop_foreign++;
                return;
            }
            if (from_port == 0 || IsOwnTunnelPortLocked(from_port)) {
                st.stun_ignored++;
                return;
            }
            const std::int64_t now = SteadyUs();
            if (o.restrict_guest_ports) {
                NoteLearnedEphemeralLocked(from_port, now);
                if (!IsAllowedGuestPortLocked(from_port, now)) {
                    st.drop_unowned_port++;
                    return;
                }
            }
        }
        constexpr std::uint32_t kCookie = 0x2112A442;
        auto u16at = [&](std::size_t i) { return static_cast<std::uint16_t>((std::uint8_t(d[i]) << 8) | std::uint8_t(d[i + 1])); };
        auto u32at = [&](std::size_t i) { return (std::uint32_t{u16at(i)} << 16) | u16at(i + 2); };
        if (d.size() < 20 || d.size() > 1500 || u32at(4) != kCookie || 20u + u16at(2) > d.size()) {
            std::lock_guard lk{mu};
            st.stun_ignored++;
            return;
        }
        if (u16at(0) != 0x0001) { // TURN Allocate (0x0003) and anything else: ignored, as the stub does
            std::lock_guard lk{mu};
            st.stun_ignored++;
            return;
        }
        const std::uint32_t me = self.load();
        if (me == 0) { // no own address yet: no answer, the game asks again
            std::lock_guard lk{mu};
            st.stun_not_ready++;
            return;
        }
        // the port a peer reaches this socket at = the guest's port (EDEN_NX2_BIND_PORT_MAP undone)
        std::uint16_t port = from_port;
        if (o.map_host_port != 0 && port == o.map_host_port) port = o.map_guest_port;
        std::string r(20, '\0');
        auto put16 = [&](std::size_t i, std::uint16_t v) { r[i] = char(v >> 8); r[i + 1] = char(v); };
        auto put32 = [&](std::size_t i, std::uint32_t v) { put16(i, std::uint16_t(v >> 16)); put16(i + 2, std::uint16_t(v)); };
        put16(0, 0x0101);                    // Binding success response
        put16(2, 24);                        // two 12-byte attributes
        put32(4, kCookie);
        r.replace(8, 12, d.substr(8, 12));   // transaction id
        r.resize(44);
        put16(20, 0x0020); put16(22, 8); r[24] = 0; r[25] = 1; // XOR-MAPPED-ADDRESS, IPv4
        put16(26, std::uint16_t(port ^ (kCookie >> 16)));
        put32(28, me ^ kCookie);
        put16(32, 0x0001); put16(34, 8); r[36] = 0; r[37] = 1; // MAPPED-ADDRESS, IPv4
        put16(38, port);
        put32(40, me);
        const sockaddr_in to = SockAddr(from_ip, from_port);
        sendto(sk, r.data(), static_cast<int>(r.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
        std::lock_guard lk{mu};
        if (st.stun_answered++ < 4) {
            TLog("stun: Binding from %s:%u answered with %s:%u", DuskPeer::AddrText(from_ip).c_str(), from_port,
                 DuskPeer::AddrText(me).c_str(), port);
        }
    }

    // ------------------------------------------------------------ proxies (mu held)
    bool CheckAndRecordChurnLocked(std::uint32_t vip, std::int64_t now) {
        constexpr std::int64_t kWindowUs = 10'000'000;
        while (!global_churn.empty() && now - global_churn.front() > kWindowUs) global_churn.pop_front();
        if (o.max_new_proxies_per_10s > 0 && global_churn.size() >= o.max_new_proxies_per_10s) {
            return false;
        }
        auto& pc = peer_churn[vip];
        while (!pc.empty() && now - pc.front() > kWindowUs) pc.pop_front();
        if (o.max_new_proxies_per_peer_10s > 0 && pc.size() >= o.max_new_proxies_per_peer_10s) {
            return false;
        }
        global_churn.push_back(now);
        pc.push_back(now);
        // Periodically prune empty peer_churn entries so the map cannot grow unboundedly
        if (peer_churn.size() > 256) {
            for (auto it = peer_churn.begin(); it != peer_churn.end();) {
                while (!it->second.empty() && now - it->second.front() > kWindowUs) it->second.pop_front();
                if (it->second.empty()) it = peer_churn.erase(it);
                else ++it;
            }
        }
        return true;
    }

    Proxy* FindOrMake(std::uint32_t vip, std::uint16_t vport, bool from_guest) {
        if (vport == 0 || !DuskPeer::InNet(vip, net.load(), bits.load())) return nullptr;
        const std::int64_t now = SteadyUs();
        if (const auto it = by_remote.find(Key(vip, vport)); it != by_remote.end()) {
            it->second->last_us = now;
            if (from_guest) it->second->guest_initiated = true;
            return it->second.get();
        }
        // Rate-limit new proxy socket creation (per-peer and global) to resist port-churn DoS.
        if (!CheckAndRecordChurnLocked(vip, now)) {
            if (st.drop_churn++ < 5) {
                TLog("proxy churn limit hit for peer %s:%u (refused)", DuskPeer::AddrText(vip).c_str(), vport);
            }
            return nullptr;
        }
        // Per-peer proxy cap: evict ONLY this peer's oldest proxy if it hits its cap.
        std::size_t peer_count = 0;
        auto peer_lru = by_remote.end();
        for (auto it = by_remote.begin(); it != by_remote.end(); ++it) {
            if (it->second->vip == vip) {
                ++peer_count;
                if (peer_lru == by_remote.end() || it->second->last_us < peer_lru->second->last_us) {
                    peer_lru = it;
                }
            }
        }
        if (o.max_proxies_per_peer > 0 && peer_count >= o.max_proxies_per_peer) {
            if (peer_lru != by_remote.end()) {
                Close(peer_lru);
            } else {
                st.drop_churn++;
                return nullptr;
            }
        }
        // Global proxy cap: prefer evicting this peer's own proxy, then an idle or remote-only proxy;
        // never let a remote peer evict an active guest-initiated proxy of another peer.
        if (by_remote.size() >= o.max_proxies) {
            auto victim = by_remote.end();
            constexpr std::int64_t kActiveUs = 5'000'000;
            for (auto it = by_remote.begin(); it != by_remote.end(); ++it) {
                const bool protected_other =
                    !from_guest && it->second->vip != vip && it->second->guest_initiated &&
                    (now - it->second->last_us < kActiveUs);
                if (protected_other) continue;
                if (victim == by_remote.end() || it->second->last_us < victim->second->last_us) {
                    victim = it;
                }
            }
            if (victim == by_remote.end()) {
                st.drop_churn++;
                return nullptr;
            }
            Close(victim);
        }
        auto p = std::make_unique<Proxy>();
        p->s = OpenProxySocket(o.local_ip, &p->lport);
        if (p->s == kNoSock) {
            TLog("cannot open a proxy socket on %s (error %d)", DuskPeer::AddrText(o.local_ip).c_str(), LastError());
            return nullptr;
        }
        p->vip = vip;
        p->vport = vport;
        p->last_us = now;
        p->guest_initiated = from_guest;
        Proxy* raw = p.get();
        by_lport[p->lport] = raw;
        by_remote[Key(vip, vport)] = std::move(p);
        st.proxies_made++;
        st.proxies_open = by_remote.size();
        if (DuskLoad::PairCounts* c = Pair(vip, vport)) {
            c->open = true;
            c->opened_us = now;
        }
        if (st.proxies_made <= 16) {
            TLog("proxy %s:%u for peer %s:%u", DuskPeer::AddrText(o.local_ip).c_str(), raw->lport,
                 DuskPeer::AddrText(vip).c_str(), vport);
        }
        return raw;
    }
    void Close(std::map<std::uint64_t, std::unique_ptr<Proxy>>::iterator it) {
        if (const auto pc = pairs.find(it->first); pc != pairs.end()) pc->second.open = false;
        by_lport.erase(it->second->lport);
        graveyard.push_back(it->second->s);
        by_remote.erase(it);
        st.proxies_closed++;
        st.proxies_open = by_remote.size();
    }

    // ------------------------------------------------------------ relay -> guest
    void Deliver(std::uint32_t src, std::uint16_t sport, std::uint16_t dport, std::string_view data,
                 bool from_self_loop = false) {
        std::lock_guard lk{mu};
        if (stop) return;
        const std::uint32_t me = self.load();
        if (me == 0 || sport == 0 || dport == 0 || data.size() > DuskPeer::kMaxPayload) {
            st.drop_deliver++;
            return;
        }
        if (!DuskPeer::InNet(src, net.load(), bits.load()) || (!from_self_loop && src == me)) {
            st.drop_foreign++;
            return;
        }
        if (o.map_guest_port != 0 && dport == o.map_guest_port) dport = o.map_host_port;
        const std::int64_t now = SteadyUs();
        if (!IsAllowedGuestPortLocked(dport, now)) {
            if (st.drop_unowned_port++ < 5) {
                TLog("datagram from %s:%u to unowned local UDP port %u refused", DuskPeer::AddrText(src).c_str(),
                     sport, dport);
            }
            return;
        }
        Proxy* p = FindOrMake(src, sport, from_self_loop);
        if (!p) {
            st.drop_deliver++;
            return;
        }
        const sockaddr_in to = SockAddr(o.local_ip, dport);
        const auto n = sendto(p->s, data.data(), static_cast<int>(data.size()), 0,
                              reinterpret_cast<const sockaddr*>(&to), sizeof to);
        if (n < 0 || static_cast<std::size_t>(n) != data.size()) {
            if (st.drop_deliver++ < 5) {
                TLog("datagram from %s:%u to local port %u not delivered (error %d)", DuskPeer::AddrText(src).c_str(),
                     sport, dport, LastError());
            }
            return;
        }
        st.in++;
        st.in_bytes += data.size();
        if (DuskLoad::PairCounts* c = Pair(src, sport)) {
            c->in++;
            c->in_bytes += data.size();
            c->last_in_us = now;
        }
    }

    // ------------------------------------------------------------ the thread: guest -> relay
    void Loop() {
        OpenStun();
        std::vector<char> buf(65536);
        std::int64_t next_peer = 0, next_idle = 0, next_stats = SteadyUs() + 60'000'000;
        std::uint64_t last_logged = 0;
        struct Item {
            Sock s;
            std::uint64_t key;
        };
        std::vector<Item> items;
#ifdef _WIN32
        std::vector<WSAPOLLFD> fds;
#else
        std::vector<pollfd> fds;
#endif
        while (!stop) {
            const std::int64_t now = SteadyUs();
            if (now >= next_peer) { // the own address / network as the server gave them
                next_peer = now + 100'000;
                const NetSharePeer pi = share->Peer();
                if (pi.self != self.load()) {
                    if (pi.self) {
                        TLog("this console is %s (peer datagrams through %s)", DuskPeer::AddrText(pi.self).c_str(),
                             "dusk-relay");
                    }
                    self = pi.self;
                }
                if (pi.self && pi.bits) {
                    net = pi.net;
                    bits = pi.bits;
                }
            }
            items.clear();
            {
                std::lock_guard lk{mu};
                for (const Sock g : graveyard) CloseSock(g);
                graveyard.clear();
                if (now >= next_idle) {
                    next_idle = now + 1'000'000;
                    for (auto it = by_remote.begin(); it != by_remote.end();) {
                        if (now - it->second->last_us > o.idle_ms * 1000LL) {
                            auto dead = it++;
                            Close(dead);
                        } else {
                            ++it;
                        }
                    }
                }
                for (const auto& [key, p] : by_remote) items.push_back({p->s, key});
                for (int k = 0; k < 2; ++k) {
                    if (stun[k] != kNoSock) items.push_back({stun[k], kStunKey - k});
                }
                if (now >= next_stats) {
                    next_stats = now + 60'000'000;
                    const std::uint64_t total = st.out + st.in + st.drop_not_ready + st.drop_relay + st.drop_deliver +
                                                 st.stun_answered + st.stun_ignored + st.stun_not_ready + st.self_dropped;
                    if (total != last_logged) {
                        last_logged = total;
                        TLog("%s", StatsLineLocked().c_str());
                    }
                }
            }
            if (items.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            fds.resize(items.size());
            for (std::size_t i = 0; i < items.size(); ++i) {
                fds[i] = {};
                fds[i].fd = items[i].s;
                fds[i].events = POLLIN;
            }
#ifdef _WIN32
            const int ready = WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), 5);
#else
            const int ready = poll(fds.data(), fds.size(), 5);
#endif
            if (ready <= 0) {
                if (ready < 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            for (std::size_t i = 0; i < items.size() && !stop; ++i) {
                if ((fds[i].revents & (POLLIN | POLLERR | POLLHUP)) == 0) continue;
                for (int round = 0; round < 64; ++round) {
                    sockaddr_in from{};
                    socklen_t len = sizeof from;
                    const auto n = recvfrom(items[i].s, buf.data(), static_cast<int>(buf.size()), 0,
                                            reinterpret_cast<sockaddr*>(&from), &len);
                    if (n < 0) break; // would block, or an error on a socket closed meanwhile
                    const std::string_view got{buf.data(), static_cast<std::size_t>(n)};
                    if (items[i].key >= kStunKey - 1) {
                        Stun(items[i].s, ntohl(from.sin_addr.s_addr), ntohs(from.sin_port), got);
                    } else {
                        Forward(items[i], ntohl(from.sin_addr.s_addr), ntohs(from.sin_port), got);
                    }
                }
            }
        }
    }

    template <class ItemT>
    void Forward(const ItemT& item, std::uint32_t from_ip, std::uint16_t from_port, std::string_view data) {
        std::uint32_t vip;
        std::uint16_t vport;
        {
            std::lock_guard lk{mu};
            if (from_ip != o.local_ip || from_port == 0 || IsOwnTunnelPortLocked(from_port)) {
                st.drop_foreign++;
                return;
            }
            const auto it = by_remote.find(item.key);
            if (it == by_remote.end() || it->second->s != item.s) return; // closed meanwhile
            const std::int64_t now = SteadyUs();
            if (o.restrict_guest_ports) {
                if (it->second->guest_initiated) NoteLearnedEphemeralLocked(from_port, now);
                if (!IsAllowedGuestPortLocked(from_port, now)) {
                    st.drop_unowned_port++;
                    return;
                }
            }
            it->second->last_us = now;
            vip = it->second->vip;
            vport = it->second->vport;
        }
        const std::uint32_t me = self.load();
        if (me == 0) {
            std::lock_guard lk{mu};
            st.drop_not_ready++;
            return;
        }
        if (vip == me) { // to this console itself (front door topology "self"): no relay
            if (o.drop_self) { // TEMPORARY (EDEN_NX2_DUSK_PEER_NOSELF=1): no self-member, no ghost copy of the player
                std::lock_guard lk{mu};
                if (st.self_dropped++ == 0) {
                    TLog("datagram to this console's own address %s:%u dropped (EDEN_NX2_DUSK_PEER_NOSELF; TEMPORARY "
                         "until an N-member topology replaces \"self\")",
                         DuskPeer::AddrText(me).c_str(), vport);
                }
                return;
            }
            {
                std::lock_guard lk{mu};
                st.loops++;
                if (EchoLogOn()) {
                    EchoLoop& e = echo_loops[(static_cast<std::uint32_t>(from_port) << 16) | vport];
                    e.n++;
                    e.bytes += data.size();
                    e.sizes[EchoBucket(data.size())]++;
                }
                if (DuskLoad::PairCounts* c = Pair(vip, vport)) {
                    c->out++;
                    c->out_bytes += data.size();
                    c->last_out_us = SteadyUs();
                }
            }
            Deliver(me, from_port, vport, data, /*from_self_loop=*/true);
            return;
        }
        const bool sent = share->PeerSend(vip, from_port, vport, data);
        std::lock_guard lk{mu};
        if (sent) {
            st.out++;
            st.out_bytes += data.size();
            if (DuskLoad::PairCounts* c = Pair(vip, vport)) {
                c->out++;
                c->out_bytes += data.size();
                c->last_out_us = SteadyUs();
            }
        } else if (st.drop_relay++ < 5) {
            TLog("datagram of %zu B to %s:%u not sent (relay link down or too big)", data.size(),
                 DuskPeer::AddrText(vip).c_str(), vport);
        }
    }

    std::string StatsLineLocked() const {
        char b[512];
        std::snprintf(b, sizeof b,
                      "peer tunnel: out %llu (%llu B), in %llu (%llu B), local loops %llu, proxies %llu open / %llu "
                      "made / %llu closed; dropped: not ready %llu, relay %llu, delivery %llu, unowned %llu, churn %llu, "
                      "foreign %llu; stun answered %llu, ignored %llu, not ready %llu; self dropped %llu",
                      static_cast<unsigned long long>(st.out), static_cast<unsigned long long>(st.out_bytes),
                      static_cast<unsigned long long>(st.in), static_cast<unsigned long long>(st.in_bytes),
                      static_cast<unsigned long long>(st.loops), static_cast<unsigned long long>(st.proxies_open),
                      static_cast<unsigned long long>(st.proxies_made),
                      static_cast<unsigned long long>(st.proxies_closed),
                      static_cast<unsigned long long>(st.drop_not_ready),
                      static_cast<unsigned long long>(st.drop_relay), static_cast<unsigned long long>(st.drop_deliver),
                      static_cast<unsigned long long>(st.drop_unowned_port),
                      static_cast<unsigned long long>(st.drop_churn),
                      static_cast<unsigned long long>(st.drop_foreign),
                      static_cast<unsigned long long>(st.stun_answered),
                      static_cast<unsigned long long>(st.stun_ignored),
                      static_cast<unsigned long long>(st.stun_not_ready),
                      static_cast<unsigned long long>(st.self_dropped));
        return b;
    }
};

// ================================================================= PeerTunnel
PeerTunnel::PeerTunnel(const PeerTunnelOptions& options) : s{std::make_shared<State>()} {
    s->o = options;
    s->net = options.net;
    s->bits = options.bits;
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
}

PeerTunnel::~PeerTunnel() { Stop(); }

void PeerTunnel::Attach(NetShare* share) {
    std::lock_guard lk{s->mu};
    if (s->attached || !share) return;
    s->attached = true;
    s->share = share;
    std::weak_ptr<State> weak = s;
    share->SetPeerReceiver([weak](std::uint32_t src, std::uint16_t sport, std::uint16_t dport, std::string_view d) {
        if (const auto st = weak.lock()) st->Deliver(src, sport, dport, d);
    });
    s->th = std::thread([st = s.get()] { st->Loop(); });
    TLog("on: guest sockets and proxies on %s, virtual network %s/%d", DuskPeer::AddrText(s->o.local_ip).c_str(),
         DuskPeer::AddrText(s->net.load()).c_str(), s->bits.load());
}

void PeerTunnel::Stop() {
    NetShare* share = nullptr;
    {
        std::lock_guard lk{s->mu};
        if (s->stop) return;
        s->stop = true;
        share = s->share;
    }
    if (s->th.joinable()) s->th.join();
    for (Sock& k : s->stun) {
        if (k != kNoSock) CloseSock(k);
        k = kNoSock;
    }
    if (share) share->SetPeerReceiver(nullptr);
    std::lock_guard lk{s->mu};
    if (s->attached) TLog("%s (stopped)", s->StatsLineLocked().c_str());
    s->share = nullptr;
    for (auto& [key, p] : s->by_remote) CloseSock(p->s);
    s->by_remote.clear();
    s->by_lport.clear();
    for (const Sock g : s->graveyard) CloseSock(g);
    s->graveyard.clear();
}

std::uint32_t PeerTunnel::Self() const { return s->self.load(); }

bool PeerTunnel::IsVirtual(std::uint32_t ip) const { return DuskPeer::InNet(ip, s->net.load(), s->bits.load()); }

std::optional<PeerTunnel::Endpoint> PeerTunnel::MapOutgoing(std::uint32_t ip, std::uint16_t port) {
    std::lock_guard lk{s->mu};
    if (s->stop || !s->attached || s->self.load() == 0) {
        if (s->st.drop_not_ready++ < 5) {
            TLog("datagram to %s:%u dropped: no peer address yet (relay link not up?)", DuskPeer::AddrText(ip).c_str(),
                 port);
        }
        return std::nullopt;
    }
    State::Proxy* p = s->FindOrMake(ip, port, /*from_guest=*/true);
    if (!p) {
        s->st.drop_not_ready++;
        return std::nullopt;
    }
    return Endpoint{s->o.local_ip, p->lport};
}

void PeerTunnel::RegisterGuestSocket(std::uint64_t socket_id, std::uint16_t port) {
    std::lock_guard lk{s->mu};
    const auto it = s->guest_sock_port.find(socket_id);
    if (it != s->guest_sock_port.end()) {
        if (it->second == port) return;
        if (it->second == 0) {
            if (s->ephemeral_udp_sockets > 0) --s->ephemeral_udp_sockets;
        } else {
            if (auto r = s->guest_port_refs.find(it->second); r != s->guest_port_refs.end()) {
                if (--r->second == 0) s->guest_port_refs.erase(r);
            }
        }
        it->second = port;
    } else {
        s->guest_sock_port.emplace(socket_id, port);
    }
    if (port == 0) {
        ++s->ephemeral_udp_sockets;
    } else {
        ++s->guest_port_refs[port];
    }
}

void PeerTunnel::UnregisterGuestSocket(std::uint64_t socket_id) {
    std::lock_guard lk{s->mu};
    const auto it = s->guest_sock_port.find(socket_id);
    if (it == s->guest_sock_port.end()) return;
    if (it->second == 0) {
        if (s->ephemeral_udp_sockets > 0) --s->ephemeral_udp_sockets;
        if (s->ephemeral_udp_sockets == 0) s->learned_ephemeral_ports.clear();
    } else {
        if (auto r = s->guest_port_refs.find(it->second); r != s->guest_port_refs.end()) {
            if (--r->second == 0) s->guest_port_refs.erase(r);
        }
    }
    s->guest_sock_port.erase(it);
}

std::optional<PeerTunnel::Endpoint> PeerTunnel::MapStun(std::uint32_t ip, std::uint16_t port) const {
    if (ip != 0x7f000001 || s->o.stun_ip == 0 || s->o.stun_ip == 0x7f000001) return std::nullopt;
    for (int k = 0; k < 2; ++k) {
        if (port == s->o.stun_ports[k] && s->stun_open[k].load()) return Endpoint{s->o.stun_ip, port};
    }
    return std::nullopt;
}

bool PeerTunnel::MapIncoming(std::uint32_t& ip, std::uint16_t& port) const {
    if (ip != s->o.local_ip) return false;
    if (s->o.stun_ip == ip && ip != 0x7f000001) { // the STUN answerer stands for 127.0.0.1:<port>
        for (int k = 0; k < 2; ++k) {
            if (port == s->o.stun_ports[k] && s->stun_open[k].load()) {
                ip = 0x7f000001;
                return true;
            }
        }
    }
    std::lock_guard lk{s->mu};
    const auto it = s->by_lport.find(port);
    if (it == s->by_lport.end()) return false;
    it->second->last_us = SteadyUs();
    ip = it->second->vip;
    port = it->second->vport;
    return true;
}

PeerTunnelStats PeerTunnel::Stats() const {
    std::lock_guard lk{s->mu};
    return s->st;
}

std::string PeerTunnel::PairsLine() const {
    const std::int64_t now = SteadyUs();
    const std::uint32_t me = s->self.load();
    std::lock_guard lk{s->mu};
    std::string line = "self " + (me ? DuskLoad::AddrText(me) : std::string{"none yet"});
    if (s->pairs.empty()) line += "; no peer endpoint yet";
    for (const auto& [k, c] : s->pairs) {
        line += "; " + DuskLoad::PairText(static_cast<std::uint32_t>(k >> 16), static_cast<std::uint16_t>(k), c,
                                           now);
        if (me && static_cast<std::uint32_t>(k >> 16) == me) line += " (self)";
    }
    char b[160];
    std::snprintf(b, sizeof b, " | dropped: not ready %llu, relay %llu, delivery %llu, self %llu",
                  static_cast<unsigned long long>(s->st.drop_not_ready),
                  static_cast<unsigned long long>(s->st.drop_relay),
                  static_cast<unsigned long long>(s->st.drop_deliver),
                  static_cast<unsigned long long>(s->st.self_dropped));
    return line + b;
}

std::string PeerTunnel::EchoLoopsLine() {
    const std::int64_t now = SteadyUs();
    const std::uint32_t me = s->self.load();
    std::lock_guard lk{s->mu};
    char b[256];
    std::snprintf(b, sizeof b, "self %s, %s", me ? DuskPeer::AddrText(me).c_str() : "none yet",
                  s->o.drop_self ? "self loops OFF (EDEN_NX2_DUSK_PEER_NOSELF)" : "self loops on");
    std::string line = b;
    if (s->echo_since_us != 0) {
        std::snprintf(b, sizeof b, ", window %.1f s", (now - s->echo_since_us) / 1e6);
        line += b;
    }
    std::uint64_t total = 0;
    for (const auto& [k, e] : s->echo_loops) {
        total += e.n;
        std::snprintf(b, sizeof b,
                      "; port %u -> %u: %llu datagrams %llu B (sizes <32 %llu, <64 %llu, <128 %llu, <256 %llu, <512 "
                      "%llu, >=512 %llu)",
                      k >> 16, k & 0xffffu, static_cast<unsigned long long>(e.n),
                      static_cast<unsigned long long>(e.bytes), static_cast<unsigned long long>(e.sizes[0]),
                      static_cast<unsigned long long>(e.sizes[1]), static_cast<unsigned long long>(e.sizes[2]),
                      static_cast<unsigned long long>(e.sizes[3]), static_cast<unsigned long long>(e.sizes[4]),
                      static_cast<unsigned long long>(e.sizes[5]));
        line += b;
    }
    std::snprintf(b, sizeof b, "; looped total %llu (all-time %llu)", static_cast<unsigned long long>(total),
                  static_cast<unsigned long long>(s->st.loops));
    line += b;
    s->echo_loops.clear();
    s->echo_since_us = now;
    return line;
}

std::string PeerTunnel::StatsLine() const {
    std::lock_guard lk{s->mu};
    return s->StatsLineLocked();
}

void SetPeerTunnelLog(std::function<void(const std::string&)> fn) {
    std::lock_guard lk{g_log_mu};
    g_log_fn = std::move(fn);
}

} // namespace Core::DuskHost
