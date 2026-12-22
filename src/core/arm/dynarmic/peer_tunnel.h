// SPDX-License-Identifier: GPL-3.0-or-later
// PeerTunnel (BETA_SERVER_PLAN.md step 3, PEER_DESIGN.md 2.1): the game's console-to-console UDP
// through dusk-relay. The guest addresses its peers by VIRTUAL addresses (a reserved network that
// the front door's p2p_host_info and the guest's own interface list use); the socket layer asks
// this tunnel where such a datagram really goes, and what a received datagram's source stands for.
//
// - For every remote endpoint (virtual address, port) the guest talks to, one PROXY: a host UDP
//   socket bound to local_ip:ephemeral. MapOutgoing(V, P) = that proxy's address: the guest's
//   datagram lands in the proxy, and the tunnel's thread sends it to dusk-relay (NetShare::PeerSend,
//   unreliable) with the guest socket's port as the source port.
// - A datagram from a member (NetShare's peer receiver) leaves the proxy of (its source address,
//   source port) towards local_ip:<destination port>: a plain loopback datagram into the guest's
//   socket, so the guest's select / poll / recv see it as any other. MapIncoming turns the proxy's
//   address back into (V, P) for RecvFrom.
// - A datagram to this console's own virtual address loops back locally (topology "self").
// - STUN (2026-11-19, E829: the game's libwebrtc asks the ICE servers the NPLN stub hands out,
//   stun./relay.npln.nintendo.net = 127.0.0.1:3478 / 3479, before it pairs candidates; locally the stub
//   answers there, over the internet server nothing did): sockets on 127.0.0.1:<stun_ports> answer a
//   STUN Binding request exactly like the stub's ice_server (XOR-MAPPED-ADDRESS + MAPPED-ADDRESS),
//   but with this console's VIRTUAL address and the guest's port, i.e. the address peers reach it at
//   through the relay; TURN Allocate is ignored, as the stub does by default.
// No emulator types here; the emulator's socket layer (internal_network) calls it.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace Core::DuskHost {

class NetShare;

struct PeerTunnelOptions {
    std::uint32_t local_ip = 0x7f000001;    // host order: where the guest's sockets are (+ the proxies)
    std::uint16_t map_guest_port = 0;       // EDEN_NX2_BIND_PORT_MAP: a guest port bound as another
    std::uint16_t map_host_port = 0;        //   host port (applied to the delivery port)
    std::size_t max_proxies = 64;           // least recently used one closed beyond this
    std::size_t max_proxies_per_peer = 8;   // max proxy sockets per virtual peer IP
    std::size_t max_new_proxies_per_10s = 32;      // global proxy-creation rate cap per 10 s
    std::size_t max_new_proxies_per_peer_10s = 12; // per-peer proxy-creation rate cap per 10 s
    bool restrict_guest_ports = true;       // deliver ONLY to UDP ports owned by the game
    int idle_ms = 120000;                   // a proxy unused this long is closed
    std::uint32_t net = 0xC6120000u;        // the virtual network until the server names its own
    int bits = 15;
    std::uint32_t stun_ip = 0x7f000001;     // the STUN answerer's address (0 = off); the guest's datagrams to
    std::uint16_t stun_ports[2] = {3478, 3479}; //   127.0.0.1:<these ports> (where the redirected ICE server names
                                            //   point: STUN_PORT, RELAY_PORT of the stub) are sent there
    bool drop_self = false;                 // TEMPORARY: drop datagrams to the own virtual address instead of
                                            //   looping them back (EDEN_NX2_DUSK_PEER_NOSELF=1; 3-player XP)
};

struct PeerTunnelStats {
    std::uint64_t out = 0, out_bytes = 0;             // guest -> relay
    std::uint64_t in = 0, in_bytes = 0;               // relay -> guest
    std::uint64_t loops = 0;                          // to the own address, looped back locally
    std::uint64_t drop_not_ready = 0;                 // no link / no own address yet
    std::uint64_t drop_relay = 0;                     // NetShare::PeerSend refused (down, too big)
    std::uint64_t drop_deliver = 0;                   // could not hand a datagram to the guest socket
    std::uint64_t drop_unowned_port = 0;              // destination port not owned by the game
    std::uint64_t drop_churn = 0;                     // proxy creation refused (per-peer cap / churn limit)
    std::uint64_t drop_foreign = 0;                   // a datagram on a proxy not from local_ip
    std::uint64_t proxies_open = 0, proxies_made = 0, proxies_closed = 0;
    std::uint64_t stun_answered = 0, stun_ignored = 0, stun_not_ready = 0; // STUN answerer
    std::uint64_t self_dropped = 0;                    // to the own address, dropped (drop_self)
};

class PeerTunnel {
public:
    explicit PeerTunnel(const PeerTunnelOptions& options);
    ~PeerTunnel(); // Stop()
    PeerTunnel(const PeerTunnel&) = delete;
    PeerTunnel& operator=(const PeerTunnel&) = delete;

    // Starts using `share` (its peer receiver is set) and the tunnel's thread. Once.
    void Attach(NetShare* share);
    // Stops the thread and detaches from the share (call before the share is destroyed). Idempotent.
    void Stop();

    // This console's virtual address (host order), 0 while not known (not attached, link not up yet,
    // no peer relay on the server).
    std::uint32_t Self() const;
    // In the virtual network (the server's once known, else the options').
    bool IsVirtual(std::uint32_t ip) const;

    struct Endpoint {
        std::uint32_t ip;   // host order
        std::uint16_t port;
    };
    // Guest -> virtual ip:port: the address to send to instead. nullopt: drop the datagram (not
    // ready, or no proxy could be made); counted.
    std::optional<Endpoint> MapOutgoing(std::uint32_t ip, std::uint16_t port);
    // A received datagram's source: true (and rewritten) when it is one of the proxies (or the STUN
    // answerer, which stands for 127.0.0.1:<port>).
    bool MapIncoming(std::uint32_t& ip, std::uint16_t& port) const;
    // Guest -> 127.0.0.1:<stun port>: the answerer's address when it listens elsewhere (the instance
    // address: Windows drops a datagram from a LAN-bound socket to 127.0.0.1). nullopt: unchanged.
    std::optional<Endpoint> MapStun(std::uint32_t ip, std::uint16_t port) const;

    // Track guest-owned UDP sockets/ports (from LICHII_SOCKET_BIND / LOCAL_NAME / CLOSE) so incoming
    // peer traffic can NEVER be delivered to unrelated local UDP services. port == 0 marks an
    // ephemeral UDP socket whose assigned port may be learned from its own outbound traffic.
    void RegisterGuestSocket(std::uint64_t socket_id, std::uint16_t port);
    void UnregisterGuestSocket(std::uint64_t socket_id);

    PeerTunnelStats Stats() const;
    std::string StatsLine() const;
    // Per remote endpoint (virtual ip:port) counters, kept for the whole run (T10 load watch, log only):
    // "self <vaddr>; <ip:port> in N/size last X ms out N/size last Y ms proxy Z s; ..." + the drop counters.
    std::string PairsLine() const;
    // EDEN_NX2_DUSK_ECHO_LOG=1 (log only): the self loops since the previous call, per (guest source port ->
    // destination port) with a size histogram; resets them. Empty counters without the env var.
    std::string EchoLoopsLine();

    struct State;

private:
    std::shared_ptr<State> s;
};

// Where the tunnel's log lines go (default: stderr, "[PeerTunnel] ...").
void SetPeerTunnelLog(std::function<void(const std::string&)> fn);

} // namespace Core::DuskHost
