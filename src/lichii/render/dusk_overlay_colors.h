// SPDX-License-Identifier: GPL-3.0-or-later
// Overlay colours chosen by the player (owner 2026-11-30). TEMPORARY / NOT RETAIL (our own overlays; the original
// game had no chat or voice). Shared by the chat box (dusk_chat_overlay.cpp: /chatcolor, /chatbg, /voicecolor) and
// any other overlay that draws the "speaking" colour. No Qt: Rgba is plain bytes.
//
// STABLE API (other overlays rely on it):
//   DuskOverlayColors::Rgba              {r, g, b, a, set}; set = false -> the overlay's built-in default
//   DuskOverlayColors::Colors            all choices (see the struct)
//   const Colors& Current()              the live choices (loaded from the file on first use, UI thread)
//   void SetCurrent(const Colors&)       replace + save (the chat commands call it)
//   Rgba VoiceColor()                    the "speaking" colour, ALWAYS resolved (default 124,252,154 green)
//   std::uint64_t Revision()             +1 on every SetCurrent (cheap "did it change" check)
//   bool ParseColor(text, Rgba&)         "#rrggbb", "#rgb", "rrggbb" or a name (white, red, ...)
//   std::string Parse/Format             file text <-> Colors (keys below; other keys are kept untouched)
// File: user\beta\chatbox.ini (the same file as the chat box place, dusk_chatbox_layout.h), keys:
//   c_text c_own c_notice c_all c_team c_lobby c_hub c_server = #rrggbb     c_bg = #rrggbbaa     c_voice = #rrggbb
// EDEN_NX2_DUSK_CHATBOX_INI overrides the path. Define DUSK_OVERLAY_COLORS_NO_FS for the stand-alone test (no
// files, no Lichii paths).
#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#ifndef DUSK_OVERLAY_COLORS_NO_FS
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include "common/fs/path_util.h"
#endif

namespace DuskOverlayColors {

struct Rgba {
    std::uint8_t r = 0, g = 0, b = 0, a = 255;
    bool set = false;
    bool operator==(const Rgba&) const = default;
};

struct Colors {
    Rgba text;    // message text of other players (default white)
    Rgba own;     // your own lines (default 215 grey)
    Rgba notice;  // client notices / help lines (default 190 grey)
    Rgba all, team, lobby, hub, server; // channel tag + name (defaults: the channel colours)
    Rgba bg;      // box background while open (default black, alpha 150); closed line backs use alpha * 0.8
    Rgba voice;   // "speaking" colour (default 124,252,154)
    bool operator==(const Colors&) const = default;
};

inline Rgba Make(int r, int g, int b, int a = 255) {
    return Rgba{static_cast<std::uint8_t>(r), static_cast<std::uint8_t>(g), static_cast<std::uint8_t>(b),
                static_cast<std::uint8_t>(a), true};
}
inline Rgba DefaultVoice() { return Make(124, 252, 154); }

namespace detail {
inline std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
inline std::string Trim(std::string_view s) {
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string{s.substr(a, b - a)};
}
inline int Hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}
} // namespace detail

// "#rrggbb", "rrggbb", "#rgb", "#rrggbbaa" (alpha kept as given) or a colour name
inline bool ParseColor(std::string_view text, Rgba& out) {
    std::string s = detail::Lower(detail::Trim(text));
    struct Named { const char* n; int r, g, b; };
    static const Named kNames[] = {
        {"white", 255, 255, 255}, {"black", 0, 0, 0},       {"grey", 160, 160, 160}, {"gray", 160, 160, 160},
        {"red", 255, 85, 85},     {"green", 124, 252, 154}, {"blue", 110, 160, 255}, {"yellow", 255, 235, 90},
        {"orange", 255, 170, 60}, {"purple", 214, 176, 255}, {"pink", 255, 150, 210}, {"cyan", 110, 235, 255},
        {"lime", 190, 255, 90},   {"gold", 255, 211, 107},  {"sky", 142, 201, 255},
    };
    for (const Named& n : kNames)
        if (s == n.n) return out = Make(n.r, n.g, n.b), true;
    if (!s.empty() && s[0] == '#') s.erase(s.begin());
    for (char c : s)
        if (detail::Hex(c) < 0) return false;
    auto byte = [&](std::size_t i) { return detail::Hex(s[i]) * 16 + detail::Hex(s[i + 1]); };
    if (s.size() == 3) {
        out = Make(detail::Hex(s[0]) * 17, detail::Hex(s[1]) * 17, detail::Hex(s[2]) * 17);
        return true;
    }
    if (s.size() == 6 || s.size() == 8) {
        out = Make(byte(0), byte(2), byte(4), s.size() == 8 ? byte(6) : 255);
        return true;
    }
    return false;
}

inline std::string ToHex(const Rgba& c, bool with_alpha = false) {
    char buf[16];
    if (with_alpha) std::snprintf(buf, sizeof buf, "#%02x%02x%02x%02x", c.r, c.g, c.b, c.a);
    else std::snprintf(buf, sizeof buf, "#%02x%02x%02x", c.r, c.g, c.b);
    return buf;
}

struct Field { const char* key; Rgba Colors::*m; bool alpha; };
inline const std::vector<Field>& Fields() {
    static const std::vector<Field> f = {
        {"c_text", &Colors::text, false},   {"c_own", &Colors::own, false},     {"c_notice", &Colors::notice, false},
        {"c_all", &Colors::all, false},     {"c_team", &Colors::team, false},   {"c_lobby", &Colors::lobby, false},
        {"c_hub", &Colors::hub, false},     {"c_server", &Colors::server, false}, {"c_bg", &Colors::bg, true},
        {"c_voice", &Colors::voice, false},
    };
    return f;
}
inline bool IsColorKey(const std::string& k) {
    for (const Field& f : Fields())
        if (k == f.key) return true;
    return false;
}

// colour keys from a file text (other keys ignored; a bad value = default)
inline Colors Parse(std::string_view text) {
    Colors c;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t nl = text.find('\n', at);
        const std::string line = detail::Trim(text.substr(at, nl == std::string_view::npos ? text.size() - at : nl - at));
        at = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = detail::Trim(std::string_view(line).substr(0, eq));
        for (const Field& f : Fields()) {
            if (k != f.key) continue;
            Rgba v;
            if (ParseColor(std::string_view(line).substr(eq + 1), v)) {
                if (!f.alpha) v.a = 255;
                c.*(f.m) = v;
            }
        }
    }
    return c;
}

// only the chosen colours, one key per line (empty when everything is default)
inline std::string Format(const Colors& c) {
    std::string out;
    for (const Field& f : Fields()) {
        const Rgba& v = c.*(f.m);
        if (v.set) out += std::string(f.key) + "=" + ToHex(v, f.alpha) + "\n";
    }
    return out;
}

// `other` (e.g. the [chatbox] place lines) with the colour keys replaced by `c`
inline std::string Merge(std::string_view other, const Colors& c) {
    std::string out;
    std::size_t at = 0;
    while (at < other.size()) {
        const std::size_t nl = other.find('\n', at);
        const std::string_view raw = other.substr(at, nl == std::string_view::npos ? other.size() - at : nl - at);
        at = nl == std::string_view::npos ? other.size() : nl + 1;
        const std::string line = detail::Trim(raw);
        const auto eq = line.find('=');
        if (eq != std::string::npos && IsColorKey(detail::Trim(std::string_view(line).substr(0, eq)))) continue;
        if (line.empty()) continue;
        out += line + "\n";
    }
    return out + Format(c);
}

inline Colors& Store() {
    static Colors c;
    return c;
}
inline std::uint64_t& RevisionRef() {
    static std::uint64_t r = 0;
    return r;
}
inline std::uint64_t Revision() { return RevisionRef(); }

#ifndef DUSK_OVERLAY_COLORS_NO_FS
inline std::filesystem::path FilePath() {
    if (const char* v = std::getenv("EDEN_NX2_DUSK_CHATBOX_INI"); v && *v) return std::filesystem::path{v};
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "beta" / "chatbox.ini";
}
inline std::string ReadFile() {
    std::error_code ec;
    const auto p = FilePath();
    if (!std::filesystem::exists(p, ec)) return {};
    std::ifstream f{p, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{}};
}
// write the whole file atomically (tmp + rename)
inline void WriteFile(const std::string& text) {
    std::error_code ec;
    const auto p = FilePath();
    std::filesystem::create_directories(p.parent_path(), ec);
    const std::filesystem::path tmp = p.string() + ".tmp";
    {
        std::ofstream f{tmp, std::ios::binary | std::ios::trunc};
        f << text;
    }
    std::filesystem::rename(tmp, p, ec);
}
inline const Colors& Current() {
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        Store() = Parse(ReadFile());
    }
    return Store();
}
inline void SetCurrent(const Colors& c) {
    (void)Current();
    Store() = c;
    ++RevisionRef();
    WriteFile(Merge(ReadFile(), c));
}
inline Rgba VoiceColor() {
    const Rgba v = Current().voice;
    return v.set ? v : DefaultVoice();
}
#endif

} // namespace DuskOverlayColors
