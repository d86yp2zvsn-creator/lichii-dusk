// SPDX-License-Identifier: GPL-3.0-or-later
// EDEN_NX2_BIND_IP decision (pure; stand-alone test dusk_bindip_test.cpp): which outgoing guest
// traffic is bound to the instance address.
//
// Several instances on one PC each take a loopback address (127.0.0.1 / .2 / .3), so their fixed
// guest ports (FSDP UDP 15500 ...) do not clash. A socket bound to a 127.x address cannot reach
// the internet or the LAN (connect / sendto fail with "invalid argument"), so with a LOOPBACK
// instance address only traffic that stays on this PC is bound to it; a socket that first
// connects / sends to any other destination goes out unbound (the host's normal route).
// A non-loopback instance address (a LAN address per instance) is used for every destination,
// as before.
#pragma once

#include <array>
#include <cstdint>

namespace Network::InstanceAddress {

using Addr = std::array<std::uint8_t, 4>;

constexpr bool IsLoopback(const Addr& ip) {
    return ip[0] == 127;
}

/// dest = the host-side destination after every rewrite (online redirect; a virtual peer is
/// already its local proxy, i.e. a loopback address). True: bind the unbound socket to the
/// instance address before it connects / sends.
constexpr bool ShouldUseInstanceAddress(const Addr& dest, const Addr& instance) {
    if (!IsLoopback(instance)) {
        return true; // a routable instance address: unchanged behaviour
    }
    if (dest == Addr{0, 0, 0, 0}) {
        return true; // "this host" (sendto 0.0.0.0 = local on Windows / Linux)
    }
    return IsLoopback(dest);
}

} // namespace Network::InstanceAddress
