// Proximity voice chat (PROTOTYPE, plans/proximity_voice_PLAN.md). NOT RETAIL: the original game had no voice
// chat; this is our own addition. It touches no game code.
//
// Shared by dusk-relay (routing) and the thin client (send / receive). No GNS, no emulator, no audio library.
//
// Voice frame = ONE GNS message on lane kLane (unreliable, lowest priority: game traffic always goes first).
// Integers / floats little-endian.
//   client -> relay  Up    : u8 kFrameVoice | u8 kUpAudio | u16 seq | u8 flags | u8 channel | f32 x,y,z | opus
//   client -> relay  State : u8 kFrameVoice | u8 kUpState | u8 listen (0 off / 1 on) | f32 x,y,z | u8 have_pos
//   relay  -> client Down  : u8 kFrameVoice | u8 kDownAudio | u16 speaker tag | u16 seq | u8 flags | u8 channel |
//                            f32 x,y,z (speaker) | opus
//   client -> relay  Control (reliable): u8 kFrameVoice | u8 kUpControl | u8 op (1 mute / 2 unmute) | u16 tag
//   relay  -> client Config  (reliable): u8 kFrameVoice | u8 kDownConfig | u8 enabled | u16 own tag | f32 near |
//                                        f32 far | u8 max_streams | u8 partner_always
// Version safety: a client asks with "voice=1" in its hello and sends voice frames ONLY after the relay's Config
// (an older relay drops a link on an unknown frame byte and never sends Config); the relay sends voice frames
// only to links that asked (an older client would drop the link the same way).
// Lanes: each side configures the lanes it SENDS on (GNS: the two directions are unrelated), so lane 2 needs no
// agreement. Speaker tags are small per-room numbers (never an address, pass or key).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace DuskVoice {

constexpr std::uint8_t kFrameVoice = 4;      // after the share frames 0..2 and the peer frame 3
constexpr int kLane = 2;                     // lane 0 share, lane 1 peer, lane 2 voice
constexpr std::uint8_t kUpAudio = 1, kUpState = 2, kUpControl = 3, kDownAudio = 0x81, kDownConfig = 0x82;
constexpr std::size_t kUpControlBytes = 5, kDownConfigBytes = 1 + 1 + 1 + 2 + 4 + 4 + 1 + 1;
constexpr std::size_t kMaxOpus = 400;        // one or two 20 ms Opus frames at <= 64 kbit/s
constexpr std::size_t kUpAudioHead = 1 + 1 + 2 + 1 + 1 + 12;
constexpr std::size_t kUpStateBytes = 1 + 1 + 1 + 12 + 1;
constexpr std::size_t kDownAudioHead = 1 + 1 + 2 + 2 + 1 + 1 + 12;

// flags
constexpr std::uint8_t kFlagEnd = 1;   // last frame of a talk spurt
constexpr std::uint8_t kFlagPtt = 2;   // push-to-talk (else voice activation)
// channels
enum class Channel : std::uint8_t { Near = 0, Team = 1, Lobby = 2 };

struct Vec3 {
    float x = 0, y = 0, z = 0;
};
inline float Dist(const Vec3& a, const Vec3& b) {
    const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// ------------------------------------------------------------------ little-endian helpers
namespace detail {
inline void PutU16(std::string& s, std::uint16_t v) {
    s.push_back(static_cast<char>(v & 255));
    s.push_back(static_cast<char>(v >> 8));
}
inline void PutF32(std::string& s, float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    for (int i = 0; i < 4; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 255));
}
inline std::uint16_t GetU16(const unsigned char* p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); }
inline float GetF32(const unsigned char* p) {
    const std::uint32_t v = p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
inline bool Finite(const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
inline void PutVec(std::string& s, const Vec3& v) {
    PutF32(s, v.x);
    PutF32(s, v.y);
    PutF32(s, v.z);
}
inline Vec3 GetVec(const unsigned char* p) { return {GetF32(p), GetF32(p + 4), GetF32(p + 8)}; }
} // namespace detail

// ------------------------------------------------------------------ frames
struct UpAudio {
    std::uint16_t seq = 0;
    std::uint8_t flags = 0;
    Channel channel = Channel::Near;
    Vec3 pos;
    std::string opus;
};
struct UpState {
    bool listen = false;
    bool have_pos = false;
    Vec3 pos;
};
struct DownAudio {
    std::uint16_t speaker = 0;
    std::uint16_t seq = 0;
    std::uint8_t flags = 0;
    Channel channel = Channel::Near;
    Vec3 pos;
    std::string opus;
};

inline std::string Encode(const UpAudio& f) {
    std::string s;
    s.reserve(kUpAudioHead + f.opus.size());
    s.push_back(static_cast<char>(kFrameVoice));
    s.push_back(static_cast<char>(kUpAudio));
    detail::PutU16(s, f.seq);
    s.push_back(static_cast<char>(f.flags));
    s.push_back(static_cast<char>(f.channel));
    detail::PutVec(s, f.pos);
    s += f.opus;
    return s;
}
inline std::string Encode(const UpState& f) {
    std::string s;
    s.push_back(static_cast<char>(kFrameVoice));
    s.push_back(static_cast<char>(kUpState));
    s.push_back(static_cast<char>(f.listen ? 1 : 0));
    detail::PutVec(s, f.pos);
    s.push_back(static_cast<char>(f.have_pos ? 1 : 0));
    return s;
}
inline std::string Encode(const DownAudio& f) {
    std::string s;
    s.reserve(kDownAudioHead + f.opus.size());
    s.push_back(static_cast<char>(kFrameVoice));
    s.push_back(static_cast<char>(kDownAudio));
    detail::PutU16(s, f.speaker);
    detail::PutU16(s, f.seq);
    s.push_back(static_cast<char>(f.flags));
    s.push_back(static_cast<char>(f.channel));
    detail::PutVec(s, f.pos);
    s += f.opus;
    return s;
}
// 0 if not a voice frame / malformed; else the kind byte.
inline std::uint8_t KindOf(std::string_view m) {
    if (m.size() < 2 || static_cast<std::uint8_t>(m[0]) != kFrameVoice) return 0;
    return static_cast<std::uint8_t>(m[1]);
}
inline bool Decode(std::string_view m, UpAudio& f) {
    if (KindOf(m) != kUpAudio || m.size() < kUpAudioHead + 1 || m.size() > kUpAudioHead + kMaxOpus) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(m.data());
    f.seq = detail::GetU16(p + 2);
    f.flags = p[4];
    if (p[5] > 2) return false;
    f.channel = static_cast<Channel>(p[5]);
    f.pos = detail::GetVec(p + 6);
    if (!detail::Finite(f.pos)) return false;
    f.opus.assign(m.substr(kUpAudioHead));
    return true;
}
inline bool Decode(std::string_view m, UpState& f) {
    if (KindOf(m) != kUpState || m.size() != kUpStateBytes) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(m.data());
    if (p[2] > 1 || p[15] > 1) return false;
    f.listen = p[2] == 1;
    f.pos = detail::GetVec(p + 3);
    f.have_pos = p[15] == 1 && detail::Finite(f.pos);
    return true;
}
inline bool Decode(std::string_view m, DownAudio& f) {
    if (KindOf(m) != kDownAudio || m.size() < kDownAudioHead + 1 || m.size() > kDownAudioHead + kMaxOpus)
        return false;
    const auto* p = reinterpret_cast<const unsigned char*>(m.data());
    f.speaker = detail::GetU16(p + 2);
    f.seq = detail::GetU16(p + 4);
    f.flags = p[6];
    if (p[7] > 2) return false;
    f.channel = static_cast<Channel>(p[7]);
    f.pos = detail::GetVec(p + 8);
    if (!detail::Finite(f.pos)) return false;
    f.opus.assign(m.substr(kDownAudioHead));
    return true;
}

struct UpControl {
    std::uint8_t op = 0; // 1 mute, 2 unmute
    std::uint16_t tag = 0;
};
struct DownConfig {
    bool enabled = false;
    std::uint16_t own_tag = 0;
    float near_m = 15, far_m = 40;
    std::uint8_t max_streams = 3;
    bool partner_always = true;
};
inline std::string Encode(const UpControl& f) {
    std::string s;
    s.push_back(static_cast<char>(kFrameVoice));
    s.push_back(static_cast<char>(kUpControl));
    s.push_back(static_cast<char>(f.op));
    detail::PutU16(s, f.tag);
    return s;
}
inline bool Decode(std::string_view m, UpControl& f) {
    if (KindOf(m) != kUpControl || m.size() != kUpControlBytes) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(m.data());
    if (p[2] != 1 && p[2] != 2) return false;
    f.op = p[2];
    f.tag = detail::GetU16(p + 3);
    return true;
}
inline std::string Encode(const DownConfig& f) {
    std::string s;
    s.push_back(static_cast<char>(kFrameVoice));
    s.push_back(static_cast<char>(kDownConfig));
    s.push_back(static_cast<char>(f.enabled ? 1 : 0));
    detail::PutU16(s, f.own_tag);
    detail::PutF32(s, f.near_m);
    detail::PutF32(s, f.far_m);
    s.push_back(static_cast<char>(f.max_streams));
    s.push_back(static_cast<char>(f.partner_always ? 1 : 0));
    return s;
}
inline bool Decode(std::string_view m, DownConfig& f) {
    if (KindOf(m) != kDownConfig || m.size() != kDownConfigBytes) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(m.data());
    f.enabled = p[2] == 1;
    f.own_tag = detail::GetU16(p + 3);
    f.near_m = detail::GetF32(p + 5);
    f.far_m = detail::GetF32(p + 9);
    f.max_streams = p[13];
    f.partner_always = p[14] == 1;
    return std::isfinite(f.near_m) && std::isfinite(f.far_m) && f.near_m >= 0.f && f.far_m > f.near_m &&
           f.far_m <= 10000.f;
}

// ------------------------------------------------------------------ routing (relay side, pure)
struct Rules {
    bool enabled = false;          // global switch (off = no VoiceConfig is sent, every frame dropped)
    float near_m = 15.f;           // full volume up to here (client side; the server only uses far_m)
    float far_m = 40.f;            // nobody beyond this hears a Near frame
    bool partner_always = true;    // the duo partner hears Near frames at any distance
    int max_streams = 3;           // speakers a listener receives at once
    double kbps = 48;              // per speaker, bytes of Up frames
    double pps = 60;               // per speaker, Up frames per second
    std::int64_t pos_stale_ms = 2000; // a position older than this is unknown (only partner / team routing)
    std::int64_t active_ms = 400;     // a stream counts as active this long after its last frame
};

struct Member {
    std::uint16_t tag = 0;
    bool listen = false;           // voice switched on by the player (State frames)
    bool banned = false;           // admin: no voice at all (neither talk nor hear)
    std::optional<std::uint16_t> partner;
    std::set<std::uint16_t> muted; // tags this member muted (they never reach it)
    std::string group;             // the match it is in (the relay sets it); "" = none (hub): hears / reaches nobody
    Vec3 pos;
    std::int64_t pos_ms = -1;      // -1 = never
    // token bucket for Up frames
    double tok_bytes = 0, tok_pkts = 0;
    std::int64_t tok_ms = -1;
    // listener side: speakers it currently receives -> last frame time
    std::map<std::uint16_t, std::int64_t> active;
    // counters
    std::uint64_t up = 0, up_drop_rate = 0, down = 0, down_capped = 0;
};

class Router {
public:
    explicit Router(Rules r = {}) : rules_{r} {}
    Rules& rules() { return rules_; }
    // Optional extra gate (the relay sets it from text chat: same groups, mutes, admin mute / ban, chat off):
    // false = the listener does not get this speaker's frame. Unset = only the rules above.
    std::function<bool(std::uint16_t listener, std::uint16_t speaker, Channel channel)> may_hear;
    Member& Add(std::uint16_t tag) {
        Member& m = members_[tag];
        m.tag = tag;
        return m;
    }
    void Remove(std::uint16_t tag) {
        members_.erase(tag);
        for (auto& [t, m] : members_) m.active.erase(tag);
    }
    Member* Find(std::uint16_t tag) {
        const auto it = members_.find(tag);
        return it == members_.end() ? nullptr : &it->second;
    }
    void OnState(std::uint16_t tag, const UpState& s, std::int64_t now_ms) {
        Member* m = Find(tag);
        if (!m) return;
        m->listen = s.listen;
        if (s.have_pos) {
            m->pos = s.pos;
            m->pos_ms = now_ms;
        }
    }
    struct Out {
        std::uint16_t to;
        float dist; // -1 = not by distance (partner / team / lobby)
    };
    // The listeners this frame goes to (the Down frame is the same for all of them).
    std::vector<Out> Route(std::uint16_t from, const UpAudio& f, std::int64_t now_ms) {
        std::vector<Out> out;
        if (!rules_.enabled) return out;
        Member* s = Find(from);
        if (!s || s->banned || !s->listen || s->group.empty()) return out;
        if (!Admit(*s, kUpAudioHead + f.opus.size(), now_ms)) {
            s->up_drop_rate++;
            return out;
        }
        s->up++;
        s->pos = f.pos; // the newest position of a talking member
        s->pos_ms = now_ms;
        for (auto& [tag, l] : members_) {
            if (tag == from || !l.listen || l.banned || l.muted.count(from) || l.group != s->group) continue;
            const bool partner = s->partner && *s->partner == tag;
            float d = -1;
            bool send = false;
            switch (f.channel) {
            case Channel::Team: send = partner; break;
            case Channel::Lobby: send = false; break; // hub / party groups: not in this prototype
            case Channel::Near:
                if (partner && rules_.partner_always) {
                    send = true;
                } else if (l.pos_ms >= 0 && now_ms - l.pos_ms <= rules_.pos_stale_ms) {
                    d = Dist(l.pos, f.pos);
                    send = d <= rules_.far_m;
                }
                break;
            }
            if (!send) continue;
            if (may_hear && !may_hear(tag, from, f.channel)) continue;
            if (!Slot(l, from, d, now_ms)) {
                l.down_capped++;
                continue;
            }
            l.down++;
            out.push_back({tag, d});
        }
        return out;
    }

private:
    bool Admit(Member& s, std::size_t bytes, std::int64_t now_ms) {
        if (s.tok_ms < 0) {
            s.tok_ms = now_ms;
            s.tok_bytes = rules_.kbps * 128.0; // half a second of credit
            s.tok_pkts = rules_.pps * 0.5;
        }
        const double dt = (now_ms - s.tok_ms) * 1e-3;
        s.tok_ms = now_ms;
        s.tok_bytes = std::min(s.tok_bytes + dt * rules_.kbps * 128.0, rules_.kbps * 128.0);
        s.tok_pkts = std::min(s.tok_pkts + dt * rules_.pps, rules_.pps * 0.5);
        if (s.tok_pkts < 1 || s.tok_bytes < static_cast<double>(bytes)) return false;
        s.tok_pkts -= 1;
        s.tok_bytes -= static_cast<double>(bytes);
        return true;
    }
    // Stream cap per listener: a speaker already active keeps its slot; a new one takes a free slot, or the slot
    // of the farthest active distance-routed speaker if it is nearer. Partner / team streams always fit.
    bool Slot(Member& l, std::uint16_t from, float d, std::int64_t now_ms) {
        for (auto it = l.active.begin(); it != l.active.end();) {
            if (now_ms - it->second > rules_.active_ms) it = l.active.erase(it);
            else ++it;
        }
        if (l.active.count(from) || d < 0 || static_cast<int>(l.active.size()) < rules_.max_streams) {
            l.active[from] = now_ms;
            return true;
        }
        std::uint16_t far_tag = 0;
        float far_d = -1;
        for (const auto& [t, last] : l.active) {
            const Member* o = Find(t);
            if (!o) continue;
            const bool by_dist = !(o->partner && *o->partner == l.tag);
            if (!by_dist) continue;
            const float od = Dist(o->pos, l.pos);
            if (od > far_d) {
                far_d = od;
                far_tag = t;
            }
        }
        if (far_d > d) {
            l.active.erase(far_tag);
            l.active[from] = now_ms;
            return true;
        }
        return false;
    }
    Rules rules_;
    std::map<std::uint16_t, Member> members_;
};

// ------------------------------------------------------------------ client-side placement (pure)
// Gain 1 up to near_m, then falling linearly in dB to -30 dB at far_m, 0 beyond. Pan -1 (left) .. +1 (right)
// from the listener's facing yaw (radians, 0 = +z, positive turning towards +x - to be confirmed against the
// game's camera value). Equal-power pan law.
struct Place {
    float left = 0, right = 0;
};
inline Place Spatial(const Vec3& listener, float yaw, const Vec3& speaker, float near_m, float far_m,
                     bool flat = false) {
    Place p;
    if (!flat && (!detail::Finite(listener) || !detail::Finite(speaker) || !std::isfinite(yaw) ||
                  !std::isfinite(near_m) || !std::isfinite(far_m) || near_m < 0.f || far_m <= near_m)) {
        return p;
    }
    float g = 1.f;
    const float d = flat ? 0.f : Dist(listener, speaker);
    if (!flat) {
        if (!std::isfinite(d) || d >= far_m) return p;
        if (d > near_m) g = std::pow(10.f, (-30.f * (d - near_m) / (far_m - near_m)) / 20.f);
    }
    float pan = 0;
    if (!flat && d > 0.5f) {
        const float dx = speaker.x - listener.x, dz = speaker.z - listener.z;
        // listener's right vector for facing yaw: (cos yaw, -sin yaw) in (x, z)
        const float right = dx * std::cos(yaw) - dz * std::sin(yaw);
        const float horiz = std::sqrt(dx * dx + dz * dz);
        pan = horiz > 1e-3f && std::isfinite(right) && std::isfinite(horiz)
                  ? std::clamp(right / horiz, -1.f, 1.f) * 0.8f
                  : 0.f; // never fully one-sided
    }
    const float a = (pan + 1.f) * 0.25f * 3.14159265f; // 0 .. pi/2
    p.left = std::isfinite(g) ? g * std::cos(a) : 0.f;
    p.right = std::isfinite(g) ? g * std::sin(a) : 0.f;
    return p;
}

} // namespace DuskVoice
