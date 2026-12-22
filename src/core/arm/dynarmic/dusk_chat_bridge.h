// Text chat bridge (TEXT_CHAT_PLAN, 2026-11-27): the hand-over between the thin client's network thread
// (dusk_client.cpp: NetShare's Host channel) and the frontend's chat overlay (src/lichii/render/
// dusk_chat_overlay.cpp). Header only, no game memory, no emulator state: chat never touches the game.
// Also the "side message" lane the party panel / voice can reuse for their own Host-channel types.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dusk_chat.h"
#include "dusk_party.h" // TEMPORARY / NOT RETAIL: party panel types share this lane

namespace DuskChatBridge {

struct State {
    std::mutex m;
    std::deque<std::string> in;  // server -> overlay (encoded dusk_chat.h messages)
    std::deque<std::string> out; // overlay -> server
    std::atomic<bool> link{false};
};
inline State& S() {
    static State s;
    return s;
}

// ---- network thread (dusk_client.cpp)
// Maximum serialized size of any valid server -> client side-lane message (ChatDeliver/Status/Roster, PartyStatus).
constexpr std::size_t kMaxSideMessageBytes = 4096;

// true = a side-lane type (chat, or the party panel's 133 - TEMPORARY / NOT RETAIL).
// Enforces link-ready state, server->client direction (rejects client-only types 28/29/30), and payload size cap.
inline bool FromServer(std::string_view m) {
    if (m.empty()) return false;
    const auto type = static_cast<std::uint8_t>(m[0]);
    if (!DuskParty::IsSideType(type)) return false;
    if (!S().link.load(std::memory_order_acquire) || !DuskParty::IsServerSideType(type) ||
        m.size() < 2 || m.size() > kMaxSideMessageBytes) {
        return true; // side-lane type consumed and dropped (never forwarded to Host channel)
    }
    std::scoped_lock lock{S().m};
    S().in.emplace_back(m);
    while (S().in.size() > 256) S().in.pop_front();
    return true;
}
inline void TakeOutgoing(std::vector<std::string>& to) {
    std::scoped_lock lock{S().m};
    while (!S().out.empty()) {
        to.push_back(std::move(S().out.front()));
        S().out.pop_front();
    }
}
inline void SetLink(bool up) { S().link = up; }

// ---- frontend (Qt thread)
inline void ToServer(std::string msg) {
    std::scoped_lock lock{S().m};
    if (S().out.size() < 64) S().out.push_back(std::move(msg)); // the server rate-limits; this only bounds memory
}
inline void TakeIncoming(std::vector<std::string>& to) {
    std::scoped_lock lock{S().m};
    while (!S().in.empty()) {
        to.push_back(std::move(S().in.front()));
        S().in.pop_front();
    }
}
inline bool LinkUp() { return S().link; }

// ---- proximity voice -> overlay: who is talking, by chat roster tag (the server hands voice the same tag).
// Voice calls SetTalking from any thread; the overlay draws a marker next to that name.
struct Talk {
    std::mutex m;
    std::vector<std::uint32_t> tags; // talking now (small: <= 8)
    bool self = false;               // this player is sending voice
};
inline Talk& T() {
    static Talk t;
    return t;
}
inline void SetTalking(std::uint32_t tag, bool on) {
    std::scoped_lock lock{T().m};
    auto& v = T().tags;
    for (auto it = v.begin(); it != v.end(); ++it)
        if (*it == tag) {
            if (!on) v.erase(it);
            return;
        }
    if (on && v.size() < 16) v.push_back(tag);
}
inline void SetSelfTalking(bool on) {
    std::scoped_lock lock{T().m};
    T().self = on;
}
inline std::vector<std::uint32_t> Talking(bool* self) {
    std::scoped_lock lock{T().m};
    if (self) *self = T().self;
    return T().tags;
}

// ---- voice "toggle" talk mode (PROTOTYPE, not retail): the mic is latched ON by one press of the talk key until the
// next press. The overlay shows a "MIC ON" strip for as long as it is latched, and the engine's short notices.
struct MicLatch {
    std::mutex m;
    bool on = false;
    std::string key;                 // the talk key, for the hint ("B")
    std::deque<std::string> notices; // short local lines for the overlay ("Mic ON ...")
    std::string strip;               // PostStrip: shown as the overlay's strip (voice mode key)
};
inline MicLatch& ML() {
    static MicLatch l;
    return l;
}
inline void PostNotice(std::string text) {
    std::scoped_lock lock{ML().m};
    if (ML().notices.size() < 16) ML().notices.push_back(std::move(text));
}
inline void TakeNotices(std::vector<std::string>& to) {
    std::scoped_lock lock{ML().m};
    for (auto& n : ML().notices) to.push_back(std::move(n));
    ML().notices.clear();
}
// a strip on top of the chat overlay for a few seconds (voice mode key, owner 2026-11-29); the newest wins
inline void PostStrip(std::string text) {
    std::scoped_lock lock{ML().m};
    ML().strip = std::move(text);
}
inline std::string TakeStrip() {
    std::scoped_lock lock{ML().m};
    std::string s = std::move(ML().strip);
    ML().strip.clear();
    return s;
}
inline void SetMicLatched(bool on, const std::string& key) {
    std::scoped_lock lock{ML().m};
    ML().on = on;
    ML().key = key;
}
inline bool MicLatched(std::string* key) {
    std::scoped_lock lock{ML().m};
    if (key) *key = ML().key;
    return ML().on;
}

// ---- local chat commands (proximity voice settings: /voice, /vol, /mic, /ptt; PROTOTYPE, not retail): the voice
// engine sets a handler; the overlay asks it first. true = handled, `reply` is shown as a notice. Any thread.
using LocalCommandFn = std::function<bool(const std::string& line, std::string& reply)>;
struct LocalCmd {
    std::mutex m;
    LocalCommandFn fn;
    std::vector<std::pair<std::string, LocalCommandFn>> extra; // AddLocalCommand: asked before fn
};
inline LocalCmd& L() {
    static LocalCmd l;
    return l;
}
// the chat box is open (it takes every key): voice push-to-talk must not fire while the player types its key
inline std::atomic<bool>& TypingFlag() {
    static std::atomic<bool> t{false};
    return t;
}
inline void SetTyping(bool on) { TypingFlag().store(on, std::memory_order_relaxed); }
inline bool Typing() { return TypingFlag().load(std::memory_order_relaxed); }

inline void SetLocalCommand(LocalCommandFn fn) {
    std::scoped_lock lock{L().m};
    L().fn = std::move(fn);
}
// a further handler under a name (the voice icon's /voicehead; ours); the same name replaces the old one
inline void AddLocalCommand(const std::string& name, LocalCommandFn fn) {
    std::scoped_lock lock{L().m};
    for (auto& [n, f] : L().extra)
        if (n == name) {
            f = std::move(fn);
            return;
        }
    L().extra.emplace_back(name, std::move(fn));
}
inline bool LocalCommand(const std::string& line, std::string& reply) {
    LocalCommandFn fn;
    std::vector<LocalCommandFn> extra;
    {
        std::scoped_lock lock{L().m};
        fn = L().fn;
        for (const auto& e : L().extra) extra.push_back(e.second);
    }
    for (const auto& f : extra)
        if (f && f(line, reply)) return true;
    return fn && fn(line, reply);
}

} // namespace DuskChatBridge
