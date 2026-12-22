// SPDX-License-Identifier: GPL-3.0-or-later
// Chat box place / size / scroll (owner 2026-11-30: "make the text chat box scrollable, resizable, and movable").
// TEMPORARY / NOT RETAIL (our own overlay; the original game had no chat). Pure (no Qt, no files) so it is tested
// offline: dusk_chatbox_layout_test.cpp. The overlay (dusk_chat_overlay.cpp) keeps the box as FRACTIONS of the game
// picture (anchor) so a window resize / fullscreen keeps it in the same place; stored in user\beta\chatbox.ini:
//   [chatbox]
//   x=0.0125   left edge / picture width
//   y=0.5200   top edge / picture height
//   w=0.4500   width / picture width
//   h=0.4000   height / picture height
// All four must be there and sane, else the default place is used. /chatreset deletes the custom place.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>

namespace DuskChatBox {

struct Box {
    int x = 0, y = 0, w = 0, h = 0; // relative to the picture's top left
    bool operator==(const Box&) const = default;
};
struct Frac {
    double x = 0, y = 0, w = 0, h = 0;
    bool set = false; // false = the default place
};

constexpr int kMinW = 240, kMinH = 140;

inline int ClampI(int v, int lo, int hi) { return hi < lo ? lo : std::clamp(v, lo, hi); }

// the place it always had (bottom left, above the game's own HUD line)
inline Box DefaultBox(int aw, int ah) {
    Box b;
    b.w = ClampI(aw * 45 / 100, 320, 620);
    b.h = ClampI(ah * 40 / 100, 180, 320);
    b.x = 16;
    b.y = ah - b.h - std::max(40, ah / 9);
    return b;
}

// inside the picture, at least the minimum size (smaller only when the picture itself is smaller)
inline Box Clamp(Box b, int aw, int ah) {
    aw = std::max(aw, 1);
    ah = std::max(ah, 1);
    b.w = ClampI(b.w, std::min(kMinW, aw), aw);
    b.h = ClampI(b.h, std::min(kMinH, ah), ah);
    b.x = ClampI(b.x, 0, aw - b.w);
    b.y = ClampI(b.y, 0, ah - b.h);
    return b;
}

inline Box Resolve(const Frac& f, int aw, int ah) {
    if (!f.set || aw <= 0 || ah <= 0) return DefaultBox(aw, ah);
    Box b;
    b.x = static_cast<int>(std::lround(f.x * aw));
    b.y = static_cast<int>(std::lround(f.y * ah));
    b.w = static_cast<int>(std::lround(f.w * aw));
    b.h = static_cast<int>(std::lround(f.h * ah));
    return Clamp(b, aw, ah);
}

inline Frac ToFrac(const Box& b, int aw, int ah) {
    Frac f;
    if (aw <= 0 || ah <= 0) return f;
    f.x = static_cast<double>(b.x) / aw;
    f.y = static_cast<double>(b.y) / ah;
    f.w = static_cast<double>(b.w) / aw;
    f.h = static_cast<double>(b.h) / ah;
    f.set = true;
    return f;
}

// which edges a drag moves: none of them = the whole box moves
enum Edge : unsigned { Move = 0, Left = 1, Right = 2, Top = 4, Bottom = 8 };

// the box after dragging by (dx, dy) from `start`; the opposite edge stays where it was
inline Box Drag(const Box& start, unsigned edges, int dx, int dy, int aw, int ah) {
    const int min_w = std::min(kMinW, std::max(aw, 1)), min_h = std::min(kMinH, std::max(ah, 1));
    Box b = start;
    if (edges == Move) {
        b.x += dx;
        b.y += dy;
        return Clamp(b, aw, ah);
    }
    if (edges & Left) {
        const int right = start.x + start.w;
        b.x = ClampI(start.x + dx, 0, right - min_w);
        b.w = right - b.x;
    } else if (edges & Right) {
        b.w = ClampI(start.w + dx, min_w, aw - start.x);
    }
    if (edges & Top) {
        const int bottom = start.y + start.h;
        b.y = ClampI(start.y + dy, 0, bottom - min_h);
        b.h = bottom - b.y;
    } else if (edges & Bottom) {
        b.h = ClampI(start.h + dy, min_h, ah - start.y);
    }
    return Clamp(b, aw, ah);
}

// the drag zone under (px, py) inside a w x h box. strip = height of the title strip (move);
// alt = Alt held (move from anywhere that is not a grip). -1 = no drag here.
inline int HitZone(int px, int py, int w, int h, int strip, bool alt) {
    constexpr int kEdge = 6, kCorner = 16, kTop = 4;
    if (px < 0 || py < 0 || px >= w || py >= h) return -1;
    const bool near_l = px < kCorner, near_r = px >= w - kCorner;
    const bool near_t = py < kCorner, near_b = py >= h - kCorner;
    if (near_r && near_b) return Right | Bottom; // the visible grip
    if (near_l && near_b && px < kEdge * 2) return Left | Bottom;
    if (near_r && near_t && py < kTop) return Right | Top;
    if (near_l && near_t && py < kTop && px < kEdge) return Left | Top;
    unsigned e = 0;
    if (px < kEdge) e |= Left;
    else if (px >= w - kEdge) e |= Right;
    if (py < kTop) e |= Top;
    else if (py >= h - kEdge) e |= Bottom;
    if (e) return static_cast<int>(e);
    if (py < strip || alt) return Move;
    return -1;
}

// scroll = how many of the newest lines are hidden below the view (0 = follow the newest)
inline int ClampScroll(int scroll, int lines) { return ClampI(scroll, 0, std::max(0, lines - 1)); }

namespace detail {
inline std::string Trim(std::string_view s) {
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return std::string{s.substr(a, b - a)};
}
// a plain decimal "0.1234" / "1" (no locale, no sign, no exponent)
inline bool Num(const std::string& s, double& out) {
    if (s.empty() || s.size() > 12) return false;
    double v = 0, scale = 1;
    bool dot = false, digit = false;
    for (char c : s) {
        if (c == '.' && !dot) { dot = true; continue; }
        if (c < '0' || c > '9') return false;
        digit = true;
        if (dot) { scale /= 10; v += (c - '0') * scale; }
        else v = v * 10 + (c - '0');
    }
    if (!digit) return false;
    out = v;
    return true;
}
inline std::string Dec(double v) { // 4 places, no locale
    const long n = std::lround(std::clamp(v, 0.0, 1.0) * 10000);
    char buf[16];
    std::snprintf(buf, sizeof buf, "%ld.%04ld", n / 10000, n % 10000);
    return buf;
}
} // namespace detail

inline Frac Parse(std::string_view text) {
    Frac f;
    bool hx = false, hy = false, hw = false, hh = false;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t nl = text.find('\n', at);
        const std::string line = detail::Trim(text.substr(at, nl == std::string_view::npos ? text.size() - at : nl - at));
        at = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = detail::Trim(std::string_view(line).substr(0, eq));
        double v = 0;
        if (!detail::Num(detail::Trim(std::string_view(line).substr(eq + 1)), v)) continue;
        if (k == "x") { f.x = v; hx = true; }
        else if (k == "y") { f.y = v; hy = true; }
        else if (k == "w") { f.w = v; hw = true; }
        else if (k == "h") { f.h = v; hh = true; }
    }
    f.set = hx && hy && hw && hh && f.x >= 0 && f.x < 1 && f.y >= 0 && f.y < 1 && f.w > 0 && f.w <= 1 && f.h > 0 &&
            f.h <= 1;
    if (!f.set) f = Frac{};
    return f;
}

inline std::string Format(const Frac& f) {
    if (!f.set) return "[chatbox]\n";
    return "[chatbox]\nx=" + detail::Dec(f.x) + "\ny=" + detail::Dec(f.y) + "\nw=" + detail::Dec(f.w) +
           "\nh=" + detail::Dec(f.h) + "\n";
}

} // namespace DuskChatBox
