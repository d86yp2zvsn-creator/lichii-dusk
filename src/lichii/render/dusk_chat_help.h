// SPDX-License-Identifier: GPL-2.0-or-later
// TEMPORARY / NOT RETAIL (our own overlay; the original game had no chat): the chat box's /help text. Answered in
// the client, never sent. Pure (no Qt) so it is tested offline (tests: dusk_chat_help_test.cpp).
// Lines are short so they fit the chat box (320-620 px wide); the overlay still wraps a line that is too long.
#pragma once

#include <cctype>
#include <string>
#include <vector>

namespace DuskChatHelp {

// What this player can use right now. Party commands need a lobby / party (the front door answers them only
// then); ranked commands only exist once the ranked ladder is live (ChatControl op 7, ranked-ladder branch).
struct Context {
    bool in_party = false;
    bool ranked = false;
};

inline std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// /help [1 | 2 | 3 | <command>]. topic = the text after "/help", trimmed.
inline std::vector<std::string> Lines(std::string topic, const Context& ctx) {
    topic = Lower(topic);
    while (!topic.empty() && topic.front() == '/') topic.erase(topic.begin());
    const auto sp = topic.find(' ');
    if (sp != std::string::npos) topic.resize(sp);

    // three pages of at most 7 short rows: the box (180-320 px tall) shows about 7 rows above the input line
    if (topic.empty() || topic == "1") {
        return {
            "Help 1/3. More: /help 2, 3, /help <cmd>",
            "Enter send, Esc close, Tab channel",
            "/a /t /l /h [text] = All/Team/Lobby/Hub",
            "/who, /mute, /unmute, /report <name>",
            "Wheel / PgUp / PgDn = scroll, End = new",
            "Drag top bar / corner, /chatreset",
            "/chatcolor, /chatbg, /voicecolor",
        };
    }
    if (topic == "2") {
        std::vector<std::string> v = {
            "Help 2/3: lobby and party",
            "/lobby CODE = make or join a lobby",
            "/lobby = show it, /lobby leave",
        };
        if (ctx.in_party) {
            v.push_back("/party = panel, /duo NAME = Duo pick"); // DUOPICK (ours)
            v.push_back("Leader: /party duo | standard");
            v.push_back("Leader: /party fill | only | premades");
            v.push_back("Leader: /party kick | leader <name>");
        } else {
            v.push_back("Party commands: once in a lobby.");
            v.push_back("/duo NAME = pick your Duo partner");
        }
        return v;
    }
    if (topic == "3") {
        std::vector<std::string> v = {
            "Help 3/3: voice",
            "/voice [on|off|test on|off] = status",
            "/voice devices, /voice in | out <name>",
            "/vol 0-200, /mic 0-400 = loudness",
            "/ptt hold|toggle|off|<key>, F3 = mode",
            "/voicehead = icon over the speaker",
        };
        if (ctx.ranked) v.push_back("/rank [duo] top|history|hide|show");
        return v;
    }

    struct One { const char* names; const char* line; };
    static const One kOne[] = {
        {" a all ", "/a [text] = All channel: everyone in your match."},
        {" t team ", "/t [text] = Team channel: your duo partner (duo matches only)."},
        {" l ", "/l [text] = Lobby channel: everyone in your lobby."},
        {" h hub ", "/h [text] = Hub channel: everyone in the hub or searching (not in a match)."},
        {" who ", "/who = the players you can chat with here (muted ones marked)."},
        {" mute ", "/mute name = stop seeing that player's lines (they are not told)."},
        {" unmute ", "/unmute name = see that player's lines again."},
        {" report ", "/report name = sends the recent lines to the admins."},
        {" chat ", "/chat off = no chat at all, /chat on = back on."},
        {" lobby ", "/lobby CODE = make or join (4-8 letters / digits), /lobby leave, /lobby = show."},
        // DUOPICK (owner 2026-12-04; ours, NOT RETAIL)
        {" duo pick ", "/duo NAME (or panel number) = pick your Duo partner in the lobby, /duo off = clear, /duo = show. "
                       "Two players who pick each other are paired; the rest are paired at random."},
        {" party p ", "/party duo | standard | fill | only | premades | kick name | leader name (leader only)."},
        {" voice ", "/voice on | off | test on | test off | devices | in <name> | out <name>. The mode key (F3 unless "
                    "you changed it: /ptt modekey <key>) switches push-to-talk / open mic."},
        {" vol ", "/vol 0-200 = how loud other players' voices are."},
        {" mic ", "/mic 0-400 = how loud your microphone is sent."},
        {" ptt ", "/ptt hold = hold B to talk, /ptt toggle = press B once = mic on, again = off, "
                  "/ptt off = voice activation, /ptt <key> = another key (default B). The mode key (default F3) "
                  "switches push-to-talk / open mic with one press: /ptt modekey <key> | off."},
        {" chatreset box move resize scroll ", "Open chat: wheel or PgUp / PgDn / Shift+Up / Shift+Down scroll, "
                                               "End = newest. Drag the top bar (or Alt+drag) = move, drag a corner "
                                               "or edge = resize. /chatreset = back to the normal place and size."},
        {" chatcolor chatcolour color colour colors colours ",
         "/chatcolor <colour> = message text; /chatcolor all | team | party | hub | server | own | notice <colour>; "
         "/chatcolor [target] reset. Colour = #rrggbb (e.g. #55ffaa) or a name (white, red, gold, cyan ...)."},
        {" chatbg bg background ", "/chatbg <colour> [opacity 0-100 %] = the open box's background, /chatbg reset."},
        {" voicehead head icon ", "/voicehead on | off | height <m> | side <px> | size <px> | range <m, 0 = voice range> "
                                  "| reset = the icon over a speaking player's head (its colour: /voicecolor)."},
        {" voicecolor voicecolour ", "/voicecolor <colour> = the colour of who is speaking, /voicecolor reset = green."},
        {" help ", "/help = commands (pages 1-3: /help 2, /help 3), /help <command> = one line."},
        {" tab ", "Tab / Shift+Tab = next / previous open channel."},
        {" enter esc ", "Enter opens the chat and sends, Esc closes it."},
    };
    const std::string key = " " + topic + " ";
    for (const One& o : kOne)
        if (std::string(o.names).find(key) != std::string::npos) return {o.line};
    if (ctx.ranked && topic == "rank") return {"/rank = your ladder rank, /rank top = the top 10, /rank history = your last 10 ranked matches, "
                                                     "/rank hide | show = leave the public lists / come back. /rank duo, /rank duo top, "
                                                     "/rank duo history = the same for the duos ladder."};
    return {"No help for \"" + topic + "\" - type /help."};
}

inline std::string Unknown(const std::string& cmd) {
    return "Unknown command " + cmd + " - type /help.";
}

} // namespace DuskChatHelp
