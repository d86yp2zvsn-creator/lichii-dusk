// SPDX-License-Identifier: GPL-3.0-or-later
// The thin client's emulator side (DUSK_THIN_CLIENT builds; SERVER_SPLIT_DESIGN.md 2.1, phase 2).
// Replaces dusk_host.cpp in those builds: the same five hooks (dusk_host.h), but every decision
// is the server's (dusk-hostd). This file holds no rules, no tables and no feature logic:
//   - the hooks read the registers / the message and call DuskClient::Client (dusk_client.h);
//   - the views V1..V13 are read with dusk_views.h when the server's policy / ViewAsk asks;
//   - the link is NetShare's (net_share.h; EDEN_NX2_DUSK_SHARE=net://..., the token, the server
//     identity check): its Host channel carries the messages (types 20-39 / 120-139).
// On: EDEN_NX2_DUSK_SHARE names a dusk-relay (net://...). EDEN_NX2_DUSK_HOST (a rules file) is
// ignored by this build. Optional: EDEN_NX2_DUSK_MATCH_TICKET (MatchJoin ticket),
// EDEN_NX2_DUSK_LOG_BYTES (payload bytes per logged message, default 64).
//
// The only guest writes are the network delivery itself, as in dusk_host.cpp: a reply copied into
// the game's receive buffer (+ w0 = size), and a relayed member message (+ the x5 float = 0).

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <sstream>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "core/arm/dynarmic/dusk_chat_bridge.h"
#include "core/arm/dynarmic/dusk_client.h"
#include "core/arm/dynarmic/dusk_echo.h"
#include "core/arm/dynarmic/dusk_forgeprobe.h"
#include "core/arm/dynarmic/dusk_host.h"
#include "core/arm/dynarmic/dusk_loadwatch.h"
#include "core/arm/dynarmic/dusk_pcprobe.h"
#include "core/arm/dynarmic/dusk_share.h"
#include "core/arm/dynarmic/dusk_trespwatch.h"
#include "core/arm/dynarmic/dusk_views.h"
#include "core/arm/dynarmic/net_share.h"
#ifdef DUSK_VOICE
#include "core/arm/dynarmic/dusk_voice_engine.h"
#include "core/arm/dynarmic/dusk_voice_head.h"
#endif
#include "core/internal_network/peer_relay.h"
#include "core/memory.h"
#include "dynarmic/interface/A64/a64.h"

#ifndef DUSK_THIN_CLIENT
#error "dusk_client.cpp is built only with DUSK_THIN_CLIENT (CMake option); otherwise dusk_host.cpp"
#endif

// T21 LIGHT (-DDUSK_LIGHT=ON): every diagnostic below returns at once (compiled out by the optimizer) and the
// Dusk info / debug lines of this file are not compiled at all (their arguments - message hex dumps, memory
// walks - are never computed). Kept: the message hooks the thin client needs, and the client's own connection
// lines (welcome, refused, out of the match, link down, server error), logged as warnings.
#ifdef DUSK_LIGHT
#undef LOG_INFO
#define LOG_INFO(...) ((void)0)
#undef LOG_DEBUG
#define LOG_DEBUG(...) ((void)0)
#endif

namespace Core::DuskHost {
#ifdef DUSK_LIGHT
constexpr bool kLight = true;
#else
constexpr bool kLight = false;
#endif
namespace {

// the hook offsets (dusk_host.cpp; main build 14925E87E1ACD4D5E9D071AFEED230A1D4569F98)
constexpr u64 SendOffset = 0x1cd79d0;
constexpr u64 RecvOffset = 0x1cd8480;
constexpr u64 BroadcastOffset = 0x1cd8014;
constexpr u64 MemberSendOffset = 0x1cd7340;
constexpr u64 GameClockOffset = 0x5b79310; // f32 game clock G (FUN_710182e560; dusk_netclock.h)
constexpr u8 NetClockType = 0x39;          // the server clock request / answer
constexpr u64 SessionClockFrom = 0x678;    // u64 [session+0x678]: key of the entry the 0x39 answer must come from
thread_local bool t_clock_noted = false;   // the one log line of the redirect
thread_local u64 t_guest_ticks = 0;        // NoteGuestTicks: the guest's CNTPCT at this hook
// Powers of Blood 0x57 (diagnosis, read only): after a 0x57 was handed, the next 0x57 poll logs where the game
// stored it. 0xd4e620 stores a 0x57 into the player data of the SENDER entry's slot byte (+0xd1):
// [[main+0x5b57eb8]+0x30] + slot x 0x47f0, list +0x1c6c (200 pairs {s32 base, s32 level}), id +0xd0.
thread_local bool t_powers_due = false;
thread_local u8 t_powers_slot = 0xff;
constexpr u64 SessionClockAskedTick = 0x14d8; // u64 [session+0x14d8]: tick of the 0x39 request (0x1cd0900)
constexpr u64 TickFreqGot = 0x59e0a60;     // [[GOT]]: the tick frequency the sync divides by (0x1cd275c)
constexpr u64 EchoRecvOffset = 0x179e400; // 0x03 receive / apply callback; hooked with EDEN_NX2_DUSK_ECHO_LOG=1
                                           // or a non-empty EDEN_NX2_DUSK_CHR_WATCH (T17 HP apply lines)
constexpr u64 FrameOffset = 0x113ee80; // the stage task update (dusk_probe.h FrameHookOffset): observed only
constexpr u64 FanoutReturns[] = {0x1cd7ea8, 0x1cd7ef0, 0x1cd7f20, 0x1cd7f70};
constexpr u32 Pacibsp = 0xD503237F;
constexpr u32 Brk = 0xD4200000;
constexpr u64 HostKey = ~0ULL;
// HostHello client build number (the server's min_client_build). 2 = member sends follow RelayMember /
// MuteMember, no longer SkipTransport (the server sends build 1 the old table). 3 = knows the text chat
// types (dusk_chat.h; the server sends them only to build 3+). 4 = knows the party panel types (dusk_party.h,
// TEMPORARY / NOT RETAIL; the server sends 133 only to build 4+). 5 = knows the Hub chat
// channel 5 and /rank duo targets 5-7 (hubchat 2026-11-28; ours, NOT RETAIL; the server puts only build 5+ in Hub).
// 6 = decodes PartyStatus pver 2 with the Duo picks (DUOPICK 2026-12-04, dusk_party.h kDuoPickMinClientBuild;
// ours, NOT RETAIL; a relay with DUOPICK sends pver 2 only to build 6+).
constexpr std::uint32_t ClientBuild = 6;
constexpr const char* ClientId = "dusk-thin-client/1";
constexpr u32 MaxPayload = 0x10000;

std::string Env(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string{v} : std::string{};
}

const size_t LogBytes = [] {
    const std::string v = Env("EDEN_NX2_DUSK_LOG_BYTES");
    if (v.empty()) return size_t{64};
    char* end = nullptr;
    const unsigned long long n = std::strtoull(v.c_str(), &end, 10);
    return end == v.c_str() || *end != '\0' ? size_t{64} : static_cast<size_t>(std::min<unsigned long long>(n, 8192));
}();

std::string Hex(std::string_view data) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    const size_t n = std::min(data.size(), LogBytes);
    out.reserve(n * 2 + 3);
    for (size_t i = 0; i < n; ++i) {
        const auto b = static_cast<u8>(data[i]);
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    if (data.size() > n) out += "...";
    return out;
}

// Core::Memory::Memory for dusk_views.h (read only)
struct GuestMem {
    Core::Memory::Memory& m;
    bool Valid(u64 a, u64 n) { return m.IsValidVirtualAddressRange(a, n); }
    u8 R8(u64 a) { return m.Read8(a); }
    u16 R16(u64 a) { return m.Read16(a); }
    u32 R32(u64 a) { return m.Read32(a); }
    u64 R64(u64 a) { return m.Read64(a); }
};

std::string ReadPayload(Core::Memory::Memory& memory, u64 data, u32 size) {
    std::string p(std::min<u32>(size, MaxPayload), '\0');
    if (data != 0 && !p.empty()) memory.ReadBlock(data, p.data(), p.size());
    return p;
}

// the 0x1cd79d0 send whose per-member pass 0x1cd7340 follows on this thread (not forwarded twice)
struct DirectPass {
    bool armed = false;
    u8 type = 0;
    u64 data = 0;
    u32 size = 0;
};
thread_local DirectPass t_direct;

// Read only: the 12 player data slots (id +0xd0) and the Powers list +0x1c6c of the stored slot.
void LogPowersStore(Core::Memory::Memory& memory, u64 base, u8 slot) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    const auto ok = [&](u64 at, u64 n) { return at != 0 && memory.IsValidVirtualAddressRange(at, n); };
    const u64 holder = base + 0x5b57eb8;
    const u64 table = ok(holder, 8) ? memory.Read64(holder) : 0;
    const u64 players = ok(table + 0x30, 8) ? memory.Read64(table + 0x30) : 0;
    if (players == 0 || !ok(players, 12 * 0x47f0)) {
        LOG_INFO(Core_ARM, "Dusk host: powers: player data table not readable ([[main+0x5b57eb8]+0x30] = {:#x})",
                 players);
        return;
    }
    std::string ids;
    for (u32 i = 0; i < 12; ++i) {
        ids += fmt::format("{}{}:{}", i ? " " : "", i, static_cast<s32>(memory.Read32(players + i * 0x47f0 + 0xd0)));
    }
    std::string list = "slot out of range";
    if (slot < 12) {
        const u64 at = players + slot * 0x47f0 + 0x1c6c;
        list.clear();
        u32 n = 0;
        for (u32 k = 0; k < 200; ++k) {
            const s32 b = static_cast<s32>(memory.Read32(at + k * 8));
            const s32 l = static_cast<s32>(memory.Read32(at + k * 8 + 4));
            if (b > 0 && l > 0) {
                if (n < 12) {
                    list += fmt::format("{}{}/{}", n ? " " : "", b, l);
                }
                ++n;
            }
        }
        list = fmt::format("{} pair(s) with base > 0 and level > 0: {}", n, list.empty() ? "none" : list);
    }
    LOG_INFO(Core_ARM, "Dusk host: powers: after the 0x57: player data ids by slot [{}]; slot {} Powers (+0x1c6c) {}",
             ids, slot, list);
}

// the store's / NetShare's own log lines to the emulator log (as dusk_host.cpp); set before main
[[maybe_unused]] const bool share_logs_hooked = [] {
    ShareLogHook() = [](const std::string& line) { LOG_INFO(Core_ARM, "Dusk host: {}", line); };
    ShareNetLogHook() = [](const std::string& line) { LOG_INFO(Core_ARM, "Dusk host: net: {}", line); };
    return true;
}();

bool IsOtherConsole(u64 key, u8 slot) {
    return key != HostKey && slot <= 0xb; // dusk_host.cpp IsOtherConsole
}

} // namespace

// The per-process state of the thin client: the main module's base and the client logic.
class ThinSession {
public:
    ThinSession(const Kernel::KProcess* owner_, u64 base_, std::shared_ptr<DuskClient::Client> client_)
        : owner{owner_}, base{base_}, client{std::move(client_)} {}
    ~ThinSession() {
        if (client) client->OnLeave(0); // best effort: the game process went away
    }
    ThinSession(const ThinSession&) = delete;
    ThinSession& operator=(const ThinSession&) = delete;

    const Kernel::KProcess* const owner;
    const u64 base;
    const std::shared_ptr<DuskClient::Client> client;
};

namespace {
std::mutex sessions_mutex;
std::shared_ptr<ThinSession> current;
// the client the network thread talks to (the current session's)
std::mutex client_mutex;
std::shared_ptr<DuskClient::Client> net_client;
std::shared_ptr<DuskClient::Client> retiring; // the previous game's client: its last messages (leave)
bool channel_set = false;

std::shared_ptr<DuskClient::Client> NetClient() {
    std::scoped_lock lock{client_mutex};
    return net_client;
}

// NetShare's Host channel -> the current client (network thread)
void SetChannel(NetShare& net) {
    NetShareHostChannel ch;
    ch.on_link = [](bool up) {
        DuskChatBridge::SetLink(up);
#ifdef DUSK_VOICE
        DuskVoice::EngineOnLink(up);
#endif
        if (auto c = NetClient()) c->NetLink(up);
    };
    ch.on_message = [](std::string_view m) {
        if (DuskChatBridge::FromServer(m)) { // text chat: for the overlay, never the game (TEXT_CHAT_PLAN)
#ifdef DUSK_VOICE
            if (!m.empty() && static_cast<std::uint8_t>(m[0]) == static_cast<std::uint8_t>(DuskChat::Type::Roster)) {
                DuskChat::Message msg;
                if (DuskChat::Decode(m, msg) == DuskChat::DecodeStatus::Ok) {
                    if (const auto* r = std::get_if<DuskChat::Roster>(&msg)) {
                        std::vector<std::uint16_t> tags;
                        tags.reserve(r->members.size());
                        for (const auto& entry : r->members) {
                            if (entry.tag > 0 && entry.tag <= 0xffffu) {
                                tags.push_back(static_cast<std::uint16_t>(entry.tag));
                            }
                        }
                        DuskVoice::EngineSetAllowedSpeakers(std::move(tags));
                    }
                }
            }
#endif
            return;
        }
        if (auto c = NetClient()) c->NetMessage(m);
    };
    ch.pump = [](std::vector<std::pair<std::string, bool>>& out) {
        std::shared_ptr<DuskClient::Client> c, old;
        {
            std::scoped_lock lock{client_mutex};
            c = net_client;
            old = retiring;
        }
        std::vector<DuskClient::Outgoing> got;
        if (old) {
            old->Pump(got); // the previous game's leave notice, before the new client's hello
            if (got.empty()) {
                std::scoped_lock lock{client_mutex};
                if (retiring == old) retiring.reset();
            }
        }
        if (c) c->Pump(got);
        for (auto& g : got) out.emplace_back(std::move(g.msg), g.more);
        // text chat from the overlay, after the game's messages (TEXT_CHAT_PLAN). Only once this client said
        // hello on the link: the server drops chat before it.
        if (c && c->Welcomed()) {
            std::vector<std::string> chat;
            DuskChatBridge::TakeOutgoing(chat);
            for (auto& m : chat) out.emplace_back(std::move(m), false);
        }
    };
    net.SetHostChannel(std::move(ch));
}

std::shared_ptr<DuskClient::Client> MakeClient() {
    ShareStore* const store = TheShare(); // made from EDEN_NX2_DUSK_SHARE at its first use (waits for the link)
    auto* const net = store ? store->AsNetShare() : nullptr;
    if (net == nullptr) {
        LOG_ERROR(Core_ARM, "Dusk host: thin client: EDEN_NX2_DUSK_SHARE is not a working net:// link ({}); "
                            "nothing reaches the server, every Host poll runs the game's own receive",
                  store ? store->Where() : "none");
    }
    DuskClient::Config cfg;
    cfg.token = Env("EDEN_NX2_DUSK_TOKEN");
    cfg.client_build = ClientBuild;
    cfg.client_id = ClientId;
    cfg.game_build = MainBuildId;
    cfg.self_key = Env("EDEN_NX2_DUSK_SELF_KEY");
    cfg.ticket = Env("EDEN_NX2_DUSK_MATCH_TICKET");
    if (net != nullptr) {
        cfg.server_ms = [net] { return static_cast<long long>(net->NowMs()); };
        cfg.local_ms = [net] { return static_cast<long long>(net->LocalMs()); };
    } else {
        cfg.server_ms = [] { return ShareStore::SystemMs(); };
        cfg.local_ms = [] { return ShareStore::SystemMs(); };
    }
#ifdef DUSK_LIGHT
    cfg.log = [](const std::string& s) { LOG_WARNING(Core_ARM, "Dusk host: thin client: {}", s); };
#else
    cfg.log = [](const std::string& s) { LOG_INFO(Core_ARM, "Dusk host: thin client: {}", s); };
#endif
    auto client = std::make_shared<DuskClient::Client>(std::move(cfg));
    bool replaced = false;
    {
        std::scoped_lock lock{client_mutex};
        replaced = net_client != nullptr;
        if (replaced) {
            net_client->OnLeave(1); // the game was started again: the old client leaves its match
            retiring = net_client;
        }
        net_client = client;
        if (net != nullptr && !channel_set) {
            SetChannel(*net); // its first service sees the ready link and says hello
            channel_set = true;
#ifdef DUSK_VOICE
            DuskVoice::EngineStart(net); // proximity voice (PROTOTYPE): only with EDEN_NX2_DUSK_VOICE=1
            // who is talking -> the chat overlay's marker strip (the relay's speaker tag = the chat roster tag)
            DuskVoice::EngineOnTalking([](std::uint16_t tag, bool on) {
                if (tag == 0) DuskChatBridge::SetSelfTalking(on);
                else DuskChatBridge::SetTalking(tag, on);
            });
#endif
        }
    }
    if (net != nullptr && replaced && net->Ready()) {
        client->NetLink(true); // a game started again on the same link: this client's own hello
    }
    return client;
}

DuskClient::ViewFn Views(const ThinSession& session, Core::Memory::Memory& memory) {
    return [&session, &memory](u32 mask) {
        GuestMem m{memory};
        DuskViews::Reader<GuestMem> r{m, session.base};
        return r.ReadMask(mask);
    };
}
} // namespace

bool Enabled() {
    static const bool on = [] {
        const std::string share = Env("EDEN_NX2_DUSK_SHARE");
        return share.rfind("net://", 0) == 0;
    }();
    return on;
}

void OnModuleLoaded(const Kernel::KProcess* process, u64 program_id, std::string_view name,
                    std::string_view build_id_hex, u64 base) {
    if (!Enabled() || program_id != ProgramId || name != "main") {
        return;
    }
    const bool match = build_id_hex == MainBuildId;
    LOG_INFO(Core_ARM, "Dusk host: thin client (no rules in this build): main build {} at {:#x}: {}", build_id_hex,
             base, match ? "hooks on" : "unknown build, hooks off");
    if (!Env("EDEN_NX2_DUSK_HOST").empty()) {
        LOG_INFO(Core_ARM, "Dusk host: thin client: EDEN_NX2_DUSK_HOST is ignored (the rules are the server's)");
    }
    std::shared_ptr<ThinSession> old;
    {
        std::scoped_lock lock{sessions_mutex};
        old = std::move(current);
    }
    old.reset(); // its leave notice before the new client's messages
    std::shared_ptr<ThinSession> made = match ? std::make_shared<ThinSession>(process, base, MakeClient()) : nullptr;
    std::scoped_lock lock{sessions_mutex};
    current = std::move(made);
}

std::shared_ptr<Session> Find(const Kernel::KProcess* process) {
    std::scoped_lock lock{sessions_mutex};
    return current && current->owner == process ? current : nullptr;
}

static bool EchoOn(); // EDEN_NX2_DUSK_ECHO_LOG (the echo log, below)
static bool PosOn();  // EDEN_NX2_DUSK_POS_LOG (T18 position log, below; on unless "0")
// T20 cost of our log code: wall time inside each part, summed per 10 s ("Dusk cost:" line)
namespace {
enum CostPart { kCostChrWatch, kCostPos, kCostHp, kCostEcho, kCostProbe, kCostForge, kCostParts };
constexpr const char* kCostNames[kCostParts] = {"chr watch", "positions", "hp apply", "echo", "pc probe", "forge watch"};
struct CostAcc {
    std::atomic<u64> ns[kCostParts] = {};
    std::atomic<u64> calls[kCostParts] = {};
    std::atomic<long long> next_ms{0};
    std::atomic<long long> since_ms{0};
};
CostAcc& CA() {
    static CostAcc* const c = new CostAcc;
    return *c;
}
#ifdef DUSK_LIGHT
struct CostScope {
    explicit CostScope(int) {}
};
#else
struct CostScope {
    int part;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit CostScope(int k) : part(k) {}
    ~CostScope() {
        const auto d = std::chrono::steady_clock::now() - t0;
        CA().ns[part].fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()),
                                std::memory_order_relaxed);
        CA().calls[part].fetch_add(1, std::memory_order_relaxed);
    }
};
#endif
} // namespace
static bool PosPacketsOn(); // EDEN_NX2_DUSK_POS_LOG=2: also the raw 0x00 / 0x02 packet lines
namespace {
long long LoadNowMs(); // defined below (same unnamed namespace)
} // namespace
static void PosNotePacket(u8 type, u64 key, const std::array<u8, 32>& after, u32 n);
static const std::vector<u32>& ChrWatchIds(); // EDEN_NX2_DUSK_CHR_WATCH ids (below)
// the 0x03 callback hook: echo log, or the chr watch's HP apply lines (T17)
static bool CbHookOn() {
    if constexpr (kLight) return false; // T21 light: diagnostic compiled out
    static const bool on = EchoOn() || !ChrWatchIds().empty();
    return on;
}

// EDEN_NX2_DUSK_PC_PROBE (log only, dusk_pcprobe.h): the entries, parsed once.
constexpr u64 MainSpan = 0x5c00000; // return addresses past this are printed as "?" (main's code ends well below)
static std::deque<PcProbe::Entry>& Probes() {
    if constexpr (kLight) { // T21 light: no pc probes
        static std::deque<PcProbe::Entry> none;
        return none;
    }
    static std::deque<PcProbe::Entry> list = [] {
        std::deque<PcProbe::Entry> out;
        const std::string text = Env("EDEN_NX2_DUSK_PC_PROBE");
        if (text.empty()) return out;
        std::vector<std::string> bad;
        std::deque<PcProbe::Entry> parsed;
        PcProbe::Parse(text, parsed, bad);
        for (const auto& p : parsed) {
            // never on the message / frame hooks (they have their own handling)
            if (p.off == SendOffset || p.off == RecvOffset || p.off == BroadcastOffset || p.off == MemberSendOffset ||
                p.off == FrameOffset || (p.off == EchoRecvOffset && CbHookOn())) {
                LOG_WARNING(Core_ARM, "Dusk host: pc probe {:#x}: a message hook, not probed", p.off);
                continue;
            }
            auto& e = out.emplace_back();
            e.off = p.off;
            e.cap = p.cap;
            e.after = p.after;
            e.implicit = p.implicit;
            e.chr_only = p.chr_only;
            e.msg_type = p.msg_type;
            e.msg_data = p.msg_data;
            e.window_ms = p.window_ms;
        }
        for (const auto& b : bad) LOG_WARNING(Core_ARM, "Dusk host: pc probe: cannot read item \"{}\"", b);
        std::string list_text;
        for (const auto& e : out) {
            list_text += fmt::format("{}{:#x}!{}{}{}{}{}", list_text.empty() ? "" : " ", e.off, e.cap,
                                     e.chr_only ? "@chr" : "",
                                     e.after ? fmt::format("@after={:#x}", e.after) : "",
                                     e.msg_type >= 0 ? fmt::format("@msg={:02x}{}{}+{}ms", e.msg_type,
                                                                   e.msg_data.empty() ? "" : ":", Hex(e.msg_data),
                                                                   e.window_ms)
                                                     : "",
                                     e.implicit ? "(gate only)" : "");
        }
        LOG_INFO(Core_ARM, "Dusk host: pc probe: {} entr{} from EDEN_NX2_DUSK_PC_PROBE: {}", out.size(),
                 out.size() == 1 ? "y" : "ies", list_text);
        return out;
    }();
    return list;
}
static PcProbe::Entry* ProbeAt(u64 offset) {
    for (auto& e : Probes())
        if (e.off == offset) return &e;
    return nullptr;
}
static u64 ProbeNowMs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}
// @msg arm: the client has just handed the game a Host message; open the window of each entry it matches
static void ProbeMessage(u32 type, std::string_view data) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    auto& list = Probes();
    if (list.empty()) return;
    const u64 now = ProbeNowMs();
    for (auto& e : list) {
        if (!PcProbe::MsgOpens(e, type, data)) continue;
        e.armed_until_ms.store(now + e.window_ms, std::memory_order_relaxed);
        const u32 w = e.windows.fetch_add(1, std::memory_order_relaxed) + 1;
        LOG_INFO(Core_ARM, "Dusk host: pc probe {:#x}: window #{} open for {} ms (Host -> game type={:#x} data={})",
                 e.off, w, e.window_ms, type, Hex(data.substr(0, 16)));
    }
}
// character pointer -> watched id, filled by the chr watch (EDEN_NX2_DUSK_CHR_WATCH) every 0.5 s
static std::mutex chr_of_watch_mutex;
static std::map<u32, u64> chr_of_watch;

u32 InstructionFor(const Session& session, u64 vaddr, u32 instruction) {
    const u64 offset = vaddr - session.base;
    if (PcProbe::Entry* e = ProbeAt(offset)) {
        if (instruction == Pacibsp) return Brk;
        if (!e->told_skip.exchange(true)) {
            LOG_WARNING(Core_ARM, "Dusk host: pc probe {:#x}: not a PACIBSP entry ({:#010x}), skipped", offset,
                        instruction);
        }
        return instruction;
    }
    if ((offset == SendOffset || offset == RecvOffset || offset == BroadcastOffset || offset == MemberSendOffset ||
         offset == FrameOffset || (offset == EchoRecvOffset && CbHookOn())) &&
        instruction == Pacibsp) {
        return Brk;
    }
    return instruction;
}

// Read-only log of the session's clock state ("netclock on" diagnosis, runs C-E 2026-11-21: both consoles
// synced and both refused member messages at the window check 0x1cd8904-0x1cd892c). Session = [[GOT
// 0x59dfec8]] (the object that check uses); fields: +0x30 window (u32 ms), +0x14d0 synced (u8), +0x14d4
// server clock at the answer (f32), +0x1324 (u32, the 0.5 x / 1000 term of the sync), +0x678 the entry the
// answer must come from; G = f32 [main+0x5b79310]; the other send-stamp clock f32 [main+0x5b78f80].
static void LogSessionClock(Session& session, Core::Memory::Memory& memory) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    // one timer for the process (the hooks run on several CPU threads)
    static std::atomic<long long> next_ms{0};
    const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    long long due = next_ms.load(std::memory_order_relaxed);
    if (now_ms < due || !next_ms.compare_exchange_strong(due, now_ms + 10000, std::memory_order_relaxed)) {
        return;
    }
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto f32 = [&](u64 a) {
        const u32 v = ok(a, 4) ? memory.Read32(a) : 0;
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    };
    const u64 got = session.base + 0x59dfec8;
    const u64 holder = ok(got, 8) ? memory.Read64(got) : 0;
    const u64 s = ok(holder, 8) ? memory.Read64(holder) : 0;
    if (!ok(s + 0x1324, 4)) {
        return;
    }
    const bool synced = memory.Read8(s + 0x14d0) != 0;
    LOG_INFO(Core_ARM,
             "Dusk host: netclock state: synced {} window +0x30 {} ms / +0x34 {} ms, clock at answer +0x14d4 {:.3f}, "
             "+0x1324 {}, answer entry +0x678 {:#x}; game clock G {:.3f}, other stamp clock {:.3f}",
             synced ? 1 : 0, memory.Read32(s + 0x30), memory.Read32(s + 0x34), f32(s + 0x14d4),
             memory.Read32(s + 0x1324), memory.Read64(s + 0x678), f32(session.base + GameClockOffset),
             f32(session.base + 0x5b78f80));
}

void NoteGuestTicks(u64 ticks) {
    t_guest_ticks = ticks;
}

// EDEN_NX2_DUSK_CHR_WATCH=<hex id>[,<hex id>...] (lab, read-only): every 0.5 s, for each watched enemy id, what
// the enemy-control table says (virtue/enemy_handover.md: ChrSync object [[[GOT 0x59dfe68]]+0x540], group g =
// id bits 12-15 at [obj+0x10+g*8], count s32 +0x10, s16 owner entries [grp+0x18], u32 state words [grp+0x30]
// (bits 0-18 HP, 19-23 flags), 12-byte sync records [grp+0x38]). Logged only when something changed.
// World boxes (read only; the Server program's final check, 2026-11-21): W = [main+0x5b65c38] (the object the V12
// map-3 read reaches through GOT 0x59e0e98): u32 count W+8, entry ids u32 [W+0x10] + 8 + i x 0x1b0 (i = 0..3), box i
// = lo 3 x f32 W+0x1b40 + i x 0x50, hi +0x10, valid byte +0x20 (W+0x1b60 / 1bb0 / 1c00 / 1c50). Logged when it
// changes, and once after a 0x5e / 0x51 is handed (the final's start: t_box_mark).
static std::atomic<bool> t_box_mark{false};
template <class Ok, class R64>
static void LogWorldBoxes(Session& session, Core::Memory::Memory& memory, const Ok& ok, const R64& r64) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    static std::mutex bmu;
    static std::string blast;
    const u64 w = r64(session.base + 0x5b65c38);
    std::string line;
    if (w == 0 || !ok(w + 0x1b40, 4 * 0x50)) {
        line = fmt::format("W = {:#x}: not readable", w);
    } else {
        const auto f = [&](u64 a) {
            const u32 v = memory.Read32(a);
            float x;
            std::memcpy(&x, &v, 4);
            return x;
        };
        const u32 count = ok(w + 8, 4) ? memory.Read32(w + 8) : 0xffffffffu;
        const u64 ents = r64(w + 0x10);
        std::string ids;
        for (u32 i = 0; i < 4; ++i) {
            const u64 at = ents + 8 + i * 0x1b0;
            ids += fmt::format("{}{}", i ? " " : "", ents && ok(at, 4) ? fmt::format("{:#x}", memory.Read32(at)) : "-");
        }
        line = fmt::format("count {} ids [{}]", count, ids);
        for (u32 i = 0; i < 4; ++i) {
            const u64 e = w + 0x1b40 + i * 0x50;
            line += fmt::format("; box {} valid {} lo ({:.3f} {:.3f} {:.3f}) hi ({:.3f} {:.3f} {:.3f})", i,
                                memory.Read8(e + 0x20), f(e), f(e + 4), f(e + 8), f(e + 0x10), f(e + 0x14), f(e + 0x18));
        }
    }
    const bool mark = t_box_mark.exchange(false);
    std::scoped_lock lk{bmu};
    if (mark || line != blast) {
        blast = line;
        LOG_INFO(Core_ARM, "Dusk host: world boxes{}: {}", mark ? " (after the final's 0x5e / 0x51)" : "", line);
    }
}

// T7 trespasser log (read only; offsets from the Server program 2026-11-22, READ: core dusk_probe.h "pos" / "chr"
// lines, E740): position = 3 x f32 at [[chr+0x2470]+0xe8]+0x70; own character = [[main+0x5b3cd88]+0x1a8].
// One line per watched id when it first has a character and then each time it has moved 3 m or more.
template <class Ok, class R64>
static std::optional<std::array<float, 3>> ChrPos(Core::Memory::Memory& memory, u64 chr, const Ok& ok, const R64& r64) {
    if (chr == 0) return std::nullopt;
    const u64 phys = r64(r64(chr + 0x2470) + 0xe8);
    if (!ok(phys + 0x70, 12)) return std::nullopt;
    std::array<float, 3> v{};
    for (int i = 0; i < 3; ++i) {
        const u32 w = memory.Read32(phys + 0x70 + 4 * i);
        std::memcpy(&v[i], &w, 4);
        if (!(v[i] > -1.0e6f && v[i] < 1.0e6f)) return std::nullopt; // not sane (also NaN)
    }
    return v;
}
// Proximity voice (PROTOTYPE, NOT RETAIL): the own position for the voice engine, every 100 ms, READ ONLY.
// Position as ChrPos; facing = CANDIDATE orientation quaternion (x, y, z, w) at the same physics block +0x80
// (NOT DETERMINED: used only when it is a unit quaternion; else no left / right). Yaw 0 = facing +z.
static void VoicePosTick(Session& session, Core::Memory::Memory& memory) {
#ifdef DUSK_VOICE
    static std::atomic<long long> next_ms{0};
    const long long t0 = LoadNowMs();
    long long due = next_ms.load(std::memory_order_relaxed);
    if (t0 < due || !next_ms.compare_exchange_strong(due, t0 + 100, std::memory_order_relaxed)) return;
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto r64 = [&](u64 a) { return ok(a, 8) ? memory.Read64(a) : u64{0}; };
    const u64 chr = r64(r64(session.base + 0x5b3cd88) + 0x1a8);
    const auto at = ChrPos(memory, chr, ok, r64);
    if (!at) return;
    std::optional<float> yaw;
    const u64 phys = r64(r64(chr + 0x2470) + 0xe8);
    if (ok(phys + 0x80, 16)) {
        float q[4];
        for (int i = 0; i < 4; ++i) {
            const u32 w = memory.Read32(phys + 0x80 + 4 * i);
            std::memcpy(&q[i], &w, 4);
        }
        const float len = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        if (len > 0.9f && len < 1.1f) {
            yaw = std::atan2(2.f * (q[3] * q[1] + q[0] * q[2]), 1.f - 2.f * (q[0] * q[0] + q[1] * q[1]));
            static std::atomic<long long> next_log{0};
            if (t0 >= next_log.load(std::memory_order_relaxed)) {
                next_log = t0 + 30000;
                LOG_WARNING(Core_ARM, "Dusk voice: own position ({:.1f} {:.1f} {:.1f}), facing candidate "
                                      "q ({:.3f} {:.3f} {:.3f} {:.3f}) -> yaw {:.0f} deg (unconfirmed)",
                            (*at)[0], (*at)[1], (*at)[2], q[0], q[1], q[2], q[3], *yaw * 57.2958f);
            }
        }
    }
    DuskVoice::EngineListener((*at)[0], (*at)[1], (*at)[2], yaw);
#else
    (void)session;
    (void)memory;
#endif
}
// Voice icon over the speaker's head (owner 2026-11-30; OUR feature, NOT RETAIL): the field camera and the player
// characters for the overlay, READ ONLY, at most every 15 ms and only while the overlay wants them. Addresses and
// layout: dusk_voice_head.h (CSCamera [main+0x5b415e0], pers_cam_1 +0x08, matrix +0x10, fov +0x50).
static void VoiceHeadTick(Session& session, Core::Memory::Memory& memory) {
#ifdef DUSK_VOICE
    if (!DuskVoiceHead::Wanted()) return;
    static std::atomic<long long> next_ms{0};
    const long long t0 = LoadNowMs();
    long long due = next_ms.load(std::memory_order_relaxed);
    if (t0 < due || !next_ms.compare_exchange_strong(due, t0 + 15, std::memory_order_relaxed)) return;
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto r64 = [&](u64 a) { return ok(a, 8) ? memory.Read64(a) : u64{0}; };
    const auto f32 = [&](u64 a) {
        const u32 w = memory.Read32(a);
        float f;
        std::memcpy(&f, &w, 4);
        return f;
    };
    DuskVoiceHead::Frame fr;
    fr.ms = DuskVoiceHead::NowMs();
    const u64 pc = r64(r64(session.base + 0x5b415e0) + 0x08); // CSCamera -> pers_cam_1
    if (ok(pc + 0x10, 0x50)) {
        for (int i = 0; i < 16; ++i) fr.cam.m[i] = f32(pc + 0x10 + 4 * i);
        fr.cam.fov = f32(pc + 0x50);
        fr.cam.aspect = f32(pc + 0x54);
        fr.cam.near_z = f32(pc + 0x58);
        fr.have_cam = DuskVoiceHead::Sane(fr.cam);
    }
    const u64 mgr = r64(session.base + 0x5b3cd88);
    const u64 own = mgr ? r64(mgr + 0x1a8) : 0;
    if (const auto at = ChrPos(memory, own, ok, r64)) {
        fr.have_own = true;
        fr.own = {(*at)[0], (*at)[1], (*at)[2]};
    }
    if (mgr != 0 && ok(mgr + 0x28, 4)) {
        const s32 count = static_cast<s32>(memory.Read32(mgr + 0x28));
        const u64 table = r64(mgr + 0x30);
        for (s32 i = 0; table != 0 && i < std::min<s32>(count, 64); ++i) {
            const u64 chr = r64(table + 0x38ULL * i);
            if (chr == 0 || chr == own || (chr & 7) != 0) continue;
            const u64 pd = r64(r64(chr + 0x20) + 0x1d0);
            if (!ok(pd + 0xd0, 4)) continue; // not a player character
            const auto at = ChrPos(memory, chr, ok, r64);
            if (!at) continue;
            if (fr.others.size() < 16)
                fr.others.push_back({static_cast<std::int32_t>(memory.Read32(pd + 0xd0)), {(*at)[0], (*at)[1], (*at)[2]}});
        }
    }
    static std::atomic<long long> next_log{0};
    if (t0 >= next_log.load(std::memory_order_relaxed)) {
        next_log = t0 + 60000;
        const auto& m = fr.cam.m;
        LOG_WARNING(Core_ARM,
                    "Dusk voicehead: camera {} (pos {:.1f} {:.1f} {:.1f}, depth axis {:.2f} {:.2f} {:.2f}, fov {:.3f}, "
                    "aspect {:.3f}), own {}, other players {}{}",
                    fr.have_cam ? "read" : (pc ? "NOT SANE" : "not found"), m[12], m[13], m[14], m[8], m[9], m[10],
                    fr.cam.fov, fr.cam.aspect, fr.have_own ? "yes" : "no", fr.others.size(),
                    fr.have_cam && fr.have_own
                        ? fmt::format(", own in front: {}",
                                      DuskVoiceHead::DepthSign(fr.cam, fr.own) > 0 ? "along +depth" : "along -depth")
                        : std::string{});
    }
    DuskVoiceHead::Publish(std::move(fr));
#else
    (void)session;
    (void)memory;
#endif
}
template <class Ok, class R64>
static void LogChrWhere(Session& session, Core::Memory::Memory& memory, u32 id, u64 chr, const Ok& ok, const R64& r64) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    static std::mutex wmu;
    static std::map<u32, std::array<float, 3>> wlast;
    static std::map<u32, long long> wlast_ms; // T18: the where line also every 1 s while moving, 5 s standing
    const auto pos = ChrPos(memory, chr, ok, r64);
    std::scoped_lock lk{wmu};
    if (!pos) {
        wlast.erase(id); // next appearance logs again
        wlast_ms.erase(id);
        return;
    }
    const long long now_ms = LoadNowMs();
    if (const auto it = wlast.find(id); it != wlast.end()) {
        const float dx = (*pos)[0] - it->second[0], dy = (*pos)[1] - it->second[1], dz = (*pos)[2] - it->second[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        const long long age = now_ms - wlast_ms[id];
        if (d2 < 9.0f && !(age >= 1000 && d2 > 0.01f) && age < 5000) return;
    }
    const bool first = !wlast.contains(id);
    wlast[id] = *pos;
    wlast_ms[id] = now_ms;
    const auto own = ChrPos(memory, r64(r64(session.base + 0x5b3cd88) + 0x1a8), ok, r64);
    std::string dist = "own position not readable";
    if (own) {
        const float dx = (*pos)[0] - (*own)[0], dy = (*pos)[1] - (*own)[1], dz = (*pos)[2] - (*own)[2];
        dist = fmt::format("own ({:.1f} {:.1f} {:.1f}), distance {:.1f} m", (*own)[0], (*own)[1], (*own)[2],
                           std::sqrt(dx * dx + dy * dy + dz * dz));
    }
    LOG_INFO(Core_ARM, "Dusk host: chr watch {:#06x} where{}: pos ({:.1f} {:.1f} {:.1f}); {}", id,
             first ? " (first)" : "", (*pos)[0], (*pos)[1], (*pos)[2], dist);
}

// T7: the struggle instances (read only; Server program 2026-11-22, C048 / tresp_respawn.md): manager =
// [main+0x5b3cd90], instance pointers from [mgr+0x08] to [mgr+0x10]; per instance u16 +0xc2 = trespasser id,
// u32 +0xc0 = key (phase counter | id << 16), u8 +0x10c latch, u8 +0x11d trespasser dead, u8 +0x360 cancel
// reason, u32 vector +0x340..+0x348 = left / dead ids (end offset a GUESS), vector +0x2b0..+0x2b8 = members
// (entry size not read: bytes only). The step is a virtual call: not logged. A line per instance on change.
template <class Ok, class R64>
static void LogStruggles(Session& session, Core::Memory::Memory& memory, const Ok& ok, const R64& r64) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    static std::mutex smu;
    static std::map<u64, std::string> slast;
    static std::string count_last;
    const u64 mgr = r64(session.base + 0x5b3cd90);
    const u64 b = r64(mgr + 0x08), e = r64(mgr + 0x10);
    std::map<u64, std::string> now;
    std::string count_line;
    if (mgr == 0) {
        count_line = "no manager";
    } else if (e < b || (e - b) % 8 != 0 || (e - b) / 8 > 64) {
        count_line = fmt::format("vector not sane ({:#x}..{:#x})", b, e);
    } else {
        count_line = fmt::format("{} instance(s)", (e - b) / 8);
        for (u64 a = b; a < e; a += 8) {
            const u64 ins = r64(a);
            if (!ok(ins + 0xc0, 0x2a8)) {
                if (ins) now[ins] = "not readable";
                continue;
            }
            const u16 tid = memory.Read16(ins + 0xc2);
            const u32 key = memory.Read32(ins + 0xc0);
            std::string left;
            const u64 lb = r64(ins + 0x340), le = r64(ins + 0x348);
            if (lb && le >= lb && (le - lb) % 4 == 0 && (le - lb) / 4 <= 32 && ok(lb, le - lb)) {
                for (u64 x = lb; x < le; x += 4) left += fmt::format("{}{:#x}", left.empty() ? "" : " ", memory.Read32(x));
            } else if (lb || le) {
                left = fmt::format("? {:#x}..{:#x}", lb, le);
            }
            const u64 mb = r64(ins + 0x2b0), me = r64(ins + 0x2b8);
            now[ins] = fmt::format("id {:#06x} key {:#010x}: latch {} dead {} cancel {} left/dead ids [{}] members {} "
                                   "bytes ({} x 0x80), stored count +2f0 {}",
                                   tid, key, memory.Read8(ins + 0x10c), memory.Read8(ins + 0x11d),
                                   memory.Read8(ins + 0x360), left, me >= mb ? static_cast<s64>(me - mb) : -1,
                                   me >= mb ? static_cast<s64>((me - mb) >> 7) : -1,
                                   static_cast<s32>(memory.Read32(ins + 0x2f0)));
        }
    }
    std::scoped_lock lk{smu};
    if (count_line != count_last) {
        count_last = count_line;
        LOG_INFO(Core_ARM, "Dusk host: struggle manager: {}", count_line);
    }
    for (const auto& [ins, line] : now) {
        auto& l = slast[ins];
        if (l != line) {
            l = line;
            LOG_INFO(Core_ARM, "Dusk host: struggle ins {:#x} {}", ins, line);
        }
    }
    for (auto it = slast.begin(); it != slast.end();) {
        if (!now.contains(it->first)) {
            LOG_INFO(Core_ARM, "Dusk host: struggle ins {:#x} gone (was {})", it->first, it->second);
            it = slast.erase(it);
        } else {
            ++it;
        }
    }
}

// T7: every 0x59 seen by the hooks, decoded (dusk_trespwatch.h). Subtype 0xf (console -> Host once a second)
// only when it differs from the last one of that direction and id.
static void LogTresp59(Session& session, Core::Memory::Memory& memory, const char* dir, std::string_view payload) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    std::int32_t counts[16];
    bool have = false;
    const u64 h = memory.IsValidVirtualAddressRange(session.base + 0x59e92a8, 8) ? memory.Read64(session.base + 0x59e92a8)
                                                                                : 0;
    if (h != 0 && (h & 3) == 0 && memory.IsValidVirtualAddressRange(h, 16 * 4)) {
        for (int i = 0; i < 16; ++i) counts[i] = static_cast<std::int32_t>(memory.Read32(h + 4 * i));
        have = true;
    }
    const auto d = TrespWatch::Decode59(payload, have ? counts : nullptr);
    if (!d.ok) {
        LOG_INFO(Core_ARM, "Dusk host: tresp 0x59 {}: too short ({})", dir, Hex(payload));
        return;
    }
    const std::string who = d.chr ? fmt::format("{:#06x}", *d.chr)
                                  : d.chr_none ? std::string{"none"}
                                               : std::string{have ? "unreadable" : "? (no handle counts)"};
    if (d.subtype == 0xf) {
        static std::mutex fmu;
        static std::map<std::string, std::string> flast;
        std::scoped_lock lk{fmu};
        auto& l = flast[fmt::format("{} {}", dir, who)];
        const std::string p{payload};
        if (l == p) return;
        l = p;
    }
    LOG_INFO(Core_ARM, "Dusk host: tresp 0x59 {}: subtype {:#x} ({}) phase {} id {}{} data={}", dir, d.subtype,
             TrespWatch::SubtypeName(d.subtype), d.phase, who, d.reason >= 0 ? fmt::format(" reason {}", d.reason) : "",
             Hex(payload));
}

// EDEN_NX2_DUSK_FORGE_WATCH=1 (2026-11-22, read only, log only; FORGE_WATCH_SPEC.md, virtue/forge_icons.md):
// the own character's forge state and the HUD buff icon records. own = [[main+0x5b3cd88]+0x1a8], chrdata =
// [own+0x20]; fkind = s32 [chrdata+0x270]; fwlv = 6 x u32 [chrdata+0x20c]; icons = 19 records of 0x18 bytes
// starting AT [main+0x5b76c38]+0x38f0 (u32 icon id at +0, the other 0x14 bytes as hex; empty records (all zero)
// are left out). Checked every 1 s, a line only on a change; force = always one line (each Host 0x76 / 0x50).
static void LogForgeWatch(Session& session, Core::Memory::Memory& memory, const char* why) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    static const bool on = [] {
        const char* e = std::getenv("EDEN_NX2_DUSK_FORGE_WATCH");
        const bool v = e && e[0] == '1';
        if (v) LOG_INFO(Core_ARM, "Dusk host: forge watch: on (EDEN_NX2_DUSK_FORGE_WATCH)");
        return v;
    }();
    if (!on) return;
    static std::mutex fmu;
    static long long next_ms = 0;
    static std::string last_kind, last_lv, last_icons;
    const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    std::scoped_lock lk{fmu};
    if (why == nullptr) {
        if (now_ms < next_ms) return;
        next_ms = now_ms + 1000;
    }
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto r64 = [&](u64 a) { return ok(a, 8) ? memory.Read64(a) : u64{0}; };
    const u64 own = r64(r64(session.base + 0x5b3cd88) + 0x1a8);
    const u64 cd = r64(own + 0x20);
    std::string kind = "?", lv = "?", icons = "?";
    if (ok(cd + 0x270, 4)) kind = fmt::format("{}", static_cast<s32>(memory.Read32(cd + 0x270)));
    if (ok(cd + 0x20c, 24)) {
        lv.clear();
        for (int s = 0; s < 6; ++s) lv += fmt::format("{}{}", s ? "," : "", memory.Read32(cd + 0x20c + 4 * s));
    }
    const u64 hud = r64(session.base + 0x5b76c38);
    if (ok(hud + 0x38f0, 19 * 0x18)) {
        icons.clear();
        for (int i = 0; i < 19; ++i) {
            const u64 rec = hud + 0x38f0 + 0x18 * i;
            std::string rest(0x14, '\0');
            memory.ReadBlock(rec + 4, rest.data(), rest.size());
            const u32 id = memory.Read32(rec);
            if (id == 0 && rest.find_first_not_of('\0') == std::string::npos) continue;
            icons += fmt::format("{}{}@{}:{}", icons.empty() ? "" : " ", id, i, Hex(rest));
        }
    }
    const bool ch_kind = kind != last_kind, ch_lv = lv != last_lv, ch_icons = icons != last_icons;
    if (why == nullptr && !ch_kind && !ch_lv && !ch_icons) return;
    std::string changed;
    if (ch_kind) changed += "fkind";
    if (ch_lv) changed += changed.empty() ? "fwlv" : "|fwlv";
    if (ch_icons) changed += changed.empty() ? "icons" : "|icons";
    last_kind = kind;
    last_lv = lv;
    last_icons = icons;
    LOG_INFO(Core_ARM, "Dusk host: forge watch{}: fkind={} fwlv={} icons=[{}] (changed: {})",
             why ? fmt::format(" at {}", why) : std::string{}, kind, lv, icons, changed.empty() ? "none" : changed);
}

// EDEN_NX2_DUSK_FORGEPROBE=1 (T26, owner 2026-12-01; OURS, owner pass test client only, default off): READ ONLY,
// LOG ONLY iron-forge probe, layout and question in dusk_forgeprobe.h. Each forge use (game -> Host 0x74 on
// either send path, Host -> game 0x74) opens a 20 s window with a line at once and every 2 s; outside a window
// it checks every 2 s and writes a line only when the iron / affinity entries or the resident keys change.
namespace {
struct ForgeProbeState {
    std::mutex mu;
    long long window_until = 0;
    long long trigger_ms = 0;
    long long next_check = 0;
    std::string why = "start";
    std::string last_key;
};
ForgeProbeState& FP() {
    static ForgeProbeState* const s = new ForgeProbeState; // never destroyed
    return *s;
}
long long FpNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
bool ForgeProbeOn() {
    static const bool on = [] {
        const char* e = std::getenv("EDEN_NX2_DUSK_FORGEPROBE");
        const bool v = e && e[0] == '1';
        if (v) LOG_INFO(Core_ARM, "Dusk forgeprobe: on (EDEN_NX2_DUSK_FORGEPROBE=1; read only, own character)");
        return v;
    }();
    return on;
}
} // namespace

static void ForgeProbeTrigger(const char* why) {
    if (!ForgeProbeOn()) return;
    auto& st = FP();
    std::scoped_lock lk{st.mu};
    const long long now = FpNowMs();
    st.window_until = now + 20000;
    st.trigger_ms = now;
    st.next_check = 0; // a line at the next hook call
    st.why = why;
}

static void ForgeProbeTick(Session& session, Core::Memory::Memory& memory) {
    if (!ForgeProbeOn()) return;
    auto& st = FP();
    std::scoped_lock lk{st.mu};
    const long long now = FpNowMs();
    if (now < st.next_check) return;
    st.next_check = now + 2000;
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto r64 = [&](u64 a) { return memory.Read64(a); };
    const auto r32 = [&](u64 a) { return memory.Read32(a); };
    const u64 mgr = ok(session.base + 0x5b3cd88, 8) ? memory.Read64(session.base + 0x5b3cd88) : 0;
    const u64 own = mgr != 0 && ok(mgr + 0x1a8, 8) ? memory.Read64(mgr + 0x1a8) : 0;
    const DuskForgeProbe::Snapshot snap = DuskForgeProbe::Read(own, ok, r64, r32);
    const std::string key = DuskForgeProbe::Key(snap);
    const bool in_window = now <= st.window_until;
    if (!in_window && key == st.last_key) return;
    const bool changed = key != st.last_key;
    st.last_key = key;
    LOG_INFO(Core_ARM, "Dusk forgeprobe: {} {}: {}",
             in_window ? fmt::format("t=+{:.1f}s after {}", (now - st.trigger_ms) / 1000.0, st.why)
                       : std::string{"change (no forge use in the last 20 s)"},
             changed ? "CHANGED" : "same", DuskForgeProbe::Line(snap));
}

// Load watch (T10, 2026-11-22, read only, log only; e891 / e893: consoles that stay on the map loading screen
// after the start list 0x51 + go 0x47 01 never send their own 0x94). At each Host -> game 0x51 hand-over a
// line, then every 5 s (from a timer thread, so it also logs when the game stops polling) until the game sends
// its own 0x94 or 120 s pass. Each line: the player table and the peer tunnel's per remote endpoint counters.
// Player table (dusk_probe.h walk, E740): M2 = [main+0x5b57eb8], local player data [M2+0x20], 12 slots of
// 0x47f0 at the POINTER [M2+0x30] (used: s32 +0xd0 != -1; slot u8 +0x104); characters: manager
// [main+0x5b3cd88], own [mgr+0x1a8], table [mgr+0x30] (stride 0x38, count s32 [mgr+0x28]); a character's
// player data = [[chr+0x20]+0x1d0]. The player table is read only on the emulator's own hook calls (guest
// memory is never read from the timer thread); a line says how old its snapshot is.
namespace {
struct LoadWatchState {
    std::mutex mu;
    std::condition_variable cv;
    std::thread thread;
    DuskLoad::Timer timer;
    std::string players = "not read yet";
    long long players_ms = 0;
    bool thread_started = false;
    std::atomic<bool> hub_checked{false};
    long long first_hook_ms = 0;
    std::atomic<bool> active{false};
    std::atomic<long long> last_hook_ms{0};
    std::atomic<bool> exiting{false};
    // T12 member watch: from the own 0x32 join to the end of the load watch
    DuskLoad::MemberTally members;
    std::atomic<bool> members_open{false};
};
LoadWatchState& LW() {
    static LoadWatchState* const s = new LoadWatchState; // never destroyed (the timer thread may outlive main)
    return *s;
}
long long LoadNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace

static std::string ReadPlayerTable(Session& session, Core::Memory::Memory& memory) {
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto r64 = [&](u64 a) { return ok(a, 8) ? memory.Read64(a) : u64{0}; };
    const auto s32at = [&](u64 a) { return ok(a, 4) ? static_cast<s32>(memory.Read32(a)) : s32{-1}; };
    const u64 m2 = r64(session.base + 0x5b57eb8);
    if (m2 == 0) return "player table unreadable ([main+0x5b57eb8] = 0)";
    const u64 local = r64(m2 + 0x20);
    const u64 slots = r64(m2 + 0x30);
    // the characters and the player data each links to
    const u64 mgr = r64(session.base + 0x5b3cd88);
    const u64 own = mgr ? r64(mgr + 0x1a8) : 0;
    const auto pd_of = [&](u64 chr) { return chr ? r64(r64(chr + 0x20) + 0x1d0) : u64{0}; };
    const u64 own_pd = pd_of(own);
    std::vector<u64> chr_pds;
    int chrs = 0, chrs_no_pd = 0;
    std::string chr_note;
    if (mgr == 0) {
        chr_note = "character manager unreadable ([main+0x5b3cd88] = 0)";
    } else {
        const u64 table = r64(mgr + 0x30);
        const s32 count = s32at(mgr + 0x28);
        if (table != 0 && count > 0) {
            for (int i = 0; i < std::min<s32>(count, 64); ++i) {
                const u64 chr = r64(table + 0x38ULL * i);
                if (chr == 0 || (chr & 7) != 0 || chr == own) continue;
                ++chrs;
                if (const u64 pd = pd_of(chr)) chr_pds.push_back(pd); else ++chrs_no_pd;
            }
        }
        chr_note = fmt::format("characters: own {}, table count {} (other {}; without player data {})",
                               own ? (own_pd ? "yes" : "yes, no player data") : "NONE", count, chrs, chrs_no_pd);
    }
    std::vector<DuskLoad::PlayerEntry> v;
    s32 local_id = local ? s32at(local + 0xd0) : -1;
    bool local_in_slots = false;
    const auto entry = [&](u64 pd) {
        DuskLoad::PlayerEntry e;
        e.id = s32at(pd + 0xd0);
        e.slot = ok(pd + 0x104, 1) ? memory.Read8(pd + 0x104) : -1;
        e.local = pd == local;
        e.chr = pd == own_pd && own_pd ? 2
                : std::find(chr_pds.begin(), chr_pds.end(), pd) != chr_pds.end() ? 1 : 0;
        return e;
    };
    std::string slots_note;
    if (slots == 0) {
        slots_note = " (slots unreadable: [M2+0x30] = 0)";
    } else {
        for (int n = 0; n < 12; ++n) {
            const u64 pd = slots + 0x47f0ULL * n;
            if (!ok(pd + 0xd0, 4)) {
                slots_note = fmt::format(" (slot {} unreadable)", n);
                break;
            }
            if (s32at(pd + 0xd0) == -1) continue;
            if (pd == local) local_in_slots = true;
            v.push_back(entry(pd));
        }
    }
    if (local != 0 && !local_in_slots) v.insert(v.begin(), entry(local));
    return DuskLoad::PlayersText(local_id, v) + slots_note + "; " + chr_note;
}

// Every hook call: the time of the last one; while a watch runs, a fresh player-table snapshot (at most 1 / s);
// once ~20 s after the first hook, one player-table line (the hub check that the walk reads).
static void LoadWatchHook(Session& session, Core::Memory::Memory& memory) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    LoadWatchState& w = LW();
    const long long now = LoadNowMs();
    w.last_hook_ms.store(now, std::memory_order_relaxed);
    if (!w.hub_checked) {
        std::scoped_lock lk{w.mu};
        if (w.first_hook_ms == 0) w.first_hook_ms = now;
        if (!w.hub_checked && now - w.first_hook_ms >= 20000) {
            w.hub_checked = true;
            LOG_INFO(Core_ARM, "Dusk host: load watch: player table check: {}", ReadPlayerTable(session, memory));
        }
    }
    if (!w.active.load(std::memory_order_relaxed)) return;
    std::scoped_lock lk{w.mu};
    if (now - w.players_ms < 1000) return;
    w.players = ReadPlayerTable(session, memory);
    w.players_ms = now;
}

static void MemberWatchClose(LoadWatchState& w, const char* why, long long now);

static void LoadWatchThread() {
    LoadWatchState& w = LW();
    for (;;) {
        {
            std::unique_lock lk{w.mu};
            if (w.cv.wait_for(lk, std::chrono::milliseconds(250), [&] { return w.exiting.load(); })) {
                return;
            }
        }
        if (w.exiting.load()) return;
        if (!w.active.load()) {
            if (w.members_open.load()) {
                std::scoped_lock lk{w.mu};
                if (w.members.Since(LoadNowMs()) >= 300000) MemberWatchClose(w, "no Host 0x51 within 300 s", LoadNowMs());
            }
            continue;
        }
        std::scoped_lock lk{w.mu};
        const long long now = LoadNowMs();
        const long long el = w.timer.Elapsed(now);
        const DuskLoad::Timer::Tick tick = w.timer.Poll(now);
        if (tick == DuskLoad::Timer::Tick::None) continue;
        const long long hook_ago = now - w.last_hook_ms.load();
        const std::string body = fmt::format("players (read {} ms ago): {}; peer pairs: {}; last game hook {} ms ago",
                                             now - w.players_ms, w.players, Network::PeerRelay::PairsLine(), hook_ago);
        if (tick == DuskLoad::Timer::Tick::Expired) {
            w.active = false;
            LOG_INFO(Core_ARM, "Dusk host: load watch: no own 0x94 after 120 s; {}", body);
            MemberWatchClose(w, "no own 0x94 after 120 s", now);
        } else {
            LOG_INFO(Core_ARM, "Dusk host: load watch t={}: {}", DuskLoad::SecondsText(el), body);
        }
    }
}

static void LoadWatchEnsureThread(LoadWatchState& w) { // w.mu held
    if (!w.thread_started && !w.exiting.load()) {
        w.thread_started = true;
        w.thread = std::thread(LoadWatchThread);
    }
}

static void LoadWatchStop() {
    LoadWatchState& w = LW();
    std::thread th;
    {
        std::scoped_lock lk{w.mu};
        w.exiting = true;
        w.active = false;
        th = std::move(w.thread);
    }
    w.cv.notify_all();
    if (th.joinable()) th.join();
}

// The member watch ends (w.mu held): one summary line.
static void MemberWatchClose(LoadWatchState& w, const char* why, long long now) {
    if (!w.members.Open()) return;
    LOG_INFO(Core_ARM, "Dusk host: member watch summary ({}) after {}: {}", why,
             DuskLoad::SecondsText(w.members.Since(now)), w.members.Summary());
    w.members.Stop();
    w.members_open = false;
}

// The game sent its 0x32 join to the Host: the member watch (re)starts.
static void MemberWatchJoin() {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    LoadWatchState& w = LW();
    std::scoped_lock lk{w.mu};
    const long long now = LoadNowMs();
    MemberWatchClose(w, "a new 0x32 join", now);
    w.members.Start(now);
    w.members_open = true;
    LoadWatchEnsureThread(w);
    LOG_INFO(Core_ARM, "Dusk host: member watch: start at the own 0x32 join (types 05 07 08 09 9a c0, until the load "
                       "watch ends)");
}

// One member message of a watched type. received: from that entry; else sent to it.
static void MemberWatchNote(bool received, u64 key, int slot, u8 type, std::string_view data, long long size,
                            const char* how) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    LoadWatchState& w = LW();
    if (!w.members_open.load(std::memory_order_relaxed) || !DuskLoad::MemberType(type)) return;
    std::scoped_lock lk{w.mu};
    const long long now = LoadNowMs();
    if (!w.members.Note(received, key, slot, type, now)) return;
    LOG_INFO(Core_ARM, "Dusk host: member watch: {} type={:#04x} size={} {} entry={:#x} slot={} t={} data={}{}",
             received ? "got" : "sent", type, size < 0 ? std::string{"?"} : std::to_string(size),
             received ? "from" : "to", key, slot, DuskLoad::SecondsText(w.members.Since(now)),
             Hex(data.substr(0, 48)), how);
}

// A member poll of a watched type: the game's own receive runs after the hook, so its result is read at the
// next hook call on this thread by comparing the buffer (first 64 bytes) and the sender time stamp [x5].
struct PendingRecv {
    bool armed = false;
    u64 key = 0;
    int slot = -1;
    u8 type = 0;
    u64 buf = 0, tout = 0;
    u32 n = 0;
    std::string before;
    u32 tbefore = 0;
};
thread_local PendingRecv t_recv;

static void MemberRecvResolve(Core::Memory::Memory& memory) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    if (!t_recv.armed) return;
    t_recv.armed = false;
    std::string after(t_recv.n, '\0');
    if (t_recv.n != 0 && memory.IsValidVirtualAddressRange(t_recv.buf, t_recv.n)) {
        memory.ReadBlock(t_recv.buf, after.data(), after.size());
    }
    u32 tafter = t_recv.tbefore;
    if (t_recv.tout != 0 && memory.IsValidVirtualAddressRange(t_recv.tout, 4)) tafter = memory.Read32(t_recv.tout);
    if (after == t_recv.before && tafter == t_recv.tbefore) return; // nothing received
    MemberWatchNote(true, t_recv.key, t_recv.slot, t_recv.type, after, -1, " (game receive; buffer compare)");
}

static void MemberRecvArm(Core::Memory::Memory& memory, u64 key, int slot, u8 type, u64 buf, u32 max, u64 tout) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    if (!LW().members_open.load(std::memory_order_relaxed) || !DuskLoad::MemberType(type) || buf == 0) return;
    PendingRecv& r = t_recv;
    r.key = key;
    r.slot = slot;
    r.type = type;
    r.buf = buf;
    r.tout = tout;
    r.n = std::min<u32>(max, 64);
    r.before.assign(r.n, '\0');
    if (r.n != 0 && memory.IsValidVirtualAddressRange(buf, r.n)) memory.ReadBlock(buf, r.before.data(), r.n);
    r.tbefore = tout != 0 && memory.IsValidVirtualAddressRange(tout, 4) ? memory.Read32(tout) : 0;
    r.armed = true;
}

// Echo log (EDEN_NX2_DUSK_ECHO_LOG=1, 2026-11-24; read only, log only, off by default). Question: does a
// console get its OWN enemy HP stream 0x03 back (a member entry that resolves to itself, peer tunnel
// "topology self" loop), so the enemy's owner re-applies an old HP and other consoles' bars flip?
// Counted, one summary every 10 s while anything was counted (no per-message lines; 0x00 / 0x02 / 0x03 run
// ~70 / s):
//  - sends of 0x00 / 0x02 / 0x03 at the member send 0x1cd7340 per (type, entry key +0x10, slot +0xd1);
//  - the peer tunnel's self loops per (guest source port, destination port) with sizes (peer_tunnel.cpp);
//  - 0x03 receives: (a) at the apply callback 0x179e400, sender = [x3] (its scope-log closure at
//    0x179e430 / 0x179f060 prints [x3] as "senderPlayerId=%llu"; the byte at x3+8 is NOT verified, logged as
//    "+8?"), (b) member polls of type 0x03 at 0x1cd8480 (T16: also 0x00 / 0x02, one line per type), each
//    classified by dusk_echo.h: data (time stamp out written) / DUP (same bytes + stamp as the previous
//    delivery of the type on this thread, with the entry that got it first) / write-no-time (buffer changed,
//    no delivery). T14's "new data" also counted a poll that only rewrote a buffer the previous entry's poll
//    had filled (m6-m1795578353-6: the counter doubled after a leave while the callback stayed 1:1).
// The entry -> peer virtual address link is not known in our layer (the entry holds no address we have
// read), so sends carry the key only; the tunnel's own address is in the loop line.
static bool EchoOn() {
    if constexpr (kLight) return false; // T21 light: diagnostic compiled out
    static const bool on = Env("EDEN_NX2_DUSK_ECHO_LOG") == "1";
    return on;
}
namespace {
struct EchoState {
    std::mutex mu;
    std::map<std::tuple<u8, u64, u8>, u64> sends;  // (type, key, slot) -> count
    std::map<std::pair<u64, int>, u64> cb_recv;    // 0x179e400: ([x3], byte [x3+8] or -1) -> count
    u64 cb_bad = 0;                                // 0x179e400 with an unreadable x3
    // 0x1cd8480 member polls of 0x00 / 0x02 / 0x03 (T16, dusk_echo.h): (type, key, slot) -> counts
    struct PollCounts {
        u64 polled = 0, data = 0, dup = 0, write = 0;
        std::map<u64, u64> dup_of; // the entry that got the bytes first -> duplicates
    };
    std::map<std::tuple<u8, u64, u8>, PollCounts> poll_recv;
    std::atomic<long long> next_ms{0};
    long long since_ms = 0;
};
EchoState& ES() {
    static EchoState* const s = new EchoState;
    return *s;
}
struct EchoPending {
    bool armed = false;
    u8 type = 0;
    u8 slot = 0;
    u64 buf = 0, tout = 0;
    Core::DuskHost::Echo::PollSample s;
};
thread_local EchoPending t_echo;
thread_local Core::DuskHost::Echo::LastData t_echo_last[3]; // per type 0x00 / 0x02 / 0x03
} // namespace

static void EchoNoteSend(u8 type, u64 key, u8 slot) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    EchoState& e = ES();
    std::scoped_lock lk{e.mu};
    ++e.sends[{type, key, slot}];
}

static void EchoNoteCallback(Core::Memory::Memory& memory, u64 x3) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    EchoState& e = ES();
    const bool ok = x3 != 0 && memory.IsValidVirtualAddressRange(x3, 9);
    const u64 id = ok ? memory.Read64(x3) : 0;
    const int b8 = ok ? memory.Read8(x3 + 8) : -1;
    std::scoped_lock lk{e.mu};
    if (!ok) {
        ++e.cb_bad;
        return;
    }
    ++e.cb_recv[{id, b8}];
}

// the previous 0x00 / 0x02 / 0x03 member poll on this thread: what did the game's receive hand it?
// (dusk_echo.h: data / dup / write / none)
static void EchoPollResolve(Core::Memory::Memory& memory) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    if (!t_echo.armed) return;
    t_echo.armed = false;
    using namespace Core::DuskHost;
    Echo::PollSample& s = t_echo.s;
    s.after.fill(0);
    if (s.n != 0 && memory.IsValidVirtualAddressRange(t_echo.buf, s.n)) memory.ReadBlock(t_echo.buf, s.after.data(), s.n);
    s.tafter = s.tbefore;
    if (s.has_time && memory.IsValidVirtualAddressRange(t_echo.tout, 4)) s.tafter = memory.Read32(t_echo.tout);
    const int ti = Echo::TypeIndex(t_echo.type);
    if (ti < 0) return;
    u64 dup_of = 0;
    const Echo::PollResult r = Echo::Classify(s, t_echo_last[ti], &dup_of);
    if ((r == Echo::PollResult::Data || r == Echo::PollResult::Dup) && t_echo.type != 0x03) {
        PosNotePacket(t_echo.type, s.key, s.after, s.n); // T18 (EDEN_NX2_DUSK_POS_LOG=2)
    }
    EchoState& e = ES();
    std::scoped_lock lk{e.mu};
    EchoState::PollCounts& c = e.poll_recv[{t_echo.type, s.key, t_echo.slot}];
    ++c.polled;
    switch (r) {
    case Echo::PollResult::Data: ++c.data; break;
    case Echo::PollResult::Dup: ++c.dup; ++c.dup_of[dup_of]; break;
    case Echo::PollResult::Write: ++c.write; break;
    case Echo::PollResult::None: break;
    }
}

static void EchoPollArm(Core::Memory::Memory& memory, u8 type, u64 key, u8 slot, u64 buf, u32 max, u64 tout) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    if (buf == 0) return;
    EchoPending& r = t_echo;
    r.type = type;
    r.slot = slot;
    r.buf = buf;
    r.tout = tout;
    r.s.key = key;
    r.s.n = std::min<u32>(max, static_cast<u32>(r.s.before.size()));
    r.s.before.fill(0);
    if (r.s.n != 0 && memory.IsValidVirtualAddressRange(buf, r.s.n)) memory.ReadBlock(buf, r.s.before.data(), r.s.n);
    r.s.has_time = tout != 0 && memory.IsValidVirtualAddressRange(tout, 4);
    r.s.tbefore = r.s.has_time ? memory.Read32(tout) : 0;
    r.armed = true;
}

// Every hook call (echo log on): the 10 s summary, from a game thread (guest memory readable here).
static void EchoSummary(Session& session, Core::Memory::Memory& memory) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    EchoState& e = ES();
    const long long now = LoadNowMs();
    long long due = e.next_ms.load(std::memory_order_relaxed);
    if (now < due || !e.next_ms.compare_exchange_strong(due, now + 10000, std::memory_order_relaxed)) return;
    // own key: V3 [[[main+0x5b3ce08]+0x12a0]+0xb78] (dusk_views.h ReadOwnKey)
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto r64 = [&](u64 a) { return ok(a, 8) ? memory.Read64(a) : u64{0}; };
    const u64 net = r64(session.base + 0x5b3ce08);
    const u64 account = net ? r64(net + 0x12a0) : 0;
    const u64 own = account ? r64(account + 0xb78) : 0;
    decltype(e.sends) sends;
    decltype(e.cb_recv) cb;
    decltype(e.poll_recv) polls;
    u64 cb_bad;
    long long since;
    {
        std::scoped_lock lk{e.mu};
        sends.swap(e.sends);
        cb.swap(e.cb_recv);
        polls.swap(e.poll_recv);
        cb_bad = e.cb_bad;
        e.cb_bad = 0;
        since = e.since_ms;
        e.since_ms = now;
    }
    const std::string loops = Network::PeerRelay::EchoLoopsLine(); // resets the tunnel's window too
    if (sends.empty() && cb.empty() && polls.empty() && cb_bad == 0) return; // not in a match: nothing to say
    const std::string win = since ? fmt::format("{:.1f} s", (now - since) / 1000.0) : std::string{"first window"};
    const std::string own_text = own ? fmt::format("{:#x}", own) : std::string{"unreadable"};
    // keys this console sends 0x03 to
    std::vector<u64> to03;
    std::string s_text;
    for (const auto& [k, n] : sends) {
        const auto& [type, key, slot] = k;
        if (type == 0x03) to03.push_back(key);
        const char* tag = key == HostKey ? " (Host entry)" : own != 0 && key == own ? " OWN KEY" : "";
        s_text += fmt::format("{}{:02x} key={:#x} slot={} n={}{}", s_text.empty() ? "" : "; ", type, key, slot, n, tag);
    }
    const auto is03 = [&](u64 k) { return std::find(to03.begin(), to03.end(), k) != to03.end(); };
    const auto rtag = [&](u64 key) {
        std::string t;
        if (own != 0 && key == own) t += " OWN KEY (own 0x03 came back)";
        if (key != HostKey && is03(key)) t += " (also a 0x03 send destination)";
        return t;
    };
    std::string c_text;
    for (const auto& [k, n] : cb) {
        c_text += fmt::format("{}sender={:#x} +8?={} n={}{}", c_text.empty() ? "" : "; ", k.first, k.second, n,
                              rtag(k.first));
    }
    if (cb_bad) c_text += fmt::format("{}x3 unreadable n={}", c_text.empty() ? "" : "; ", cb_bad);
    // per type: polled / data / dup (of which entry) / write-without-time-stamp, per (key, slot)
    std::map<u8, std::string> p_text;
    for (const auto& [k, c] : polls) {
        const auto& [type, key, slot] = k;
        std::string& pt = p_text[type];
        pt += fmt::format("{}key={:#x} slot={} polled {} data {}", pt.empty() ? "" : "; ", key, slot, c.polled,
                          c.data);
        if (c.dup) {
            pt += fmt::format(" DUP {} (", c.dup);
            bool first = true;
            for (const auto& [from, n] : c.dup_of) {
                pt += fmt::format("{}first at {:#x} x{}", first ? "" : ", ", from, n);
                first = false;
            }
            pt += ")";
        }
        if (c.write) pt += fmt::format(" write-no-time {}", c.write);
        if (type == 0x03) pt += rtag(key);
        else if (own != 0 && key == own) pt += " OWN KEY";
    }
    const auto ptext = [&](u8 type) {
        const auto it = p_text.find(type);
        return it == p_text.end() ? std::string{"none"} : it->second;
    };
    LOG_INFO(Core_ARM, "Dusk echo: sends ({}; own key {}; entry -> peer vip NOT mapped: no entry address link "
                       "known in our layer): {}",
             win, own_text, s_text.empty() ? "none" : s_text);
    LOG_INFO(Core_ARM, "Dusk echo: self loops ({}): {}", win, loops);
    LOG_INFO(Core_ARM, "Dusk echo: 0x03 receives ({}; own key {}): callback 0x179e400: {} | polls 0x1cd8480 "
                       "(data = time stamp written; DUP = same bytes + stamp as the previous delivery of the "
                       "type; write-no-time = buffer changed, no delivery): {}",
             win, own_text, c_text.empty() ? "none" : c_text, ptext(0x03));
    LOG_INFO(Core_ARM, "Dusk echo: 0x00 receives ({}; own key {}): polls 0x1cd8480: {}", win, own_text, ptext(0x00));
    LOG_INFO(Core_ARM, "Dusk echo: 0x02 receives ({}; own key {}): polls 0x1cd8480: {}", win, own_text, ptext(0x02));
}

// T18 position log (read only, log only; on unless EDEN_NX2_DUSK_POS_LOG=0). Every player character this console
// has, as it shows them: own = [[main+0x5b3cd88]+0x1a8], others = the character table [+0x30] (count +0x28,
// 0x38-byte entries; the same walk as view V6 ReadPlayers), a player character = one with player data
// [[chr+0x20]+0x1d0] (id s32 +0xd0, slot u8 +0x104); position = 3 x f32 [[[chr+0x2470]+0xe8]+0x70], map u32
// chr+0x13b4. Names are not read (ids only).
//  - "Dusk pos:" one line every 0.5 s while any player moved > 0.3 m since the last line, else every 5 s;
//  - "Dusk pos: JUMP" when a player moved > 5 m between two frames <= 200 ms apart (at most 20 / s);
//  - with EDEN_NX2_DUSK_POS_LOG=2 also, every 2 s per type 0x00 / 0x02: the member polls that delivered
//    (dusk_echo.h data / DUP) per sender key: count, the last arrival, its first 32 bytes and the byte
//    positions that changed between consecutive packets of that key (the layout is not decoded).
static bool PosOn() {
    if constexpr (kLight) return false; // T21 light: diagnostic compiled out
    static const bool on = Env("EDEN_NX2_DUSK_POS_LOG") != "0";
    return on;
}
static bool PosPacketsOn() {
    if constexpr (kLight) return false; // T21 light: diagnostic compiled out
    static const bool on = Env("EDEN_NX2_DUSK_POS_LOG") == "2";
    return on;
}
namespace {
struct PosSample {
    s32 id = -1;
    int slot = -1;
    bool own = false;
    std::array<float, 3> p{};
    u32 map = 0;
};
struct PosTrack {
    std::array<float, 3> p{};
    long long ms = 0;
};
struct PosPkt {
    std::array<u8, 32> bytes{}, changed{};
    u32 n = 0;
    long long ms = 0;
    u64 count = 0;
    bool have = false;
};
struct PosState {
    std::mutex mu;
    std::map<s32, PosTrack> frame_last, line_last;
    long long next_line_ms = 0, last_line_ms = 0, jump_sec = 0;
    u32 jumps_in_sec = 0;
    u64 jumps_held = 0;
    std::map<std::pair<u8, u64>, PosPkt> pkts;
    long long next_pkt_ms = 0;
};
PosState& PS() {
    static PosState* const s = new PosState;
    return *s;
}
float Dist(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
} // namespace

// a delivered 0x00 / 0x02 member poll (from EchoPollResolve)
static void PosNotePacket(u8 type, u64 key, const std::array<u8, 32>& after, u32 n) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    if (!PosPacketsOn()) return;
    PosState& s = PS();
    std::scoped_lock lk{s.mu};
    PosPkt& k = s.pkts[{type, key}];
    if (k.have) {
        for (u32 i = 0; i < 32; ++i) {
            if (k.bytes[i] != after[i]) k.changed[i] = 1;
        }
    }
    k.bytes = after;
    k.n = n;
    k.ms = LoadNowMs();
    k.have = true;
    ++k.count;
}

// T20: T18-T19 called this only from the frame hook 0x113ee80, which does not run in a match (m10: no line at
// all). It now also runs from the member receive hook (as the chr watch), sampled at most every 50 ms.
static void LogPositions(Session& session, Core::Memory::Memory& memory) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    if (!PosOn()) return;
    static std::atomic<long long> next_sample_ms{0};
    {
        const long long t0 = LoadNowMs();
        long long due = next_sample_ms.load(std::memory_order_relaxed);
        if (t0 < due || !next_sample_ms.compare_exchange_strong(due, t0 + 50, std::memory_order_relaxed)) return;
    }
    CostScope cost{kCostPos};
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto r64 = [&](u64 a) { return ok(a, 8) ? memory.Read64(a) : u64{0}; };
    const u64 mgr = r64(session.base + 0x5b3cd88);
    // the 10 s check line: what the walk found and why characters were left out
    static std::atomic<long long> next_check_ms{0};
    struct Skips {
        int table = -1, chrs = 0, no_pd = 0, no_pos = 0, bad_ptr = 0;
        bool own_chr = false, own_used = false;
    } sk;
    std::vector<PosSample> v;
    const auto check_line = [&] {
        const long long t1 = LoadNowMs();
        long long due = next_check_ms.load(std::memory_order_relaxed);
        if (t1 < due || !next_check_ms.compare_exchange_strong(due, t1 + 10000, std::memory_order_relaxed)) return;
        LOG_INFO(Core_ARM,
                 "Dusk pos: check: manager {}, own character {}{}, table count {}, characters looked at {}, players "
                 "{}; left out: no player data {}, no position {}, bad pointer {}",
                 mgr ? "found" : "NOT FOUND ([main+0x5b3cd88] = 0)", sk.own_chr ? "yes" : "no",
                 sk.own_chr && !sk.own_used ? " (not used)" : "", sk.table, sk.chrs, v.size(), sk.no_pd, sk.no_pos,
                 sk.bad_ptr);
    };
    if (mgr == 0) {
        check_line();
        return;
    }
    const u64 own = r64(mgr + 0x1a8);
    sk.own_chr = own != 0;
    const auto look = [&](u64 chr, bool is_own) {
        if (chr == 0) return;
        if (!is_own && chr == own) return;
        ++sk.chrs;
        if ((chr & 7) != 0 || !ok(chr + 0x13b4, 4)) {
            ++sk.bad_ptr;
            return;
        }
        const u64 pd = r64(r64(chr + 0x20) + 0x1d0);
        if (!ok(pd + 0xd0, 0x38)) {
            ++sk.no_pd;
            return;
        }
        const auto at = ChrPos(memory, chr, ok, r64);
        if (!at) {
            ++sk.no_pos;
            return;
        }
        if (is_own) sk.own_used = true;
        PosSample s;
        s.id = static_cast<s32>(memory.Read32(pd + 0xd0));
        s.slot = memory.Read8(pd + 0x104);
        s.own = is_own;
        s.p = *at;
        s.map = memory.Read32(chr + 0x13b4);
        if (v.size() < 16) v.push_back(s);
    };
    look(own, true);
    if (ok(mgr + 0x28, 4)) {
        const s32 count = static_cast<s32>(memory.Read32(mgr + 0x28));
        sk.table = count;
        const u64 table = r64(mgr + 0x30);
        for (s32 i = 0; table != 0 && i < std::min<s32>(count, 64); ++i) look(r64(table + 0x38ULL * i), false);
    }
    check_line();
    const long long now = LoadNowMs();
    PosState& st = PS();
    std::scoped_lock lk{st.mu};
    // jumps, frame to frame
    const long long sec = now / 1000;
    if (st.jump_sec != sec) {
        st.jump_sec = sec;
        st.jumps_in_sec = 0;
    }
    for (const PosSample& s : v) {
        PosTrack& f = st.frame_last[s.id];
        if (f.ms != 0 && now - f.ms <= 250) {
            const float d = Dist(f.p, s.p);
            if (d > 5.0f) {
                if (++st.jumps_in_sec > 20) {
                    ++st.jumps_held;
                } else {
                    LOG_INFO(Core_ARM,
                             "Dusk pos: JUMP player {}{} s{}: {:.1f} m in {} ms ({:.1f} {:.1f} {:.1f}) -> ({:.1f} "
                             "{:.1f} {:.1f}) map {:#x}{}",
                             s.id, s.own ? " (own)" : "", s.slot, d, now - f.ms, f.p[0], f.p[1], f.p[2], s.p[0],
                             s.p[1], s.p[2], s.map,
                             st.jumps_held ? fmt::format(" ({} earlier jump(s) not logged, 20 / s limit)", st.jumps_held)
                                           : std::string{});
                    st.jumps_held = 0;
                }
            }
        }
        f.p = s.p;
        f.ms = now;
    }
    // the position line
    if (now >= st.next_line_ms && !v.empty()) {
        st.next_line_ms = now + 500;
        bool moved = now - st.last_line_ms >= 5000;
        for (const PosSample& s : v) {
            const auto it = st.line_last.find(s.id);
            if (it == st.line_last.end() || Dist(it->second.p, s.p) > 0.3f) moved = true;
        }
        if (moved) {
            const PosSample* me = nullptr;
            for (const PosSample& s : v) {
                if (s.own) me = &s;
            }
            std::string line;
            for (const PosSample& s : v) {
                line += fmt::format("{}{}{} s{} ({:.1f} {:.1f} {:.1f}) map {:#x}", line.empty() ? "" : "; ",
                                    s.own ? "own " : "", s.id, s.slot, s.p[0], s.p[1], s.p[2], s.map);
                if (!s.own && me) line += fmt::format(" {:.1f} m away", Dist(me->p, s.p));
                st.line_last[s.id] = PosTrack{s.p, now};
            }
            if (!me) line += "; own character not readable";
            LOG_INFO(Core_ARM, "Dusk pos: {} player(s): {}", v.size(), line);
            st.last_line_ms = now;
        }
    }
    // the packet lines
    if (PosPacketsOn() && now >= st.next_pkt_ms) {
        st.next_pkt_ms = now + 2000;
        for (const u8 type : {u8{0x00}, u8{0x02}}) {
            std::string line;
            for (auto& [k, pk] : st.pkts) {
                if (k.first != type || pk.count == 0) continue;
                std::string hex, chg;
                for (u32 i = 0; i < pk.n && i < 32; ++i) {
                    hex += fmt::format("{:02x}", pk.bytes[i]);
                    if (pk.changed[i]) chg += fmt::format("{}{}", chg.empty() ? "" : ",", i);
                }
                line += fmt::format("{}key={:#x} n={} last {} ms ago bytes {} changed [{}]", line.empty() ? "" : "; ",
                                    k.second, pk.count, now - pk.ms, hex, chg);
                pk.count = 0;
                pk.changed.fill(0);
            }
            if (!line.empty()) LOG_INFO(Core_ARM, "Dusk pos: {:#04x} received (2 s): {}", type, line);
        }
    }
}

// T20: one "Dusk cost:" line every 10 s (read only): wall time our log code took per part, calls, and the
// share of one CPU core. Times include the guest memory reads; the hooks themselves are not counted.
static void CostSummary() {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    CostAcc& c = CA();
    const long long now = LoadNowMs();
    long long due = c.next_ms.load(std::memory_order_relaxed);
    if (now < due || !c.next_ms.compare_exchange_strong(due, now + 10000, std::memory_order_relaxed)) return;
    const long long since = c.since_ms.exchange(now, std::memory_order_relaxed);
    if (since == 0) {
        for (int k = 0; k < kCostParts; ++k) {
            c.ns[k].store(0, std::memory_order_relaxed);
            c.calls[k].store(0, std::memory_order_relaxed);
        }
        return;
    }
    const double win_ms = static_cast<double>(now - since);
    double total = 0;
    std::string parts;
    for (int k = 0; k < kCostParts; ++k) {
        const u64 ns = c.ns[k].exchange(0, std::memory_order_relaxed);
        const u64 n = c.calls[k].exchange(0, std::memory_order_relaxed);
        if (n == 0) continue;
        const double ms = ns / 1e6;
        total += ms;
        parts += fmt::format("{}{} {:.1f} ms ({} calls)", parts.empty() ? "" : ", ", kCostNames[k], ms, n);
    }
    if (parts.empty()) return;
    LOG_INFO(Core_ARM, "Dusk cost ({:.1f} s): {}; total {:.1f} ms = {:.2f} % of one core", win_ms / 1000.0, parts,
             total, win_ms > 0 ? 100.0 * total / win_ms : 0.0);
}

// A Host -> game 0x51 was handed: (re)start the watch, one line now.
static void LoadWatchStart(Session& session, Core::Memory::Memory& memory) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    LoadWatchState& w = LW();
    std::scoped_lock lk{w.mu};
    const long long now = LoadNowMs();
    const auto prev = w.timer.Start(now);
    w.players = ReadPlayerTable(session, memory);
    w.players_ms = now;
    w.active = true;
    LoadWatchEnsureThread(w);
    LOG_INFO(Core_ARM, "Dusk host: load watch: start at Host 0x51{}; players: {}; peer pairs: {}",
             prev ? fmt::format(" (the previous watch had run {} without an own 0x94)", DuskLoad::SecondsText(*prev))
                  : std::string{},
             w.players, Network::PeerRelay::PairsLine());
}

// The game sent its own 0x94 (any path): the watch ends.
static void LoadWatchGameSent(Session& session, Core::Memory::Memory& memory, u8 type) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    if (type != 0x94) return;
    LoadWatchState& w = LW();
    if (!w.active.load(std::memory_order_relaxed)) return;
    std::scoped_lock lk{w.mu};
    const auto el = w.timer.Seen94(LoadNowMs());
    if (!el) return;
    w.active = false;
    LOG_INFO(Core_ARM, "Dusk host: load watch: load done after {} (own 0x94 sent); players: {}; peer pairs: {}",
             DuskLoad::SecondsText(*el), ReadPlayerTable(session, memory), Network::PeerRelay::PairsLine());
    MemberWatchClose(w, "load done", LoadNowMs());
}

static const std::vector<u32>& ChrWatchIds() {
    static const std::vector<u32> ids = [] {
        std::vector<u32> v;
        // items: "<hex id>", "<hex a>-<hex b>" (a range), "tre:<path>" (every trespasser candidate and its
        // companions of a tresp_<map>.tsv of "table draw trespassers": its "tre" lines, decimal ids). Separated by
        // ';' (a path may hold ','); ',' also separates ids and ranges.
        if (const char* e = std::getenv("EDEN_NX2_DUSK_CHR_WATCH")) {
            const std::string all{e};
            const auto add_ids = [&](std::string_view s) {
                for (; !s.empty();) {
                    const auto comma = s.find(',');
                    const std::string one{s.substr(0, comma)};
                    if (const auto dash = one.find('-'); dash != std::string::npos) {
                        const u32 a = static_cast<u32>(std::strtoul(one.substr(0, dash).c_str(), nullptr, 16));
                        const u32 b = static_cast<u32>(std::strtoul(one.substr(dash + 1).c_str(), nullptr, 16));
                        for (u32 x = a; x <= b && x - a < 0x1000; ++x) v.push_back(x);
                    } else if (!one.empty()) {
                        v.push_back(static_cast<u32>(std::strtoul(one.c_str(), nullptr, 16)));
                    }
                    if (comma == std::string_view::npos) break;
                    s.remove_prefix(comma + 1);
                }
            };
            for (size_t at = 0; at <= all.size();) {
                const auto semi = all.find(';', at);
                const std::string item = all.substr(at, semi == std::string::npos ? std::string::npos : semi - at);
                if (item.rfind("tre:", 0) == 0) {
                    const std::string raw_path = item.substr(4);
                    const std::u8string u8p(reinterpret_cast<const char8_t*>(raw_path.data()), raw_path.size());
                    std::ifstream in{std::filesystem::path{u8p}};
                    for (std::string line; std::getline(in, line);) {
                        std::istringstream ls{line};
                        std::string word, comp;
                        long id = 0, group = 0, area = 0, kind = 0, weight = 0, level = 0;
                        if (!(ls >> word) || word != "tre" || !(ls >> id >> group >> area >> kind >> weight >> level)) {
                            continue;
                        }
                        v.push_back(static_cast<u32>(id));
                        if (ls >> comp && comp != "-") {
                            std::istringstream cs{comp};
                            for (std::string c; std::getline(cs, c, ',');) {
                                if (!c.empty()) v.push_back(static_cast<u32>(std::strtoul(c.c_str(), nullptr, 10)));
                            }
                        }
                    }
                } else {
                    add_ids(item);
                }
                if (semi == std::string::npos) break;
                at = semi + 1;
            }
            std::sort(v.begin(), v.end());
            v.erase(std::unique(v.begin(), v.end()), v.end());
            LOG_INFO(Core_ARM, "Dusk host: chr watch: {} id(s) from EDEN_NX2_DUSK_CHR_WATCH", v.size());
        }
        return v;
    }();
    return ids;
}

// T17 HP apply lines (read only, log only; EDEN_NX2_DUSK_CHR_WATCH): for each watched id, the 0x03 state word
// (block [[[WorldChrMan]+0x540]+0x10+g*8] +0x30, u32 per index; HP = low 19 bits, as the chr watch line) is read
// when the 0x03 callback 0x179e400 starts and again at the next hook on that game thread. The callback's apply
// functor 0x179f2f8 writes the carried word there (E212); a changed word = one line with the sender entry
// ([x3] key, [x3+8] slot), old -> new, and the character's HP / max HP now. Same-value applies are not visible.
// At most 10 lines per id per second; the rest are counted and named in the next line. First 128 ids only.
namespace {
struct HpApplyPending {
    bool armed = false;
    u64 key = 0;
    int slot = -1;
    std::vector<std::tuple<u32, u64, u32, s16>> words; // (id, address, word before, owner entry short)
};
thread_local HpApplyPending t_hpapply;
struct HpApplyRate {
    long long sec = 0;
    u32 in_sec = 0;
    u64 held = 0;
};
std::mutex hpapply_mu;
std::map<u32, HpApplyRate> hpapply_rate;
} // namespace

static void HpApplyArm(Session& session, Core::Memory::Memory& memory, u64 x3) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    HpApplyPending& p = t_hpapply;
    p.armed = false;
    p.words.clear();
    const std::vector<u32>& ids = ChrWatchIds();
    if (ids.empty()) return;
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto r64 = [&](u64 a) { return ok(a, 8) ? memory.Read64(a) : u64{0}; };
    const u64 wcm = r64(r64(session.base + 0x59dfe68));
    const u64 obj = wcm ? r64(wcm + 0x540) : 0;
    if (obj == 0) return;
    const std::size_t n = std::min<std::size_t>(ids.size(), 128);
    for (std::size_t i = 0; i < n; ++i) {
        const u32 id = ids[i], g = (id >> 12) & 0xf, idx = id & 0xfff;
        const u64 grp = r64(obj + 0x10 + g * 8);
        if (!ok(grp + 0x10, 4) || static_cast<s32>(idx) >= static_cast<s32>(memory.Read32(grp + 0x10))) continue;
        const u64 at = r64(grp + 0x30) + idx * 4;
        if (!ok(at, 4)) continue;
        const u64 own = r64(grp + 0x18) + idx * 2;
        const s16 owner = ok(own, 2) ? static_cast<s16>(memory.Read16(own)) : s16{-2};
        p.words.emplace_back(id, at, memory.Read32(at), owner);
    }
    if (p.words.empty()) return;
    p.key = ok(x3, 8) ? memory.Read64(x3) : 0;
    p.slot = ok(x3 + 8, 1) ? memory.Read8(x3 + 8) : -1;
    p.armed = true;
}

static void HpApplyResolve(Core::Memory::Memory& memory) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    HpApplyPending& p = t_hpapply;
    if (!p.armed) return;
    p.armed = false;
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const long long sec = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    for (const auto& [id, at, before, owner] : p.words) {
        if (!ok(at, 4)) continue;
        const u32 now = memory.Read32(at);
        if (now == before) continue;
        u64 held = 0;
        {
            std::scoped_lock lk{hpapply_mu};
            HpApplyRate& r = hpapply_rate[id];
            if (r.sec != sec) {
                r.sec = sec;
                r.in_sec = 0;
            }
            if (++r.in_sec > 10) {
                ++r.held;
                continue;
            }
            held = r.held;
            r.held = 0;
        }
        u64 chr = 0;
        {
            std::scoped_lock pl{chr_of_watch_mutex};
            if (const auto it = chr_of_watch.find(id); it != chr_of_watch.end()) chr = it->second;
        }
        const u64 m = ok(chr + 0x2470, 8) ? memory.Read64(chr + 0x2470) : 0;
        const u64 data = ok(m + 0x18, 8) ? memory.Read64(m + 0x18) : 0;
        const std::string hp =
            ok(data + 0x290, 8)
                ? fmt::format("chr HP {} max {}, owner entry {}", static_cast<s32>(memory.Read32(data + 0x290)),
                              static_cast<s32>(memory.Read32(data + 0x294)), owner)
                : fmt::format("chr not known, owner entry {}", owner);
        LOG_INFO(Core_ARM,
                 "Dusk host: chr watch {:#06x}: 0x03 applied from entry {:#x} slot {}: state word {:#010x} -> "
                 "{:#010x} (HP {} -> {}, bits 19-23 {:05b} -> {:05b}); {} now{}",
                 id, p.key, p.slot, before, now, before & 0x7ffff, now & 0x7ffff, (before >> 19) & 0x1f,
                 (now >> 19) & 0x1f, hp, held ? fmt::format(" ({} earlier change(s) not logged, 10 / s limit)", held)
                                              : std::string{});
    }
}

static void LogChrWatch(Session& session, Core::Memory::Memory& memory) {
    if constexpr (kLight) return; // T21 light: diagnostic compiled out
    const std::vector<u32>& ids = ChrWatchIds();
    if (ids.empty()) {
        return;
    }
    static std::atomic<long long> next_ms{0};
    const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    long long due = next_ms.load(std::memory_order_relaxed);
    if (now_ms < due || !next_ms.compare_exchange_strong(due, now_ms + 500, std::memory_order_relaxed)) {
        return;
    }
    const auto ok = [&](u64 a, u64 n) { return a != 0 && memory.IsValidVirtualAddressRange(a, n); };
    const auto r64 = [&](u64 a) { return ok(a, 8) ? memory.Read64(a) : u64{0}; };
    const u64 wcm = r64(r64(session.base + 0x59dfe68));
    const u64 obj = r64(wcm + 0x540);
    static std::mutex mu;
    static std::map<u32, std::string> last;
    for (const u32 id : ids) {
        const u32 g = (id >> 12) & 0xf, idx = id & 0xfff;
        const u64 grp = obj ? r64(obj + 0x10 + g * 8) : 0;
        std::string line;
        if (grp == 0 || !ok(grp + 0x10, 4)) {
            line = "no table";
        } else {
            const s32 count = static_cast<s32>(memory.Read32(grp + 0x10));
            if (static_cast<s32>(idx) >= count) {
                line = fmt::format("index past the group ({} entries)", count);
            } else {
                const u64 own = r64(grp + 0x18), st = r64(grp + 0x30), sy = r64(grp + 0x38);
                const s16 owner = ok(own + idx * 2, 2) ? static_cast<s16>(memory.Read16(own + idx * 2)) : s16{-2};
                const u32 word = ok(st + idx * 4, 4) ? memory.Read32(st + idx * 4) : 0;
                std::string rec;
                if (ok(sy + idx * 12, 12)) {
                    for (u32 k = 0; k < 12; ++k) rec += fmt::format("{:02x}", memory.Read8(sy + idx * 12 + k));
                }
                line = fmt::format("owner entry {} (this console runs it: {}), state word {:#010x} (HP {}, flag bits "
                                   "19-23 {:05b}), sync record {}",
                                   owner, owner >= 0 ? "yes" : "no", word, word & 0x7ffff, (word >> 19) & 0x1f, rec);
            }
        }
        // Hit state (read only; virtue/enemy_handover.md NOT DETERMINED list, tresp_vanish.md READ 5). The character
        // by the game's own walk FUN_71017e7828: [WorldChrMan + 0x4a0 + group x 8] -> {s32 count, +8 entries},
        // 0x38 bytes per entry, character pointer at +0. X = [chr+0x18] (s32 +0x10 = control state, 5 = running;
        // byte +0x20 = the one-way flags, bit 1); data = [[chr+0x2470]+0x18] (s32 +0x290 HP, s32 +0x294 max HP: matched
        // a boss's bar exactly in m8 (T17 logs); T17's +0x388 / +0x38c / +0x3c0 read 0 there - dropped), bytes +0x128 /
        // +0x129 / +0x130, s32 +0x12c (event-warp / standby), u16 +0x1a0 bits 6 / 8); chr u32 +0x12c5 (bit 25),
        // u32 +0x5c8 (AI state), u16 +0x1c50 (the byte +0x1c51 of the claim test). The team byte is not located.
        {
            const u32 g = (id >> 12) & 0xf, idx = id & 0xfff;
            const u64 tab = r64(wcm + 0x4a0 + g * 8);
            const s32 cnt = ok(tab, 4) ? static_cast<s32>(memory.Read32(tab)) : -1;
            const u64 ents = r64(tab + 8);
            const u64 chr = (cnt > static_cast<s32>(idx)) ? r64(ents + idx * 0x38) : 0;
            {
                std::scoped_lock pl{chr_of_watch_mutex}; // for the pc probe's "chr of watch" tag
                if (chr) chr_of_watch[id] = chr; else chr_of_watch.erase(id);
            }
            LogChrWhere(session, memory, id, chr, ok, r64);
            if (chr == 0) {
                line += " | hit state: no character";
            } else {
                const auto r8 = [&](u64 a) { return ok(a, 1) ? memory.Read8(a) : u8{0xff}; };
                const auto r16 = [&](u64 a) { return ok(a, 2) ? memory.Read16(a) : u16{0xffff}; };
                const auto r32 = [&](u64 a) { return ok(a, 4) ? memory.Read32(a) : u32{0xffffffff}; };
                const auto r32u = [&](u64 a) { // unaligned
                    u32 v = 0;
                    for (u32 k = 0; k < 4; ++k) v |= static_cast<u32>(r8(a + k)) << (8 * k);
                    return v;
                };
                const u64 x = r64(chr + 0x18);
                const u64 data = r64(r64(chr + 0x2470) + 0x18);
                line += fmt::format(" | hit state: X ctl {} flags {:#04x}; data HP {} max {} +128 {:#04x} +129 {:#04x} +12c "
                                    "{:#x} +130 {:#04x} +1a0 {:#06x}; chr +12c5 {:#010x} +5c8 {:#x} +1c50 {:#06x}",
                                    x ? static_cast<s32>(r32(x + 0x10)) : -1, x ? r8(x + 0x20) : 0xff,
                                    data ? static_cast<s32>(r32(data + 0x290)) : -1,
                                    data ? static_cast<s32>(r32(data + 0x294)) : -1, data ? r8(data + 0x128) : 0xff,
                                    data ? r8(data + 0x129) : 0xff, data ? r32(data + 0x12c) : 0xffffffffu,
                                    data ? r8(data + 0x130) : 0xff, data ? r16(data + 0x1a0) : 0xffff, r32u(chr + 0x12c5),
                                    r32(chr + 0x5c8), r16(chr + 0x1c50));
            }
        }
        std::scoped_lock lk{mu};
        if (last[id] != line) {
            last[id] = line;
            LOG_INFO(Core_ARM, "Dusk host: chr watch {:#06x}: {}", id, line);
        }
    }
    LogWorldBoxes(session, memory, ok, r64);
    LogStruggles(session, memory, ok, r64);
}

static bool HandleProbe(Session& session, PcProbe::Entry& e, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory) {
    e.ever.store(true, std::memory_order_relaxed);
    if (e.after) {
        const PcProbe::Entry* gate = ProbeAt(e.after);
        if (!gate || !gate->ever.load(std::memory_order_relaxed)) return true;
        if (!e.told_armed.exchange(true)) {
            LOG_INFO(Core_ARM, "Dusk host: pc probe {:#x}: armed ({:#x} has run)", e.off, e.after);
        }
    }
    if (!PcProbe::MsgArmed(e, ProbeNowMs())) return true; // @msg: outside a window, not counted
    const u64 base = session.base;
    const auto r64 = [&](u64 a) -> std::optional<u64> {
        a &= 0x0000ffffffffffffull;
        if (a == 0 || !memory.IsValidVirtualAddressRange(a, 8)) return std::nullopt;
        return memory.Read64(a);
    };
    const u64 fp = jit.GetRegister(29);
    std::string c2 = "?", c3 = "?";
    if (const auto ra2 = r64(fp + 8)) c2 = PcProbe::MainOff(*ra2, base, MainSpan);
    if (const auto fp2 = r64(fp)) {
        if (const auto ra3 = r64(*fp2 + 8)) c3 = PcProbe::MainOff(*ra3, base, MainSpan);
    }
    u64 x[4];
    for (int i = 0; i < 4; ++i) x[i] = jit.GetRegister(i);
    std::string tags;
    {
        std::scoped_lock pl{chr_of_watch_mutex};
        for (int i = 0; i < 4; ++i) {
            if (x[i] == 0) continue;
            for (const auto& [id, chr] : chr_of_watch) {
                if (chr == x[i]) {
                    tags += fmt::format(" [x{} = chr of watch {:#06x}]", i, id);
                    break;
                }
            }
        }
    }
    if (e.chr_only && tags.empty()) return true; // @chr: not about a watched character, not counted
    const u32 n = e.hits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n > e.cap) {
        if (e.cap > 0 && !e.told_cap.exchange(true)) {
            LOG_INFO(Core_ARM, "Dusk host: pc probe {:#x}: cap {} reached, later hits not logged", e.off, e.cap);
        }
        return true;
    }
    LOG_INFO(Core_ARM, "Dusk host: pc probe {:#x} hit #{}: lr={} caller2={} caller3={} x0={:#x} x1={:#x} x2={:#x} "
                       "x3={:#x}{}{}",
             e.off, n, PcProbe::MainOff(jit.GetRegister(30), base, MainSpan), c2, c3, x[0], x[1], x[2], x[3], tags,
             e.msg_type >= 0 ? fmt::format(" (window #{})", e.windows.load(std::memory_order_relaxed)) : "");
    return true;
}

bool Handle(Session& session, u64 pc, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory) {
    using DuskWire::Host::Path;
    const u64 offset = pc - session.base;
    if (PcProbe::Entry* e = ProbeAt(offset); e && memory.Read32(pc) == Pacibsp) {
        CostScope cost{kCostProbe}; // T20
        return HandleProbe(session, *e, jit, memory); // log only; the function runs on at pc + 4
    }
    if (offset == EchoRecvOffset && CbHookOn() && memory.Read32(pc) == Pacibsp) {
        // the 0x03 apply callback, x3 -> sender (read only); the function runs on at pc + 4
        CostScope cost{kCostHp}; // T20 (the echo counts inside are small)
        HpApplyResolve(memory); // T17: the previous callback's applied HP words
        if (EchoOn() || PosPacketsOn()) EchoPollResolve(memory);
        if (EchoOn()) {
            EchoNoteCallback(memory, jit.GetRegister(3));
            EchoSummary(session, memory);
        }
        HpApplyArm(session, memory, jit.GetRegister(3)); // T17 (watched ids only)
        return true;
    }
    if ((offset != SendOffset && offset != RecvOffset && offset != BroadcastOffset && offset != MemberSendOffset &&
         offset != FrameOffset) ||
        memory.Read32(pc) != Pacibsp) {
        return false;
    }
    DuskClient::Client& client = *session.client;
    const DuskClient::ViewFn read = Views(session, memory);
    const u64 lr = jit.GetRegister(30) - session.base;
    MemberRecvResolve(memory);      // T12 member watch: the previous member poll's result (read only)
    {
        CostScope cost{kCostHp};
        HpApplyResolve(memory); // T17: HP words the previous 0x03 callback applied (read only)
    }
    if (EchoOn() || PosPacketsOn()) {
        CostScope cost{kCostEcho};
        EchoPollResolve(memory); // the previous member poll's result (read only)
        if (EchoOn()) EchoSummary(session, memory);
    }
    LoadWatchHook(session, memory); // T10 load watch (read only, log only)
    // Every hook replaces a PACIBSP: carrying on (PC = pc + 4, already set) skips only the
    // pointer signing, which the JIT does not check.
    if (offset == FrameOffset) {
        client.OnFrame(read); // timed views, the Handed batch; the function runs on unchanged
        LogSessionClock(session, memory); // read-only: the netclock state (every 10 s synced, 60 s not)
        LogPositions(session, memory);    // T18 position log (read only; EDEN_NX2_DUSK_POS_LOG=0 = off)
        VoicePosTick(session, memory);    // proximity voice (PROTOTYPE): own position, read only
        VoiceHeadTick(session, memory);   // voice icon over heads (ours): camera + characters, read only
        ForgeProbeTick(session, memory);  // EDEN_NX2_DUSK_FORGEPROBE (T26, read-only, log only)
        CostSummary();                    // T20
        return true;
    }
    if (offset == BroadcastOffset) {
        // 0x1cd8014(session, type, data, size, 0): to every peer; never skipped
        const u8 type = static_cast<u8>(jit.GetRegister(1));
        const u32 size = static_cast<u32>(jit.GetRegister(3));
        const std::string payload = ReadPayload(memory, jit.GetRegister(2), size);
        LOG_INFO(Core_ARM, "Dusk host: game -> all type={:#x} size={} data={} lr={:#x}", type, size, Hex(payload), lr);
        LoadWatchGameSent(session, memory, type);
        if (type == 0x59) LogTresp59(session, memory, "game -> all", payload);
        MemberWatchNote(false, HostKey, -1, type, payload, size, " (broadcast 0x1cd8014: to every peer)");
        client.OnHostSend(Path::Broadcast, type, static_cast<u32>(lr), payload, read);
        return true;
    }
    const u64 entry = jit.GetRegister(1);
    if (entry == 0) {
        return true;
    }
    const u64 key = memory.Read64(entry + 0x10);
    const u8 type = static_cast<u8>(jit.GetRegister(2));
    if (offset == MemberSendOffset || offset == SendOffset) {
        LoadWatchGameSent(session, memory, type); // own 0x94 on any send path ends the load watch
        if (type == 0x74 && key == HostKey) ForgeProbeTrigger("game -> Host 0x74"); // T26 forge probe
        if (type == 0x32 && key == HostKey) MemberWatchJoin(); // T12 member watch window opens
    }
    if (offset == MemberSendOffset) {
        if (EchoOn() && (type == 0x00 || type == 0x02 || type == 0x03)) {
            EchoNoteSend(type, key, memory.Read8(entry + 0xd1)); // echo log: count only
        }
        const u64 data = jit.GetRegister(3);
        const u32 size = static_cast<u32>(jit.GetRegister(4));
        if (DuskLoad::MemberType(type) && LW().members_open.load(std::memory_order_relaxed)) {
            const bool fan = std::find(std::begin(FanoutReturns), std::end(FanoutReturns), lr) != std::end(FanoutReturns);
            MemberWatchNote(false, key, memory.Read8(entry + 0xd1), type, ReadPayload(memory, data, std::min<u32>(size, 48)),
                            size, key == HostKey ? (fan ? " (Host copy of a fan-out)" : " (Host entry)")
                                                 : (fan ? " (fan-out copy)" : " (member send)"));
        }
        if (key != HostKey) {
            // a send to a member entry: reported / relayed only when the policy says so
            const u8 f = client.FlagsFor(type, Path::Member);
            const u8 slot = memory.Read8(entry + 0xd1);
            if (type == 0x59 && IsOtherConsole(key, slot)) {
                LogTresp59(session, memory, "game -> member", ReadPayload(memory, data, size));
            }
            if (!(f & (DuskWire::Host::ReportMemberSend | DuskWire::Host::RelayMember |
                       DuskWire::Host::MuteMember)) ||
                !IsOtherConsole(key, slot)) {
                return true;
            }
            const std::string payload = ReadPayload(memory, data, size);
            if (client.OnMemberSend(key, type, static_cast<u32>(lr), payload, read).skip) {
                jit.SetPC(jit.GetRegister(30)); // carried by the server ("relay") or muted: skip the send
            }
            return true;
        }
        const bool fanout = std::find(std::begin(FanoutReturns), std::end(FanoutReturns), lr) != std::end(FanoutReturns);
        const bool continuation =
            !fanout && t_direct.armed && t_direct.type == type && t_direct.data == data && t_direct.size == size;
        if (continuation) {
            t_direct.armed = false;
        }
        const std::string payload = continuation ? std::string{} : ReadPayload(memory, data, size);
        // not logged for the movement streams 0x00 / 0x02 / 0x03 (~70 lines/s per console, E854: 40k of
        // 0x02 alone - frame time on every console for nothing); the rare fan-out types still are
        if (fanout && type != 0x00 && type != 0x02 && type != 0x03) {
            LOG_INFO(Core_ARM, "Dusk host: game -> all (Host copy) type={:#x} size={} data={} lr={:#x}", type, size,
                     Hex(payload), lr);
        }
        if (type == 0x59 && !continuation) {
            LogTresp59(session, memory, fanout ? "game -> all (Host copy)" : "game -> Host (member path)", payload);
        }
        if (client.OnHostMemberSend(fanout, continuation, type, static_cast<u32>(lr), payload, read).skip) {
            jit.SetPC(jit.GetRegister(30)); // skip the send; callers ignore the result
        }
        return true;
    }
    if (offset == SendOffset) {
        if (key != HostKey) {
            return true;
        }
        const u64 data = jit.GetRegister(3);
        const u32 size = static_cast<u32>(jit.GetRegister(4));
        const std::string payload = ReadPayload(memory, data, size);
        LOG_INFO(Core_ARM, "Dusk host: game -> Host type={:#x} size={} data={} lr={:#x}", type, size, Hex(payload), lr);
        if (type == 0x59) LogTresp59(session, memory, "game -> Host", payload);
        t_direct = DirectPass{true, type, data, size};
        if (client.OnHostSend(Path::Direct, type, static_cast<u32>(lr), payload, read).skip) {
            t_direct.armed = false;
            jit.SetPC(jit.GetRegister(30)); // 0x1cd79d0 skipped whole (void), as "hostlink sink"
        }
        return true;
    }
    // RecvOffset: the receive from one entry, polled every frame per type
    LogSessionClock(session, memory); // read-only netclock state, every 10 s (the frame hook stops in a match)
    {
        CostScope cost{kCostChrWatch};
        LogChrWatch(session, memory); // EDEN_NX2_DUSK_CHR_WATCH (read-only, lab)
    }
    {
        CostScope cost{kCostForge};
        LogForgeWatch(session, memory, nullptr); // EDEN_NX2_DUSK_FORGE_WATCH (read-only, log only)
        ForgeProbeTick(session, memory);         // EDEN_NX2_DUSK_FORGEPROBE (T26, read-only, log only)
    }
    LogPositions(session, memory); // T18 / T20 position log (read only; sampled every 50 ms)
    VoicePosTick(session, memory); // proximity voice (PROTOTYPE): own position, read only
    VoiceHeadTick(session, memory); // voice icon over heads (ours): camera + characters, read only
    CostSummary();                 // T20 "Dusk cost:" every 10 s
    const u64 buf = jit.GetRegister(3);
    const u32 max = static_cast<u32>(jit.GetRegister(4));
    // The server clock answer 0x39 ("netclock on"): the session takes it only from the entry whose key is
    // [session+0x678] (0x1cd2544-0x1cd2550; x0 here = the session). On the match host that is the Host
    // entry (all ones, run C owner2); a member may name another entry there (its Host link). The answer is
    // handed on that entry, so the console syncs whichever entry it expects it from.
    bool host_poll = key == HostKey;
    if (type == NetClockType) {
        const u64 s = jit.GetRegister(0);
        const u64 expect =
            memory.IsValidVirtualAddressRange(s + SessionClockFrom, sizeof(u64)) ? memory.Read64(s + SessionClockFrom) : 0;
        if (expect != 0 && expect != HostKey) {
            if (key == HostKey) {
                return true; // not here: the session would refuse it (the real receive runs)
            }
            if (key == expect) {
                host_poll = true;
                if (!t_clock_noted) {
                    t_clock_noted = true;
                    LOG_INFO(Core_ARM, "Dusk host: netclock: this console takes the server clock 0x39 only from "
                                       "entry {:#x} ([session+0x678]), not the Host entry: the answer is handed "
                                       "there", expect);
                }
            }
        }
    }
    if (!host_poll) {
        auto m = client.OnMemberPoll(key, type, max); // a message the server relayed from that console
        if (!m) {
            MemberRecvArm(memory, key, memory.Read8(entry + 0xd1), type, buf, max, jit.GetRegister(5)); // T12
            if ((type == 0x00 || type == 0x02 || type == 0x03) && (EchoOn() || PosPacketsOn())) { // read only
                CostScope cost{kCostEcho};
                EchoPollArm(memory, type, key, memory.Read8(entry + 0xd1), buf, max, jit.GetRegister(5));
            }
            return true; // the game's own receive runs
        }
        MemberWatchNote(true, key, memory.Read8(entry + 0xd1), type, *m, static_cast<long long>(m->size()),
                        " (server relay)");
        if (buf != 0 && !m->empty()) memory.WriteBlock(buf, m->data(), m->size());
        if (const u64 out = jit.GetRegister(5); out != 0 && memory.IsValidVirtualAddressRange(out, sizeof(float))) {
            // the sender's time stamp: this console's own game clock G (f32 [main+0x5b79310]) = "sent
            // just now". It was 0.0, which is outside the +/- 30 s window ([session+0x30]) of a console
            // synced to the server clock by "netclock on" (G ~ 34000 s): run B / E861 lost players then
            // (virtue/remote_movement_timing.md). Unsynced, nothing checks it, as before.
            u32 g = 0;
            if (const u64 at = session.base + GameClockOffset; memory.IsValidVirtualAddressRange(at, sizeof(u32))) {
                g = memory.Read32(at);
            }
            memory.WriteBlock(out, &g, sizeof(g));
        }
        jit.SetRegister(0, m->size());
        jit.SetPC(jit.GetRegister(30));
        return true;
    }
    if (type == 0x57 && t_powers_due) {
        t_powers_due = false;
        LogPowersStore(memory, session.base, t_powers_slot);
    }
    DuskClient::Client::PollAnswer a = client.OnHostPoll(type, max, read);
    if (a.poll_note != 0) {
        LOG_INFO(Core_ARM, "Dusk host: game polls Host for type={:#x} ({}) lr={:#x}", type,
                 a.poll_note == 1 ? std::string{"first time"} : fmt::format("again after {:.1f} s", a.gap_ms / 1000.0),
                 lr);
    }
    if (!a.handed) {
        if (a.sink) {
            jit.SetRegister(0, 0); // nothing on this entry: the caller's walk goes on
            jit.SetPC(jit.GetRegister(30));
        }
        return true; // nothing from the Host: the real receive runs
    }
    const u32 written = static_cast<u32>(std::min<size_t>(a.data.size(), max));
    if (type == NetClockType && written == 4) {
        // What the sync 0x1cd2574-0x1cd27a0 adds to the answer it takes, read here the same way:
        //  (a) (tick now - [session+0x14d8]) / freq ([[GOT 0x59e0a60]]): the request tick is written only when
        //      the console's own send filter 0x1cd0800 lets the 0x39 out (0x1cd0900); run G owner3 refused it
        //      ([session+0x1568]) while our hook still passed the request on -> tick 0 -> + its PC uptime;
        //  (b) 0.0005 x u32 [link+0xc8] (half the Host link's round trip in ms), link = [session+0x668], only
        //      when [session+0x728] != 0, link != 0 and u32 [link+0xb8] != 0 (0x1cd2574-0x1cd25e4, 0x1cd2704);
        //      run H owner2: +0.75 s (its Host link is the other console's P2P link);
        //  (c) 0.5 x 0.001 x u32 [session+0x1324] when byte [session+0x1320] == 0 (else a frame value, NOT read:
        //      taken as 0) (0x1cd2714-0x1cd2744).
        // The answer handed is lowered by (a) + (b) + (c), so every console's clock = the server's at the answer
        // (run H: owner3 0.02 s behind the server, owner2 0.75 s ahead -> owner3 saw owner2 late).
        const u64 s = jit.GetRegister(0);
        const auto ok = [&](u64 at, u64 n) { return at != 0 && memory.IsValidVirtualAddressRange(at, n); };
        const u64 got = session.base + TickFreqGot;
        const u64 fp = ok(got, 8) ? memory.Read64(got) : 0;
        const u64 freq = ok(fp, 8) ? memory.Read64(fp) : 0;
        const u64 asked = ok(s + SessionClockAskedTick, 8) ? memory.Read64(s + SessionClockAskedTick) : 0;
        double add_tick = 0.0, add_link = 0.0, add_half = 0.0;
        if (freq != 0 && t_guest_ticks != 0 && t_guest_ticks >= asked) {
            add_tick = static_cast<double>(t_guest_ticks - asked) / static_cast<double>(freq);
        }
        if (ok(s + 0x728, 8) && memory.Read64(s + 0x728) != 0 && ok(s + 0x668, 8)) {
            const u64 link = memory.Read64(s + 0x668);
            if (ok(link + 0xc8, 4) && memory.Read32(link + 0xb8) != 0) {
                add_link = 0.0005 * static_cast<double>(memory.Read32(link + 0xc8));
            }
        }
        if (ok(s + 0x1324, 4) && memory.Read8(s + 0x1320) == 0) {
            add_half = 0.0005 * static_cast<double>(memory.Read32(s + 0x1324));
        }
        const double add = add_tick + add_link + add_half;
        if (std::isfinite(add) && add > 0.0) {
            float v;
            std::memcpy(&v, a.data.data(), 4);
            if (std::isfinite(v)) {
                const float fixed = static_cast<float>(static_cast<double>(v) - add);
                if (std::isfinite(fixed)) {
                    std::memcpy(a.data.data(), &fixed, 4);
                    LOG_INFO(Core_ARM, "Dusk host: netclock: the game will add {:.3f} s to the answer (request tick {:#x}: "
                                       "{:.3f} s, Host link half round trip {:.3f} s, +0x1324 half {:.3f} s); answer {:.3f} "
                                       "handed as {:.3f}, so the clock it computes is the server's",
                             add, asked, add_tick, add_link, add_half, v, fixed);
                }
            }
        }
    }
    if (buf != 0 && written != 0) {
        memory.WriteBlock(buf, a.data.data(), written);
    }
    if (type == 0x5e || type == 0x51) {
        t_box_mark.store(true); // the world-box log once more at the next watch tick
    }
    if (!a.repeat) {
        LOG_INFO(Core_ARM, "Dusk host: Host -> game type={:#x} size={} (max {}) data={} lr={:#x} id={}", type, written,
                 max, Hex(std::string_view{a.data}.substr(0, written)), lr, a.id);
        ProbeMessage(type, std::string_view{a.data}.substr(0, written)); // pc probe @msg arm (log only)
        if (type == 0x59) LogTresp59(session, memory, "Host -> game", std::string_view{a.data}.substr(0, written));
        if (type == 0x76) LogForgeWatch(session, memory, "Host 0x76");
        if (type == 0x74) ForgeProbeTrigger("Host -> game 0x74"); // T26 forge probe
        if (type == 0x50) LogForgeWatch(session, memory, "Host 0x50");
        if (type == 0x51) LoadWatchStart(session, memory); // T10 load watch
    }
    if (type == 0x57) {
        t_powers_due = true;
        t_powers_slot = memory.Read8(entry + 0xd1);
        LOG_INFO(Core_ARM, "Dusk host: powers: 0x57 handed on the Host entry, slot byte (+0xd1) {} - 0xd4e620 "
                           "stores it as the Powers of the player data in that slot (the next 0x57 poll logs it)",
                 t_powers_slot);
    }
    jit.SetRegister(0, written);
    jit.SetPC(jit.GetRegister(30));
    return true;
}

void Shutdown() {
    LoadWatchStop();
#ifdef DUSK_VOICE
    DuskVoice::EngineStop();
#endif
    {
        std::scoped_lock lock{sessions_mutex};
        current.reset();
    }
    {
        std::scoped_lock lock{client_mutex};
        net_client.reset();
        retiring.reset();
        channel_set = false;
    }
}

} // namespace Core::DuskHost
