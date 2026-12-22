// SPDX-License-Identifier: GPL-3.0-or-later
// NetShare (see net_share.h): the mirror, the optimistic writes, locks and the server clock over
// one GameNetworkingSockets connection to dusk-relay. All GNS use of the process goes through one
// network thread (Runtime) that serves every NetShare of the process (one in the emulator; several
// in the tests).
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "ws2_32.lib")
#else
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#endif

#include "net_share.h"

#ifdef DUSK_ENABLE_DIRECT_PATH
#include "direct_path.h"
#endif
#include "dusk_peer.h"
#include "dusk_voice.h"
#include "dusk_room.h"
#include "dusk_wire.h"
#include "core/internal_network/console_preface.h"

#include <steam/isteamnetworkingutils.h>
#include <steam/steamnetworkingsockets.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Core::DuskHost {

using namespace DuskWire;
static_assert(kAppReasonBase == k_ESteamNetConnectionEnd_App_Min);

namespace {

// ---------------------------------------------------------------- log
std::mutex g_log_mu;
std::function<void(const std::string&)> g_log_fn;

void NLog(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::lock_guard lk{g_log_mu};
    if (g_log_fn) {
        g_log_fn(buf);
    } else {
        std::fprintf(stderr, "[NetShare] %s\n", buf);
    }
}

std::int64_t SteadyUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

constexpr std::int64_t kSilentUs = 5'000'000;
constexpr std::uint64_t kProvisional = 1ull << 62; // a mirror version not confirmed by the server yet

// ---------------------------------------------------------------- GNS status events
struct StatusEvent {
    HSteamNetConnection h;
    ESteamNetworkingConnectionState state;
    int reason;
    std::string debug;
    bool encrypted;
    bool authenticated;                 // GNS: the remote cert chains to our root key (flag not set)
    SteamNetworkingIdentity remote;     // GNS's identity of the server (from its cert when authenticated)
};
std::mutex g_ev_mu;
std::vector<StatusEvent> g_events;

void OnStatus(SteamNetConnectionStatusChangedCallback_t* cb) {
    StatusEvent e{cb->m_hConn,
                  cb->m_info.m_eState,
                  cb->m_info.m_eEndReason,
                  cb->m_info.m_szEndDebug,
                  (cb->m_info.m_nFlags & k_nSteamNetworkConnectionInfoFlags_Unencrypted) == 0,
                  (cb->m_info.m_nFlags & k_nSteamNetworkConnectionInfoFlags_Unauthenticated) == 0,
                  cb->m_info.m_identityRemote};
    std::lock_guard lk{g_ev_mu};
    g_events.push_back(std::move(e));
}

} // namespace

// ================================================================= Impl
struct NetShare::Impl {
    enum class Link { Down, Connecting, Hello, Snap, Ready, Closed };
    enum class Res { Ok, Refused, Down };

    NetShareOptions o;
    std::string where;
    std::int64_t t0_us = SteadyUs();

    mutable std::mutex mu;
    std::condition_variable cv;
    Link link = Link::Down;
    HSteamNetConnection conn = k_HSteamNetConnection_Invalid;
    std::int64_t next_try_us = 0;
    int backoff_ms = 0;
    std::int64_t link_since_us = 0;
    std::atomic<std::int64_t> last_rx_us{0}; // anything from the server (liveness)
    bool was_ready = false;
    Limits lim;
    std::uint32_t conn_id = 0;

    // runtime-thread only: reassembly
    HSteamNetConnection frag_conn = k_HSteamNetConnection_Invalid;
    std::string frag;

    // mirror: base = what the server has confirmed; view = base + this client's unconfirmed ops
    Tree base, view, snap;
    struct Pending {
        std::uint32_t seq;
        OpKind kind;
        std::string name;
        std::string data;
    };
    std::deque<Pending> pending;
    std::unordered_map<std::string, int> pend_count;
    std::uint32_t next_seq = 1;

    // locks
    struct Waiter {
        int state = 0; // 0 waiting, 1 granted, 2 denied
    };
    std::unordered_map<std::uint32_t, Waiter*> waiters;
    std::unordered_map<std::uint32_t, std::string> abandoned; // gave up locally: unlock on a late grant
    std::uint32_t next_req = 1;

    // clock (NowMs reads the atomics without the mutex)
    std::atomic<std::int64_t> offset_us{0};
    std::atomic<bool> clock_ok{false};
    std::atomic<std::int64_t> last_now_ms{std::numeric_limits<std::int64_t>::min()};
    struct Sample {
        std::int64_t rtt, off, at;
    };
    std::deque<Sample> samples;
    std::int64_t cur_offset = 0;
    std::int64_t next_ping_us = 0;
    int burst_left = 0;

    NetShareStats st;
    std::function<void(int, const std::string&, std::string_view)> observer;

    // peer datagrams (step 3): what the welcome said; kept across reconnects (the same IP gets the
    // same address)
    NetSharePeer peer;
    PeerReceiver peer_receiver;
    std::function<void(std::string_view)> voice_receiver; // proximity voice (PROTOTYPE)
    std::string voice_config; // the relay's last Config frame (it comes during the first sync, maybe
                              // before a receiver is set; handed to a receiver set later)
    // opt-in direct path (DIRECT_DESIGN.md): compiled out unless DUSK_ENABLE_DIRECT_PATH
#ifdef DUSK_ENABLE_DIRECT_PATH
    std::shared_ptr<DirectPath> direct;
#endif
    std::uint32_t server_ip4 = 0;          // the relay's IPv4 as the link resolved it (0 = IPv6 / unknown)
    std::uint64_t direct_locals_sent = 0;  // DirectLocal messages (home-network address) sent
    std::weak_ptr<Impl> self;              // for the direct path's deliver function
    struct PeerIn {
        std::uint32_t src;
        std::uint16_t src_port, dst_port;
        std::string data;
    };
    // Host channel (thin client): set once; the network thread's own view of the link for it
    std::shared_ptr<const NetShareHostChannel> host_ch;
    std::atomic<bool> host_set{false};     // a channel was set (else HostService does nothing)
    bool host_ready = false;               // runtime thread only
    std::uint64_t host_syncs = 0;          // runtime thread only: st.syncs at the last on_link(true)

    // ---------------------------------------------------------- time
    std::int64_t LocalUs() const {
        const std::int64_t now = SteadyUs();
        const double d = static_cast<double>(now - t0_us);
        return t0_us + static_cast<std::int64_t>(d * (1.0 + o.test_clock_drift_ppm * 1e-6)) +
               o.test_clock_skew_ms * 1000;
    }
    long long NowMs() {
        if (!clock_ok.load(std::memory_order_acquire)) return ShareStore::SystemMs();
        const std::int64_t est = (LocalUs() + offset_us.load(std::memory_order_relaxed)) / 1000;
        std::int64_t last = last_now_ms.load(std::memory_order_relaxed);
        while (est > last && !last_now_ms.compare_exchange_weak(last, est)) {
        }
        return std::max(est, last);
    }
    void AddSample(std::int64_t t1, std::int64_t server_us, std::int64_t t2) { // mu held
        const std::int64_t rtt = t2 - t1;
        if (rtt < 0 || rtt > 10'000'000) return;
        samples.push_back({rtt, server_us - (t1 + t2) / 2, t2});
        while (samples.size() > 12 || t2 - samples.front().at > 30'000'000) samples.pop_front();
        const Sample* best = &samples.front();
        for (const Sample& s : samples) {
            if (s.rtt < best->rtt) best = &s;
        }
        if (!clock_ok.load()) {
            cur_offset = best->off;
            offset_us.store(cur_offset);
            clock_ok.store(true, std::memory_order_release);
            NLog("clock: server time taken (server - this PC's clock = %+lld ms, rtt %.1f ms)",
                 static_cast<long long>((LocalUs() + cur_offset) / 1000 - ShareStore::SystemMs()), best->rtt / 1000.0);
        } else {
            const std::int64_t diff = best->off - cur_offset;
            if (diff > 500'000 || diff < -500'000) {
                NLog("clock: server time moved %+.1f ms; stepping (NowMs never goes back)", diff / 1000.0);
                cur_offset = best->off;
            } else {
                cur_offset += diff / 4;
            }
            offset_us.store(cur_offset);
        }
        st.best_rtt_ms = best->rtt / 1000.0;
        st.clock_offset_ms = cur_offset / 1000.0;
    }

    // ---------------------------------------------------------- sending (mu held)
    bool SendLogical(const std::string& m, int flags = k_nSteamNetworkingSend_ReliableNoNagle) {
        if (conn == k_HSteamNetConnection_Invalid) return false;
        auto* gns = SteamNetworkingSockets();
        std::string f;
        auto one = [&](std::uint8_t frame, std::size_t at, std::size_t n) {
            f.assign(1, static_cast<char>(frame));
            f.append(m, at, n);
            const EResult r = gns->SendMessageToConnection(conn, f.data(), static_cast<uint32>(f.size()), flags,
                                                           nullptr);
            if (r != k_EResultOK) return false;
            st.msgs_out++;
            st.bytes_out += f.size();
            return true;
        };
        if (m.size() + 1 <= kFragmentBytes) return one(kFrameWhole, 0, m.size());
        for (std::size_t at = 0; at < m.size(); at += kFragmentBytes - 1) {
            const std::size_t n = std::min(kFragmentBytes - 1, m.size() - at);
            if (!one(at + n >= m.size() ? kFrameLast : kFrameMore, at, n)) return false;
        }
        return true;
    }
    bool Send(const std::string& m) {
        if (SendLogical(m)) return true;
        LinkDown("send failed", 0, "");
        return false;
    }

    // ---------------------------------------------------------- link (mu held)
    void LinkDown(const char* why, int reason, const std::string& text) {
        if (conn != k_HSteamNetConnection_Invalid) {
            SteamNetworkingSockets()->CloseConnection(conn, 0, why, false);
            conn = k_HSteamNetConnection_Invalid;
        }
        if (link == Link::Closed) return;
        const bool refused = reason == kAppReasonBase + static_cast<int>(CloseReason::BadToken) ||
                             reason == kAppReasonBase + static_cast<int>(CloseReason::BadVersion) ||
                             reason == kAppReasonBase + static_cast<int>(CloseReason::BadHello);
        if (reason >= kAppReasonBase && reason < kAppReasonBase + 1000) {
            NLog("link to %s closed by the server: %s (%s)", where.c_str(), CloseText(reason - kAppReasonBase),
                 text.c_str());
        } else {
            NLog("link to %s down: %s%s%s (writes fail until it is back)", where.c_str(), why,
                 text.empty() ? "" : ": ", text.c_str());
        }
        st.last_close_reason = reason;
        st.last_close_text = text.empty() ? why : text;
        if (link == Link::Ready) st.reconnects++;
        link = Link::Down;
        st.ready = false;
        for (auto& [req, w] : waiters) w->state = 2;
        abandoned.clear();
        in_snap = false;
        backoff_ms = refused ? 30000 : std::min(std::max(250, backoff_ms * 2), 5000);
        next_try_us = SteadyUs() + backoff_ms * 1000LL;
        cv.notify_all();
    }
    bool in_snap = false;

    void Resync(const char* why) {
        NLog("mirror out of step (%s): asking for a fresh snapshot", why);
        link = Link::Snap;
        st.ready = false;
        Send(Writer{Msg::Resync}.Out());
    }

    void Connect(const SteamNetworkingIPAddr& addr) { // mu held, link Down
        const int rate = std::clamp(o.send_rate_kbps, 64, 100 * 1024) * 1024;
        SteamNetworkingConfigValue_t cfg[9];
        cfg[0].SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged, reinterpret_cast<void*>(OnStatus));
        cfg[1].SetInt32(k_ESteamNetworkingConfig_SendRateMin, rate);
        cfg[2].SetInt32(k_ESteamNetworkingConfig_SendRateMax, rate);
        cfg[3].SetInt32(k_ESteamNetworkingConfig_SendBufferSize, 16 << 20);
        cfg[4].SetInt32(k_ESteamNetworkingConfig_RecvBufferSize, 16 << 20);
        cfg[5].SetInt32(k_ESteamNetworkingConfig_RecvMaxMessageSize, static_cast<int>(kFragmentBytes + 64));
        cfg[6].SetInt32(k_ESteamNetworkingConfig_TimeoutInitial, 5000);
        cfg[7].SetInt32(k_ESteamNetworkingConfig_TimeoutConnected, 8000);
        cfg[8].SetInt32(k_ESteamNetworkingConfig_RecvBufferMessages, 1 << 16); // a snapshot of many entries
        conn = SteamNetworkingSockets()->ConnectByIPAddress(addr, 9, cfg);
        if (conn == k_HSteamNetConnection_Invalid) {
            backoff_ms = std::min(std::max(250, backoff_ms * 2), 5000);
            next_try_us = SteadyUs() + backoff_ms * 1000LL;
            return;
        }
        link = Link::Connecting;
        link_since_us = SteadyUs();
        last_rx_us = link_since_us;
    }

    void OnStatusEvent(const StatusEvent& e) { // mu held, e.h == conn
        switch (e.state) {
        case k_ESteamNetworkingConnectionState_Connected:
            if (!e.encrypted) {
                LinkDown("the link is not encrypted", 0, "");
                return;
            }
            {
                char who[SteamNetworkingIdentity::k_cchMaxString] = "";
                e.remote.ToString(who, sizeof who);
                st.server_authenticated = e.authenticated;
                st.server_identity = who;
                // Server authentication is REQUIRED (fail closed): GNS clears the Unauthenticated
                // flag only when the server's cert chains to the root key compiled into GNS and its
                // identity is not an IP address; the session keys are signed with that cert's key.
                // Never send the player token or self key to an unverified server.
                if (o.server_id.empty()) {
                    st.server_refused++;
                    LinkDown("server authentication failed", 0,
                             "no server identity configured (EDEN_NX2_DUSK_SERVER_ID required)");
                    backoff_ms = 5000;
                    next_try_us = SteadyUs() + backoff_ms * 1000LL;
                    return;
                }
                SteamNetworkingIdentity want;
                const bool parsed = want.ParseString(o.server_id.c_str()) && !want.IsInvalid() &&
                                    want.m_eType != k_ESteamNetworkingIdentityType_IPAddress;
                if (!e.authenticated || !parsed || !(want == e.remote)) {
                    st.server_refused++;
                    const std::string text = std::string{"server is "} + (e.authenticated ? "" : "NOT ") +
                                             "authenticated as " + (who[0] ? who : "?") + ", required " +
                                             o.server_id + (parsed ? "" : " (invalid identity)");
                    LinkDown("server authentication failed", 0, text);
                    backoff_ms = 5000; // try again later; maybe the impostor is gone
                    next_try_us = SteadyUs() + backoff_ms * 1000LL;
                    return;
                }
            }
            link = Link::Hello;
            if (o.voice) { // + lane 2: proximity voice (PROTOTYPE), with share traffic, equal weight
                const int prio[3] = {1, 0, 1};
                const uint16 weight[3] = {1, 1, 1};
                SteamNetworkingSockets()->ConfigureConnectionLanes(conn, 3, prio, weight);
            } else if (o.peer) { // lane 0: share traffic; lane 1: peer datagrams, always sent first
                const int prio[2] = {1, 0};
                const uint16 weight[2] = {1, 1};
                SteamNetworkingSockets()->ConfigureConnectionLanes(conn, 2, prio, weight);
            }
            if (o.test_skip_hello) return;
            {
#ifdef _WIN32
                std::string info = "NetShare/1 windows";
#else
                std::string info = "NetShare/1 posix";
#endif
                if (o.host_channel) info += " host=1"; // SERVER_SPLIT_DESIGN.md 3 (thin client)
                if (o.voice) info += " voice=1";       // proximity voice (PROTOTYPE, not retail)
                if (o.peer) {
                    info += " peer=1";
                    if (!o.peer_bind.empty()) info += " bind=" + o.peer_bind;
                    if (o.peer_ident_pass) info += " ident=pass"; // address by pass (SAME_HOUSE_DESIGN.md A)
                    if (o.direct) {
                        info += " direct=1";                   // opt-in direct path (DIRECT_DESIGN.md)
                        if (o.direct_lan) info += " lan=1";    // home-network candidates (SAME_HOUSE C)
                    }
                }
                Send(Writer{Msg::Hello}
                         .U32(kMagic)
                         .U16(kVersion)
                         .Str(o.token)
                         .Str(o.self_key)
                         .Str(o.room)
                         .Str(info)
                         .I64(LocalUs())
                         .Out());
            }
            return;
        case k_ESteamNetworkingConnectionState_ClosedByPeer:
        case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
            LinkDown(e.state == k_ESteamNetworkingConnectionState_ClosedByPeer ? "closed by the server"
                                                                               : "connection problem",
                     e.reason, e.debug);
            return;
        default: return;
        }
    }

    // ---------------------------------------------------------- mirror (mu held)
    void SyncMeta(const std::string& name) {
        if (pend_count.count(name)) return;
        const Node* b = base.Find(name);
        auto it = view.nodes.find(name);
        if (b && it != view.nodes.end()) {
            it->second.version = b->version;
            it->second.gen = b->gen;
            it->second.ms = b->ms;
        }
    }
    void RebuildView(const std::string& name) {
        auto it = view.nodes.find(name);
        if (it != view.nodes.end()) {
            view.bytes -= it->second.data.size();
            view.nodes.erase(it);
        }
        if (const Node* b = base.Find(name)) view.Put(name, *b, lim);
        for (const Pending& p : pending) {
            if (p.name == name) {
                view.Apply(p.kind, name, p.data, kProvisional | p.seq, NowMs(), lim);
            }
        }
    }
    void DropPend(const std::string& name) {
        auto it = pend_count.find(name);
        if (it != pend_count.end() && --it->second <= 0) pend_count.erase(it);
    }

    void Handle(const std::string& m) { // mu held
        if (m.empty()) return;
        st.msgs_in++;
        Reader rd{std::string_view{m}.substr(1)};
        switch (static_cast<Msg>(static_cast<std::uint8_t>(m[0]))) {
        case Msg::Welcome: {
            if (link != Link::Hello) return Bad("unexpected welcome");
            std::uint16_t version;
            std::int64_t t1, server_us;
            std::string room;
            if (!rd.U16(version) || !rd.U32(conn_id) || !rd.I64(t1) || !rd.I64(server_us) || !rd.U32(lim.max_entry) ||
                !rd.U32(lim.max_queue) || !rd.U32(lim.max_nodes) || !rd.U64(lim.max_room_bytes) || !rd.Str(room) ||
                room.size() > 64) {
                return Bad("welcome");
            }
            lim.ClampToClientCeiling();
            { // step 3: optional u32 own_vaddr | u32 vnet | u8 vbits (an older server sends none)
                NetSharePeer pi;
                std::uint8_t bits = 0;
                if (rd.U32(pi.self) && rd.U32(pi.net) && rd.U8(bits) && bits >= 8 && bits <= 24 &&
                    DuskPeer::InNet(pi.self, pi.net, bits)) {
                    pi.bits = bits;
                } else {
                    pi = {};
                }
                if (o.peer && pi.self != peer.self) {
                    if (pi.self) {
                        NLog("peer datagrams: this console is %s in %s/%d", DuskPeer::AddrText(pi.self).c_str(),
                             DuskPeer::AddrText(pi.net).c_str(), pi.bits);
                    } else {
                        NLog("peer datagrams: the server at %s does not relay them (no --peer-secret, or an "
                             "older dusk-relay)",
                             where.c_str());
                    }
                }
                peer = pi;
            }
            AddSample(t1, server_us, LocalUs());
            link = Link::Snap;
            burst_left = 5;
            next_ping_us = SteadyUs() + 20'000;
            return;
        }
        case Msg::SnapBegin:
            if (link != Link::Snap) return Bad("unexpected snapshot begin");
            snap = Tree{};
            in_snap = true;
            return;
        case Msg::SnapNode: {
            if (link != Link::Snap || !in_snap) return Bad("snapshot node");
            std::uint8_t folder;
            std::string name;
            Node n;
            std::string_view d;
            if (!rd.U8(folder) || !rd.Str(name) || !rd.U64(n.version) || !rd.I64(n.ms) || !rd.Bytes(d)) {
                return Bad("snapshot node");
            }
            std::string norm;
            if (!snap.CanPut(name, d.size(), folder != 0, lim, &norm)) {
                return Bad("snapshot node exceeds client limits");
            }
            n.folder = folder != 0;
            n.gen = n.version;
            n.data.assign(d.data(), d.size());
            if (!snap.Put(norm, std::move(n), lim)) {
                return Bad("snapshot node exceeds client limits");
            }
            return;
        }
        case Msg::SnapAppend: {
            if (link != Link::Snap || !in_snap) return Bad("snapshot append");
            std::string name;
            std::string_view d;
            if (!rd.Str(name) || !rd.Bytes(d)) return Bad("snapshot append");
            std::string norm;
            if (!NormalizeName(name, norm, false)) return Bad("snapshot append bad name");
            auto it = snap.nodes.find(norm);
            if (it == snap.nodes.end() || it->second.folder) return Bad("snapshot append");
            if (d.size() > lim.max_queue || it->second.data.size() > lim.max_queue - d.size() ||
                d.size() > lim.max_room_bytes || snap.bytes > lim.max_room_bytes - d.size()) {
                return Bad("snapshot append exceeds client limits");
            }
            it->second.data.append(d.data(), d.size());
            snap.bytes += d.size();
            return;
        }
        case Msg::SnapEnd: {
            std::uint64_t room_version;
            if (link != Link::Snap || !in_snap || !rd.U64(room_version)) return Bad("snapshot end");
            in_snap = false;
            base = std::move(snap);
            snap = Tree{};
            view = base;
            const std::size_t dropped = pending.size();
            pending.clear();
            pend_count.clear();
            link = Link::Ready;
            st.ready = true;
            st.syncs++;
            backoff_ms = 0;
            NLog("%s %s: room %s, %zu entries, %llu bytes, version %llu%s", was_ready ? "re-synced" : "synced",
                 where.c_str(), o.room.c_str(), base.nodes.size(), static_cast<unsigned long long>(base.bytes),
                 static_cast<unsigned long long>(room_version),
                 dropped ? " (unconfirmed writes from before were dropped)" : "");
            was_ready = true;
            cv.notify_all();
            return;
        }
        case Msg::Ack: {
            if (link != Link::Ready) return Bad("ack before ready");
            std::uint32_t seq;
            std::uint64_t version;
            std::int64_t ms;
            if (!rd.U32(seq) || !rd.U64(version) || !rd.I64(ms)) return Bad("ack");
            if (pending.empty() || pending.front().seq != seq) return Resync("ack out of order");
            Pending p = std::move(pending.front());
            pending.pop_front();
            const Code c = base.Apply(p.kind, p.name, p.data, version, ms, lim);
            DropPend(p.name);
            if (c != Code::Ok) return Resync("an acked write does not apply");
            if (p.kind == OpKind::MakeFolder) {
                for (std::size_t at = 0; at <= p.name.size();) { // the folders above, then itself
                    std::size_t end = p.name.find('/', at);
                    if (end == std::string::npos) end = p.name.size();
                    SyncMeta(p.name.substr(0, end));
                    at = end + 1;
                }
            } else {
                SyncMeta(p.name);
            }
            return;
        }
        case Msg::Reject: {
            if (link != Link::Ready) return Bad("reject before ready");
            std::uint32_t seq;
            std::uint8_t code;
            if (!rd.U32(seq) || !rd.U8(code)) return Bad("reject");
            if (pending.empty() || pending.front().seq != seq) return Resync("reject out of order");
            Pending p = std::move(pending.front());
            pending.pop_front();
            DropPend(p.name);
            st.ops_rejected++;
            NLog("write of %s refused by the server: %s (rolled back)", p.name.c_str(),
                 CodeText(static_cast<Code>(code)));
            RebuildView(p.name);
            return;
        }
        case Msg::Push: {
            if (link != Link::Ready) return Bad("push before ready");
            std::uint8_t kind_raw;
            std::string name;
            std::uint64_t version;
            std::int64_t ms;
            std::string_view d;
            if (!rd.U8(kind_raw) || !rd.Str(name) || !rd.U64(version) || !rd.I64(ms) || !rd.Bytes(d)) {
                return Bad("push");
            }
            const OpKind kind = static_cast<OpKind>(kind_raw);
            std::string norm;
            if (!NormalizeName(name, norm, kind == OpKind::MakeFolder)) {
                return Bad("push bad name");
            }
            const Code bc = base.Apply(kind, norm, d, version, ms, lim);
            if (bc == Code::TooBig || bc == Code::RoomFull || bc == Code::BadName || bc == Code::BadOp) {
                return Bad("push exceeds client limits");
            }
            if (bc != Code::Ok) {
                return Resync("a push does not apply");
            }
            st.pushes_in++;
            if (!pend_count.count(norm) && view.Apply(kind, norm, d, version, ms, lim) == Code::Ok) {
                // in step
            } else {
                RebuildView(norm);
            }
            if (observer) observer(kind_raw, norm, d);
            return;
        }
        case Msg::Pong: {
            if (link != Link::Snap && link != Link::Ready) return Bad("pong before welcome");
            std::int64_t t1, server_us;
            if (!rd.I64(t1) || !rd.I64(server_us)) return Bad("pong");
            AddSample(t1, server_us, LocalUs());
            return;
        }
        case Msg::DirectKey:
            if (link != Link::Ready) return Bad("direct key before ready");
            OnDirectKey(rd);
            return;
        case Msg::DirectOffer:
            if (link != Link::Ready) return Bad("direct offer before ready");
            OnDirectOffer(rd, false);
            return;
        case Msg::DirectOffer2:
            if (link != Link::Ready) return Bad("direct offer2 before ready");
            OnDirectOffer(rd, true);
            return;
        case Msg::DirectStop:
            if (link != Link::Ready) return Bad("direct stop before ready");
            OnDirectStop(rd);
            return;
        case Msg::LockGrant:
        case Msg::LockDeny: {
            if (link != Link::Ready) return Bad("lock answer before ready");
            std::uint32_t req;
            if (!rd.U32(req)) return Bad("lock answer");
            const bool granted = static_cast<Msg>(static_cast<std::uint8_t>(m[0])) == Msg::LockGrant;
            const auto w = waiters.find(req);
            if (w != waiters.end()) {
                w->second->state = granted ? 1 : 2;
                cv.notify_all();
            } else if (const auto a = abandoned.find(req); a != abandoned.end()) {
                if (granted) Send(Writer{Msg::Unlock}.Str(a->second).Out()); // given up on: hand it back
                abandoned.erase(a);
            }
            return;
        }
        default: return Bad("unknown message");
        }
    }
    // ---------------------------------------------------------- opt-in direct path (mu held)
#ifdef DUSK_ENABLE_DIRECT_PATH
    void OnDirectKey(Reader& rd) {
        std::uint32_t id;
        std::string_view key;
        std::uint16_t port;
        if (!rd.U32(id) || !rd.Bytes(key) || !rd.U16(port) || key.size() != DuskDirect::kKeyBytes || port == 0) {
            return Bad("direct key");
        }
        if (!o.direct || !o.peer) return; // never asked for it: ignore
        if (server_ip4 == 0) {
            NLog("direct: the relay's address is not IPv4; direct path off (relay only)");
            return;
        }
        if (!direct) {
            DirectOptions d;
            d.bind_ip = o.direct_bind_ip;
            d.bind_port = o.direct_port;
            d.cfg.punch_ms = std::max(500, o.direct_punch_ms);
            d.cfg.dead_ms = std::max(1500, o.direct_dead_ms);
            d.cfg.retry_ms = std::max(1000, o.direct_retry_ms);
            d.log = [](const std::string& line) { NLog("direct: %s", line.c_str()); };
            d.lan = o.direct_lan;
            if (o.test_direct_fake_local_port) d.test_local_port = o.test_direct_fake_local_port;
            std::weak_ptr<Impl> w = self;
            direct = std::make_shared<DirectPath>(
                d, [w](std::uint32_t src, std::uint16_t sport, std::uint16_t dport, std::string_view data) {
                    const auto im = w.lock();
                    if (!im) return;
                    PeerReceiver fn;
                    {
                        std::lock_guard lk{im->mu};
                        fn = im->peer_receiver;
                    }
                    if (fn) fn(src, sport, dport, data);
                });
        }
        if (o.test_direct_block_out) direct->TestBlock(true, false);
        direct->SetRendezvous(server_ip4, port, id, std::string{key});
    }
    // DirectOffer, or DirectOffer2 = the same + the peer's home-network address (SAME_HOUSE_DESIGN.md C)
    void OnDirectOffer(Reader& rd, bool with_local) {
        std::uint32_t pair, vaddr, ip, lip = 0;
        std::uint8_t role;
        std::string_view secret;
        std::uint16_t port, lport = 0;
        if (!rd.U32(pair) || !rd.U32(vaddr) || !rd.U8(role) || !rd.Bytes(secret) || !rd.U32(ip) || !rd.U16(port) ||
            (with_local && (!rd.U32(lip) || !rd.U16(lport))) || secret.size() != DuskDirect::kKeyBytes || role > 1) {
            return Bad(with_local ? "direct offer (local)" : "direct offer");
        }
        if (!direct) return;
        direct->Offer(pair, vaddr, role, std::string{secret}, ip, port, lip, lport);
    }
    void OnDirectStop(Reader& rd) {
        std::uint32_t pair;
        std::uint8_t reason;
        if (!rd.U32(pair) || !rd.U8(reason)) return Bad("direct stop");
        if (direct) direct->StopPair(pair, reason);
    }
#else
    void OnDirectKey(Reader&) {}
    void OnDirectOffer(Reader&, bool) {}
    void OnDirectStop(Reader&) {}
#endif

    void Bad(const char* what) {
        NLog("malformed %s from the server; reconnecting", what);
        LinkDown("protocol error", 0, what);
    }

    // ---------------------------------------------------------- runtime thread
    // Receives what arrived, then handles it under the mutex.
    void Service(std::int64_t now) {
        std::vector<std::string> host_got;
        ServiceLink(now, host_got);
        HostService(host_got);
    }
    // Host channel (thin client): link changes, messages in and the client's messages out, all
    // outside the mutex except the GNS sends.
    void HostService(std::vector<std::string>& got) {
        if (!host_set.load(std::memory_order_acquire)) return; // no thin client: nothing changes
        std::shared_ptr<const NetShareHostChannel> ch;
        bool ready;
        std::uint64_t syncs;
        {
            std::lock_guard lk{mu};
            ch = host_ch;
            ready = link == Link::Ready;
            syncs = st.syncs;
        }
        if (!ch) return;
        if (host_ready && (!ready || syncs != host_syncs)) { // down, or down and up again
            host_ready = false;
            if (ch->on_link) ch->on_link(false);
        }
        if (ready && !host_ready) {
            host_ready = true;
            host_syncs = syncs;
            if (ch->on_link) ch->on_link(true);
        }
        if (ch->on_message) {
            for (const std::string& m : got) ch->on_message(m);
        }
        if (!ch->pump) return;
        std::vector<std::pair<std::string, bool>> out;
        ch->pump(out);
        if (out.empty()) return;
        std::lock_guard lk{mu};
        if (link != Link::Ready || st.syncs != host_syncs) return; // went down: the client resends after its hello
        for (const auto& [m, more] : out) {
            if (!SendLogical(m, more ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_ReliableNoNagle)) {
                LinkDown("send failed", 0, "");
                return;
            }
        }
    }
    void ServiceLink(std::int64_t now, std::vector<std::string>& host_got) {
        HSteamNetConnection c;
        Link link_now;
        bool peer_ready = false;
        {
            std::lock_guard lk{mu};
            c = conn;
            link_now = link;
            peer_ready = (link == Link::Ready && o.peer && peer.self != 0);
        }
        std::vector<std::string> got;
        std::vector<PeerIn> got_peer;
        std::vector<std::string> got_voice;
        if (c != k_HSteamNetConnection_Invalid) {
            if (frag_conn != c) {
                frag_conn = c;
                frag.clear();
            }
            const std::size_t max_logical = 2 * static_cast<std::size_t>(std::max<std::uint32_t>(lim.max_entry, 1u << 20)) +
                                            kSnapChunk + 4096;
            SteamNetworkingMessage_t* msgs[64];
            int n;
            bool bad = false;
            while ((n = SteamNetworkingSockets()->ReceiveMessagesOnConnection(c, msgs, 64)) > 0) {
                for (int i = 0; i < n; ++i) {
                    const auto* p = static_cast<const char*>(msgs[i]->m_pData);
                    const std::size_t sz = static_cast<std::size_t>(msgs[i]->m_cbSize);
                    if (sz >= 1 && !bad) {
                        std::lock_guard lk{mu};
                        st.bytes_in += sz;
                        last_rx_us = SteadyUs();
                    }
                    DuskPeer::Frame pf;
                    if (sz < 1 || bad) {
                        bad = true;
                    } else if (o.voice && static_cast<std::uint8_t>(p[0]) == DuskVoice::kFrameVoice) {
                        if (link_now == Link::Snap || link_now == Link::Ready) {
                            got_voice.emplace_back(p, sz); // outside the reliable framing, like peer frames
                        }
                    } else if (static_cast<std::uint8_t>(p[0]) == DuskPeer::kFramePeer) {
                        // a peer datagram: outside the reliable framing (may arrive mid-reassembly)
                        if (peer_ready && DuskPeer::Decode(std::string_view{p, sz}, pf)) {
                            got_peer.push_back({pf.addr, pf.src_port, pf.dst_port, std::string{pf.payload}});
                        }
                    } else if (p[0] == kFrameWhole) {
                        if (!frag.empty()) bad = true;
                        got.emplace_back(p + 1, sz - 1);
                    } else if (p[0] == kFrameMore || p[0] == kFrameLast) {
                        frag.append(p + 1, sz - 1);
                        if (frag.size() > max_logical) bad = true;
                        if (p[0] == kFrameLast && !bad) {
                            got.emplace_back(std::move(frag));
                            frag.clear();
                        }
                    } else {
                        bad = true;
                    }
                    msgs[i]->Release();
                }
                if (n < 64) break;
            }
            if (bad) {
                std::lock_guard lk{mu};
                frag.clear();
                if (conn == c) LinkDown("protocol error", 0, "bad frame from the server");
                return;
            }
        }
        if (!got_voice.empty()) { // proximity voice: to the receiver, outside the mutex
            std::function<void(std::string_view)> fn;
            {
                std::lock_guard lk{mu};
                for (const std::string& v : got_voice) {
                    st.voice_in++;
                    st.voice_in_bytes += v.size();
                    if (DuskVoice::KindOf(v) == DuskVoice::kDownConfig) voice_config = v;
                }
                fn = voice_receiver;
            }
            if (fn) {
                for (const std::string& v : got_voice) fn(v);
            }
        }
        if (!got_peer.empty()) { // to the receiver, outside the mutex
            PeerReceiver fn;
            {
                std::lock_guard lk{mu};
                for (const PeerIn& d : got_peer) {
                    st.peer_in++;
                    st.peer_in_bytes += d.data.size();
                }
                fn = peer_receiver;
            }
            if (fn) {
                for (const PeerIn& d : got_peer) fn(d.src, d.src_port, d.dst_port, d.data);
            }
        }
        std::unique_lock lk{mu};
        if (host_ch && !got.empty()) { // Host channel: to the thin client (HostService), not to Handle
            std::vector<std::string> rest;
            for (std::string& m : got) {
                if (!m.empty() && Host::IsHostChannel(static_cast<std::uint8_t>(m[0]))) {
                    if (conn == c && link == Link::Ready) host_got.push_back(std::move(m));
                } else {
                    rest.push_back(std::move(m));
                }
            }
            got.swap(rest);
        }
        if (conn == c) {
            for (const std::string& m : got) {
                Handle(m);
                if (conn != c) break;
            }
        }
        if (link == Link::Closed) return;
#ifdef DUSK_ENABLE_DIRECT_PATH
        if (direct && link == Link::Ready) { // the direct path's reports, to the relay (logged there)
            for (const DirectReportMsg& r : direct->TakeReports()) {
                Writer w{Msg::DirectReport};
                w.U32(r.pair).U8(r.state).U32(r.rtt_ms);
                if (r.lan) w.U8(r.via); // only for a DirectOffer2 pair: that relay reads it
                Send(w.Out());
            }
            std::uint32_t lip;
            std::uint16_t lport;
            if (o.direct_lan && direct->TakeLocal(lip, lport)) { // home-network address (SAME_HOUSE C)
                Send(Writer{Msg::DirectLocal}.U32(lip).U16(lport).Out());
                direct_locals_sent++;
                NLog("direct: home-network address %s sent to the relay", DuskDirect::Masked(lip, lport).c_str());
            }
        }
#endif
        // pings: a burst after the welcome, then one every second
        if ((link == Link::Snap || link == Link::Ready) && now >= next_ping_us) {
            Send(Writer{Msg::Ping}.I64(LocalUs()).Out());
            if (burst_left > 0) {
                --burst_left;
                next_ping_us = now + 25'000;
            } else {
                next_ping_us = now + 1'000'000;
            }
        }
        // a server that went silent (pings go out every second): do not wait for GNS's own timeout,
        // which does not fire on an idle link (seen in the outage test)
        if ((link == Link::Snap || link == Link::Ready) && now - last_rx_us > kSilentUs) {
            LinkDown("the server is silent", 0, "nothing received for 5 s");
            return;
        }
        // a handshake that hangs
        if ((link == Link::Connecting || link == Link::Hello || link == Link::Snap) && !st.ready &&
            link_since_us != 0 && now - link_since_us > 15'000'000 && !o.test_skip_hello) {
            LinkDown("no sync within 15 s", 0, "");
        }
        if (link == Link::Down && now >= next_try_us) {
            lk.unlock();
            SteamNetworkingIPAddr addr;
            const bool ok = Resolve(addr);
            lk.lock();
            if (link != Link::Down) return;
            server_ip4 = ok && addr.IsIPv4() ? addr.GetIPv4() : 0;
            if (!ok) {
                backoff_ms = std::min(std::max(1000, backoff_ms * 2), 10000);
                next_try_us = SteadyUs() + backoff_ms * 1000LL;
                NLog("cannot resolve %s; retrying in %d ms", o.host.c_str(), backoff_ms);
                return;
            }
            Connect(addr);
        }
    }

    bool Resolve(SteamNetworkingIPAddr& addr) const {
        addr.Clear();
        if (addr.ParseString(o.host.c_str())) {
            addr.m_port = o.port;
            return true;
        }
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(o.host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
        bool ok = false;
        for (int pass = 0; pass < 2 && !ok; ++pass) { // IPv4 first
            for (addrinfo* a = res; a && !ok; a = a->ai_next) {
                if (pass == 0 && a->ai_family == AF_INET) {
                    const auto* sa = reinterpret_cast<const sockaddr_in*>(a->ai_addr);
                    addr.SetIPv4(ntohl(sa->sin_addr.s_addr), o.port);
                    ok = true;
                } else if (pass == 1 && a->ai_family == AF_INET6) {
                    const auto* sa = reinterpret_cast<const sockaddr_in6*>(a->ai_addr);
                    addr.SetIPv6(reinterpret_cast<const uint8*>(&sa->sin6_addr), o.port);
                    ok = true;
                }
            }
        }
        freeaddrinfo(res);
        return ok;
    }

    // ---------------------------------------------------------- the store's calls
    Res DoOp(OpKind kind, const std::string& raw, std::string_view data) {
        std::string name;
        if (!NormalizeName(raw, name, kind == OpKind::MakeFolder)) return Res::Refused;
        std::lock_guard lk{mu};
        if (link != Link::Ready) return Res::Down;
        if (kind == OpKind::MakeFolder && name.empty()) return Res::Ok;
        const std::uint32_t seq = next_seq;
        bool changed = false;
        const Code c = view.Apply(kind, name, data, kProvisional | seq, NowMs(), lim, &changed);
        if (c != Code::Ok) return Res::Refused;
        if (kind == OpKind::MakeFolder && !changed) return Res::Ok;
        ++next_seq;
        pending.push_back({seq, kind, name, std::string{data}});
        pend_count[name]++;
        if (!Send(Writer{Msg::Op}.U32(seq).U8(static_cast<std::uint8_t>(kind)).Str(name).Bytes(data).Out())) {
            return Res::Down;
        }
        st.ops_sent++;
        return Res::Ok;
    }
};

// ================================================================= Runtime
namespace {
class Runtime {
public:
    static Runtime& Get() {
        static Runtime r;
        return r;
    }
    bool Add(NetShare::Impl* impl) {
        std::lock_guard lk{mu};
        if (!inited) {
#ifdef _WIN32
            WSADATA wsa;
            WSAStartup(MAKEWORD(2, 2), &wsa);
            timeBeginPeriod(1);
#endif
            SteamNetworkingErrMsg err;
            if (!GameNetworkingSockets_Init(nullptr, err)) {
                NLog("GameNetworkingSockets_Init failed: %s", err);
                return false;
            }
            SteamNetworkingUtils()->SetDebugOutputFunction(
                k_ESteamNetworkingSocketsDebugOutputType_Warning,
                [](ESteamNetworkingSocketsDebugOutputType, const char* msg) { NLog("[gns] %s", msg); });
            inited = true;
            th = std::thread([this] { Loop(); });
        }
        list.push_back(impl);
        return true;
    }
    void Remove(NetShare::Impl* impl) {
        std::lock_guard lk{mu};
        list.erase(std::remove(list.begin(), list.end(), impl), list.end());
    }
    void Shutdown() {
        std::thread join_th;
        bool was_inited = false;
        {
            std::lock_guard lk{mu};
            if (stop.exchange(true)) return;
            join_th = std::move(th);
            was_inited = inited;
            inited = false;
            list.clear();
        }
        stop_cv.notify_all();
        if (join_th.joinable()) join_th.join();
        if (was_inited) {
            GameNetworkingSockets_Kill();
#ifdef _WIN32
            timeEndPeriod(1);
#endif
        }
    }
    ~Runtime() { Shutdown(); }

private:
    void Loop() {
        while (!stop.load(std::memory_order_acquire)) {
            SteamNetworkingSockets()->RunCallbacks();
            std::vector<StatusEvent> evs;
            {
                std::lock_guard lk{g_ev_mu};
                evs.swap(g_events);
            }
            {
                std::lock_guard lk{mu};
                for (const StatusEvent& e : evs) {
                    bool known = false;
                    for (NetShare::Impl* impl : list) {
                        std::lock_guard ilk{impl->mu};
                        if (impl->conn == e.h) {
                            impl->OnStatusEvent(e);
                            known = true;
                            break;
                        }
                    }
                    if (!known && (e.state == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                                   e.state == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)) {
                        SteamNetworkingSockets()->CloseConnection(e.h, 0, nullptr, false);
                    }
                }
                const std::int64_t now = SteadyUs();
                for (NetShare::Impl* impl : list) impl->Service(now);
            }
            std::unique_lock lk{stop_mu};
            stop_cv.wait_for(lk, std::chrono::milliseconds(1), [this] { return stop.load(std::memory_order_acquire); });
        }
    }
    std::mutex mu;
    std::vector<NetShare::Impl*> list;
    std::thread th;
    std::mutex stop_mu;
    std::condition_variable stop_cv;
    std::atomic<bool> stop{false};
    bool inited = false;
};

class NetQueue final : public ShareQueue {
public:
    NetQueue(std::shared_ptr<NetShare::Impl> impl, std::string name) : impl{std::move(impl)}, name{std::move(name)} {}
    bool Append(std::string_view bytes) override {
        return impl->DoOp(OpKind::Append, name, bytes) == NetShare::Impl::Res::Ok;
    }

private:
    std::shared_ptr<NetShare::Impl> impl;
    std::string name;
};
} // namespace

// ================================================================= NetShare
NetShare::NetShare(const NetShareOptions& options, std::string where_) : impl{std::make_shared<Impl>()} {
    impl->o = options;
    impl->self = impl;
    impl->where = std::move(where_);
    if (!Runtime::Get().Add(impl.get())) {
        impl->link = Impl::Link::Closed;
        return;
    }
    if (!WaitReady(options.connect_wait_ms) && options.connect_wait_ms > 0) {
        NLog("%s not linked after %d ms; it keeps trying (writes fail until then)", impl->where.c_str(),
             options.connect_wait_ms);
    }
}

NetShare::~NetShare() {
#ifdef DUSK_ENABLE_DIRECT_PATH
    std::shared_ptr<DirectPath> direct;
    {
        std::lock_guard lk{impl->mu};
        direct = impl->direct;
    }
    if (direct) direct->Stop(); // joins its thread (which may wait for impl->mu): not under the mutex
#endif
    Runtime::Get().Remove(impl.get());
    std::lock_guard lk{impl->mu};
    if (impl->conn != k_HSteamNetConnection_Invalid) {
        SteamNetworkingSockets()->CloseConnection(impl->conn, kAppReasonBase, "client closing", true);
        impl->conn = k_HSteamNetConnection_Invalid;
    }
    impl->link = Impl::Link::Closed;
    impl->st.ready = false;
    for (auto& [req, w] : impl->waiters) w->state = 2;
    impl->cv.notify_all();
}

const char* NetShare::Where() const { return impl->where.c_str(); }
std::string NetShare::Describe(const std::string& name) const { return impl->where + "/" + name; }
long long NetShare::NowMs() { return impl->NowMs(); }
long long NetShare::LocalMs() const { return impl->LocalUs() / 1000; }

NetSharePeer NetShare::Peer() const {
    std::lock_guard lk{impl->mu};
    return impl->peer;
}

bool NetShare::PeerSend(std::uint32_t dst, std::uint16_t src_port, std::uint16_t dst_port, std::string_view data) {
    std::lock_guard lk{impl->mu};
    NetShareStats& st = impl->st;
    if (data.size() > DuskPeer::kMaxPayload) {
        st.peer_drop_size++;
        return false;
    }
#ifdef DUSK_ENABLE_DIRECT_PATH
    if (impl->direct && impl->direct->Send(dst, src_port, dst_port, data)) return true; // opt-in direct path
#endif
    if (impl->link != Impl::Link::Ready || impl->peer.self == 0 || impl->conn == k_HSteamNetConnection_Invalid) {
        st.peer_drop_down++;
        return false;
    }
    const std::string f = DuskPeer::Encode(dst, src_port, dst_port, data);
    SteamNetworkingMessage_t* m = SteamNetworkingUtils()->AllocateMessage(static_cast<int>(f.size()));
    if (!m) {
        st.peer_drop_send++;
        return false;
    }
    std::memcpy(m->m_pData, f.data(), f.size());
    m->m_conn = impl->conn;
    m->m_nFlags = k_nSteamNetworkingSend_UnreliableNoNagle;
    m->m_idxLane = DuskPeer::kLane;
    int64 result = 0;
    SteamNetworkingSockets()->SendMessages(1, &m, &result, true);
    if (result < 0) {
        st.peer_drop_send++;
        return false;
    }
    st.peer_out++;
    st.peer_out_bytes += data.size();
    st.msgs_out++;
    st.bytes_out += f.size();
    return true;
}

bool NetShare::VoiceSend(std::string_view frame, bool reliable) {
    std::lock_guard lk{impl->mu};
    auto& st = impl->st;
    if (!impl->o.voice || impl->link != Impl::Link::Ready || impl->conn == k_HSteamNetConnection_Invalid ||
        frame.empty() || static_cast<std::uint8_t>(frame[0]) != DuskVoice::kFrameVoice) {
        st.voice_drop++;
        return false;
    }
    SteamNetworkingMessage_t* m = SteamNetworkingUtils()->AllocateMessage(static_cast<int>(frame.size()));
    if (!m) {
        st.voice_drop++;
        return false;
    }
    std::memcpy(m->m_pData, frame.data(), frame.size());
    m->m_conn = impl->conn;
    m->m_nFlags = reliable ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_UnreliableNoNagle;
    m->m_idxLane = DuskVoice::kLane;
    int64 result = 0;
    SteamNetworkingSockets()->SendMessages(1, &m, &result, true);
    if (result < 0) {
        st.voice_drop++;
        return false;
    }
    st.voice_out++;
    st.voice_out_bytes += frame.size();
    return true;
}

void NetShare::SetVoiceReceiver(std::function<void(std::string_view frame)> fn) {
    std::string cfg;
    {
        std::lock_guard lk{impl->mu};
        impl->voice_receiver = fn;
        cfg = impl->voice_config;
    }
    if (fn && !cfg.empty()) fn(cfg); // the Config that came before the receiver was set
}

void NetShare::SetPeerReceiver(PeerReceiver fn) {
    std::lock_guard lk{impl->mu};
    impl->peer_receiver = std::move(fn);
}

void NetShare::SetHostChannel(NetShareHostChannel channel) {
    std::lock_guard lk{impl->mu};
    impl->host_ch = std::make_shared<const NetShareHostChannel>(std::move(channel));
    impl->host_set.store(true, std::memory_order_release);
}

bool NetShare::Exists(const std::string& raw) {
    std::string name;
    if (!NormalizeName(raw, name, true)) return false;
    std::lock_guard lk{impl->mu};
    return name.empty() || impl->view.Find(name) != nullptr;
}

std::optional<std::string> NetShare::Read(const std::string& raw, ShareMode mode) {
    std::string name;
    if (!NormalizeName(raw, name)) return std::nullopt;
    std::string out;
    {
        std::lock_guard lk{impl->mu};
        const Node* n = impl->view.Find(name);
        if (!n || n->folder) return std::nullopt;
        out = n->data;
    }
    if (mode == ShareMode::Text && out.find('\r') != std::string::npos) { // as a text-mode stream reads
        std::string t;
        t.reserve(out.size());
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (out[i] == '\r' && i + 1 < out.size() && out[i + 1] == '\n') continue;
            t.push_back(out[i]);
        }
        out.swap(t);
    }
    return out;
}

bool NetShare::Replace(const std::string& name, std::string_view data, const std::string& tmp,
                       const ShareReplace& how) {
    // The tmp is never written over the network, but where FolderShare could not have written it
    // (its folder is missing / it is a folder), the replace fails the same way.
    bool tmp_ok = false;
    {
        std::string t;
        if (NormalizeName(tmp, t)) {
            std::lock_guard lk{impl->mu};
            const Node* n = impl->view.Find(t);
            tmp_ok = impl->view.IsFolder(ParentOf(t)) && !(n && n->folder);
        }
    }
    if (!tmp_ok && how.check != ShareCheck::None) return false;
    for (int attempt = 0; attempt < std::max(1, how.tries); ++attempt) {
        if (tmp_ok) {
            const Impl::Res r = impl->DoOp(OpKind::Set, name, data);
            if (r == Impl::Res::Ok) return true;
            if (r == Impl::Res::Down) return false; // no link: no point waiting for retries
        }
        if (how.retry_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(how.retry_ms));
    }
    return false;
}

void NetShare::Write(const std::string& name, std::string_view data, ShareMode) {
    impl->DoOp(OpKind::Set, name, data);
}

bool NetShare::Remove(const std::string& name) { return impl->DoOp(OpKind::Remove, name, {}) == Impl::Res::Ok; }

void NetShare::MakeFolder(const std::string& folder) { impl->DoOp(OpKind::MakeFolder, folder, {}); }

std::vector<std::string> NetShare::List(const std::string& raw) {
    std::string folder;
    if (!NormalizeName(raw, folder, true)) return {};
    std::lock_guard lk{impl->mu};
    return impl->view.List(folder);
}

std::optional<long long> NetShare::Stamp(const std::string& raw) {
    std::string name;
    if (!NormalizeName(raw, name)) return std::nullopt;
    std::lock_guard lk{impl->mu};
    const Node* n = impl->view.Find(name);
    if (!n) return std::nullopt;
    if (n->version & kProvisional) return -static_cast<long long>(n->version & ~kProvisional);
    return static_cast<long long>(n->version);
}

std::optional<std::chrono::nanoseconds> NetShare::Age(const std::string& raw) {
    std::string name;
    if (!NormalizeName(raw, name)) return std::nullopt;
    std::int64_t ms;
    {
        std::lock_guard lk{impl->mu};
        const Node* n = impl->view.Find(name);
        if (!n) return std::nullopt;
        ms = n->ms;
    }
    const long long age = std::max<long long>(0, impl->NowMs() - ms);
    return std::chrono::milliseconds{age};
}

std::unique_ptr<ShareQueue> NetShare::QueueBegin(const std::string& raw, std::string_view head) {
    std::string name;
    if (!NormalizeName(raw, name)) return nullptr;
    if (impl->DoOp(OpKind::BeginQueue, name, head) != Impl::Res::Ok) return nullptr;
    return std::make_unique<NetQueue>(impl, name);
}

std::optional<std::uint64_t> NetShare::QueueSize(const std::string& raw) {
    std::string name;
    if (!NormalizeName(raw, name)) return std::nullopt;
    std::lock_guard lk{impl->mu};
    const Node* n = impl->view.Find(name);
    if (!n || n->folder) return std::nullopt;
    return n->data.size();
}

bool NetShare::QueueLook(const std::string& raw, std::size_t head_len,
                         const std::function<std::optional<std::uint64_t>(std::string_view head)>& from,
                         std::string& tail) {
    tail.clear();
    std::string name;
    if (!NormalizeName(raw, name)) return false;
    // `from` runs without the mutex; if the queue was begun anew meanwhile, look again.
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::string head;
        std::uint64_t gen;
        {
            std::lock_guard lk{impl->mu};
            const Node* n = impl->view.Find(name);
            if (!n || n->folder || n->data.size() < head_len) return false;
            head = n->data.substr(0, head_len);
            gen = n->gen & ~kProvisional;
        }
        const std::optional<std::uint64_t> offset = from(head);
        if (!offset) return true;
        std::lock_guard lk{impl->mu};
        const Node* n = impl->view.Find(name);
        if (!n || n->folder || (n->gen & ~kProvisional) != gen) continue;
        if (*offset < n->data.size()) tail.assign(n->data, static_cast<std::size_t>(*offset));
        return true;
    }
    return true;
}

bool NetShare::Lock(const std::string& raw, long long wait_ms, long long stale_ms) {
    std::string name;
    if (!NormalizeName(raw, name)) return false;
    wait_ms = std::clamp<long long>(wait_ms, 0, 60000);
    stale_ms = std::clamp<long long>(stale_ms, 0, 600000);
    std::unique_lock lk{impl->mu};
    if (impl->link != Impl::Link::Ready) return false;
    const std::uint32_t req = impl->next_req++;
    Impl::Waiter w;
    impl->waiters[req] = &w;
    if (!impl->Send(Writer{Msg::Lock}
                        .U32(req)
                        .Str(name)
                        .U32(static_cast<std::uint32_t>(wait_ms))
                        .U32(static_cast<std::uint32_t>(stale_ms))
                        .Out())) {
        impl->waiters.erase(req);
        return false;
    }
    // The server answers at the latest when the wait runs out; allow for the trip.
    const auto grace = std::chrono::milliseconds{1000 + static_cast<long long>(3 * impl->st.best_rtt_ms)};
    impl->cv.wait_until(lk, std::chrono::steady_clock::now() + std::chrono::milliseconds{wait_ms} + grace,
                        [&] { return w.state != 0; });
    impl->waiters.erase(req);
    if (w.state == 1) {
        impl->st.locks_granted++;
        return true;
    }
    if (w.state == 0) {
        impl->abandoned[req] = name;
        NLog("lock %s: no answer from the server in time", name.c_str());
    }
    impl->st.locks_denied++;
    return false;
}

void NetShare::Unlock(const std::string& raw) {
    std::string name;
    if (!NormalizeName(raw, name)) return;
    std::lock_guard lk{impl->mu};
    if (impl->link == Impl::Link::Ready) impl->Send(Writer{Msg::Unlock}.Str(name).Out());
}

bool NetShare::Ready() const {
    std::lock_guard lk{impl->mu};
    return impl->link == Impl::Link::Ready;
}

bool NetShare::WaitReady(int timeout_ms) {
    std::unique_lock lk{impl->mu};
    return impl->cv.wait_for(lk, std::chrono::milliseconds{std::max(0, timeout_ms)},
                             [&] { return impl->link == Impl::Link::Ready || impl->link == Impl::Link::Closed; }) &&
           impl->link == Impl::Link::Ready;
}

NetShareStats NetShare::Stats() const {
    std::lock_guard lk{impl->mu};
    NetShareStats s = impl->st;
    if (impl->conn != k_HSteamNetConnection_Invalid) {
        SteamNetConnectionRealTimeStatus_t rs{};
        if (SteamNetworkingSockets()->GetConnectionRealTimeStatus(impl->conn, &rs, 0, nullptr) == k_EResultOK) {
            s.gns_ping_ms = rs.m_nPing;
            s.wire_out_Bps = rs.m_flOutBytesPerSec;
            s.wire_in_Bps = rs.m_flInBytesPerSec;
        }
    }
#ifdef DUSK_ENABLE_DIRECT_PATH
    if (impl->direct) {
        const DirectStats d = impl->direct->Stats();
        s.direct_on = d.socket_ok;
        s.direct_rendezvous_ok = d.rendezvous_ok;
        s.direct_local_port = d.local_port;
        s.direct_offers = d.offers;
        s.direct_stops = d.stops;
        s.direct_ups = d.ups;
        s.direct_punch_failed = d.punch_failed;
        s.direct_downs = d.downs;
        s.direct_gave_up = d.gave_up;
        s.direct_out = d.out;
        s.direct_out_bytes = d.out_bytes;
        s.direct_in = d.in;
        s.direct_in_bytes = d.in_bytes;
        s.direct_bad = d.bad;
        s.direct_replays = d.replays;
        s.direct_unknown_pair = d.unknown_pair;
        s.direct_pairs = d.pairs;
        s.direct_pairs_up = d.pairs_up;
        s.direct_rtt_ms = d.rtt_ms;
        s.direct_offers_local = d.offers_local;
        s.direct_ups_local = d.ups_local;
        s.direct_pairs_local = d.pairs_local;
        s.direct_locals_sent = impl->direct_locals_sent;
    }
#endif
    return s;
}

void NetShare::SetPushObserver(std::function<void(int, const std::string&, std::string_view)> fn) {
    std::lock_guard lk{impl->mu};
    impl->observer = std::move(fn);
}

void NetShare::DebugDropLink() {
    std::lock_guard lk{impl->mu};
    impl->LinkDown("dropped by a test", 0, "");
}

bool NetShare::DebugSendRaw(std::string_view m) {
    std::lock_guard lk{impl->mu};
    return impl->SendLogical(std::string{m});
}

void NetShare::DebugDirectBlock(bool out, bool in) {
#ifdef DUSK_ENABLE_DIRECT_PATH
    std::lock_guard lk{impl->mu};
    if (impl->direct) impl->direct->TestBlock(out, in);
#else
    (void)out;
    (void)in;
#endif
}

// ================================================================= spec / factory
bool ParseNetSpec(const char* spec, NetShareOptions& out, std::string* error) {
    auto fail = [&](const char* why) {
        if (error) *error = why;
        return false;
    };
    if (!spec) return fail("no spec");
    std::string_view s{spec};
    if (s.substr(0, 6) == "net://") s.remove_prefix(6);
    std::string_view hostport = s, room;
    if (const auto slash = s.find('/'); slash != std::string_view::npos) {
        hostport = s.substr(0, slash);
        room = s.substr(slash + 1);
        while (!room.empty() && room.back() == '/') room.remove_suffix(1);
    }
    std::string_view host = hostport, port;
    if (!hostport.empty() && hostport.front() == '[') {
        const auto close = hostport.find(']');
        if (close == std::string_view::npos) return fail("unclosed [ in the host");
        host = hostport.substr(1, close - 1);
        if (close + 1 < hostport.size()) {
            if (hostport[close + 1] != ':') return fail("junk after ]");
            port = hostport.substr(close + 2);
        }
    } else if (const auto colon = hostport.rfind(':'); colon != std::string_view::npos) {
        host = hostport.substr(0, colon);
        port = hostport.substr(colon + 1);
    }
    if (host.empty()) return fail("no host");
    out.host.assign(host);
    if (!port.empty()) {
        int p = 0;
        for (const char c : port) {
            if (c < '0' || c > '9') return fail("bad port");
            p = p * 10 + (c - '0');
            if (p > 65535) return fail("bad port");
        }
        if (p == 0) return fail("bad port");
        out.port = static_cast<std::uint16_t>(p);
    }
    if (!room.empty()) {
        if (room.size() > 64) return fail("room name too long");
        for (const char c : room) {
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.')) {
                return fail("room name: letters, digits, - _ . only");
            }
        }
        out.room.assign(room);
    }
    return true;
}

std::unique_ptr<ShareStore> MakeNetShare(const char* spec) {
    NetShareOptions o;
    std::string err;
    if (!ParseNetSpec(spec, o, &err)) {
        NLog("EDEN_NX2_DUSK_SHARE=%s: %s; no share store", spec ? spec : "", err.c_str());
        return nullptr;
    }
    auto env = [](const char* k) {
        const char* v = std::getenv(k);
        return std::string{v ? v : ""};
    };
    o.token = env("EDEN_NX2_DUSK_TOKEN");
    o.self_key = env("EDEN_NX2_DUSK_SELF_KEY");
    if (const std::string w = env("EDEN_NX2_DUSK_NET_WAIT_MS"); !w.empty()) o.connect_wait_ms = std::atoi(w.c_str());
    if (const std::string r = env("EDEN_NX2_DUSK_NET_RATE_KBPS"); !r.empty()) o.send_rate_kbps = std::atoi(r.c_str());
    if (o.token.empty()) NLog("EDEN_NX2_DUSK_TOKEN is not set; the server will refuse the link");
#ifdef DUSK_THIN_CLIENT
    o.host_channel = true; // the thin client's Host channel rides on this link (dusk_client.cpp)
#endif
    o.server_id = env("EDEN_NX2_DUSK_SERVER_ID");
    if (o.server_id.empty()) {
        NLog("EDEN_NX2_DUSK_SERVER_ID is not set; refusing unauthenticated connection (fail closed)");
        return nullptr; // fail closed: never send the token to an unchecked server
    }
    {
        SteamNetworkingIdentity want;
        if (!want.ParseString(o.server_id.c_str()) || want.IsInvalid() ||
            want.m_eType == k_ESteamNetworkingIdentityType_IPAddress) {
            NLog("EDEN_NX2_DUSK_SERVER_ID=%s is not a valid non-IP server identity (e.g. str:dusk-relay); no share store",
                 o.server_id.c_str());
            return nullptr; // fail closed: never send the token to an unchecked server
        }
        NLog("server must authenticate as %s", o.server_id.c_str());
    }
    // step 3: peer datagrams through the server (the emulator's PeerTunnel uses them)
    // proximity voice (PROTOTYPE, NOT RETAIL): asks with voice=1; the relay decides (--voice)
    if (const std::string v = env("EDEN_NX2_DUSK_VOICE"); !v.empty() && v != "0") o.voice = true;
    if (const std::string p = env("EDEN_NX2_DUSK_PEER_RELAY"); !p.empty() && p != "0") {
        o.peer = true;
        const std::string bind = env("EDEN_NX2_BIND_IP"); // two instances on one PC: say which one
        if (bind.rfind("127.", 0) == 0) o.peer_bind = bind;
        // opt-in direct path (DIRECT_DESIGN.md): only asks; the relay decides (both passes opted in)
        // peer address by pass (SAME_HOUSE_DESIGN.md A.2): the console ticket is never logged
        if (Network::ConsolePreface::ParseTicket(env("EDEN_NX2_DUSK_CONSOLE"))) {
            o.peer_ident_pass = true;
            NLog("peer datagrams: virtual address by pass asked for (EDEN_NX2_DUSK_CONSOLE set)");
        }
#ifndef DUSK_ENABLE_DIRECT_PATH
        // DirectPath is compiled out of this build (relay only); EDEN_NX2_DUSK_DIRECT is ignored.
        o.direct = false;
        o.direct_lan = false;
        if (const std::string d = env("EDEN_NX2_DUSK_DIRECT"); !d.empty() && d != "0") {
            NLog("EDEN_NX2_DUSK_DIRECT ignored: direct path is disabled and compiled out of this build (relay only)");
        }
        if (false) {
#else
        if (const std::string d = env("EDEN_NX2_DUSK_DIRECT"); !d.empty() && d != "0") {
#endif
            o.direct = true;
            if (env("EDEN_NX2_DUSK_DIRECT_LAN") == "0") o.direct_lan = false;
            if (const std::string dp = env("EDEN_NX2_DUSK_DIRECT_PORT"); !dp.empty()) {
                o.direct_port = static_cast<std::uint16_t>(std::clamp(std::atoi(dp.c_str()), 0, 65535));
            }
            NLog("direct path asked for (EDEN_NX2_DUSK_DIRECT=1, local port %s); used only if the relay offers it",
                 o.direct_port ? std::to_string(o.direct_port).c_str() : "any");
        }
    }
    return std::make_unique<NetShare>(o, spec);
}

void SetNetShareLog(std::function<void(const std::string&)> fn) {
    std::lock_guard lk{g_log_mu};
    g_log_fn = std::move(fn);
}

void ShutdownNetShare() {
    Runtime::Get().Shutdown();
}

} // namespace Core::DuskHost
