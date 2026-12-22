// SPDX-License-Identifier: GPL-3.0-or-later
// Peer relay (see peer_relay.h): the emulator's side of dusk_relay's PeerTunnel.

#include "core/internal_network/peer_relay.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

#include "common/logging.h"
#include "core/internal_network/network.h"

#ifdef DUSK_NETSHARE
#include "core/arm/dynarmic/dusk_peer.h"
#include "core/arm/dynarmic/dusk_share.h"
#include "core/arm/dynarmic/net_share.h"
#include "core/arm/dynarmic/peer_tunnel.h"
#endif

namespace Network::PeerRelay {

namespace {

u32 ToU32(const IPv4Address& ip) {
    return (u32{ip[0]} << 24) | (u32{ip[1]} << 16) | (u32{ip[2]} << 8) | ip[3];
}
IPv4Address FromU32(u32 v) {
    return {static_cast<u8>(v >> 24), static_cast<u8>(v >> 16), static_cast<u8>(v >> 8), static_cast<u8>(v)};
}

#ifdef DUSK_NETSHARE
std::mutex g_lifecycle_mu;
std::atomic<Core::DuskHost::PeerTunnel*> g_tunnel{nullptr};
std::thread g_attach_thread;
std::atomic<bool> g_stopping{false};
#endif

} // namespace

bool Enabled() {
    static const bool enabled = [] {
        const char* on = std::getenv("EDEN_NX2_DUSK_PEER_RELAY");
        if (on == nullptr || on[0] == '\0' || on[0] == '0') {
            return false;
        }
        const char* share = std::getenv("EDEN_NX2_DUSK_SHARE");
        if (share == nullptr || std::string{share}.rfind("net://", 0) != 0) {
            LOG_ERROR(Network, "EDEN_NX2_DUSK_PEER_RELAY needs EDEN_NX2_DUSK_SHARE=net://...; peer relay off "
                               "(peer UDP goes straight to the addresses the game is given)");
            return false;
        }
#ifdef DUSK_NETSHARE
        return true;
#else
        LOG_ERROR(Network, "EDEN_NX2_DUSK_PEER_RELAY: this emulator is not built with NetShare; peer relay off");
        return false;
#endif
    }();
    return enabled;
}

void Start() {
#ifdef DUSK_NETSHARE
    if (!Enabled()) {
        return;
    }
    static std::once_flag once;
    std::call_once(once, [] {
        using namespace Core::DuskHost;
        Core::DuskHost::SetPeerTunnelLog(
            [](const std::string& line) { LOG_INFO(Network, "Peer relay: {}", line); });
        PeerTunnelOptions o;
        if (const auto own = GetInstanceBindIPv4Address()) {
            o.local_ip = ToU32(*own); // the guest's sockets are bound there (EDEN_NX2_BIND_IP)
        }
        if (const char* value = std::getenv("EDEN_NX2_BIND_PORT_MAP")) {
            unsigned guest = 0, host = 0;
            if (std::sscanf(value, "%u:%u", &guest, &host) == 2 && guest < 65536 && host < 65536) {
                o.map_guest_port = static_cast<u16>(guest);
                o.map_host_port = static_cast<u16>(host);
            }
        }
        // TEMPORARY (3-player XP, 2026-11-20): datagrams to the own virtual address dropped, not looped back
        if (const char* value = std::getenv("EDEN_NX2_DUSK_PEER_NOSELF"); value && value[0] == '1') {
            o.drop_self = true;
        }
        // STUN answerer (E829): on the instance address, standing for 127.0.0.1:3478 / 3479 (the ICE
        // servers the NPLN stub names); EDEN_NX2_DUSK_STUN=0 turns it off
        o.stun_ip = o.local_ip;
        if (const char* value = std::getenv("EDEN_NX2_DUSK_STUN"); value && value[0] == '0') {
            o.stun_ip = 0;
        }
        if (const char* value = std::getenv("EDEN_NX2_DUSK_PEER_NET")) {
            std::uint32_t net = 0;
            int bits = 0;
            if (DuskPeer::ParseNet(value, net, bits)) {
                o.net = net;
                o.bits = bits;
            } else {
                LOG_ERROR(Network, "EDEN_NX2_DUSK_PEER_NET='{}' is not a.b.c.d/8..24; using 198.18.0.0/15",
                          value);
            }
        }
        g_tunnel.store(new PeerTunnel(o), std::memory_order_release);
        LOG_INFO(Network, "Peer relay: on; linking dusk-relay ({}) in the background",
                 std::getenv("EDEN_NX2_DUSK_SHARE"));
        std::scoped_lock lk{g_lifecycle_mu};
        g_attach_thread = std::thread([] {
            if (g_stopping.load(std::memory_order_acquire)) {
                return;
            }
            // The Host's own store: makes and links the NetShare at its first use (waits up to
            // EDEN_NX2_DUSK_NET_WAIT_MS for the link; it keeps trying after that).
            ShareStore* const store = TheShare();
            if (g_stopping.load(std::memory_order_acquire)) {
                return;
            }
            auto* const net = store ? store->AsNetShare() : nullptr;
            if (net == nullptr) {
                LOG_ERROR(Network, "Peer relay: the share is not a NetShare ({}); peer relay off",
                          store ? store->Where() : "none");
                return;
            }
            if (auto* const t = g_tunnel.load(std::memory_order_acquire)) {
                if (!g_stopping.load(std::memory_order_acquire)) {
                    t->Attach(net);
                }
            }
        });
    });
#endif
}

void Stop() {
#ifdef DUSK_NETSHARE
    g_stopping.store(true, std::memory_order_release);
    std::thread attach;
    {
        std::scoped_lock lk{g_lifecycle_mu};
        attach = std::move(g_attach_thread);
    }
    if (attach.joinable()) {
        attach.join();
    }
    if (auto* const t = g_tunnel.load(std::memory_order_acquire)) {
        t->Stop();
    }
#endif
}

void NoteGuestSocket(u64 socket_id, u16 port) {
#ifdef DUSK_NETSHARE
    if (auto* const t = g_tunnel.load(std::memory_order_acquire)) {
        t->RegisterGuestSocket(socket_id, port);
    }
#else
    (void)socket_id;
    (void)port;
#endif
}

void NoteGuestClose(u64 socket_id) {
#ifdef DUSK_NETSHARE
    if (auto* const t = g_tunnel.load(std::memory_order_acquire)) {
        t->UnregisterGuestSocket(socket_id);
    }
#else
    (void)socket_id;
#endif
}

std::optional<IPv4Address> SelfAddress() {
#ifdef DUSK_NETSHARE
    if (auto* const t = g_tunnel.load()) {
        if (const u32 self = t->Self()) {
            return FromU32(self);
        }
    }
#endif
    return std::nullopt;
}

bool IsVirtual(const IPv4Address& ip) {
#ifdef DUSK_NETSHARE
    if (auto* const t = g_tunnel.load()) {
        return t->IsVirtual(ToU32(ip));
    }
#endif
    return false;
}

bool MapOutgoing(SockAddrIn& addr) {
#ifdef DUSK_NETSHARE
    if (auto* const t = g_tunnel.load()) {
        const auto e = t->MapOutgoing(ToU32(addr.ip), addr.portno);
        if (!e) {
            return false;
        }
        addr.ip = FromU32(e->ip);
        addr.portno = e->port;
        return true;
    }
#endif
    return false;
}

bool MapStun(SockAddrIn& addr) {
#ifdef DUSK_NETSHARE
    if (auto* const t = g_tunnel.load()) {
        if (const auto e = t->MapStun(ToU32(addr.ip), addr.portno)) {
            addr.ip = FromU32(e->ip);
            addr.portno = e->port;
            return true;
        }
    }
#endif
    return false;
}

std::string PairsLine() {
#ifdef DUSK_NETSHARE
    if (!Enabled()) {
        return "peer relay off";
    }
    if (auto* const t = g_tunnel.load()) {
        return t->PairsLine();
    }
    return "peer relay not started";
#else
    return "peer relay not built";
#endif
}

std::string EchoLoopsLine() {
#ifdef DUSK_NETSHARE
    if (!Enabled()) {
        return "peer relay off";
    }
    if (auto* const t = g_tunnel.load()) {
        return t->EchoLoopsLine();
    }
    return "peer relay not started";
#else
    return "peer relay not built";
#endif
}

void MapIncoming(SockAddrIn& addr) {
#ifdef DUSK_NETSHARE
    if (auto* const t = g_tunnel.load()) {
        u32 ip = ToU32(addr.ip);
        u16 port = addr.portno;
        if (t->MapIncoming(ip, port)) {
            addr.ip = FromU32(ip);
            addr.portno = port;
        }
    }
#endif
}

} // namespace Network::PeerRelay
