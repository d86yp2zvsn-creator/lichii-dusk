// Party panel on the Host channel (PARTY_LOBBIES_PLAN, 2026-11-27). Shared by the thin client and the relay's host
// module (same file in both repos, like dusk_chat.h). Pure header, no emulator / GNS dependency.
//
// TEMPORARY / NOT RETAIL: the original Network Test had only 2-player Duo parties made through Switch friend
// invites. This side lane (party of up to 8 through a lobby code, leader picks Duo / Standard and who fills the
// empty seats) is ours; the game never sees any of it.
//
// Type numbers agreed with the text chat (chat owns 28, 29, 130-132; party owns 30 and 133). Own version byte
// (kPartyVersion); decoded here, never by DuskWire::Host::Decode. The server sends 133 only to clients whose
// HostHello client build is at least kPartyMinClientBuild.
//
// Every message:  u8 type | u8 pver | fields. Integers little-endian; str = u16 length + UTF-8 bytes.
//
//  client -> server
//   PartyCommand 30   u8 op (Op) | str arg (<= kMaxArgBytes)
//                     op 1 mode ("duo" / "std"), 2 fill ("closed" / "premades" / "fill"), 3 leader ("<name>"),
//                     4 pairs ("a+b c+d"), 5 refresh (""), 6 kick ("<name>"), 7 join / create lobby ("<code>"),
//                     8 leave lobby (""). Ops 1-4 and 6 are leader-only: the FRONT DOOR enforces that. 7 / 8 (owner
//                     2026-11-27 morning: lobby features in the game, the launcher is setup-only) work for anyone.
//  server -> client
//   PartyStatus  133  str party tag (8 hex, "" = not in a party) | u8 mode (Mode) | u8 fill (Fill) | u8 you_lead |
//                     str note (last result of THIS console's own command, "" none) | u8 n |
//                     n x (str name | u8 is_leader | u8 state (State))
//                     pver 2 (DUOPICK 2026-12-04) = the pver 1 fields, then u8 you (index of THIS console's own
//                     member row, kNoIndex = not listed) | n x u8 pick (index of the member that row picked as Duo
//                     partner, kNoIndex = none). Sent only to clients of build kDuoPickMinClientBuild+ (an older
//                     client's decoder refuses pver 2 and trailing bytes, so it keeps getting pver 1).
//
// DUOPICK (owner 2026-12-04, ours, NOT RETAIL: the original Network Test made Duo partners only through Switch friend
// invites; choosing a partner among the lobby members is close in spirit): any lobby member picks its own Duo
// partner with PartyCommand op 4 (Pairs) and the arg "pick <name or panel number>" / "pick off" / "pick" (show).
// Op 4 keeps the PartyCommand wire unchanged, so a relay without DUOPICK passes the command through; the front door
// tells "pick..." from the leader's "a+b c+d" (no '+'). Mutual picks become the pairs of the lobby's Duo launch.
//
// No pass, key, lobby code or address ever goes to a player: tags are 8 hex of a hash, names are chat names.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "dusk_chat.h"

namespace DuskParty {

constexpr std::uint8_t kPartyVersion = 1;
// PartyStatus with the Duo picks (DUOPICK, ours, NOT RETAIL). Commands stay pver 1.
constexpr std::uint8_t kPartyStatusVersion2 = 2;
// HostHello client build that knows the party types. 4 (not chat's 3): a chat-only client must never get a 133.
constexpr std::uint32_t kPartyMinClientBuild = 4;
// HostHello client build that decodes PartyStatus pver 2 (DUOPICK; thin client ClientBuild 6).
constexpr std::uint32_t kDuoPickMinClientBuild = 6;
constexpr std::uint8_t kNoIndex = 0xff;
// PartyCommand op 4 arg of a member's own Duo pick (DUOPICK): "pick <who>", "pick off", "pick"
constexpr std::string_view kPickWord = "pick";
constexpr std::size_t kMaxArgBytes = 64;
constexpr std::size_t kMaxTagBytes = 16;
constexpr std::size_t kMaxNoteBytes = 240;
constexpr std::size_t kMaxNameBytes = 64;
constexpr std::size_t kMaxMembers = 16;

enum class Type : std::uint8_t { Command = 30, Status = 133 };
constexpr bool IsClientPartyType(std::uint8_t t) { return t == 30; }
constexpr bool IsServerPartyType(std::uint8_t t) { return t == 133; }
constexpr bool IsPartyType(std::uint8_t t) { return IsClientPartyType(t) || IsServerPartyType(t); }
// Every side-lane type of the Host channel (chat + party): a receiver peeks these before DuskWire::Host::Decode.
constexpr bool IsSideType(std::uint8_t t) { return DuskChat::IsChatType(t) || IsPartyType(t); }
// Server -> client side-lane types only (rejects client-only types 28, 29, 30 if sent by a server).
constexpr bool IsServerSideType(std::uint8_t t) { return DuskChat::IsServerChatType(t) || IsServerPartyType(t); }

enum class Op : std::uint8_t { Mode = 1, Fill = 2, Leader = 3, Pairs = 4, Refresh = 5, Kick = 6, Join = 7, Leave = 8 };
enum class Mode : std::uint8_t { Own = 0, Std = 1, Duo = 2 };          // 0 = each picks his own rule set
enum class Fill : std::uint8_t { Closed = 0, Premades = 1, Fill = 2 };
enum class State : std::uint8_t { Starting = 0, Hub = 1, Searching = 2, InMatch = 3, Gone = 4 };

struct Command { Op op = Op::Refresh; std::string arg; };
struct Member {
    std::string name;
    std::uint8_t is_leader = 0;
    State state = State::Starting;
    std::uint8_t pick = kNoIndex; // DUOPICK (pver 2): index of the member this one picked as Duo partner
};
struct Status {
    std::string tag; // "" = not in a party
    Mode mode = Mode::Own;
    Fill fill = Fill::Closed;
    std::uint8_t you_lead = 0;
    std::string note;
    std::vector<Member> members;
    bool picks = false;         // DUOPICK: decoded from pver 2 (you / Member::pick are meaningful)
    std::uint8_t you = kNoIndex; // DUOPICK (pver 2): index of this console's own row
};
using Message = std::variant<Command, Status>;

namespace detail {
using DuskChat::detail::Reader;
using DuskChat::detail::Str;
using DuskChat::detail::U8;
inline std::string Head(Type t) {
    std::string b;
    U8(b, static_cast<std::uint8_t>(t));
    U8(b, kPartyVersion);
    return b;
}
} // namespace detail

inline std::string Encode(const Command& m) {
    using namespace detail;
    std::string b = Head(Type::Command);
    U8(b, static_cast<std::uint8_t>(m.op));
    Str(b, m.arg, kMaxArgBytes);
    return b;
}
// pver 1 (every party client); EncodeV2 (DUOPICK) for clients of build kDuoPickMinClientBuild+.
inline std::string Encode(const Status& m, bool v2 = false) {
    using namespace detail;
    std::string b;
    U8(b, static_cast<std::uint8_t>(Type::Status));
    U8(b, v2 ? kPartyStatusVersion2 : kPartyVersion);
    Str(b, m.tag, kMaxTagBytes);
    U8(b, static_cast<std::uint8_t>(m.mode));
    U8(b, static_cast<std::uint8_t>(m.fill));
    U8(b, m.you_lead ? 1 : 0);
    Str(b, m.note, kMaxNoteBytes);
    const std::size_t n = m.members.size() < kMaxMembers ? m.members.size() : kMaxMembers;
    U8(b, static_cast<std::uint8_t>(n));
    for (std::size_t i = 0; i < n; ++i) {
        Str(b, m.members[i].name, kMaxNameBytes);
        U8(b, m.members[i].is_leader ? 1 : 0);
        U8(b, static_cast<std::uint8_t>(m.members[i].state));
    }
    if (v2) {
        auto idx = [n](std::uint8_t v) { return v < n ? v : kNoIndex; };
        U8(b, idx(m.you));
        for (std::size_t i = 0; i < n; ++i) U8(b, idx(m.members[i].pick));
    }
    return b;
}
inline std::string EncodeV2(const Status& m) { return Encode(m, true); }

enum class DecodeStatus { Ok, NotParty, BadVersion, Truncated, BadValue, Trailing };

inline DecodeStatus Decode(std::string_view raw, Message& out) {
    detail::Reader r{raw};
    const std::uint8_t type = r.U8();
    const std::uint8_t ver = r.U8();
    if (!r.ok) return DecodeStatus::Truncated;
    if (!IsPartyType(type)) return DecodeStatus::NotParty;
    const bool v2 = ver == kPartyStatusVersion2 && static_cast<Type>(type) == Type::Status;
    if (ver != kPartyVersion && !v2) return DecodeStatus::BadVersion;
    if (static_cast<Type>(type) == Type::Command) {
        Command m;
        const std::uint8_t op = r.U8();
        m.arg = r.Str(kMaxArgBytes);
        if (r.ok && (op < 1 || op > 8)) return DecodeStatus::BadValue;
        m.op = static_cast<Op>(op);
        out = std::move(m);
    } else {
        Status m;
        m.tag = r.Str(kMaxTagBytes);
        const std::uint8_t mode = r.U8(), fill = r.U8(), lead = r.U8();
        m.note = r.Str(kMaxNoteBytes);
        const std::uint8_t n = r.U8();
        if (r.ok && (mode > 2 || fill > 2 || lead > 1 || n > kMaxMembers)) return DecodeStatus::BadValue;
        m.mode = static_cast<Mode>(mode);
        m.fill = static_cast<Fill>(fill);
        m.you_lead = lead;
        for (std::uint8_t i = 0; r.ok && i < n; ++i) {
            Member e;
            e.name = r.Str(kMaxNameBytes);
            const std::uint8_t is_leader = r.U8(), st = r.U8();
            if (r.ok && (is_leader > 1 || st > 4)) return DecodeStatus::BadValue;
            e.is_leader = is_leader;
            e.state = static_cast<State>(st);
            m.members.push_back(std::move(e));
        }
        if (v2) {
            m.picks = true;
            m.you = r.U8();
            if (r.ok && m.you != kNoIndex && m.you >= n) return DecodeStatus::BadValue;
            for (auto& e : m.members) {
                e.pick = r.U8();
                if (r.ok && e.pick != kNoIndex && e.pick >= n) return DecodeStatus::BadValue;
            }
        }
        out = std::move(m);
    }
    if (!r.ok) return DecodeStatus::Truncated;
    if (r.p != raw.size()) return DecodeStatus::Trailing;
    return DecodeStatus::Ok;
}

inline const char* ModeName(Mode m) {
    switch (m) {
    case Mode::Std: return "Standard";
    case Mode::Duo: return "Duo";
    default: return "own pick";
    }
}
inline const char* FillName(Fill f) {
    switch (f) {
    case Fill::Premades: return "only other parties";
    case Fill::Fill: return "randoms fill";
    default: return "just us";
    }
}
inline const char* StateName(State s) {
    switch (s) {
    case State::Starting: return "starting";
    case State::Hub: return "in the hub";
    case State::Searching: return "searching";
    case State::InMatch: return "in a match";
    case State::Gone: return "gone";
    }
    return "?";
}

} // namespace DuskParty
