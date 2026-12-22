// SPDX-License-Identifier: GPL-3.0-or-later
// NetShare: the ShareStore of the Host modules over the network (BETA_SERVER_PLAN.md step 2):
// EDEN_NX2_DUSK_SHARE=net://<host>:<port>/<room>, served by dusk-relay over one encrypted
// GameNetworkingSockets connection. Token: EDEN_NX2_DUSK_TOKEN. Self key: EDEN_NX2_DUSK_SELF_KEY.
//
// How the calls map:
//  - Reads (Read / Exists / List / Stamp / Age / QueueSize / QueueLook) come from a local MIRROR of
//    the room; no network round trip. The server pushes every change of every member, so the
//    mirror trails the server by one push (one-way delay).
//  - Writes (Replace / Write / Remove / MakeFolder / QueueBegin / Append) are checked against the
//    mirror with the server's own rules, applied to the mirror at once (optimistic), and sent; the
//    server orders them, gives each a version and a server time, and pushes them to the others.
//    The answer (true / false) is the mirror's; a write the server refuses later (a race with
//    another console) is rolled back in the mirror and logged. While the link is down, writes
//    fail (false / nothing) at once.
//  - Lock / Unlock are server round trips. A grant comes after every change the server took before
//    it, so the holder's mirror already has the previous holder's writes.
//  - NowMs = the server clock (ping exchanges; lowest round trip of the recent ones, smoothed,
//    never backwards). SystemMs stays this PC's clock.
// Lost link: reconnect with backoff, then a full snapshot replaces the mirror.
//
// No GNS header here (they define global names); everything GNS is in net_share.cpp.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/arm/dynarmic/dusk_share.h"

namespace Core::DuskHost {

struct NetShareOptions {
    std::string host;                 // name or IP of dusk-relay
    std::uint16_t port = 27020;
    std::string room = "default";
    std::string token;                // EDEN_NX2_DUSK_TOKEN
    std::string self_key;             // EDEN_NX2_DUSK_SELF_KEY (logged by the server only)
    int connect_wait_ms = 5000;       // the constructor waits this long for the first sync
    int send_rate_kbps = 1536;        // GNS send rate client -> server (fixed rate, see README)
    bool peer = false;                // ask for peer datagrams (EDEN_NX2_DUSK_PEER_RELAY=1, step 3)
    std::string peer_bind;            // a loopback instance address (EDEN_NX2_BIND_IP=127.x) for the server
    // Server authentication (EDEN_NX2_DUSK_SERVER_ID, e.g. str:dusk-relay): REQUIRED. The link is
    // used ONLY if GNS reports the server AUTHENTICATED (its cert chains to the root key compiled
    // into GNS) with exactly this non-IP identity; otherwise the connection is closed before the
    // hello so the player token and self key are never sent. Empty = fail closed.
    std::string server_id;
    // Opt-in direct path (DIRECT_DESIGN.md): EDEN_NX2_DUSK_DIRECT=1 (needs peer). Asks the relay with
    // "direct=1"; the relay offers a direct path to a peer only when both passes are opted in on the
    // server. Off = the hello and everything else exactly as without it.
    bool direct = false;
    std::uint16_t direct_port = 0;    // EDEN_NX2_DUSK_DIRECT_PORT: the direct socket's local port (0 = any)
    std::uint32_t direct_bind_ip = 0; // host order; 0 = any (tests: 127.0.0.1)
    int direct_punch_ms = 5000;       // give up punching after this (then the relay; retries later)
    int direct_dead_ms = 5000;        // an up path silent this long -> back on the relay
    int direct_retry_ms = 30000;      // first retry after a failure
    bool test_direct_block_out = false; // tests: the direct path loses everything this client sends
    // Home-network candidates (SAME_HOUSE_DESIGN.md C): with `direct`, the hello also says "lan=1" and the
    // direct socket's home-network address goes to the relay (DirectLocal), so two consoles behind one
    // public IP can be offered each other's (DirectOffer2). EDEN_NX2_DUSK_DIRECT_LAN=0 turns it off.
    bool direct_lan = true;
    std::uint16_t test_direct_fake_local_port = 0; // tests: report this port as the home-network address
    // Peer address by pass (SAME_HOUSE_DESIGN.md A.2 / A.4): EDEN_NX2_DUSK_CONSOLE set (non-empty) adds
    // "ident=pass" to the hello (with peer), so a relay with --peer-ident-pass derives this console's
    // virtual address from its pass, not its IP. Off = the hello exactly as without it.
    bool peer_ident_pass = false;
    // Host channel (SERVER_SPLIT_DESIGN.md 3, DUSK_THIN_CLIENT builds): the hello's info says
    // "host=1" so the server knows this client speaks the Host channel (types 20-39 / 120-139).
    // Off = the hello exactly as without it.
    bool host_channel = false;
    // Proximity voice (PROTOTYPE, plans/proximity_voice_PLAN.md; NOT RETAIL - the original had no voice
    // chat): EDEN_NX2_DUSK_VOICE=1 adds "voice=1" to the hello; voice frames (dusk_voice.h) go on lane 2.
    // Off = the hello and the lanes exactly as without it.
    bool voice = false;
    // ---- tests only ----
    long long test_clock_skew_ms = 0;  // added to this client's local time base
    double test_clock_drift_ppm = 0;   // and a drift of the local time base
    bool test_skip_hello = false;      // connect but never say hello (auth test)
};

struct NetShareStats {
    bool ready = false;                // linked and synced
    std::uint64_t bytes_out = 0, bytes_in = 0, msgs_out = 0, msgs_in = 0; // app level (GNS messages)
    std::uint64_t ops_sent = 0, ops_rejected = 0, pushes_in = 0, reconnects = 0, syncs = 0;
    std::uint64_t locks_granted = 0, locks_denied = 0;
    double best_rtt_ms = 0;            // of the clock samples in use
    double clock_offset_ms = 0;        // server clock minus the local time base
    int gns_ping_ms = -1;              // GNS's own estimate
    float wire_out_Bps = 0, wire_in_Bps = 0; // GNS's estimate (packets, incl. overhead)
    int last_close_reason = 0;         // GNS end reason of the last close (1000 + CloseReason)
    std::string last_close_text;
    // server authentication: what GNS said about the last connected link
    bool server_authenticated = false;
    std::string server_identity;       // GNS's remote identity (ip:... for an unauthenticated server)
    std::uint64_t server_refused = 0;  // links closed because the server failed the server_id check
    // peer datagrams (step 3)
    std::uint64_t peer_out = 0, peer_out_bytes = 0, peer_in = 0, peer_in_bytes = 0;
    std::uint64_t peer_drop_down = 0, peer_drop_size = 0, peer_drop_send = 0;
    // opt-in direct path (DIRECT_DESIGN.md); all 0 when it is off
    bool direct_on = false;            // a rendezvous key came: the direct socket exists
    bool direct_rendezvous_ok = false; // the relay answered a probe
    std::uint16_t direct_local_port = 0;
    std::uint64_t direct_offers = 0, direct_stops = 0, direct_ups = 0, direct_punch_failed = 0, direct_downs = 0;
    std::uint64_t direct_gave_up = 0;
    std::uint64_t direct_out = 0, direct_out_bytes = 0, direct_in = 0, direct_in_bytes = 0;
    std::uint64_t direct_bad = 0, direct_replays = 0, direct_unknown_pair = 0;
    int direct_pairs = 0, direct_pairs_up = 0, direct_rtt_ms = -1;
    // home-network candidates (SAME_HOUSE_DESIGN.md C)
    std::uint64_t direct_offers_local = 0; // offers with the peer's home-network address (DirectOffer2)
    std::uint64_t direct_ups_local = 0;    // pairs up on / moved to the home-network address
    std::uint64_t direct_locals_sent = 0;  // DirectLocal messages sent
    int direct_pairs_local = 0;            // up pairs on the home network now
    // proximity voice (PROTOTYPE)
    std::uint64_t voice_out = 0, voice_out_bytes = 0, voice_in = 0, voice_in_bytes = 0, voice_drop = 0;
};

// Peer datagrams (step 3): what the server said (self 0 = none: link not up yet, the server has no
// peer relay, or it was not asked for).
struct NetSharePeer {
    std::uint32_t self = 0;            // own virtual address, host byte order
    std::uint32_t net = 0;             // the virtual network
    int bits = 0;
};
using PeerReceiver = std::function<void(std::uint32_t src, std::uint16_t src_port, std::uint16_t dst_port,
                                        std::string_view data)>;

// Host channel (SERVER_SPLIT_DESIGN.md 3; the thin client, dusk_client.h): logical messages of
// types 20-39 / 120-139 on lane 0, reliable + ordered, in the same frames as the share traffic.
// Every function is called on the network thread, outside the store's mutex, and must not block
// or call into the store. Without a channel set, nothing changes (a Host-channel message from the
// server is then an unknown message, as before).
struct NetShareHostChannel {
    std::function<void(bool ready)> on_link;              // the link became ready (synced) / went down
    std::function<void(std::string_view message)> on_message; // one Host-channel message from the server
    // Called about once a millisecond: the messages to send now, in order (second = more of a
    // batch follows at once: may share a packet with the next). Sent only while the link is ready.
    std::function<void(std::vector<std::pair<std::string, bool>>& out)> pump;
};

class NetShare final : public ShareStore {
public:
    // `where` = the EDEN_NX2_DUSK_SHARE value (log text). Waits up to connect_wait_ms for the link.
    NetShare(const NetShareOptions& options, std::string where);
    ~NetShare() override;
    NetShare(const NetShare&) = delete;
    NetShare& operator=(const NetShare&) = delete;

    NetShare* AsNetShare() override { return this; }
    const char* Where() const override;
    std::string Describe(const std::string& name) const override;
    long long NowMs() override;

    bool Exists(const std::string& name) override;
    std::optional<std::string> Read(const std::string& name, ShareMode mode) override;
    bool Replace(const std::string& name, std::string_view data, const std::string& tmp,
                 const ShareReplace& how = {}) override;
    void Write(const std::string& name, std::string_view data, ShareMode mode) override;
    bool Remove(const std::string& name) override;
    void MakeFolder(const std::string& folder) override;
    std::vector<std::string> List(const std::string& folder) override;
    std::optional<long long> Stamp(const std::string& name) override;
    std::optional<std::chrono::nanoseconds> Age(const std::string& name) override;

    std::unique_ptr<ShareQueue> QueueBegin(const std::string& name, std::string_view head) override;
    std::optional<std::uint64_t> QueueSize(const std::string& name) override;
    bool QueueLook(const std::string& name, std::size_t head_len,
                   const std::function<std::optional<std::uint64_t>(std::string_view head)>& from,
                   std::string& tail) override;

    bool Lock(const std::string& name, long long wait_ms, long long stale_ms) override;
    void Unlock(const std::string& name) override;

    // ---- extra ----
    bool Ready() const;                 // linked and synced now
    bool WaitReady(int timeout_ms);
    NetShareStats Stats() const;
    // The local time base NowMs is built on (steady clock + the test skew), ms.
    long long LocalMs() const;

    // ---- peer datagrams (step 3, PEER_DESIGN.md) ----
    NetSharePeer Peer() const;
    // One datagram to the room member with virtual address dst: unreliable, GNS lane 1 (sent before
    // share traffic). False = not sent (link down, no peer relay, over DuskPeer::kMaxPayload).
    // With an UP direct path to dst (opt-in, DIRECT_DESIGN.md) it goes there instead of the relay.
    bool PeerSend(std::uint32_t dst, std::uint16_t src_port, std::uint16_t dst_port, std::string_view data);
    // Called on the network thread for each datagram from a member (src = its virtual address as this
    // console must see it), outside the store's mutex. Must not block. nullptr = none.
    void SetPeerReceiver(PeerReceiver fn);

    // ---- proximity voice (PROTOTYPE, NOT RETAIL) ----
    // One voice frame (dusk_voice.h, first byte kFrameVoice) on lane 2. The caller sends audio only after
    // the relay's Config frame came. False = not sent (voice not asked, link down).
    bool VoiceSend(std::string_view frame, bool reliable);
    // Called on the network thread for each voice frame from the relay, outside the store's mutex.
    void SetVoiceReceiver(std::function<void(std::string_view frame)> fn);

    // ---- Host channel (SERVER_SPLIT_DESIGN.md 3) ----
    void SetHostChannel(NetShareHostChannel channel);

    // ---- tests ----
    // Called on the network thread right after a push from another console was applied to the
    // mirror (kind = DuskWire::OpKind, data = the pushed bytes). Must not call into this store.
    void SetPushObserver(std::function<void(int kind, const std::string& name, std::string_view data)> fn);
    void DebugDropLink();                                   // closes the link (it reconnects)
    bool DebugSendRaw(std::string_view logical_message);    // sent as is (fragmented as needed)
    void DebugDirectBlock(bool out, bool in);               // the direct path loses datagrams (DirectPath::TestBlock)

    struct Impl;

private:
    std::shared_ptr<Impl> impl;
};

// "net://host[:port][/room]" (host may be [v6]); false + *error on a bad spec.
bool ParseNetSpec(const char* spec, NetShareOptions& out, std::string* error);
// The store for EDEN_NX2_DUSK_SHARE=net://...: options from the spec + the environment
// (EDEN_NX2_DUSK_TOKEN, EDEN_NX2_DUSK_SELF_KEY, EDEN_NX2_DUSK_NET_WAIT_MS,
// EDEN_NX2_DUSK_NET_RATE_KBPS, EDEN_NX2_DUSK_PEER_RELAY=1 + a loopback EDEN_NX2_BIND_IP,
// EDEN_NX2_DUSK_SERVER_ID = required server identity, e.g. str:dusk-relay,
// EDEN_NX2_DUSK_DIRECT=1 + optional EDEN_NX2_DUSK_DIRECT_PORT = the opt-in direct path,
// EDEN_NX2_DUSK_DIRECT_LAN=0 = no home-network candidates, EDEN_NX2_DUSK_CONSOLE set = peer address by pass).
// nullptr (logged) for a bad spec.
std::unique_ptr<ShareStore> MakeNetShare(const char* spec);
// Where NetShare's log lines go (default: stderr, "[NetShare] ...").
void SetNetShareLog(std::function<void(const std::string&)> fn);
// Cleanly stops the shared GNS runtime thread before DLL unload (lichii_plugin_shutdown).
void ShutdownNetShare();

} // namespace Core::DuskHost
