// dusk-relay wire format (BETA_SERVER_PLAN.md step 2a), shared by the server (dusk-relay) and the
// client (NetShare). No GNS and no emulator dependency.
//
// Transport: one GameNetworkingSockets connection per emulator, every message reliable + ordered
// on lane 0 (k_nSteamNetworkingSend_ReliableNoNagle).
//
// Framing: every GNS message is  u8 frame | payload.  frame 0 = a whole logical message,
// 1 = a piece with more to follow, 2 = the last piece. Pieces are at most kFragmentBytes, so a
// logical message (an entry up to the room's max entry size, a snapshot chunk) can exceed GNS's
// 512 KB per-message cap. Pieces of one logical message are sent back to back under one lock.
//
// Logical message: u8 type | fields. Integers little-endian. str = u16 length + bytes;
// bytes = u32 length + bytes.
//
//  client -> server
//   Hello   1  u32 magic 'DKN1' | u16 version | str token | str self_key | str room | str info |
//              i64 client_us (the client's clock at send, echoed for the first clock sample)
//   Ping    2  i64 client_us
//   Op      3  u32 seq | u8 kind (OpKind) | str name | bytes data
//   Lock    4  u32 req | str name | u32 wait_ms | u32 stale_ms
//   Unlock  5  str name
//   Resync  6  (nothing) -> the server sends a fresh snapshot
//  server -> client
//   Welcome   101  u16 version | u32 conn_id | i64 client_us (echo) | i64 server_us |
//                  u32 max_entry | u32 max_queue | u32 max_nodes | u64 max_room_bytes | str room
//   Pong      102  i64 client_us (echo) | i64 server_us
//   SnapBegin 103  (nothing)
//   SnapNode  104  u8 folder | str name | u64 version | i64 ms | bytes data (first chunk)
//   SnapAppend 105 str name | bytes data (next chunk of the node just sent)
//   SnapEnd   106  u64 room_version
//   Ack       107  u32 seq | u64 version | i64 ms         (to the writer: its op was applied)
//   Reject    108  u32 seq | u8 code (Code)              (to the writer: its op was not applied)
//   Push      109  u8 kind | str name | u64 version | i64 ms | bytes data   (to every OTHER member;
//                  Append carries only the appended bytes)
//   LockGrant 110  u32 req
//   LockDeny  111  u32 req
// Closing: the server closes with GNS end reason k_ESteamNetConnectionEnd_App_Min (1000) + CloseReason.
//
// Peer datagrams (step 3, dusk_peer.h, PEER_DESIGN.md): frame byte 3 = one peer datagram, sent
// unreliable on GNS lane 1, outside the logical-message framing above. A client asks for them with
// "peer=1" in the hello's info; a server with peer relay on appends to Welcome:
//   u32 own_vaddr | u32 vnet | u8 vbits      (absent / own_vaddr 0 = no peer relay: never send frame 3)
//
// Opt-in direct path (DIRECT_DESIGN.md, dusk_direct.h): a client asks with "direct=1" in the hello's info;
// only a server started with --direct-optin sends these, and only to a client that asked:
//   client -> server  DirectReport 7  u32 pair_id | u8 state (dusk_direct.h Report) | u32 rtt_ms
//   server -> client  DirectKey  112  u32 conn_id | bytes probe_key | u16 rendezvous UDP port
//                     DirectOffer 113 u32 pair_id | u32 peer_vaddr | u8 role | bytes secret | u32 peer_ip |
//                                     u16 peer_port        (both players opted in; see DIRECT_DESIGN.md 1)
//                     DirectStop 114  u32 pair_id | u8 reason (dusk_direct.h StopReason)
// Home-network candidates (SAME_HOUSE_DESIGN.md C): a client that asks for the direct path also says
// "lan=1" in the hello's info; then:
//   client -> server  DirectLocal 8   u32 local IPv4 | u16 local port   (its direct socket's home-network
//                                     address; after DirectKey, again when it changes)
//   server -> client  DirectOffer2 115 the DirectOffer fields | u32 peer local IPv4 | u16 peer local port
//                                     (only when both public endpoints have the same IP, both said lan=1 and
//                                     both sent DirectLocal; otherwise DirectOffer as before)
//   DirectReport of a pair offered by DirectOffer2 carries a trailing u8 via (dusk_direct.h Via); a relay
//   that never sent DirectOffer2 never gets it.
// Peer address by pass (SAME_HOUSE_DESIGN.md A.4): "ident=pass" in the hello's info asks the relay (with
// --peer-ident-pass) to derive the virtual address from the pass instead of the client IP.
//
// Host channel (SERVER_SPLIT_DESIGN.md section 3; namespace DuskWire::Host at the end of this file):
// client types 20-39, server types 120-139, carried in the same frames on lane 0. Unlike the
// messages above, every Host-channel field is encoded byte by byte little-endian (any host).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace DuskWire {

constexpr std::uint32_t kMagic = 0x314E4B44; // "DKN1"
constexpr std::uint16_t kVersion = 1;
constexpr std::uint16_t kDefaultPort = 27020;
constexpr std::size_t kFragmentBytes = 256 * 1024;   // one GNS message (GNS cap: 512 KB)
constexpr std::size_t kSnapChunk = 512 * 1024;       // data per SnapNode / SnapAppend
constexpr int kAppReasonBase = 1000;                 // k_ESteamNetConnectionEnd_App_Min

constexpr std::uint8_t kFrameWhole = 0, kFrameMore = 1, kFrameLast = 2; // 3 = peer (dusk_peer.h)

enum class Msg : std::uint8_t {
    Hello = 1, Ping = 2, Op = 3, Lock = 4, Unlock = 5, Resync = 6, DirectReport = 7, DirectLocal = 8,
    Welcome = 101, Pong = 102, SnapBegin = 103, SnapNode = 104, SnapAppend = 105, SnapEnd = 106,
    Ack = 107, Reject = 108, Push = 109, LockGrant = 110, LockDeny = 111,
    DirectKey = 112, DirectOffer = 113, DirectStop = 114, DirectOffer2 = 115,
};

// Set = Replace / Write (whole entry), BeginQueue = QueueBegin (whole entry, starts a queue),
// Append = queue append, Remove, MakeFolder (and the folders above it).
enum class OpKind : std::uint8_t { Set = 1, Append = 2, BeginQueue = 3, Remove = 4, MakeFolder = 5 };

enum class Code : std::uint8_t {
    Ok = 0, BadName, NoFolder, IsFolder, NotFound, TooBig, RoomFull, NotEmpty, FileInWay, BadOp,
};
inline const char* CodeText(Code c) {
    switch (c) {
    case Code::Ok: return "ok";
    case Code::BadName: return "bad name";
    case Code::NoFolder: return "no such folder";
    case Code::IsFolder: return "is a folder";
    case Code::NotFound: return "not found";
    case Code::TooBig: return "too big";
    case Code::RoomFull: return "room full";
    case Code::NotEmpty: return "folder not empty";
    case Code::FileInWay: return "an entry is in the way";
    case Code::BadOp: return "bad op";
    }
    return "?";
}

enum class CloseReason : int {
    Normal = 0, AuthTimeout = 1, BadToken = 2, BadVersion = 3, Protocol = 4, TooBig = 5,
    RateLimit = 6, ServerFull = 7, Shutdown = 8, BadHello = 9, Silent = 10,
};
inline const char* CloseText(int app_reason) {
    switch (static_cast<CloseReason>(app_reason)) {
    case CloseReason::Normal: return "normal";
    case CloseReason::AuthTimeout: return "no hello within the auth time";
    case CloseReason::BadToken: return "bad or missing token";
    case CloseReason::BadVersion: return "protocol version mismatch";
    case CloseReason::Protocol: return "protocol error";
    case CloseReason::TooBig: return "message too big";
    case CloseReason::RateLimit: return "rate limit";
    case CloseReason::ServerFull: return "server full";
    case CloseReason::Shutdown: return "server shutdown";
    case CloseReason::BadHello: return "bad hello";
    case CloseReason::Silent: return "nothing received for too long";
    }
    return "?";
}

// ---- encoding ----
class Writer {
public:
    explicit Writer(Msg type) { s.push_back(static_cast<char>(type)); }
    Writer& U8(std::uint8_t v) { s.push_back(static_cast<char>(v)); return *this; }
    Writer& U16(std::uint16_t v) { return Raw(&v, 2); }
    Writer& U32(std::uint32_t v) { return Raw(&v, 4); }
    Writer& U64(std::uint64_t v) { return Raw(&v, 8); }
    Writer& I64(std::int64_t v) { return Raw(&v, 8); }
    Writer& Str(std::string_view v) { // caller keeps v under 64 KB (names, tokens)
        U16(static_cast<std::uint16_t>(v.size() > 0xffff ? 0xffff : v.size()));
        s.append(v.data(), v.size() > 0xffff ? 0xffff : v.size());
        return *this;
    }
    Writer& Bytes(std::string_view v) {
        U32(static_cast<std::uint32_t>(v.size()));
        s.append(v.data(), v.size());
        return *this;
    }
    std::string& Out() { return s; }

private:
    Writer& Raw(const void* p, std::size_t n) { // little-endian hosts only (x86-64 / ARM64)
        s.append(static_cast<const char*>(p), n);
        return *this;
    }
    std::string s;
};

class Reader {
public:
    explicit Reader(std::string_view d) : d{d} {}
    bool U8(std::uint8_t& v) { return Raw(&v, 1); }
    bool U16(std::uint16_t& v) { return Raw(&v, 2); }
    bool U32(std::uint32_t& v) { return Raw(&v, 4); }
    bool U64(std::uint64_t& v) { return Raw(&v, 8); }
    bool I64(std::int64_t& v) { return Raw(&v, 8); }
    bool Str(std::string& v) {
        std::uint16_t n;
        if (!U16(n) || d.size() - at < n) return false;
        v.assign(d.data() + at, n);
        at += n;
        return true;
    }
    bool Bytes(std::string_view& v) { // a view into the message (valid while it lives)
        std::uint32_t n;
        if (!U32(n) || d.size() - at < n) return false;
        v = d.substr(at, n);
        at += n;
        return true;
    }
    bool End() const { return at == d.size(); }

private:
    bool Raw(void* p, std::size_t n) {
        if (d.size() - at < n) return false;
        std::memcpy(p, d.data() + at, n);
        at += n;
        return true;
    }
    std::string_view d;
    std::size_t at = 0;
};

// Entry names: parts joined by '/', as FolderShare::Path walks them (empty parts are skipped, so
// "a//b/" = "a/b"). Refused: "." / ".." parts, '\\', ':', control bytes, over 255 bytes, over 8
// levels. "" = the store itself (only MakeFolder / List accept it).
inline bool NormalizeName(std::string_view in, std::string& out, bool allow_empty = false) {
    out.clear();
    int depth = 0;
    std::size_t at = 0;
    while (at <= in.size()) {
        std::size_t end = in.find('/', at);
        if (end == std::string_view::npos) end = in.size();
        const std::string_view part = in.substr(at, end - at);
        if (!part.empty()) {
            if (part == "." || part == "..") return false;
            for (const char c : part) {
                const unsigned char u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7f || c == '\\' || c == ':') return false;
            }
            if (!out.empty()) out.push_back('/');
            out.append(part);
            if (++depth > 8) return false;
        }
        at = end + 1;
    }
    if (out.size() > 255) return false;
    return allow_empty || !out.empty();
}

// The folder an entry is in ("" = the store itself).
inline std::string_view ParentOf(std::string_view name) {
    const std::size_t slash = name.rfind('/');
    return slash == std::string_view::npos ? std::string_view{} : name.substr(0, slash);
}

// =====================================================================================================
// Host channel: the thin client <-> dusk-hostd (SERVER_SPLIT_DESIGN.md section 3, phase 0).
//
// Every Host-channel logical message:  u8 type | u8 hver (= kHostVersion) | fields
// All integers little-endian, written byte by byte. str = u16 length + bytes (<= kMaxStr);
// bytes = u32 length + bytes (limit per field below). readings = u8 count (<= kMaxReadings), then
// per reading  u8 view | u8 status | bytes data  (data <= kMaxReadingBytes, all data <= kMaxReadingsTotal).
// A decoder refuses: unknown type, other hver, a field past the end, a length over its limit, an
// enum / flag value it does not know, and bytes left over after the last field.
// Times: client_ms = the client's own steady clock; due_ms / server_ms = the server clock that
// NetShare's ping exchange estimates (net_share.h:17) - the same clock on every console.
//
//  client -> server
//   HostHello    20  u32 magic "DKH1" | u16 proto version | str pass token | u32 client build number |
//                    str client build id | str game build | str self key | u32 resume_reply_id (last
//                    ReplyQueue id received, 0 = fresh) | u32 resume_seq (last GameMsg seq acked)
//   MatchJoin    21  str ticket | u32 own player id | i64 client_ms                   (the game's 0x32)
//   GameMsg      22  u32 seq | u8 type | u8 path (Path) | u32 lr | i64 client_ms | bytes payload |
//                    readings (the views the TypePolicy asks for on a send of this type)
//   PollSeen     23  u8 type | u8 kind (PollKind) | i64 client_ms        (NotePoll, gap 5 s)
//   Handed       24  u32 reply id | u8 type | u32 bytes written | i64 client_ms | readings
//   ViewReport   25  u32 ask id | i64 client_ms | readings                (answer to ViewAsk)
//   MatchLeave   26  u8 reason | i64 client_ms
//   RelayOut     27  u64 to member key | u8 type | bytes payload           (member-send relay only)
//  server -> client
//   HostWelcome  120 u8 status (WelcomeStatus; != Ok = refused, the server closes) | u16 proto version |
//                    u32 min client build | i64 server_ms | u32 resume_reply_id (replies after it follow) |
//                    str reason (shown to the player when refused)
//   TypePolicy   121 u32 generation | u8 default flags | u16 count | count x (u8 type | u8 flags
//                    (PolicyFlag) | u32 send view mask | u32 handed view mask); replaces the whole table
//   ReplyQueue   122 u32 id | u8 type | u8 flags (ReplyFlag) | i64 due_ms | bytes data
//   ReplyRetime  123 u32 id | i64 due_ms
//   ReplyRetract 124 u32 id                       (withdraw: a queued reply that must not be handed)
//   ViewAsk      125 u32 ask id | u32 view mask (0 = cancel the ask) | u32 every_ms (0 = once)
//   MatchEnd     126 u8 reason                    (clear every queue and ask)
//   HostError    127 u8 code (ErrorCode) | u8 fatal (0 / 1) | u32 ref (seq / id it is about) | str text
//   HostAck      128 u32 seq                      (every GameMsg up to seq has arrived)
//   RelayIn      129 u64 from member key | u8 type | bytes payload
// View mask bit n = view id n (V1..V13 of SERVER_SPLIT_DESIGN.md 1.3; bit 0 unused, must be 0).
namespace Host {

constexpr std::uint8_t kHostVersion = 1;
constexpr std::uint32_t kHelloMagic = 0x31484B44; // "DKH1" (bytes 44 4b 48 31)
constexpr std::size_t kMaxStr = 1024;
constexpr std::size_t kMaxGamePayload = 0x10000;   // the hooks read at most 0x10000 bytes
constexpr std::size_t kMaxReplyBytes = 0x10000;
constexpr std::size_t kMaxReadings = 16;
constexpr std::size_t kMaxReadingBytes = 16 * 1024;
constexpr std::size_t kMaxReadingsTotal = 64 * 1024;
constexpr std::size_t kMaxPolicyEntries = 256;     // one per game message type
constexpr std::size_t kMaxQueued = 4096;           // ReplyBook entries per console
constexpr std::uint8_t kMaxView = 31;

enum class Type : std::uint8_t {
    Hello = 20, MatchJoin = 21, GameMsg = 22, PollSeen = 23, Handed = 24, ViewReport = 25,
    MatchLeave = 26, RelayOut = 27,
    Welcome = 120, TypePolicy = 121, ReplyQueue = 122, ReplyRetime = 123, ReplyRetract = 124,
    ViewAsk = 125, MatchEnd = 126, Error = 127, Ack = 128, RelayIn = 129,
};
constexpr bool IsClientType(std::uint8_t t) { return t >= 20 && t <= 27; }
constexpr bool IsServerType(std::uint8_t t) { return t >= 120 && t <= 129; }
// the ranges reserved for the Host channel (dusk-relay hands these to the host module)
constexpr bool IsHostChannel(std::uint8_t t) { return (t >= 20 && t <= 39) || (t >= 120 && t <= 139); }

// HostMember (E848, 2026-11-20): a per-member send 0x1cd7340 to the Host entry that did NOT follow a
// 0x1cd79d0 send (e.g. the game's retry of its join 0x32 2 s later): the in-emulator Host ran only the
// member-path code for it - no send rules, no match reset.
enum class Path : std::uint8_t { Direct = 0, Fanout = 1, Broadcast = 2, Member = 3, HostMember = 4 };
#define DUSK_WIRE_HOST_MEMBER 1
#define DUSK_WIRE_RELAY_MEMBER 1 // PolicyFlag RelayMember / MuteMember; SkipTransport = Host-entry sends only
enum class PollKind : std::uint8_t { First = 1, AgainAfterGap = 2 };
enum class ReadStatus : std::uint8_t { Ok = 0, Unreadable = 1, NotBuilt = 2 };
enum PolicyFlag : std::uint8_t {
    Forward = 1, SkipTransport = 2, SinkPoll = 4, ReportMemberSend = 8,
    // client build 2+ (owner 2026-11-20: movement data goes directly between the players). A send to a
    // MEMBER entry runs as the game sent it (its own P2P path / the peer tunnel) unless one of these:
    RelayMember = 16, // it goes to the server as RelayOut and the game's send is skipped (the rules' "relay")
    MuteMember = 32,  // the game's send is skipped and nothing is sent (the rules' "mute")
    KnownPolicyFlags = 0x3f,
};
enum ReplyFlag : std::uint8_t {
    Sticky = 1,  // handed on every poll of the type while nothing non-sticky is due, until retracted / replaced
    Replace = 2, // drop every queued reply of this type before adding this one
    KnownReplyFlags = 0x03,
};
enum class WelcomeStatus : std::uint8_t {
    Ok = 0, BadToken = 1, OldClient = 2, BadVersion = 3, NotAllowed = 4, ServerFull = 5, BadHello = 6,
};
enum class ErrorCode : std::uint8_t {
    Protocol = 1, TooBig = 2, RateLimit = 3, NotInMatch = 4, BadTicket = 5, Internal = 6, Refused = 7,
};

struct Reading {
    std::uint8_t view = 0;
    ReadStatus status = ReadStatus::Ok;
    std::string data;
    bool operator==(const Reading&) const = default;
};
using Readings = std::vector<Reading>;

struct Hello {
    std::uint16_t version = kHostVersion;
    std::string token;
    std::uint32_t client_build = 0;
    std::string client_id, game_build, self_key;
    std::uint32_t resume_reply_id = 0, resume_seq = 0;
    bool operator==(const Hello&) const = default;
};
struct MatchJoin {
    std::string ticket;
    std::uint32_t player_id = 0;
    std::int64_t client_ms = 0;
    bool operator==(const MatchJoin&) const = default;
};
struct GameMsg {
    std::uint32_t seq = 0;
    std::uint8_t type = 0;
    Path path = Path::Direct;
    std::uint32_t lr = 0;
    std::int64_t client_ms = 0;
    std::string payload;
    Readings readings;
    bool operator==(const GameMsg&) const = default;
};
struct PollSeen {
    std::uint8_t type = 0;
    PollKind kind = PollKind::First;
    std::int64_t client_ms = 0;
    bool operator==(const PollSeen&) const = default;
};
struct Handed {
    std::uint32_t reply_id = 0;
    std::uint8_t type = 0;
    std::uint32_t written = 0;
    std::int64_t client_ms = 0;
    Readings readings;
    bool operator==(const Handed&) const = default;
};
struct ViewReport {
    std::uint32_t ask_id = 0;
    std::int64_t client_ms = 0;
    Readings readings;
    bool operator==(const ViewReport&) const = default;
};
struct MatchLeave {
    std::uint8_t reason = 0;
    std::int64_t client_ms = 0;
    bool operator==(const MatchLeave&) const = default;
};
struct RelayOut {
    std::uint64_t to_key = 0;
    std::uint8_t type = 0;
    std::string payload;
    bool operator==(const RelayOut&) const = default;
};
struct Welcome {
    WelcomeStatus status = WelcomeStatus::Ok;
    std::uint16_t version = kHostVersion;
    std::uint32_t min_client_build = 0;
    std::int64_t server_ms = 0;
    std::uint32_t resume_reply_id = 0;
    std::string reason;
    bool operator==(const Welcome&) const = default;
};
struct PolicyEntry {
    std::uint8_t type = 0;
    std::uint8_t flags = 0;
    std::uint32_t send_views = 0, handed_views = 0;
    bool operator==(const PolicyEntry&) const = default;
};
struct TypePolicy {
    std::uint32_t generation = 0;
    std::uint8_t default_flags = 0;
    std::vector<PolicyEntry> entries; // at most one per type
    bool operator==(const TypePolicy&) const = default;
    const PolicyEntry* Find(std::uint8_t t) const {
        for (const auto& e : entries) {
            if (e.type == t) return &e;
        }
        return nullptr;
    }
    std::uint8_t FlagsFor(std::uint8_t t) const {
        const PolicyEntry* e = Find(t);
        return e ? e->flags : default_flags;
    }
};
struct ReplyQueue {
    std::uint32_t id = 0;
    std::uint8_t type = 0;
    std::uint8_t flags = 0;
    std::int64_t due_ms = 0;
    std::string data;
    bool operator==(const ReplyQueue&) const = default;
};
struct ReplyRetime {
    std::uint32_t id = 0;
    std::int64_t due_ms = 0;
    bool operator==(const ReplyRetime&) const = default;
};
struct ReplyRetract {
    std::uint32_t id = 0;
    bool operator==(const ReplyRetract&) const = default;
};
struct ViewAsk {
    std::uint32_t ask_id = 0, views = 0, every_ms = 0;
    bool operator==(const ViewAsk&) const = default;
};
struct MatchEnd {
    std::uint8_t reason = 0;
    bool operator==(const MatchEnd&) const = default;
};
struct Error {
    ErrorCode code = ErrorCode::Protocol;
    bool fatal = false;
    std::uint32_t ref = 0;
    std::string text;
    bool operator==(const Error&) const = default;
};
struct Ack {
    std::uint32_t seq = 0;
    bool operator==(const Ack&) const = default;
};
struct RelayIn {
    std::uint64_t from_key = 0;
    std::uint8_t type = 0;
    std::string payload;
    bool operator==(const RelayIn&) const = default;
};

using Message = std::variant<Hello, MatchJoin, GameMsg, PollSeen, Handed, ViewReport, MatchLeave, RelayOut,
                             Welcome, TypePolicy, ReplyQueue, ReplyRetime, ReplyRetract, ViewAsk, MatchEnd,
                             Error, Ack, RelayIn>;

constexpr Type TypeOf(const Hello&) { return Type::Hello; }
constexpr Type TypeOf(const MatchJoin&) { return Type::MatchJoin; }
constexpr Type TypeOf(const GameMsg&) { return Type::GameMsg; }
constexpr Type TypeOf(const PollSeen&) { return Type::PollSeen; }
constexpr Type TypeOf(const Handed&) { return Type::Handed; }
constexpr Type TypeOf(const ViewReport&) { return Type::ViewReport; }
constexpr Type TypeOf(const MatchLeave&) { return Type::MatchLeave; }
constexpr Type TypeOf(const RelayOut&) { return Type::RelayOut; }
constexpr Type TypeOf(const Welcome&) { return Type::Welcome; }
constexpr Type TypeOf(const TypePolicy&) { return Type::TypePolicy; }
constexpr Type TypeOf(const ReplyQueue&) { return Type::ReplyQueue; }
constexpr Type TypeOf(const ReplyRetime&) { return Type::ReplyRetime; }
constexpr Type TypeOf(const ReplyRetract&) { return Type::ReplyRetract; }
constexpr Type TypeOf(const ViewAsk&) { return Type::ViewAsk; }
constexpr Type TypeOf(const MatchEnd&) { return Type::MatchEnd; }
constexpr Type TypeOf(const Error&) { return Type::Error; }
constexpr Type TypeOf(const Ack&) { return Type::Ack; }
constexpr Type TypeOf(const RelayIn&) { return Type::RelayIn; }

// ---- byte-by-byte little-endian codec ----
class Out {
public:
    void U8(std::uint8_t v) { s.push_back(static_cast<char>(v)); }
    void U16(std::uint16_t v) { Le(v, 2); }
    void U32(std::uint32_t v) { Le(v, 4); }
    void U64(std::uint64_t v) { Le(v, 8); }
    void I64(std::int64_t v) { Le(static_cast<std::uint64_t>(v), 8); }
    bool Str(std::string_view v) {
        if (v.size() > kMaxStr) return false;
        U16(static_cast<std::uint16_t>(v.size()));
        s.append(v.data(), v.size());
        return true;
    }
    bool Bytes(std::string_view v, std::size_t limit) {
        if (v.size() > limit) return false;
        U32(static_cast<std::uint32_t>(v.size()));
        s.append(v.data(), v.size());
        return true;
    }
    bool Reads(const Readings& r) {
        if (r.size() > kMaxReadings) return false;
        std::size_t total = 0;
        U8(static_cast<std::uint8_t>(r.size()));
        for (const Reading& x : r) {
            total += x.data.size();
            if (x.view == 0 || x.view > kMaxView || static_cast<std::uint8_t>(x.status) > 2 ||
                total > kMaxReadingsTotal) {
                return false;
            }
            U8(x.view);
            U8(static_cast<std::uint8_t>(x.status));
            if (!Bytes(x.data, kMaxReadingBytes)) return false;
        }
        return true;
    }
    std::string s;

private:
    void Le(std::uint64_t v, int n) {
        for (int i = 0; i < n; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
    }
};

class In {
public:
    explicit In(std::string_view d) : d{d} {}
    bool U8(std::uint8_t& v) {
        if (Left() < 1) return false;
        v = static_cast<std::uint8_t>(d[at++]);
        return true;
    }
    bool U16(std::uint16_t& v) {
        std::uint64_t x;
        if (!Le(x, 2)) return false;
        v = static_cast<std::uint16_t>(x);
        return true;
    }
    bool U32(std::uint32_t& v) {
        std::uint64_t x;
        if (!Le(x, 4)) return false;
        v = static_cast<std::uint32_t>(x);
        return true;
    }
    bool U64(std::uint64_t& v) { return Le(v, 8); }
    bool I64(std::int64_t& v) {
        std::uint64_t x;
        if (!Le(x, 8)) return false;
        v = static_cast<std::int64_t>(x);
        return true;
    }
    bool Str(std::string& v) {
        std::uint16_t n;
        if (!U16(n) || n > kMaxStr || Left() < n) return false;
        v.assign(d.data() + at, n);
        at += n;
        return true;
    }
    bool Bytes(std::string& v, std::size_t limit) {
        std::uint32_t n;
        if (!U32(n) || n > limit || Left() < n) return false;
        v.assign(d.data() + at, n);
        at += n;
        return true;
    }
    bool Reads(Readings& r) {
        std::uint8_t n;
        if (!U8(n) || n > kMaxReadings) return false;
        r.clear();
        r.reserve(n);
        std::size_t total = 0;
        for (int i = 0; i < n; ++i) {
            Reading x;
            std::uint8_t st;
            if (!U8(x.view) || x.view == 0 || x.view > kMaxView || !U8(st) || st > 2 ||
                !Bytes(x.data, kMaxReadingBytes)) {
                return false;
            }
            x.status = static_cast<ReadStatus>(st);
            total += x.data.size();
            if (total > kMaxReadingsTotal) return false;
            r.push_back(std::move(x));
        }
        return true;
    }
    std::size_t Left() const { return d.size() - at; }
    bool End() const { return at == d.size(); }

private:
    bool Le(std::uint64_t& v, int n) {
        if (Left() < static_cast<std::size_t>(n)) return false;
        v = 0;
        for (int i = 0; i < n; ++i) {
            v |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(d[at + i])) << (8 * i);
        }
        at += n;
        return true;
    }
    std::string_view d;
    std::size_t at = 0;
};

enum class Status : std::uint8_t { Ok = 0, Empty, NotHost, BadVersion, Bad, Trailing };
inline const char* StatusText(Status s) {
    switch (s) {
    case Status::Ok: return "ok";
    case Status::Empty: return "empty message";
    case Status::NotHost: return "not a Host-channel message type";
    case Status::BadVersion: return "other Host-channel version";
    case Status::Bad: return "field past the end, over its limit, or an unknown value";
    case Status::Trailing: return "bytes after the last field";
    }
    return "?";
}

// The type and header version of a message without decoding it (a server reads a HostHello's
// version this way and answers HostWelcome BadVersion). false = not a Host-channel type.
inline bool PeekHeader(std::string_view m, std::uint8_t& type, std::uint8_t& hver) {
    if (m.size() < 2) return false;
    type = static_cast<std::uint8_t>(m[0]);
    hver = static_cast<std::uint8_t>(m[1]);
    return IsHostChannel(type);
}

namespace detail {
inline bool Body(Out& o, const Hello& m) {
    o.U32(kHelloMagic);
    o.U16(m.version);
    if (!o.Str(m.token)) return false;
    o.U32(m.client_build);
    if (!o.Str(m.client_id) || !o.Str(m.game_build) || !o.Str(m.self_key)) return false;
    o.U32(m.resume_reply_id);
    o.U32(m.resume_seq);
    return true;
}
inline bool Body(Out& o, const MatchJoin& m) {
    if (!o.Str(m.ticket)) return false;
    o.U32(m.player_id);
    o.I64(m.client_ms);
    return true;
}
inline bool Body(Out& o, const GameMsg& m) {
    if (static_cast<std::uint8_t>(m.path) > 4) return false;
    o.U32(m.seq);
    o.U8(m.type);
    o.U8(static_cast<std::uint8_t>(m.path));
    o.U32(m.lr);
    o.I64(m.client_ms);
    return o.Bytes(m.payload, kMaxGamePayload) && o.Reads(m.readings);
}
inline bool Body(Out& o, const PollSeen& m) {
    const auto k = static_cast<std::uint8_t>(m.kind);
    if (k < 1 || k > 2) return false;
    o.U8(m.type);
    o.U8(k);
    o.I64(m.client_ms);
    return true;
}
inline bool Body(Out& o, const Handed& m) {
    o.U32(m.reply_id);
    o.U8(m.type);
    o.U32(m.written);
    o.I64(m.client_ms);
    return o.Reads(m.readings);
}
inline bool Body(Out& o, const ViewReport& m) {
    o.U32(m.ask_id);
    o.I64(m.client_ms);
    return o.Reads(m.readings);
}
inline bool Body(Out& o, const MatchLeave& m) {
    o.U8(m.reason);
    o.I64(m.client_ms);
    return true;
}
inline bool Body(Out& o, const RelayOut& m) {
    o.U64(m.to_key);
    o.U8(m.type);
    return o.Bytes(m.payload, kMaxGamePayload);
}
inline bool Body(Out& o, const Welcome& m) {
    if (static_cast<std::uint8_t>(m.status) > 6) return false;
    o.U8(static_cast<std::uint8_t>(m.status));
    o.U16(m.version);
    o.U32(m.min_client_build);
    o.I64(m.server_ms);
    o.U32(m.resume_reply_id);
    return o.Str(m.reason);
}
inline bool Body(Out& o, const TypePolicy& m) {
    if (m.entries.size() > kMaxPolicyEntries || (m.default_flags & ~KnownPolicyFlags)) return false;
    bool seen[256] = {};
    o.U32(m.generation);
    o.U8(m.default_flags);
    o.U16(static_cast<std::uint16_t>(m.entries.size()));
    for (const PolicyEntry& e : m.entries) {
        if (seen[e.type] || (e.flags & ~KnownPolicyFlags) || (e.send_views & 1u) || (e.handed_views & 1u)) {
            return false;
        }
        seen[e.type] = true;
        o.U8(e.type);
        o.U8(e.flags);
        o.U32(e.send_views);
        o.U32(e.handed_views);
    }
    return true;
}
inline bool Body(Out& o, const ReplyQueue& m) {
    if (m.flags & ~KnownReplyFlags) return false;
    o.U32(m.id);
    o.U8(m.type);
    o.U8(m.flags);
    o.I64(m.due_ms);
    return o.Bytes(m.data, kMaxReplyBytes);
}
inline bool Body(Out& o, const ReplyRetime& m) {
    o.U32(m.id);
    o.I64(m.due_ms);
    return true;
}
inline bool Body(Out& o, const ReplyRetract& m) {
    o.U32(m.id);
    return true;
}
inline bool Body(Out& o, const ViewAsk& m) {
    if (m.views & 1u) return false;
    o.U32(m.ask_id);
    o.U32(m.views);
    o.U32(m.every_ms);
    return true;
}
inline bool Body(Out& o, const MatchEnd& m) {
    o.U8(m.reason);
    return true;
}
inline bool Body(Out& o, const Error& m) {
    const auto c = static_cast<std::uint8_t>(m.code);
    if (c < 1 || c > 7) return false;
    o.U8(c);
    o.U8(m.fatal ? 1 : 0);
    o.U32(m.ref);
    return o.Str(m.text);
}
inline bool Body(Out& o, const Ack& m) {
    o.U32(m.seq);
    return true;
}
inline bool Body(Out& o, const RelayIn& m) {
    o.U64(m.from_key);
    o.U8(m.type);
    return o.Bytes(m.payload, kMaxGamePayload);
}

inline bool Parse(In& i, Hello& m) {
    std::uint32_t magic;
    return i.U32(magic) && magic == kHelloMagic && i.U16(m.version) && i.Str(m.token) &&
           i.U32(m.client_build) && i.Str(m.client_id) && i.Str(m.game_build) && i.Str(m.self_key) &&
           i.U32(m.resume_reply_id) && i.U32(m.resume_seq);
}
inline bool Parse(In& i, MatchJoin& m) {
    return i.Str(m.ticket) && i.U32(m.player_id) && i.I64(m.client_ms);
}
inline bool Parse(In& i, GameMsg& m) {
    std::uint8_t p;
    if (!i.U32(m.seq) || !i.U8(m.type) || !i.U8(p) || p > 4) return false;
    m.path = static_cast<Path>(p);
    return i.U32(m.lr) && i.I64(m.client_ms) && i.Bytes(m.payload, kMaxGamePayload) && i.Reads(m.readings);
}
inline bool Parse(In& i, PollSeen& m) {
    std::uint8_t k;
    if (!i.U8(m.type) || !i.U8(k) || k < 1 || k > 2) return false;
    m.kind = static_cast<PollKind>(k);
    return i.I64(m.client_ms);
}
inline bool Parse(In& i, Handed& m) {
    return i.U32(m.reply_id) && i.U8(m.type) && i.U32(m.written) && i.I64(m.client_ms) && i.Reads(m.readings);
}
inline bool Parse(In& i, ViewReport& m) {
    return i.U32(m.ask_id) && i.I64(m.client_ms) && i.Reads(m.readings);
}
inline bool Parse(In& i, MatchLeave& m) {
    return i.U8(m.reason) && i.I64(m.client_ms);
}
inline bool Parse(In& i, RelayOut& m) {
    return i.U64(m.to_key) && i.U8(m.type) && i.Bytes(m.payload, kMaxGamePayload);
}
inline bool Parse(In& i, Welcome& m) {
    std::uint8_t s;
    if (!i.U8(s) || s > 6) return false;
    m.status = static_cast<WelcomeStatus>(s);
    return i.U16(m.version) && i.U32(m.min_client_build) && i.I64(m.server_ms) && i.U32(m.resume_reply_id) &&
           i.Str(m.reason);
}
inline bool Parse(In& i, TypePolicy& m) {
    std::uint16_t n;
    if (!i.U32(m.generation) || !i.U8(m.default_flags) || (m.default_flags & ~KnownPolicyFlags) || !i.U16(n) ||
        n > kMaxPolicyEntries || i.Left() < static_cast<std::size_t>(n) * 10) {
        return false;
    }
    bool seen[256] = {};
    m.entries.clear();
    m.entries.reserve(n);
    for (int k = 0; k < n; ++k) {
        PolicyEntry e;
        if (!i.U8(e.type) || !i.U8(e.flags) || !i.U32(e.send_views) || !i.U32(e.handed_views) || seen[e.type] ||
            (e.flags & ~KnownPolicyFlags) || (e.send_views & 1u) || (e.handed_views & 1u)) {
            return false;
        }
        seen[e.type] = true;
        m.entries.push_back(e);
    }
    return true;
}
inline bool Parse(In& i, ReplyQueue& m) {
    return i.U32(m.id) && i.U8(m.type) && i.U8(m.flags) && !(m.flags & ~KnownReplyFlags) && i.I64(m.due_ms) &&
           i.Bytes(m.data, kMaxReplyBytes);
}
inline bool Parse(In& i, ReplyRetime& m) {
    return i.U32(m.id) && i.I64(m.due_ms);
}
inline bool Parse(In& i, ReplyRetract& m) {
    return i.U32(m.id);
}
inline bool Parse(In& i, ViewAsk& m) {
    return i.U32(m.ask_id) && i.U32(m.views) && !(m.views & 1u) && i.U32(m.every_ms);
}
inline bool Parse(In& i, MatchEnd& m) {
    return i.U8(m.reason);
}
inline bool Parse(In& i, Error& m) {
    std::uint8_t c, f;
    if (!i.U8(c) || c < 1 || c > 7 || !i.U8(f) || f > 1) return false;
    m.code = static_cast<ErrorCode>(c);
    m.fatal = f == 1;
    return i.U32(m.ref) && i.Str(m.text);
}
inline bool Parse(In& i, Ack& m) {
    return i.U32(m.seq);
}
inline bool Parse(In& i, RelayIn& m) {
    return i.U64(m.from_key) && i.U8(m.type) && i.Bytes(m.payload, kMaxGamePayload);
}

template <typename T>
Status Finish(In& i, Message& out) {
    T m;
    if (!Parse(i, m)) return Status::Bad;
    if (!i.End()) return Status::Trailing;
    out = std::move(m);
    return Status::Ok;
}
} // namespace detail

// Encode one message (type | hver | fields) into out (replaced). false = a field is over its
// limit or holds a value the decoder would refuse; out is then empty.
inline bool Encode(const Message& m, std::string& out) {
    Out o;
    const bool ok = std::visit(
        [&o](const auto& x) {
            o.U8(static_cast<std::uint8_t>(TypeOf(x)));
            o.U8(kHostVersion);
            return detail::Body(o, x);
        },
        m);
    out = ok ? std::move(o.s) : std::string{};
    return ok;
}
inline std::string Encode(const Message& m) {
    std::string s;
    Encode(m, s);
    return s;
}

// Decode one whole logical message. Never reads past `in`; on any status but Ok, out is unchanged.
inline Status Decode(std::string_view in, Message& out) {
    if (in.empty()) return Status::Empty;
    const auto type = static_cast<std::uint8_t>(in[0]);
    if (!IsHostChannel(type)) return Status::NotHost;
    if (in.size() < 2) return Status::Bad;
    if (static_cast<std::uint8_t>(in[1]) != kHostVersion) return Status::BadVersion;
    In i{in.substr(2)};
    switch (static_cast<Type>(type)) {
    case Type::Hello: return detail::Finish<Hello>(i, out);
    case Type::MatchJoin: return detail::Finish<MatchJoin>(i, out);
    case Type::GameMsg: return detail::Finish<GameMsg>(i, out);
    case Type::PollSeen: return detail::Finish<PollSeen>(i, out);
    case Type::Handed: return detail::Finish<Handed>(i, out);
    case Type::ViewReport: return detail::Finish<ViewReport>(i, out);
    case Type::MatchLeave: return detail::Finish<MatchLeave>(i, out);
    case Type::RelayOut: return detail::Finish<RelayOut>(i, out);
    case Type::Welcome: return detail::Finish<Welcome>(i, out);
    case Type::TypePolicy: return detail::Finish<TypePolicy>(i, out);
    case Type::ReplyQueue: return detail::Finish<ReplyQueue>(i, out);
    case Type::ReplyRetime: return detail::Finish<ReplyRetime>(i, out);
    case Type::ReplyRetract: return detail::Finish<ReplyRetract>(i, out);
    case Type::ViewAsk: return detail::Finish<ViewAsk>(i, out);
    case Type::MatchEnd: return detail::Finish<MatchEnd>(i, out);
    case Type::Error: return detail::Finish<Error>(i, out);
    case Type::Ack: return detail::Finish<Ack>(i, out);
    case Type::RelayIn: return detail::Finish<RelayIn>(i, out);
    }
    return Status::NotHost; // a reserved Host-channel number no message uses yet
}

// Fixed bytes of each message beside its variable parts (type + hver included; the outer frame
// byte of dusk_wire.h is not): GameMsg 25 + payload + readings, Handed 20 + readings, ReplyQueue
// 20 + data, PollSeen 12, ReplyRetime 14, ReplyRetract 6, Ack 6, ViewAsk 14, MatchEnd 3, MatchLeave
// 11, MatchJoin 16 + ticket, ViewReport 15 + readings, RelayOut / RelayIn 15 + payload, HostError 10
// + text, TypePolicy 9 + 10 per entry, HostWelcome 23 + reason, HostHello 28 + its four strings.
// One reading: 6 + data. The test checks every number.
constexpr std::size_t kGameMsgFixed = 25, kHandedFixed = 20, kReplyQueueFixed = 20, kPollSeenFixed = 12,
                      kReadingFixed = 6, kRetimeFixed = 14, kRetractFixed = 6, kAckFixed = 6;

// ---- the client's reply queue (SERVER_SPLIT_DESIGN.md 2.1 point 4) ----
// Ids grow with every ReplyQueue on one connection; an id at or below the last one added is a
// duplicate (a resend after a reconnect) and is dropped. Take(type, now): the first non-sticky
// entry of the type (in id order) whose due time has come is handed and removed; with none, the
// newest due sticky entry of the type is handed and kept. Never waits on anything.
class ReplyBook {
public:
    struct Entry {
        std::uint32_t id = 0;
        std::uint8_t type = 0;
        std::uint8_t flags = 0;
        std::int64_t due_ms = 0;
        std::string data;
    };
    // false = dropped (duplicate / older id, unknown flags, oversized, book full)
    bool Add(const ReplyQueue& r) {
        if (r.id <= last_id || (r.flags & ~KnownReplyFlags) || r.data.size() > kMaxReplyBytes) return false;
        if (r.flags & Replace) {
            auto f = by_type.find(r.type);
            if (f != by_type.end()) {
                count -= f->second.size();
                f->second.clear();
            }
        }
        if (count >= kMaxQueued) return false;
        last_id = r.id;
        by_type[r.type].push_back(Entry{r.id, r.type, r.flags, r.due_ms, r.data});
        ++count;
        return true;
    }
    bool Retime(std::uint32_t id, std::int64_t due_ms) {
        Entry* e = FindEntry(id);
        if (!e) return false;
        e->due_ms = due_ms;
        return true;
    }
    bool Retract(std::uint32_t id) {
        for (auto& [t, q] : by_type) {
            for (auto it = q.begin(); it != q.end(); ++it) {
                if (it->id == id) {
                    q.erase(it);
                    --count;
                    return true;
                }
            }
        }
        return false;
    }
    std::optional<Entry> Take(std::uint8_t type, std::int64_t now_ms) {
        auto f = by_type.find(type);
        if (f == by_type.end()) return std::nullopt;
        auto& q = f->second;
        const Entry* sticky = nullptr;
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (it->due_ms > now_ms) continue;
            if (!(it->flags & Sticky)) {
                Entry e = std::move(*it);
                q.erase(it);
                --count;
                return e;
            }
            sticky = &*it; // the newest due sticky one wins
        }
        if (sticky) return *sticky;
        return std::nullopt;
    }
    bool Has(std::uint8_t type) const {
        auto f = by_type.find(type);
        return f != by_type.end() && !f->second.empty();
    }
    std::size_t Size() const { return count; }
    std::uint32_t LastId() const { return last_id; } // HostHello resume_reply_id
    void Clear() {                                     // MatchEnd (ids keep growing)
        by_type.clear();
        count = 0;
    }

private:
    Entry* FindEntry(std::uint32_t id) {
        for (auto& [t, q] : by_type) {
            for (auto& e : q) {
                if (e.id == id) return &e;
            }
        }
        return nullptr;
    }
    std::map<std::uint8_t, std::deque<Entry>> by_type;
    std::size_t count = 0;
    std::uint32_t last_id = 0;
};

} // namespace Host

} // namespace DuskWire
