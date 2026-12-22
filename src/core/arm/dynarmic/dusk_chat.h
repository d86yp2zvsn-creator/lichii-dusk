// Text chat on the Host channel (TEXT_CHAT_PLAN, 2026-11-27). Shared by the thin client and the relay's host
// module (same file in both repos, like dusk_wire.h). Pure header, no emulator / GNS dependency.
//
// The chat types use free numbers of the Host channel (dusk_wire.h: 20-39 client -> server, 120-139 back), so the
// relay already hands them to the host module. They have their OWN version byte (kChatVersion) and are decoded by
// this header, not by DuskWire::Host::Decode (which refuses unknown types): a receiver peeks the type first and
// sends chat types here. The server sends chat types only to clients whose HostHello client build is at least
// kChatMinClientBuild, so an older client never sees one. The Hub channel (5, hubchat 2026-11-28) only exists for
// clients of build kHubMinClientBuild+: an older client is never a Hub member, gets no Hub line and no Hub bit.
//
// Every message:  u8 type | u8 cver | fields. Integers little-endian byte by byte; str = u16 length + UTF-8 bytes.
//
//  client -> server
//   ChatSend     28  u8 channel (1-3, Hub 5) | u32 msg id (client's counter) | str text (<= kMaxTextBytes)
//   ChatControl  29  u8 op (ControlOp) | u32 target tag (0 for ChatOff / ChatOn / Roster; Rank: 0 = own, 1 = top,
//                    2 = history, 3 = hide, 4 = show, 5 = duo own, 6 = duo top, 7 = duo history)
//  server -> client
//   ChatDeliver  130 u8 channel | u8 flags (DeliverFlag) | u32 sender tag (0 = server) | str sender name |
//                    i64 server_ms | str text
//   ChatStatus   131 u32 msg id (0 = not about a message) | u8 result (Result) | str text (shown to the player)
//   ChatRoster   132 u8 open channels (bit n = Channel n) | u8 count | count x (u32 tag | u8 shared channels |
//                    u8 muted by you (0 / 1) | str name)
//
// Tags are small per-server numbers the router hands out per pass; no pass, key or address ever reaches
// another player.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace DuskChat {

constexpr std::uint8_t kChatVersion = 1;
constexpr std::uint32_t kChatMinClientBuild = 3; // HostHello client build that knows the chat types (thin client ClientBuild 3)
constexpr std::size_t kMaxTextChars = 160;       // what the player may type (code points)
constexpr std::size_t kMaxTextBytes = 160 * 4;   // UTF-8 bound of that
constexpr std::size_t kMaxNameBytes = 64;
constexpr std::size_t kMaxRoster = 16;
constexpr std::uint32_t kHubMinClientBuild = 5;  // HostHello client build that knows the Hub channel (hubchat)

enum class Type : std::uint8_t { Send = 28, Control = 29, Deliver = 130, Status = 131, Roster = 132 };
constexpr bool IsClientChatType(std::uint8_t t) { return t == 28 || t == 29; }
constexpr bool IsServerChatType(std::uint8_t t) { return t == 130 || t == 131 || t == 132; }
constexpr bool IsChatType(std::uint8_t t) { return IsClientChatType(t) || IsServerChatType(t); }

// Hub (5, hubchat 2026-11-28; ours, NOT RETAIL): every linked console that is not in a match (hub, searching,
// waiting); it leaves Hub when its match starts and is back when its game returns to the hub.
enum class Channel : std::uint8_t { Team = 1, All = 2, Lobby = 3, Server = 4, Hub = 5 };
constexpr bool IsPlayerChannel(std::uint8_t c) { return (c >= 1 && c <= 3) || c == 5; }
constexpr std::uint8_t Bit(Channel c) { return static_cast<std::uint8_t>(1u << static_cast<unsigned>(c)); }

// Rank (7, 2026-11-27, ranked ladder - ours, NOT RETAIL): /rank (target 0), /rank top (1), /rank history (2), /rank hide (3),
// /rank show (4); a relay without a target answers it like 0; the answer is
// one or more ChatStatus lines (result Done). A relay without it refuses op 7 as BadValue (no answer).
enum class ControlOp : std::uint8_t { Mute = 1, Unmute = 2, Report = 3, ChatOff = 4, ChatOn = 5, Roster = 6, Rank = 7 };
constexpr std::uint32_t kRankOwn = 0, kRankTop = 1, kRankHistory = 2, kRankHide = 3, kRankShow = 4;
// ranked DUOS ladder (hubchat 2026-11-28; ours, NOT RETAIL): /rank duo, /rank duo top, /rank duo history. A relay
// without them answers these like target 0 (the Standard line).
constexpr std::uint32_t kRankDuoOwn = 5, kRankDuoTop = 6, kRankDuoHistory = 7;
enum DeliverFlag : std::uint8_t { Filtered = 1, Own = 2, KnownDeliverFlags = 3 };
enum class Result : std::uint8_t {
    Sent = 0, TooFast = 1, Repeated = 2, Blocked = 3, Muted = 4, NoChannel = 5, TooLong = 6, Empty = 7,
    ChatOff = 8, Done = 9, NoSuchPlayer = 10,
};

struct Send { std::uint8_t channel = 0; std::uint32_t id = 0; std::string text; };
struct Control { ControlOp op = ControlOp::Roster; std::uint32_t target = 0; };
struct Deliver {
    std::uint8_t channel = 0, flags = 0;
    std::uint32_t from = 0;
    std::string name;
    std::int64_t server_ms = 0;
    std::string text;
};
struct Status { std::uint32_t id = 0; Result result = Result::Sent; std::string text; };
struct RosterEntry { std::uint32_t tag = 0; std::uint8_t channels = 0, muted = 0; std::string name; };
struct Roster { std::uint8_t open = 0; std::vector<RosterEntry> members; };
using Message = std::variant<Send, Control, Deliver, Status, Roster>;

namespace detail {
inline void U8(std::string& b, std::uint8_t v) { b.push_back(static_cast<char>(v)); }
inline void U32(std::string& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}
inline void I64(std::string& b, std::int64_t v) {
    const auto u = static_cast<std::uint64_t>(v);
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<char>((u >> (8 * i)) & 0xff));
}
inline void Str(std::string& b, std::string_view s, std::size_t max) {
    if (s.size() > max) s = s.substr(0, max);
    const auto n = static_cast<std::uint16_t>(s.size());
    b.push_back(static_cast<char>(n & 0xff));
    b.push_back(static_cast<char>(n >> 8));
    b.append(s);
}
struct Reader {
    std::string_view d;
    std::size_t p = 0;
    bool ok = true;
    std::uint8_t U8() {
        if (p + 1 > d.size()) { ok = false; return 0; }
        return static_cast<std::uint8_t>(d[p++]);
    }
    std::uint32_t U32() {
        if (p + 4 > d.size()) { ok = false; return 0; }
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= std::uint32_t{static_cast<std::uint8_t>(d[p + i])} << (8 * i);
        p += 4;
        return v;
    }
    std::int64_t I64() {
        if (p + 8 > d.size()) { ok = false; return 0; }
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= std::uint64_t{static_cast<std::uint8_t>(d[p + i])} << (8 * i);
        p += 8;
        return static_cast<std::int64_t>(v);
    }
    std::string Str(std::size_t max) {
        if (p + 2 > d.size()) { ok = false; return {}; }
        const std::size_t n = static_cast<std::uint8_t>(d[p]) | (std::size_t{static_cast<std::uint8_t>(d[p + 1])} << 8);
        p += 2;
        if (n > max || p + n > d.size()) { ok = false; return {}; }
        std::string s{d.substr(p, n)};
        p += n;
        return s;
    }
};
inline std::string Head(Type t) {
    std::string b;
    U8(b, static_cast<std::uint8_t>(t));
    U8(b, kChatVersion);
    return b;
}
} // namespace detail

inline std::string Encode(const Send& m) {
    using namespace detail;
    std::string b = Head(Type::Send);
    U8(b, m.channel);
    U32(b, m.id);
    Str(b, m.text, kMaxTextBytes);
    return b;
}
inline std::string Encode(const Control& m) {
    using namespace detail;
    std::string b = Head(Type::Control);
    U8(b, static_cast<std::uint8_t>(m.op));
    U32(b, m.target);
    return b;
}
inline std::string Encode(const Deliver& m) {
    using namespace detail;
    std::string b = Head(Type::Deliver);
    U8(b, m.channel);
    U8(b, m.flags);
    U32(b, m.from);
    Str(b, m.name, kMaxNameBytes);
    I64(b, m.server_ms);
    Str(b, m.text, kMaxTextBytes);
    return b;
}
inline std::string Encode(const Status& m) {
    using namespace detail;
    std::string b = Head(Type::Status);
    U32(b, m.id);
    U8(b, static_cast<std::uint8_t>(m.result));
    Str(b, m.text, kMaxTextBytes);
    return b;
}
inline std::string Encode(const Roster& m) {
    using namespace detail;
    std::string b = Head(Type::Roster);
    U8(b, m.open);
    const std::size_t n = m.members.size() < kMaxRoster ? m.members.size() : kMaxRoster;
    U8(b, static_cast<std::uint8_t>(n));
    for (std::size_t i = 0; i < n; ++i) {
        const auto& e = m.members[i];
        U32(b, e.tag);
        U8(b, e.channels);
        U8(b, e.muted ? 1 : 0);
        Str(b, e.name, kMaxNameBytes);
    }
    return b;
}

enum class DecodeStatus { Ok, NotChat, BadVersion, Truncated, BadValue, Trailing };

// Refuses like DuskWire::Host::Decode: unknown type / version, a field past the end, a length over its limit,
// an enum value it does not know, bytes left after the last field.
inline DecodeStatus Decode(std::string_view raw, Message& out) {
    detail::Reader r{raw};
    const std::uint8_t type = r.U8();
    const std::uint8_t ver = r.U8();
    if (!r.ok) return DecodeStatus::Truncated;
    if (!IsChatType(type)) return DecodeStatus::NotChat;
    if (ver != kChatVersion) return DecodeStatus::BadVersion;
    switch (static_cast<Type>(type)) {
    case Type::Send: {
        Send m;
        m.channel = r.U8();
        m.id = r.U32();
        m.text = r.Str(kMaxTextBytes);
        if (r.ok && !IsPlayerChannel(m.channel)) return DecodeStatus::BadValue;
        out = std::move(m);
        break;
    }
    case Type::Control: {
        Control m;
        const std::uint8_t op = r.U8();
        m.target = r.U32();
        if (r.ok && (op < 1 || op > 7)) return DecodeStatus::BadValue;
        m.op = static_cast<ControlOp>(op);
        out = m;
        break;
    }
    case Type::Deliver: {
        Deliver m;
        m.channel = r.U8();
        m.flags = r.U8();
        m.from = r.U32();
        m.name = r.Str(kMaxNameBytes);
        m.server_ms = r.I64();
        m.text = r.Str(kMaxTextBytes);
        if (r.ok && ((m.channel < 1 || m.channel > 5) || (m.flags & ~KnownDeliverFlags))) return DecodeStatus::BadValue;
        out = std::move(m);
        break;
    }
    case Type::Status: {
        Status m;
        m.id = r.U32();
        const std::uint8_t res = r.U8();
        m.text = r.Str(kMaxTextBytes);
        if (r.ok && res > 10) return DecodeStatus::BadValue;
        m.result = static_cast<Result>(res);
        out = std::move(m);
        break;
    }
    case Type::Roster: {
        Roster m;
        m.open = r.U8();
        const std::uint8_t n = r.U8();
        if (r.ok && n > kMaxRoster) return DecodeStatus::BadValue;
        for (std::uint8_t i = 0; r.ok && i < n; ++i) {
            RosterEntry e;
            e.tag = r.U32();
            e.channels = r.U8();
            e.muted = r.U8();
            e.name = r.Str(kMaxNameBytes);
            if (r.ok && e.muted > 1) return DecodeStatus::BadValue;
            m.members.push_back(std::move(e));
        }
        out = std::move(m);
        break;
    }
    }
    if (!r.ok) return DecodeStatus::Truncated;
    if (r.p != raw.size()) return DecodeStatus::Trailing;
    return DecodeStatus::Ok;
}

// ---- text helpers used by both sides
// Count UTF-8 code points (invalid bytes count as one each).
inline std::size_t Utf8Chars(std::string_view s) {
    std::size_t n = 0;
    for (unsigned char c : s) if ((c & 0xc0) != 0x80) ++n;
    return n;
}
// Drop control characters (C0, DEL, C1 as UTF-8 c2 80..9f) and invalid UTF-8; collapse whitespace runs; trim.
inline std::string CleanText(std::string_view s) {
    std::string out;
    bool space = false;
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (len == 0 || i + len > s.size()) { ++i; continue; }
        bool valid = true;
        for (std::size_t k = 1; k < len; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xc0) != 0x80) valid = false;
        if (!valid) { ++i; continue; }
        if (len == 1) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { space = !out.empty(); i += 1; continue; }
            if (c < 0x20 || c == 0x7f) { i += 1; continue; }
        }
        if (len == 2 && c == 0xc2 && static_cast<unsigned char>(s[i + 1]) < 0xa0) { i += 2; continue; }
        if (space) { out.push_back(' '); space = false; }
        out.append(s.substr(i, len));
        i += len;
    }
    return out;
}
// The first max_chars code points.
inline std::string CutChars(std::string_view s, std::size_t max_chars) {
    std::size_t n = 0, i = 0;
    for (; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xc0) != 0x80) {
            if (n == max_chars) break;
            ++n;
        }
    }
    return std::string{s.substr(0, i)};
}

inline const char* ChannelName(std::uint8_t c) {
    switch (c) {
    case 1: return "Team";
    case 2: return "All";
    case 3: return "Lobby";
    case 4: return "Server";
    case 5: return "Hub";
    }
    return "?";
}

} // namespace DuskChat
