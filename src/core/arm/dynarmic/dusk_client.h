// SPDX-License-Identifier: GPL-3.0-or-later
// The thin client (SERVER_SPLIT_DESIGN.md 2.1, phase 2): the Host hooks of a DUSK_THIN_CLIENT
// build hold NO rules, tables or feature logic. They only
//   (1) forward the game's messages to the Host (and poll notices) to dusk-hostd,
//   (2) hand the replies the server queued (DuskWire::Host::ReplyBook) when they are due,
//   (3) apply the server's TypePolicy (forward / skip the game's send / sink an empty poll /
//       report member sends / which views to attach),
//   (4) attach the fixed views V1..V13 (dusk_views.h) when the policy or a ViewAsk asks,
//   (5) send Handed acks, batched once per frame.
//
// This header is the transport-free logic (pure; tested by C:\dusk\tests\dusk_client_test.cpp).
// The emulator glue (dusk_client.cpp) calls the On* hook functions from the game threads with a
// view reader, and the Net* functions from NetShare's network thread (net_share.h HostChannel).
//
// Never waits on the network: the hook functions touch only this object (one mutex, held for
// a map lookup or a copy); every message goes into an outbox the network thread drains (Pump).
//
// Link and resume (SERVER_SPLIT_DESIGN.md 3.4):
//  - each new link (NetLink(true)) sends HostHello first, with the last ReplyQueue id taken and
//    the last GameMsg seq the server acked; nothing else leaves until the HostWelcome;
//  - Welcome Ok: every GameMsg not acked yet is sent again (the server drops seq <= its last),
//    then the outbox; HostAck drops the acked ones; the book drops resent reply ids by itself;
//  - Welcome Ok with resume_reply_id 0 while this client holds a higher reply id = a server that
//    lost the session (restart): the book is emptied and restarts its ids, unacked GameMsgs are
//    dropped (logged);
//  - Welcome refused: logged with the server's reason; nothing more is sent on that link;
//  - a GameMsg left unacked while the link is down for keep_unacked_ms (60 s; 2026-11-20: a server restart replays the match, ~1 s per match minute) = the console is
//    out of the match (a retail disconnect): queues, asks and unsent messages are dropped
//    (logged) until the game's next join 0x32.
//
// Path of a forwarded message (DuskWire::Host::Path):
//  - Direct = the game's send to the Host entry. The send function 0x1cd79d0 passes on to the
//    per-member send 0x1cd7340 with the same message: that second pass is NOT forwarded again
//    (same thread, same type / data / size, right after).
//  - HostMember = a per-member send to the Host entry that did not come from 0x1cd79d0 and is no
//    send-to-all copy (E848: the game re-sent its join 0x32 that way 2 s later). The server runs only
//    the member-path code for it, as the in-emulator Host did; it is never a join.
//  - Fanout = a Host copy of the send-to-all loop 0x1cd7c80; Broadcast = 0x1cd8014.
//  - Member = a send to a MEMBER entry (not the Host), only for ReportMemberSend types.
// Flags:
//  - Forward: send it as GameMsg (with the policy's send views).
//  - SkipTransport: the game's own send to the HOST entry does not run: on 0x1cd79d0 the whole
//    function is skipped (as "hostlink sink"); on a per-member send to the Host entry the send is
//    skipped (as "drop"). The broadcast 0x1cd8014 is never skipped. It says NOTHING about sends to
//    member entries (client build 2, E849 / owner 2026-11-20: until then a SkipTransport type's member
//    sends - the movement streams of the drop list - went up to the server as RelayOut).
//  - A send to a MEMBER entry runs as the game sent it (its own P2P path) unless the type has
//    RelayMember: it goes to the server as RelayOut and the game's send is skipped (as "relay"), or
//    MuteMember: the game's send is skipped and nothing is sent (as "mute").
//  - SinkPoll: a Host poll with no due reply returns size 0 (as "hostlink sink") instead of
//    running the game's receive.
//  - ReportMemberSend: a send of the type to a member entry also goes to the server (Path Member).
// Before the first TypePolicy: Forward on Direct / Fanout / Broadcast, nothing else.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dusk_wire.h"

namespace DuskClient {

using namespace DuskWire::Host;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

constexpr u8 kJoinType = 0x32;              // the game's join request (dusk_host.cpp MatchJoinType)
constexpr long long kRepollGapMs = 5000;    // dusk_host.cpp RepollGap
constexpr long long kHandedBatchMs = 33;    // a batch older than two frames goes out without a frame
constexpr std::size_t kMaxRelayIn = 4096;   // RelayIn messages held for the game's member polls
constexpr std::size_t kMaxViewAsks = 32;    // max concurrent server ViewAsk entries
constexpr u32 kMinViewAskIntervalMs = 250;  // minimum repeat interval for periodic ViewAsk
constexpr long long kViewAskTtlMs = 300000; // stale one-shot ViewAsk expiration (5 minutes)
constexpr long long kRepeatingViewAskTtlMs = 7200000; // safety ceiling for repeating match-scoped ViewAsk (2 hours; cleared on MatchEnd)
constexpr std::size_t kMaxInflight = 4096;  // max unacked GameMsgs kept in inflight
constexpr std::size_t kMaxHostServerMsgBytes = 128 * 1024; // cap raw server -> client Host-channel message size

// The views of a mask, read now (game thread). An empty function reads nothing.
using ViewFn = std::function<Readings(u32 mask)>;

struct Config {
    std::string token;            // EDEN_NX2_DUSK_TOKEN (the pass)
    std::uint32_t client_build = 0;
    std::string client_id;        // build id text
    std::string game_build;       // dusk_host.h MainBuildId
    std::string self_key;         // EDEN_NX2_DUSK_SELF_KEY
    std::string ticket;           // EDEN_NX2_DUSK_MATCH_TICKET (front door; empty = not known)
    std::function<long long()> server_ms; // the due-time clock (NetShare::NowMs)
    std::function<long long()> local_ms;  // client_ms (NetShare::LocalMs)
    long long keep_unacked_ms = 60000;
    std::size_t max_outbox = 8192;
    std::size_t max_inflight = kMaxInflight;
    std::function<void(const std::string&)> log; // may be empty
};

struct Outgoing {
    std::string msg;  // one logical Host-channel message
    bool more = false; // more of a batch follows at once (the transport may coalesce)
};

struct Stats {
    std::uint64_t game_msgs = 0, polls_seen = 0, handed = 0, handed_batches = 0, view_reports = 0;
    std::uint64_t relay_out = 0, relay_in = 0, relay_handed = 0, relay_dropped = 0;
    std::uint64_t replies_queued = 0, replies_dropped = 0, retimes = 0, retracts = 0;
    std::uint64_t skipped_sends = 0, sunk_polls = 0, resent = 0, outbox_dropped = 0, muted_sends = 0;
    std::uint64_t hellos = 0, welcomes = 0, refusals = 0, errors = 0, bad_msgs = 0, lost_match = 0;
    std::uint64_t policies = 0;
};

class Client {
public:
    explicit Client(Config c) : cfg{std::move(c)} {
        if (!cfg.server_ms) cfg.server_ms = [] { return 0LL; };
        if (!cfg.local_ms) cfg.local_ms = [] { return 0LL; };
    }

    // ================================================================ hook side (game threads)
    struct SendDecision {
        bool skip = false;      // do not run the game's own send (see the header comment)
    };

    // A send to the Host entry: 0x1cd79d0 (Direct) or the broadcast 0x1cd8014 (Broadcast).
    SendDecision OnHostSend(Path path, u8 type, u32 lr, std::string_view payload, const ViewFn& read) {
        std::scoped_lock lk{mu};
        const u8 f = FlagsLocked(type, path);
        if (type == kJoinType && path == Path::Direct) JoinLocked(read);
        if (f & Forward) ForwardLocked(path, type, lr, payload, SendViewsLocked(type), read);
        SendDecision d;
        d.skip = path == Path::Direct && (f & SkipTransport);
        if (d.skip) ++st.skipped_sends;
        return d;
    }
    // The per-member send 0x1cd7340 to the Host entry. continuation = it is the pass of a
    // 0x1cd79d0 send this client already forwarded (the glue's same-thread check).
    SendDecision OnHostMemberSend(bool fanout, bool continuation, u8 type, u32 lr, std::string_view payload,
                                  const ViewFn& read) {
        std::scoped_lock lk{mu};
        const Path path = fanout ? Path::Fanout : Path::HostMember;
        const u8 f = FlagsLocked(type, path);
        if (!continuation) {
            // only the send hook 0x1cd79d0's 0x32 is the game's join (E848: a lone per-member 0x32 is
            // the game's retry, not a new match)
            const bool pre_policy_member = !policy_set && !fanout; // before a policy: not forwarded
            if ((f & Forward) && !pre_policy_member) {
                ForwardLocked(path, type, lr, payload, SendViewsLocked(type), read);
            }
        }
        SendDecision d;
        d.skip = (f & SkipTransport) != 0;
        if (d.skip) ++st.skipped_sends;
        return d;
    }
    // A send to a member entry (not the Host).
    SendDecision OnMemberSend(u64 to_key, u8 type, u32 lr, std::string_view payload, const ViewFn& read) {
        std::scoped_lock lk{mu};
        const u8 f = FlagsLocked(type, Path::Member);
        if (f & ReportMemberSend) ForwardLocked(Path::Member, type, lr, payload, SendViewsLocked(type), read);
        SendDecision d;
        if (f & MuteMember) {
            d.skip = true;
            ++st.muted_sends;
            ++st.skipped_sends;
            return d;
        }
        if ((f & RelayMember) && payload.size() <= kMaxGamePayload) {
            RelayOut r{to_key, type, std::string{payload}};
            PushLocked(Encode(Message{std::move(r)}));
            ++st.relay_out;
            d.skip = true;
            ++st.skipped_sends;
        }
        return d;
    }

    struct PollAnswer {
        bool handed = false;    // write `data` (at most max bytes; the glue writes min(size, max))
        bool sink = false;      // no reply: return size 0 without the game's receive
        std::string data;
        std::uint32_t id = 0;
        bool repeat = false;    // a sticky reply handed again (no Handed is sent for it)
        int poll_note = 0;      // 1 = first poll of the type, 2 = again after a gap (PollSeen sent)
        long long gap_ms = 0;
    };
    // A poll of the Host entry for `type` (max = the game's buffer). Never waits.
    PollAnswer OnHostPoll(u8 type, std::uint32_t max, const ViewFn& read) {
        std::scoped_lock lk{mu};
        const long long local = cfg.local_ms();
        PollAnswer a;
        a.poll_note = NotePollLocked(type, local, a.gap_ms);
        ServiceLocked(local, read);
        auto e = book.Take(type, cfg.server_ms());
        if (!e) {
            a.sink = (FlagsLocked(type, Path::Direct) & SinkPoll) != 0;
            if (a.sink) ++st.sunk_polls;
            return a;
        }
        a.handed = true;
        a.id = e->id;
        a.data = std::move(e->data);
        const std::uint32_t written = static_cast<std::uint32_t>(std::min<std::size_t>(a.data.size(), max));
        if (e->flags & Sticky) {
            if (sticky_handed.size() >= kMaxQueued && sticky_handed.count(e->id) == 0) {
                sticky_handed.erase(sticky_handed.begin());
            }
            a.repeat = !sticky_handed.insert(e->id).second;
        }
        if (!a.repeat) {
            Handed h;
            h.reply_id = e->id;
            h.type = type;
            h.written = written;
            h.client_ms = local;
            const u32 mask = policy_set ? handed_views[type] : 0;
            if (mask && read) h.readings = read(mask);
            if (handed_batch.size() < cfg.max_outbox) {
                if (handed_batch.empty()) handed_batch_since = local;
                handed_batch.push_back(Encode(Message{std::move(h)}));
                ++st.handed;
            }
        }
        return a;
    }
    // A poll of a member entry: a RelayIn message from that console, if one is held.
    std::optional<std::string> OnMemberPoll(u64 from_key, u8 type, std::uint32_t max) {
        std::scoped_lock lk{mu};
        auto it = relay_in.find({from_key, type});
        if (it == relay_in.end()) return std::nullopt;
        auto& q = it->second;
        while (!q.empty() && q.front().size() > max) { // as Session::RelayIn: too big for this poll
            q.pop_front();
            --relay_in_count;
            ++st.relay_dropped;
        }
        if (q.empty()) {
            relay_in.erase(it);
            return std::nullopt;
        }
        std::string m = std::move(q.front());
        q.pop_front();
        --relay_in_count;
        if (q.empty()) relay_in.erase(it);
        ++st.relay_handed;
        return m;
    }
    // Once per frame (the stage task update hook): timed views, and the Handed batch goes out.
    void OnFrame(const ViewFn& read) {
        std::scoped_lock lk{mu};
        const long long local = cfg.local_ms();
        ServiceLocked(local, read);
        FlushHandedLocked();
    }
    // The game is going away (best effort: the network thread may or may not send it).
    void OnLeave(u8 reason) {
        std::scoped_lock lk{mu};
        FlushHandedLocked();
        PushLocked(Encode(Message{MatchLeave{reason, cfg.local_ms()}}));
    }

    // ================================================================ network side
    void NetLink(bool up) {
        std::scoped_lock lk{mu};
        if (!up) {
            link = Link::Down;
            down_since = cfg.local_ms();
            // every GameMsg in flight is unacked: it goes again after the next Welcome
            for (auto& g : inflight) g.sent = false;
            Log("Host channel: link down (" + std::to_string(inflight.size()) + " messages unacked)");
            return;
        }
        link = Link::HelloSent;
        Hello h;
        h.token = cfg.token;
        h.client_build = cfg.client_build;
        h.client_id = cfg.client_id;
        h.game_build = cfg.game_build;
        h.self_key = cfg.self_key;
        h.resume_reply_id = book.LastId();
        h.resume_seq = acked_seq;
        hello = Encode(Message{std::move(h)});
        hello_due = true;
        ++st.hellos;
    }
    void NetMessage(std::string_view raw) {
        if (raw.empty() || raw.size() > kMaxHostServerMsgBytes ||
            !DuskWire::Host::IsServerType(static_cast<u8>(raw[0]))) {
            std::scoped_lock lk{mu};
            ++st.bad_msgs;
            Log("Host channel: rejected non-server or oversized message (dropped)");
            return;
        }
        Message m;
        if (Decode(raw, m) != Status::Ok) {
            std::scoped_lock lk{mu};
            ++st.bad_msgs;
            Log("Host channel: a message from the server could not be read (dropped)");
            return;
        }
        std::scoped_lock lk{mu};
        std::visit([this](auto& x) { OnServer(x); }, m);
    }
    // Messages to send now (network thread). Hello first; nothing else before the Welcome.
    void Pump(std::vector<Outgoing>& out) {
        std::scoped_lock lk{mu};
        const long long local = cfg.local_ms();
        if (!handed_batch.empty() && local - handed_batch_since >= kHandedBatchMs) FlushHandedLocked();
        ExpireLocked(local);
        if (link == Link::HelloSent && hello_due) {
            out.push_back({hello, false});
            hello_due = false;
        }
        if (link != Link::Ready) return;
        // unacked GameMsgs first (a resume), then the outbox in order
        for (auto& g : inflight) {
            if (!g.sent) {
                out.push_back({g.msg, true});
                g.sent = true;
                ++st.resent;
            }
        }
        while (!outbox.empty()) {
            Entry e = std::move(outbox.front());
            outbox.pop_front();
            if (e.seq != 0) {
                while (!inflight.empty() &&
                       (inflight.size() >= cfg.max_inflight ||
                        (cfg.keep_unacked_ms > 0 && local - inflight.front().at > cfg.keep_unacked_ms))) {
                    inflight.pop_front();
                    ++st.outbox_dropped;
                }
                inflight.push_back(Flight{e.seq, e.at, e.msg, true});
            }
            out.push_back({std::move(e.msg), e.batch_more});
        }
        if (!out.empty()) out.back().more = false;
    }

    // ================================================================ tests / log
    Stats GetStats() const {
        std::scoped_lock lk{mu};
        return st;
    }
    bool Welcomed() const {
        std::scoped_lock lk{mu};
        return link == Link::Ready;
    }
    bool Refused() const {
        std::scoped_lock lk{mu};
        return link == Link::Refused;
    }
    std::size_t Queued() const {
        std::scoped_lock lk{mu};
        return book.Size();
    }
    std::size_t Unacked() const {
        std::scoped_lock lk{mu};
        std::size_t n = inflight.size();
        for (const Entry& e : outbox) n += e.seq != 0 ? 1 : 0;
        return n;
    }
    std::uint32_t PolicyGeneration() const {
        std::scoped_lock lk{mu};
        return policy_set ? policy.generation : 0;
    }
    std::uint8_t FlagsFor(u8 type, Path path) const {
        std::scoped_lock lk{mu};
        return FlagsLocked(type, path);
    }

private:
    enum class Link { Down, HelloSent, Ready, Refused };
    struct Entry {
        std::uint32_t seq = 0;   // GameMsg seq (0 = not a GameMsg)
        long long at = 0;        // local ms when made
        std::string msg;
        bool batch_more = false;
    };
    struct Flight {
        std::uint32_t seq;
        long long at;
        std::string msg;
        bool sent;
    };
    struct Ask {
        u32 views = 0, every_ms = 0;
        long long next = 0;
        long long expires = 0;
    };

    void Log(const std::string& s) const {
        if (cfg.log) cfg.log(s);
    }

    // ---- policy
    u8 FlagsLocked(u8 type, Path path) const {
        if (!policy_set) return path == Path::Member ? 0 : Forward;
        return flags[type];
    }
    u32 SendViewsLocked(u8 type) const { return policy_set ? send_views[type] : 0; }

    // ---- outgoing
    void PushLocked(std::string msg, std::uint32_t seq = 0, bool batch_more = false) {
        if (lost) return; // out of the match until the next join
        if (outbox.size() >= cfg.max_outbox) {
            ++st.outbox_dropped;
            if (st.outbox_dropped == 1 || st.outbox_dropped % 1000 == 0) {
                Log("Host channel: outbox full (" + std::to_string(st.outbox_dropped) + " messages dropped)");
            }
            return;
        }
        outbox.push_back(Entry{seq, cfg.local_ms(), std::move(msg), batch_more});
    }
    void ForwardLocked(Path path, u8 type, u32 lr, std::string_view payload, u32 views, const ViewFn& read) {
        if (payload.size() > kMaxGamePayload) payload = payload.substr(0, kMaxGamePayload);
        GameMsg g;
        g.seq = ++next_seq;
        g.type = type;
        g.path = path;
        g.lr = lr;
        g.client_ms = cfg.local_ms();
        g.payload = std::string{payload};
        if (views && read) g.readings = read(views);
        std::string enc;
        if (!Encode(Message{std::move(g)}, enc)) { // readings over their limits: without them
            GameMsg bare{next_seq, type, path, lr, cfg.local_ms(), std::string{payload}, {}};
            enc = Encode(Message{std::move(bare)});
        }
        PushLocked(std::move(enc), next_seq);
        ++st.game_msgs;
    }
    void FlushHandedLocked() {
        if (handed_batch.empty()) return;
        for (std::size_t i = 0; i < handed_batch.size(); ++i) {
            PushLocked(std::move(handed_batch[i]), 0, i + 1 < handed_batch.size());
        }
        handed_batch.clear();
        ++st.handed_batches;
    }
    int NotePollLocked(u8 type, long long local, long long& gap) {
        auto [it, first] = polls.try_emplace(type, local);
        gap = local - it->second;
        it->second = local;
        if (first || gap >= kRepollGapMs) {
            PushLocked(Encode(Message{PollSeen{type, first ? PollKind::First : PollKind::AgainAfterGap, local}}));
            ++st.polls_seen;
            return first ? 1 : 2;
        }
        return 0;
    }
    // timed views (ViewAsk)
    void ServiceLocked(long long local, const ViewFn& read) {
        for (auto it = asks.begin(); it != asks.end();) {
            Ask& a = it->second;
            if (a.expires > 0 && local >= a.expires) {
                it = asks.erase(it);
                continue;
            }
            if (local < a.next) {
                ++it;
                continue;
            }
            ViewReport r;
            r.ask_id = it->first;
            r.client_ms = local;
            if (read) r.readings = read(a.views);
            std::string enc;
            if (!Encode(Message{std::move(r)}, enc)) enc = Encode(Message{ViewReport{it->first, local, {}}});
            PushLocked(std::move(enc));
            ++st.view_reports;
            if (a.every_ms == 0) {
                it = asks.erase(it);
            } else {
                a.next = local + std::max<u32>(a.every_ms, kMinViewAskIntervalMs);
                ++it;
            }
        }
    }
    void ExpireLocked(long long local) {
        for (auto it = asks.begin(); it != asks.end();) {
            if (it->second.expires > 0 && local >= it->second.expires) it = asks.erase(it);
            else ++it;
        }
        if (link == Link::Ready) {
            while (!inflight.empty() &&
                   (inflight.size() > cfg.max_inflight ||
                    (cfg.keep_unacked_ms > 0 && local - inflight.front().at > cfg.keep_unacked_ms))) {
                inflight.pop_front();
                ++st.outbox_dropped;
            }
            return;
        }
        if (lost) return;
        long long oldest = -1;
        if (!inflight.empty()) oldest = inflight.front().at;
        for (const Entry& e : outbox) {
            if (e.seq != 0) {
                oldest = oldest < 0 ? e.at : std::min(oldest, e.at);
                break;
            }
        }
        if (oldest < 0) return;
        const long long since = std::max(oldest, down_since); // unacked AND no link for that long
        if (local - since <= cfg.keep_unacked_ms) return;
        LoseMatchLocked("no server link for " + std::to_string(local - since) + " ms");
    }
    void LoseMatchLocked(const std::string& why) {
        Log("Host channel: this console is OUT OF THE MATCH (" + why + "): " + std::to_string(Unacked_()) +
            " unacked messages, " + std::to_string(book.Size()) + " queued replies dropped until the next join");
        inflight.clear();
        outbox.clear();
        handed_batch.clear();
        book.Clear();
        relay_in.clear();
        relay_in_count = 0;
        asks.clear();
        sticky_handed.clear();
        lost = true;
        ++st.lost_match;
    }
    std::size_t Unacked_() const {
        std::size_t n = inflight.size();
        for (const Entry& e : outbox) n += e.seq != 0 ? 1 : 0;
        return n;
    }
    void JoinLocked(const ViewFn& read) {
        // the game's join request 0x32: a new match (as Session::ResetMatch on a second 0x32)
        if (joined || lost) {
            book.Clear();
            relay_in.clear();
            relay_in_count = 0;
            asks.clear();
            sticky_handed.clear();
            handed_batch.clear();
        }
        lost = false;
        joined = true;
        MatchJoin j;
        j.ticket = cfg.ticket;
        j.client_ms = cfg.local_ms();
        if (read) {
            const Readings r = read(1u << 4); // V4 own player: the id at +0xd0
            if (!r.empty() && r[0].status == ReadStatus::Ok && r[0].data.size() >= 5 && (r[0].data[0] & 8)) {
                std::uint32_t id = 0;
                for (int i = 0; i < 4; ++i) id |= static_cast<std::uint32_t>(static_cast<u8>(r[0].data[1 + i])) << (8 * i);
                j.player_id = id;
            }
        }
        PushLocked(Encode(Message{std::move(j)}));
    }

    // ---- server messages (mu held)
    void OnServer(Welcome& w) {
        if (w.status != WelcomeStatus::Ok) {
            link = Link::Refused;
            ++st.refusals;
            Log("Host channel: the server REFUSED this client (status " + std::to_string(static_cast<int>(w.status)) +
                ", needs client build >= " + std::to_string(w.min_client_build) + "): " + w.reason);
            return;
        }
        if (link != Link::HelloSent) {
            ++st.bad_msgs;
            return;
        }
        if (w.resume_reply_id == 0 && book.LastId() != 0) {
            Log("Host channel: the server has no session of this client any more (resume 0, last reply id " +
                std::to_string(book.LastId()) + "): queued replies and " + std::to_string(inflight.size()) +
                " unacked messages dropped");
            book = ReplyBook{};
            inflight.clear();
            sticky_handed.clear();
            acked_seq = 0;
        }
        link = Link::Ready;
        ++st.welcomes;
        Log("Host channel: welcome (server protocol " + std::to_string(w.version) + ", resume after reply " +
            std::to_string(w.resume_reply_id) + ")");
    }
    void OnServer(TypePolicy& p) {
        if (link != Link::Ready) {
            ++st.bad_msgs;
            return;
        }
        policy = std::move(p);
        policy_set = true;
        flags.fill(policy.default_flags);
        send_views.fill(0);
        handed_views.fill(0);
        for (const PolicyEntry& e : policy.entries) {
            flags[e.type] = e.flags;
            send_views[e.type] = e.send_views;
            handed_views[e.type] = e.handed_views;
        }
        ++st.policies;
        Log("Host channel: type policy " + std::to_string(policy.generation) + " (" +
            std::to_string(policy.entries.size()) + " types)");
    }
    void OnServer(ReplyQueue& r) {
        if (link != Link::Ready) {
            ++st.bad_msgs;
            return;
        }
        if (lost) {
            ++st.replies_dropped;
            return;
        }
        if (book.Add(r)) {
            ++st.replies_queued;
        } else {
            ++st.replies_dropped;
        }
    }
    void OnServer(ReplyRetime& r) {
        if (link != Link::Ready) {
            ++st.bad_msgs;
            return;
        }
        if (book.Retime(r.id, r.due_ms)) ++st.retimes;
    }
    void OnServer(ReplyRetract& r) {
        if (link != Link::Ready) {
            ++st.bad_msgs;
            return;
        }
        if (book.Retract(r.id)) ++st.retracts;
        sticky_handed.erase(r.id);
    }
    void OnServer(ViewAsk& a) {
        if (link != Link::Ready) {
            ++st.bad_msgs;
            return;
        }
        if (a.views == 0) {
            asks.erase(a.ask_id);
            return;
        }
        if (asks.find(a.ask_id) == asks.end() && asks.size() >= kMaxViewAsks) {
            ++st.bad_msgs;
            return;
        }
        const u32 every = a.every_ms == 0 ? 0 : std::max<u32>(a.every_ms, kMinViewAskIntervalMs);
        const long long ttl = every == 0 ? kViewAskTtlMs : kRepeatingViewAskTtlMs;
        asks[a.ask_id] = Ask{a.views, every, 0, cfg.local_ms() + ttl};
    }
    void OnServer(MatchEnd&) {
        if (link != Link::Ready) {
            ++st.bad_msgs;
            return;
        }
        book.Clear();
        relay_in.clear();
        relay_in_count = 0;
        asks.clear();
        sticky_handed.clear();
        Log("Host channel: match end from the server (queues cleared)");
    }
    void OnServer(Error& e) {
        ++st.errors;
        Log(std::string{"Host channel: server error "} + std::to_string(static_cast<int>(e.code)) +
            (e.fatal ? " (fatal)" : "") + " about " + std::to_string(e.ref) + ": " + e.text);
    }
    void OnServer(Ack& a) {
        if (link != Link::Ready) {
            ++st.bad_msgs;
            return;
        }
        if (a.seq > acked_seq) acked_seq = a.seq;
        while (!inflight.empty() && inflight.front().seq <= acked_seq) inflight.pop_front();
    }
    void OnServer(RelayIn& r) {
        if (link != Link::Ready) {
            ++st.bad_msgs;
            return;
        }
        if (lost || relay_in_count >= kMaxRelayIn) {
            ++st.relay_dropped;
            return;
        }
        relay_in[{r.from_key, r.type}].push_back(std::move(r.payload));
        ++relay_in_count;
        ++st.relay_in;
    }
    template <typename T>
    void OnServer(T&) { // a client -> server type from the server
        ++st.bad_msgs;
    }

    Config cfg;
    mutable std::mutex mu;
    Stats st;
    Link link = Link::Down;
    std::string hello;
    bool hello_due = false;
    std::uint32_t next_seq = 0, acked_seq = 0;
    std::deque<Entry> outbox;
    std::deque<Flight> inflight;
    std::vector<std::string> handed_batch;
    long long handed_batch_since = 0;
    ReplyBook book;
    std::set<std::uint32_t> sticky_handed; // sticky ids already acked by a Handed
    std::map<std::pair<u64, u8>, std::deque<std::string>> relay_in;
    std::size_t relay_in_count = 0;
    std::map<u8, long long> polls;
    std::map<std::uint32_t, Ask> asks;
    bool policy_set = false;
    TypePolicy policy;
    std::array<u8, 256> flags{};
    std::array<u32, 256> send_views{}, handed_views{};
    bool joined = false, lost = false;
    long long down_since = 0; // local ms of the last link loss (0 = never linked)
};

} // namespace DuskClient
