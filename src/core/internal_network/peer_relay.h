// SPDX-License-Identifier: GPL-3.0-or-later
// Peer relay (BETA_SERVER_PLAN.md step 3; dusk_relay/PEER_DESIGN.md): the game's console-to-console
// UDP (FSDP on 15500 to the address p2p_host_info names, libwebrtc ICE/QUIC to the peer's SDP host
// candidates) goes through dusk-relay instead of straight to the other player's IP.
//
// EDEN_NX2_DUSK_PEER_RELAY=1, only together with EDEN_NX2_DUSK_SHARE=net://... (the same encrypted
// dusk-relay link; the server needs --peer-secret). The peers are addressed in a virtual network
// (default 198.18.0.0/15, EDEN_NX2_DUSK_PEER_NET until the server names its own). The host socket
// layer (network.cpp) rewrites:
//   - a destination in the virtual network (SendTo, UDP Connect) -> the tunnel's local proxy
//   - a received source that is a proxy (RecvFrom, RecvMsg, GetPeerName) -> the virtual endpoint
//   - a bind to the own virtual address -> the address 0.0.0.0 would get; GetSockName reports it
// and the guest's own address (interface list, nifm) is the own virtual address.
// Off (the default): none of this runs; every function here is a no-op returning "not peer".
#pragma once

#include <optional>
#include <string>

#include "common/socket_types.h"

namespace Network::PeerRelay {

/// EDEN_NX2_DUSK_PEER_RELAY on and a net:// share (and a build with NetShare).
bool Enabled();
/// Creates the tunnel and links the share in the background (once). From NetworkInstance.
void Start();
/// Stops the background attach thread and the tunnel cleanly (called from plugin shutdown).
void Stop();
/// Records a guest UDP socket and its bound/local port (0 = ephemeral) for delivery filtering.
void NoteGuestSocket(u64 socket_id, u16 port);
/// Removes a closed guest UDP socket from the delivery filter.
void NoteGuestClose(u64 socket_id);
/// The console's own virtual address once the server gave it.
std::optional<IPv4Address> SelfAddress();
/// Enabled and the address is in the virtual network.
bool IsVirtual(const IPv4Address& ip);
/// A guest destination in the virtual network: rewritten to the local proxy. False: drop the
/// datagram (not linked yet); it is counted.
bool MapOutgoing(SockAddrIn& addr);
/// A received source: a proxy is rewritten to the virtual endpoint it stands for (the STUN answerer
/// to 127.0.0.1:<port>).
void MapIncoming(SockAddrIn& addr);
/// A guest destination 127.0.0.1:3478 / 3479 (the ICE servers the NPLN stub names): rewritten to the
/// tunnel's STUN answerer on the instance address. False: not a STUN destination, unchanged.
bool MapStun(SockAddrIn& addr);
/// The tunnel's per remote endpoint counters as one log text (T10 load watch); a short reason when off.
std::string PairsLine();
/// EDEN_NX2_DUSK_ECHO_LOG: the tunnel's self loops since the previous call (and resets them); a reason when off.
std::string EchoLoopsLine();

} // namespace Network::PeerRelay
