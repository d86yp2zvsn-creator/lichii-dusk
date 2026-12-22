// SPDX-License-Identifier: GPL-3.0-or-later
// DUOPICK (owner 2026-12-04: "allow players to choose who they can duo with once they enter the lobby"). Ours, NOT
// RETAIL: the original Network Test made Duo partners only through Switch friend invites; picking a partner among the
// lobby members is close in spirit. Pure (no Qt), tested alone: dusk_duo_pick_test.cpp.
//
//   /duo <name | panel number>  pick that lobby member as your Duo partner
//   /duo                        show your pick (the front door answers in the panel note)
//   /duo off                    clear your pick
// Sent as PartyCommand op 4 with "pick ..." (dusk_party.h). Two members who picked each other play as a pair when
// the lobby's Duo match launches; everyone else is paired at random as before (front door duo_queue.pair_up).
#pragma once

#include <cctype>
#include <cstddef>
#include <string>
#include <vector>

#include "core/arm/dynarmic/dusk_party.h"

namespace DuskDuoPick {

namespace P = DuskParty;

inline std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
inline std::string Trim(const std::string& s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

struct Parsed {
    bool send = false;       // send PartyCommand op 4 with arg
    std::string arg;         // "pick", "pick off", "pick <name>" or "pick <number>"
    std::string notice;      // shown in the chat box (empty = none)
    bool show_panel = false; // open the party panel (it shows the picks)
};

inline std::string Usage() {
    return "/duo NAME (or panel number) = pick your Duo partner, /duo off = clear, /duo = show. "
           "Two players who pick each other are paired; the rest are paired at random.";
}

// rest = the text after "/duo"; names = the party panel's members (panel order); in_party = in a lobby.
inline Parsed Parse(const std::string& rest_in, const std::vector<std::string>& names, bool in_party) {
    Parsed out;
    const std::string rest = Trim(rest_in);
    const std::string low = Lower(rest);
    if (low == "help" || low == "?") {
        out.notice = Usage();
        return out;
    }
    if (!in_party) {
        out.notice = "Duo pick: join a lobby first (/lobby CODE), then /duo NAME.";
        return out;
    }
    out.send = true;
    out.show_panel = true;
    if (rest.empty()) {
        out.arg = std::string(P::kPickWord);
        return out;
    }
    if (low == "off" || low == "clear" || low == "none") {
        out.arg = std::string(P::kPickWord) + " off";
        return out;
    }
    bool digits = rest.size() <= 2;
    for (char c : rest) digits = digits && std::isdigit(static_cast<unsigned char>(c));
    if (digits) {
        const std::size_t k = static_cast<std::size_t>(std::stoi(rest));
        if (k < 1 || k > names.size()) {
            out = {};
            out.notice = "No member " + rest + " in the party panel (1-" + std::to_string(names.size()) + ").";
            return out;
        }
        // the name when it is unique in the panel, else the number (the front door counts the same list)
        int same = 0;
        for (const auto& n : names) same += Lower(n) == Lower(names[k - 1]) ? 1 : 0;
        out.arg = std::string(P::kPickWord) + " " + (same == 1 ? names[k - 1] : rest);
        return out;
    }
    // exact (any case), else the one member the typed text starts; else as typed (the front door decides)
    std::string hit;
    int hits = 0;
    for (const auto& n : names) {
        if (Lower(n) == low) {
            hit = n;
            hits = 1;
            break;
        }
        if (Lower(n).rfind(low, 0) == 0) {
            hit = n;
            ++hits;
        }
    }
    out.arg = std::string(P::kPickWord) + " " + (hits == 1 ? hit : rest);
    return out;
}

// ---- panel (needs a pver 2 status: Status::picks) ----

inline bool Mutual(const P::Status& s, std::size_t i) {
    const std::size_t n = s.members.size();
    if (i >= n) return false;
    const std::uint8_t j = s.members[i].pick;
    return j != P::kNoIndex && j < n && j != i && s.members[j].pick == i;
}

// The mark after a member's name, relative to this console: "your duo" (picked each other), "your pick",
// "picks you", "paired" (two other members picked each other), "" otherwise / for your own row.
inline std::string Mark(const P::Status& s, std::size_t i) {
    if (!s.picks || i >= s.members.size() || i == s.you) return {};
    const bool you_known = s.you != P::kNoIndex && s.you < s.members.size();
    if (you_known) {
        const bool mine = s.members[s.you].pick == i, theirs = s.members[i].pick == s.you;
        if (mine && theirs) return "your duo";
        if (mine) return "your pick";
        if (theirs) return "picks you";
    }
    return Mutual(s, i) ? "paired" : std::string{};
}

// One summary line for the panel ("" = nothing to show): the console's own pick and who picked it.
inline std::string Summary(const P::Status& s) {
    if (!s.picks || s.you == P::kNoIndex || s.you >= s.members.size()) return {};
    const auto& me = s.members[s.you];
    std::string by;
    int by_n = 0;
    for (std::size_t i = 0; i < s.members.size(); ++i) {
        if (i == s.you || s.members[i].pick != s.you) continue;
        if (me.pick == i) continue; // mutual: said below
        by += (by_n++ ? ", " : "") + s.members[i].name;
    }
    std::string out;
    if (me.pick != P::kNoIndex && me.pick < s.members.size()) {
        const std::string& who = s.members[me.pick].name;
        out = Mutual(s, s.you) ? "Duo: paired with " + who : "Duo: you picked " + who + " (waiting for them)";
    }
    if (by_n) {
        out += (out.empty() ? "Duo: " : "; ") + by + " picked you";
        if (me.pick == P::kNoIndex) out += " - /duo NAME";
    }
    return out;
}

} // namespace DuskDuoPick
