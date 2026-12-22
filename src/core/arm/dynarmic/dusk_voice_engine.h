// Proximity voice chat, client engine (PROTOTYPE, plans/proximity_voice_PLAN.md). NOT RETAIL: the original game
// had no voice chat. No game code is changed and the emulated audio is not touched: the microphone and the voice
// output are two separate host audio streams (cubeb); the game never sees either. Positions are READ ONLY.
//
// Off unless EDEN_NX2_DUSK_VOICE=1. Settings (environment, user\beta\local.cmd):
//   EDEN_NX2_DUSK_VOICE_MODE      ptt (default: hold the key) | toggle (press = mic on, press again = off) |
//                                 vad (voice activation)
//   EDEN_NX2_DUSK_VOICE_PTT       push-to-talk key: a letter / digit, F1..F12, CAPSLOCK, TAB, LALT, MOUSE4, MOUSE5
//                                 (default B: free in the default key map); only while the emulator window is in front
//   EDEN_NX2_DUSK_VOICE_MICTEST=1 hear yourself (through the codec, 0.3 s later); nothing is sent
//   EDEN_NX2_DUSK_VOICE_VOLUME    voice output 0..200 % (default 100); _MIC_VOLUME mic gain 0..400 % (100)
//   EDEN_NX2_DUSK_VOICE_IN / _OUT device name (part of it); default = the system's communication device
//   EDEN_NX2_DUSK_VOICE_SYSPROC=0 do not ask Windows for echo cancellation / noise suppression / auto gain
//   EDEN_NX2_DUSK_VOICE_PAN       1 (default) | 0 (no left / right) | -1 (left and right swapped)
//   EDEN_NX2_DUSK_VOICE_MUTE      comma-separated speaker tags muted (until the overlay has a player list)
// These are the START values; user\beta\voice.ini (dusk_voice_settings.h; EDEN_NX2_DUSK_VOICE_INI = another path)
// overrides them and is re-read every 2 s, and the chat commands /voice /vol /mic /ptt change them live.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Core::DuskHost {
class NetShare;
}

namespace DuskVoice {

// Starts once (later calls do nothing). net = the thin client's relay link; nullptr = voice stays off.
void EngineStart(Core::DuskHost::NetShare* net);
// The listener: own position, and the facing yaw (radians) when known. Called from an emulation hook: cheap,
// never blocks for long.
void EngineListener(float x, float y, float z, std::optional<float> yaw);
void EngineStop();

// ---- for the overlay (text-chat session's player list); all thread-safe, all no-ops while voice is off ----
// Mute / unmute one speaker (tag from the relay): local silence at once + the relay stops sending it.
void EngineMute(std::uint16_t tag, bool mute);
// Called from the voice thread when a speaker starts / stops being heard (tag 0 = this console's own mic
// is sending). Keep it short; nullptr = none.
void EngineOnTalking(std::function<void(std::uint16_t tag, bool talking)> fn);
// This console's own speaker tag (from the relay's Config), if voice is on and offered.
std::optional<std::uint16_t> EngineOwnTag();
// Live microphone state (thread-safe): exposes whether the mic is currently transmitting,
// whether the window is focused, and whether the selected mode is unavailable (gated/muted).
struct MicLiveState {
    bool enabled = false;
    bool live = false;
    bool focused = false;
    bool mode_unavailable = false;
    std::string mode;
    bool operator==(const MicLiveState&) const = default;
};
MicLiveState EngineMicState();

enum class MicIndicatorKind {
    Off,             // Voice disabled / engine not active
    MutedReady,      // Voice enabled, not currently transmitting (PTT released, toggle off, VAD idle, or unfocused)
    Live,            // Actually transmitting audio frames right now
    ModeUnavailable, // Selected mode (e.g. PTT) unavailable; mic stays muted instead of falling back to VAD
};

struct MicIndicator {
    MicIndicatorKind kind = MicIndicatorKind::Off;
    std::string badge;  // Compact label for status bar / overlay pill
    std::string detail; // Short explanatory status
};

struct MicEvalInput {
    bool enabled = false;
    bool focused = false;
    bool ptt = true;
    bool toggle = false;
    bool ptt_supported = true;
    bool encoder_ok = true;
    bool linked = false;
    bool mictest = false;
    bool talking = false;
};

inline MicLiveState EvaluateMicState(const MicEvalInput& in) {
    MicLiveState st;
    st.enabled = in.enabled;
    st.focused = in.focused;
    st.mode_unavailable = in.enabled && in.ptt && !in.ptt_supported;
    st.mode = !in.ptt ? "vad" : (in.toggle ? "toggle" : "ptt");
    const bool force_mute = !in.focused || st.mode_unavailable || !in.encoder_ok;
    const bool can_tx = in.enabled && !force_mute && (in.linked || in.mictest);
    st.live = can_tx && in.talking;
    return st;
}

inline MicIndicator DescribeMicState(const MicLiveState& st) {
    auto mode_tag = [&]() -> std::string {
        if (st.mode == "vad") return "VAD";
        if (st.mode == "toggle") return "TOGGLE";
        if (st.mode == "ptt") return "PTT";
        return {};
    };
    const std::string mt = mode_tag();
    if (!st.enabled) {
        return {MicIndicatorKind::Off, "MIC: VOICE OFF", "Voice disabled"};
    }
    if (st.mode_unavailable) {
        return {MicIndicatorKind::ModeUnavailable, "MIC: MODE UNAVAILABLE",
                "PTT unavailable - mic muted"};
    }
    if (st.live && st.focused) {
        return {MicIndicatorKind::Live,
                mt.empty() ? std::string{"MIC: LIVE"} : ("MIC: LIVE (" + mt + ")"),
                "Transmitting"};
    }
    if (!st.focused) {
        return {MicIndicatorKind::MutedReady,
                mt.empty() ? std::string{"MIC: MUTED (UNFOCUSED)"} : ("MIC: MUTED / UNFOCUSED (" + mt + ")"),
                "Game window unfocused - not transmitting"};
    }
    return {MicIndicatorKind::MutedReady,
            mt.empty() ? std::string{"MIC: MUTED / READY"} : ("MIC: MUTED / READY (" + mt + ")"),
            "Not transmitting"};
}

// ---- session peer & link lifecycle (called from thin client network thread; thread-safe) ----
void EngineSetAllowedSpeakers(std::vector<std::uint16_t> speakers);
void EngineClearAllowedSpeakers();
void EngineRemoveSpeaker(std::uint16_t tag);
void EngineOnLink(bool up);

} // namespace DuskVoice
