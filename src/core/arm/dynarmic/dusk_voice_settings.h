// Proximity voice chat: the player's voice settings (PROTOTYPE, plans/proximity_voice_PLAN.md). NOT RETAIL: the
// original game had no voice chat. Pure logic (no audio, no files): voice.ini text <-> Settings, and the in-game chat
// commands (/voice, /vol, /mic, /ptt). The engine (dusk_voice_engine.cpp) applies a change at once; device / mic
// processing changes reopen the audio streams.
//
// user\beta\voice.ini (written by the launcher's Voice & Audio window and by the game after a chat command):
//   [voice]
//   enabled=1             1 voice on / 0 off (mic closed, you hear nobody)
//   mode=ptt              ptt = hold the key to talk / toggle = one press = mic on, next press = off /
//                         vad = voice activation
//   ptt_key=B             A-Z, 0-9, F1-F12, CAPSLOCK, TAB, LALT, MOUSE4, MOUSE5
//   modekey=F3            the MODE key (owner 2026-11-29): each press flips push-to-talk <-> open mic (vad); from
//                         toggle mode it goes toggle -> vad -> toggle. Same key names; "off" = no mode key. F3 is free
//                         in Lichii (emulator hotkeys use F2 F4-F11, Ctrl+F5-F12; the default game map uses no F key)
//   ptt_kind=hold         which push-to-talk kind the mode key returns to from open mic (hold / toggle)
//   volume=100            voice output 0..200 %
//   mic_volume=100        microphone gain 0..400 %
//   input=                microphone: a part of its name ("" = the system's default)
//   output=               voice output device: a part of its name ("" = default)
//   system_processing=1   Windows echo cancellation / noise suppression / auto gain when offered
//   pan=1                 1 left / right, 0 off, -1 swapped
//   mic_test=0            1 = hear yourself, nothing is sent
// Unknown keys and lines are ignored; a bad value keeps the old one.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace DuskVoice {

struct Settings {
    bool enabled = true;
    bool ptt = true;      // a talk key decides (false = voice activation)
    bool toggle = false;  // with ptt: one press latches the mic on, the next press turns it off
    std::string ptt_key = "B";
    std::string mode_key;        // "" = off by default (explicit opt-in; never silently switch/persist VAD)
    bool back_toggle = false;    // the mode key returns to toggle (true) or hold (false) from open mic
    int volume = 100;
    int mic_volume = 100;
    std::string input, output;
    bool sysproc = true;
    int pan = 1;
    bool mictest = false;
    bool operator==(const Settings&) const = default;
    // a change that needs the audio streams reopened
    bool DevicesDiffer(const Settings& o) const {
        return input != o.input || output != o.output || sysproc != o.sysproc;
    }
};

namespace settings_detail {
inline std::string Trim(std::string_view s) {
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string{s.substr(a, b - a)};
}
inline std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
inline std::string Upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
inline bool Int(const std::string& v, int lo, int hi, int& out) {
    if (v.empty()) return false;
    char* end = nullptr;
    const long n = std::strtol(v.c_str(), &end, 10);
    if (!end || *end != '\0' || n < lo || n > hi) return false;
    out = static_cast<int>(n);
    return true;
}
inline bool Bool(const std::string& v, bool& out) {
    const std::string l = Lower(v);
    if (l == "1" || l == "on" || l == "yes" || l == "true") return out = true, true;
    if (l == "0" || l == "off" || l == "no" || l == "false") return out = false, true;
    return false;
}
} // namespace settings_detail

// A push-to-talk key name this client understands ("" if not).
inline std::string NormalKey(std::string k) {
    k = settings_detail::Upper(settings_detail::Trim(k));
    if (k.size() == 1 && ((k[0] >= 'A' && k[0] <= 'Z') || (k[0] >= '0' && k[0] <= '9'))) return k;
    if (k.size() >= 2 && k.size() <= 3 && k[0] == 'F') {
        int f = 0;
        if (settings_detail::Int(k.substr(1), 1, 12, f)) return "F" + std::to_string(f);
    }
    for (const char* n : {"CAPSLOCK", "TAB", "LALT", "MOUSE4", "MOUSE5"})
        if (k == n) return k;
    return {};
}
// keys the emulator's DEFAULT keyboard map uses for the game (qt_config.cpp): warn when picked
inline bool KeyUsedByGameByDefault(const std::string& k) {
    static const char* used[] = {"C", "X", "V", "Z", "F", "G", "Q", "E", "R", "T", "M", "N",
                                 "W", "S", "A", "D", "I", "K", "J", "L", "7", "8"};
    for (const char* u : used)
        if (k == u) return true;
    return false;
}

// voice.ini text -> s (only the keys present and valid change s)
inline void ParseIni(std::string_view text, Settings& s) {
    using namespace settings_detail;
    std::size_t at = 0;
    while (at <= text.size()) {
        std::size_t e = text.find('\n', at);
        if (e == std::string_view::npos) e = text.size();
        const std::string line = Trim(text.substr(at, e - at));
        at = e + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = Lower(Trim(line.substr(0, eq)));
        std::string v = Trim(line.substr(eq + 1));
        if (const std::size_t sc = v.find(" ;"); sc != std::string::npos) v = Trim(v.substr(0, sc)); // trailing comment
        int n = 0;
        bool b = false;
        if (k == "enabled" && Bool(v, b)) s.enabled = b;
        else if (k == "mode") {
            const std::string l = Lower(v);
            if (l == "ptt" || l == "hold") s.ptt = true, s.toggle = false, s.back_toggle = false;
            else if (l == "toggle") s.ptt = true, s.toggle = true, s.back_toggle = true;
            else if (l == "vad") s.ptt = false, s.toggle = false;
        } else if (k == "ptt_key") {
            if (const std::string nk = NormalKey(v); !nk.empty()) s.ptt_key = nk;
        } else if (k == "modekey") {
            if (Lower(v) == "off" || Lower(v) == "none") s.mode_key.clear();
            else if (const std::string nk = NormalKey(v); !nk.empty()) s.mode_key = nk;
        } else if (k == "ptt_kind") {
            if (Lower(v) == "toggle") s.back_toggle = true;
            else if (Lower(v) == "hold" || Lower(v) == "ptt") s.back_toggle = false;
        } else if (k == "volume" && Int(v, 0, 200, n)) s.volume = n;
        else if (k == "mic_volume" && Int(v, 0, 400, n)) s.mic_volume = n;
        else if (k == "input") s.input = v;
        else if (k == "output") s.output = v;
        else if (k == "system_processing" && Bool(v, b)) s.sysproc = b;
        else if (k == "pan" && Int(v, -1, 1, n)) s.pan = n;
        else if (k == "mic_test" && Bool(v, b)) s.mictest = b;
    }
}

inline std::string FormatIni(const Settings& s) {
    std::string o;
    o += "; Duskbloods proximity voice (test feature, not in the original game). Written by the launcher and by\n";
    o += "; the game after a chat command (/voice, /vol, /mic, /ptt). The game re-reads it every 2 s.\n";
    o += "[voice]\n";
    o += "enabled=" + std::string(s.enabled ? "1" : "0") + "\n";
    o += "mode=" + std::string(!s.ptt ? "vad" : (s.toggle ? "toggle" : "ptt")) + "\n";
    o += "ptt_key=" + s.ptt_key + "\n";
    o += "modekey=" + (s.mode_key.empty() ? std::string("off") : s.mode_key) + "\n";
    o += "ptt_kind=" + std::string(s.back_toggle ? "toggle" : "hold") + "\n";
    o += "volume=" + std::to_string(s.volume) + "\n";
    o += "mic_volume=" + std::to_string(s.mic_volume) + "\n";
    o += "input=" + s.input + "\n";
    o += "output=" + s.output + "\n";
    o += "system_processing=" + std::string(s.sysproc ? "1" : "0") + "\n";
    o += "pan=" + std::to_string(s.pan) + "\n";
    o += "mic_test=" + std::string(s.mictest ? "1" : "0") + "\n";
    return o;
}

inline std::string Describe(const Settings& s, const std::string& in_now, const std::string& out_now) {
    std::string o = std::string("Voice ") + (s.enabled ? "ON" : "OFF");
    o += !s.ptt ? std::string(", voice activation")
                : (s.toggle ? ", talk toggle " + s.ptt_key + " (press = mic on, press again = off)"
                            : ", push-to-talk " + s.ptt_key + " (hold)");
    o += s.mode_key.empty() ? std::string(", no mode key")
                            : ", " + s.mode_key + " = switch push-to-talk / open mic";
    o += ", volume " + std::to_string(s.volume) + " %, mic " + std::to_string(s.mic_volume) + " %";
    o += ", mic: " + (in_now.empty() ? std::string("(none)") : in_now);
    o += ", output: " + (out_now.empty() ? std::string("(none)") : out_now);
    o += s.sysproc ? ", Windows mic cleanup on" : ", Windows mic cleanup off";
    o += s.pan == 0 ? ", left/right off" : (s.pan < 0 ? ", left/right swapped" : "");
    if (s.mictest) o += ", MIC TEST (you hear yourself, nothing is sent)";
    return o + ".";
}

inline const char* CommandHelp() {
    return "/voice [on | off | test on | test off | in <name> | out <name> | in default | out default | devices], "
           "/vol 0-200, /mic 0-400, /ptt hold | toggle | off | <key>, /ptt modekey <key> | off";
}

// The mode key's notice for the mode s is in now (also the overlay strip).
inline std::string ModeNotice(const Settings& s) {
    if (!s.ptt) return "Open mic - players near you hear you whenever you speak";
    if (s.toggle) return "Talk toggle ON - press " + s.ptt_key + " once = mic on, again = off";
    return "Push-to-talk ON - hold " + s.ptt_key + " to talk";
}
// One press of the mode key: push-to-talk (hold or toggle) <-> open mic (vad); from open mic back to the kind it
// came from (back_toggle). Returns the notice.
inline std::string FlipMode(Settings& s) {
    if (s.ptt) {
        s.back_toggle = s.toggle;
        s.ptt = false;
        s.toggle = false;
    } else {
        s.ptt = true;
        s.toggle = s.back_toggle;
    }
    return ModeNotice(s);
}

struct CommandResult {
    bool handled = false;   // a voice command (else: not ours, the chat handles it)
    bool changed = false;   // s changed (save + apply)
    bool list_devices = false;
    std::string reply;
};

// One chat line. Only /voice, /vol, /mic and /ptt are voice commands.
inline CommandResult Command(std::string_view line, Settings& s) {
    using namespace settings_detail;
    CommandResult r;
    const std::string t = Trim(line);
    if (t.empty() || t[0] != '/') return r;
    const std::size_t sp = t.find(' ');
    const std::string cmd = Lower(t.substr(0, sp));
    const std::string arg = sp == std::string::npos ? std::string{} : Trim(t.substr(sp + 1));
    const std::string a = Lower(arg);
    if (cmd != "/voice" && cmd != "/vol" && cmd != "/mic" && cmd != "/ptt") return r;
    r.handled = true;
    const Settings before = s;
    int n = 0;
    bool b = false;
    if (cmd == "/vol") {
        if (!Int(arg, 0, 200, n)) return r.reply = "Voice volume: /vol 0-200 (now " + std::to_string(s.volume) + " %).", r;
        s.volume = n;
        r.reply = "Voice volume " + std::to_string(n) + " %.";
    } else if (cmd == "/mic") {
        if (!Int(arg, 0, 400, n)) return r.reply = "Mic gain: /mic 0-400 (now " + std::to_string(s.mic_volume) + " %).", r;
        s.mic_volume = n;
        r.reply = "Mic gain " + std::to_string(n) + " %.";
    } else if (cmd == "/ptt") {
        if (a == "modekey" || a.rfind("modekey ", 0) == 0) {
            const std::string v = Trim(arg.substr(7));
            if (Lower(v) == "off" || Lower(v) == "none") {
                s.mode_key.clear();
                r.reply = "Mode key off (/ptt modekey <key> sets one).";
            } else if (const std::string k = NormalKey(v); k.empty()) {
                r.reply = "Mode key: /ptt modekey <key> | off (A-Z, 0-9, F1-F12, CAPSLOCK, TAB, LALT, MOUSE4, MOUSE5); "
                          "now " + (s.mode_key.empty() ? std::string("off") : s.mode_key) +
                          ". Each press switches push-to-talk / open mic.";
                return r;
            } else if (k == s.ptt_key) {
                r.reply = k + " is your talk key - pick another mode key.";
                return r;
            } else {
                s.mode_key = k;
                r.reply = "Mode key " + k + ": each press switches push-to-talk / open mic.";
                if (KeyUsedByGameByDefault(k)) r.reply += " Note: " + k + " is a game key in the default key map.";
            }
        } else if (a == "toggle") {
            s.ptt = true;
            s.toggle = true;
            s.back_toggle = true;
            r.reply = "Talk toggle: press " + s.ptt_key + " once = mic ON (stays on), press " + s.ptt_key +
                      " again = off. /ptt hold = hold to talk.";
        } else if (a == "hold") {
            s.ptt = true;
            s.toggle = false;
            s.back_toggle = false;
            r.reply = "Push-to-talk: hold " + s.ptt_key + " to talk.";
        } else if (Bool(arg, b)) {
            if (!b && s.ptt) s.back_toggle = s.toggle; // the mode key returns to this kind
            s.ptt = b;
            if (!b) s.toggle = false;
            r.reply = b ? (s.toggle ? "Talk toggle on: press " + s.ptt_key + " = mic on / off."
                                    : "Push-to-talk on: hold " + s.ptt_key + " to talk.")
                        : "Voice activation on: you talk when you speak.";
        } else if (const std::string k = NormalKey(arg); !k.empty() && k == s.mode_key) {
            r.reply = k + " is your mode key (push-to-talk / open mic) - pick another talk key.";
            return r;
        } else if (!k.empty()) {
            s.ptt_key = k;
            s.ptt = true; // keeps hold / toggle
            r.reply = std::string(s.toggle ? "Talk toggle" : "Push-to-talk") + " key " + k + ".";
            if (KeyUsedByGameByDefault(k)) r.reply += " Note: " + k + " is a game key in the default key map.";
        } else {
            r.reply = "Talk key: /ptt hold | toggle | off | <key> (A-Z, 0-9, F1-F12, CAPSLOCK, TAB, LALT, MOUSE4, "
                      "MOUSE5). hold = hold to talk, toggle = press once on / once off, off = voice activation.";
            return r;
        }
    } else { // /voice
        if (a.empty()) {
            r.reply = "?"; // the engine fills in the description (devices in use)
        } else if (Bool(a, b)) {
            s.enabled = b;
            r.reply = b ? "Voice on." : "Voice off: your mic is closed and you hear nobody.";
        } else if (a == "test on" || a == "test off" || a == "test") {
            s.mictest = a != "test off";
            r.reply = s.mictest ? "Mic test on: you hear yourself, nothing is sent. /voice test off ends it."
                                : "Mic test off.";
        } else if (a == "devices") {
            r.list_devices = true;
            r.reply = "?";
        } else if (a.rfind("in ", 0) == 0 || a.rfind("out ", 0) == 0) {
            const bool in = a[0] == 'i';
            std::string name = Trim(arg.substr(in ? 3 : 4));
            if (Lower(name) == "default") name.clear();
            (in ? s.input : s.output) = name;
            r.reply = std::string(in ? "Mic" : "Voice output") + " device: " + (name.empty() ? "the default" : "\"" + name + "\"") +
                      " (switching now).";
        } else {
            r.reply = std::string("Voice commands: ") + CommandHelp();
        }
    }
    r.changed = !(s == before);
    return r;
}

} // namespace DuskVoice
