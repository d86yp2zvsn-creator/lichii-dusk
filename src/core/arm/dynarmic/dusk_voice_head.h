// Voice icon over the speaker's head (owner 2026-11-30; OUR feature, NOT RETAIL: the original game had no voice
// chat). Hand-over between the emulation side (dusk_client.cpp reads the camera and the player characters, READ
// ONLY; dusk_voice_engine.cpp notes where each speaker is) and the frontend overlay (src/lichii/render/
// dusk_voice_head.cpp draws the icon). Header only: no Qt, no emulator state, no game write.
//
// Game data used (main = the game's main module; READ from the code, 2026-11-30):
//   CSCamera singleton  = [main+0x5b415e0] (GOT main+0x59e0490; created by FUN_71018fdcfc -> ctor FUN_71018fd330
//                         which makes four CSPersCam of 0x70 bytes at +0x08 / +0x10 / +0x18 / +0x20)
//   pers_cam_1          = [CSCamera+0x08] = the field camera (the HUD compass FUN_71012a1620 takes its heading from
//                         it, FUN_7101d46a00 copies its matrix every frame)
//   CSPersCam +0x10     = 4x4 f32 matrix, row-major: +0x10 right, +0x20 up, +0x30 depth axis, +0x40 position (w=1)
//             +0x50     = vertical field of view (rad) at 16:9 (default 0.7505); +0x54 aspect (screen w / h,
//                         FUN_7101ba8220); +0x58 near (0.08); +0x5c far (10000). FUN_7101ba824c widens the
//                         vertical fov when the aspect is below 16:9 (keeps the horizontal fov) - Project() too.
//   NOT DETERMINED: whether the depth axis (+0x30) points forward or back -> decided at run time: the own
//   character (third-person camera) must be in FRONT of the camera.
//   Player characters: as the T18 position log (dusk_client.cpp LogPositions): manager [main+0x5b3cd88], own
//   [mgr+0x1a8], others = table [mgr+0x30] (count [mgr+0x28], 0x38-byte entries), a player = has player data
//   [[chr+0x20]+0x1d0] (id s32 +0xd0); position (feet) = 3 x f32 [[[chr+0x2470]+0xe8]+0x70].
//   NOT DETERMINED: where the game anchors the HP bar over a player (height, side) and when it hides it -> the
//   icon's height above the feet and its side offset are settings (/voicehead height / side).
// Speaker <-> character: the relay's voice frames carry the speaker's own position (same reading as above); the
// icon goes to the player character on THIS console nearest to it (within kMatchM), so it follows the local,
// smooth position. A speaker with no character near its reported position gets no icon.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace DuskVoiceHead {

struct V3 {
    float x = 0, y = 0, z = 0;
};
inline V3 Sub(const V3& a, const V3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline float Dot(const V3& a, const V3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float Len(const V3& a) { return std::sqrt(Dot(a, a)); }

struct Camera {
    std::array<float, 16> m{}; // row-major as in the game: rows right, up, depth, position
    float fov = 0.7505f, aspect = 16.f / 9.f, near_z = 0.08f;
    V3 Row(int r) const { return {m[4 * r], m[4 * r + 1], m[4 * r + 2]}; }
};
// sane: finite, axes about unit length, fov in (0.1, 3)
inline bool Sane(const Camera& c) {
    for (float f : c.m)
        if (!std::isfinite(f) || std::fabs(f) > 1.0e6f) return false;
    for (int r = 0; r < 3; ++r) {
        const float l = Len(c.Row(r));
        if (l < 0.9f || l > 1.1f) return false;
    }
    return std::isfinite(c.fov) && c.fov > 0.1f && c.fov < 3.f;
}

struct Chr {
    std::int32_t id = -1;
    V3 feet;
};
struct Frame {
    bool have_cam = false;
    Camera cam;
    bool have_own = false;
    V3 own;
    std::vector<Chr> others; // player characters on this console except the own one
    long long ms = 0;        // when sampled (NowMs)
};

inline long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ------------------------------------------------------------------ projection (pure; dusk_voice_head_test.cpp)
// depth_sign: +1 = the camera looks along row 2, -1 = against it. DepthSign() picks it from the own character.
inline float DepthSign(const Camera& c, const V3& own) {
    const float d = Dot(Sub(own, c.Row(3)), c.Row(2));
    return d < 0.f ? -1.f : 1.f;
}
// the vertical fov the game draws with (FUN_7101ba824c): below 16:9 the horizontal fov of 16:9 is kept
inline float RenderFov(const Camera& c) {
    constexpr float k169 = 16.f / 9.f;
    const float a = (c.aspect > 0.3f && c.aspect < 5.f) ? c.aspect : k169;
    if (a >= k169) return c.fov;
    const float h = 2.f * std::atan(std::tan(0.5f * c.fov) * k169);
    return 2.f * std::atan(std::tan(0.5f * h) / a);
}
struct Screen {
    float u = 0, v = 0; // 0..1 across / down the game picture
    float dist = 0;     // metres from the camera
};
// world point -> place in the game picture; nullopt = behind the camera / nearer than near
inline std::optional<Screen> Project(const Camera& c, float depth_sign, const V3& p) {
    const V3 d = Sub(p, c.Row(3));
    const float x = Dot(d, c.Row(0)), y = Dot(d, c.Row(1)), z = depth_sign * Dot(d, c.Row(2));
    if (z < std::max(c.near_z, 0.05f)) return std::nullopt;
    const float a = (c.aspect > 0.3f && c.aspect < 5.f) ? c.aspect : 16.f / 9.f;
    const float t = std::tan(0.5f * RenderFov(c));
    if (!(t > 1.0e-4f)) return std::nullopt;
    Screen s;
    s.u = 0.5f + 0.5f * x / (z * t * a);
    s.v = 0.5f - 0.5f * y / (z * t);
    s.dist = Len(d);
    return s;
}

// ------------------------------------------------------------------ shared state
constexpr float kMatchM = 4.f;          // speaker's reported position -> a local character within this
constexpr long long kSpeakerStaleMs = 1500;
constexpr long long kFrameStaleMs = 500; // no fresh camera for this long (menu, loading): no icons

struct State {
    std::mutex mu;
    Frame frame;
    std::map<std::uint16_t, std::pair<V3, long long>> speakers; // tag -> last reported position, when
    float far_m = 0;                                            // the relay's "silent from" distance (0 = unknown)
    std::atomic<bool> wanted{false};                            // the overlay is on: sample the game
};
inline State& S() {
    static State s;
    return s;
}

// ---- emulation side
inline bool Wanted() { return S().wanted.load(std::memory_order_relaxed); }
inline void Publish(Frame f) {
    std::scoped_lock lk{S().mu};
    S().frame = std::move(f);
}
// ---- voice engine
inline void NoteSpeaker(std::uint16_t tag, const V3& pos) {
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) return;
    std::scoped_lock lk{S().mu};
    if (S().speakers.size() < 64 || S().speakers.count(tag)) S().speakers[tag] = {pos, NowMs()};
}
inline void SetFar(float far_m) {
    std::scoped_lock lk{S().mu};
    S().far_m = far_m;
}
// ---- overlay
inline void SetWanted(bool on) { S().wanted.store(on, std::memory_order_relaxed); }

struct Icon {
    std::uint16_t tag = 0;
    Screen at;       // the head point (feet + height) in the picture
    float dist = 0;  // metres from the own character (or the camera)
};
// One icon per talking tag that has a character near its reported position and is on screen.
// height_m above the feet; max_m: farther from the own character = no icon (0 = the relay's far distance, 40 m
// when that is unknown).
inline std::vector<Icon> Icons(const std::vector<std::uint32_t>& talking, float height_m, float max_m) {
    std::vector<Icon> out;
    std::scoped_lock lk{S().mu};
    const State& s = S();
    const long long now = NowMs();
    if (!s.frame.have_cam || now - s.frame.ms > kFrameStaleMs || !Sane(s.frame.cam)) return out;
    const float sign = s.frame.have_own ? DepthSign(s.frame.cam, s.frame.own) : 1.f;
    const float lim = max_m > 0 ? max_m : (s.far_m > 0 ? s.far_m : 40.f);
    for (const std::uint32_t t : talking) {
        const auto it = s.speakers.find(static_cast<std::uint16_t>(t));
        if (it == s.speakers.end() || now - it->second.second > kSpeakerStaleMs) continue;
        const Chr* best = nullptr;
        float bd = kMatchM;
        for (const Chr& c : s.frame.others) {
            const float d = Len(Sub(c.feet, it->second.first));
            if (d < bd) {
                bd = d;
                best = &c;
            }
        }
        if (!best) continue;
        const V3 head{best->feet.x, best->feet.y + height_m, best->feet.z};
        const float from_me = s.frame.have_own ? Len(Sub(best->feet, s.frame.own)) : 0.f;
        if (from_me > lim) continue;
        const auto sc = Project(s.frame.cam, sign, head);
        if (!sc || sc->u < -0.05f || sc->u > 1.05f || sc->v < -0.05f || sc->v > 1.05f) continue;
        out.push_back({static_cast<std::uint16_t>(t), *sc, from_me});
    }
    return out;
}

} // namespace DuskVoiceHead
