// Stand-alone test of dusk_chat_help.h (not in CMake): g++ -std=c++17 -Isrc/lichii/render src/lichii/render/dusk_chat_help_test.cpp
#include "dusk_chat_help.h"
#include <cstdio>
using namespace DuskChatHelp;
static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++fails; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
static bool Has(const std::vector<std::string>& v, const std::string& s) {
    for (auto& l : v) if (l.find(s) != std::string::npos) return true;
    return false;
}
int main() {
    Context none, party, all;
    party.in_party = true;
    all.in_party = true; all.ranked = true;
    for (const Context* c : {&none, &party, &all})
        for (const char* t : {"", "1", "2", "3"}) {
            auto v = Lines(t, *c);
            CHECK(!v.empty() && v.size() <= 7);
            for (auto& l : v) {
                CHECK(l.size() <= 40);
                for (char ch : l) CHECK(ch >= 32 && ch < 127);
            }
            if (std::string(t).size() <= 1) {
                bool dump = c == &all;
                if (dump) for (auto& l : v) std::printf("  [%s] %s\n", t, l.c_str());
            }
        }
    CHECK(Lines("", none)[0].rfind("Help 1/3", 0) == 0);
    CHECK(Lines("1", none) == Lines("", none)); CHECK(Lines("CHAT", none).size() == 1);
    CHECK(!Has(Lines("2", none), "/party duo"));
    CHECK(Has(Lines("2", none), "once in a lobby"));
    CHECK(Has(Lines("2", party), "/party duo"));
    CHECK(!Has(Lines("3", party), "/rank"));
    CHECK(Has(Lines("3", all), "/rank"));
    // /help <command>, with or without the slash, any case, extra words ignored
    for (const char* t : {"mute", "/mute", "MUTE", "mute bob", "a", "all", "t", "team", "l", "who", "unmute",
                          "report", "chat", "lobby", "party", "p", "voice", "vol", "mic", "ptt", "help", "tab",
                          "enter", "esc", "h", "hub", "chatreset", "/chatreset", "scroll", "resize", "move", "chatcolor", "/chatbg", "voicecolor", "color", "voicehead", "/voicehead"}) {
        auto v = Lines(t, none);
        if (!(v.size() == 1 && v[0].find("No help") == std::string::npos)) std::printf("bad topic %s -> %s\n", t, v[0].c_str()); CHECK(v.size() == 1 && v[0].find("No help") == std::string::npos);
    }
    CHECK(Lines("mute", none)[0].rfind("/mute", 0) == 0);
    CHECK(Lines("rank", none)[0].find("No help") != std::string::npos);
    CHECK(Lines("rank", all)[0].rfind("/rank", 0) == 0);
    CHECK(Has(Lines("1", none), "/h"));
    CHECK(Has(Lines("1", none), "/chatreset"));
    CHECK(Has(Lines("1", none), "/chatcolor") && Has(Lines("1", none), "/chatbg") && Has(Lines("1", none), "/voicecolor"));
    CHECK(Has(Lines("1", none), "Tab"));
    CHECK(Has(Lines("1", none), "PgUp"));
    CHECK(Has(Lines("1", none), "/help <cmd>"));
    CHECK(Lines("chatreset", none)[0].find("/chatreset") != std::string::npos);
    CHECK(Has(Lines("3", all), "duo"));
    CHECK(Has(Lines("3", none), "/voicehead") && Has(Lines("3", none), "test on|off"));
    CHECK(Lines("voicehead", none)[0].find("/voicecolor") != std::string::npos);
    CHECK(Lines("rank", all)[0].find("/rank duo") != std::string::npos);
    // DUOPICK (ours): /duo on page 2 (in a lobby and not), /help duo
    CHECK(Has(Lines("2", party), "/duo NAME"));
    CHECK(Has(Lines("2", none), "/duo NAME"));
    CHECK(Lines("duo", none)[0].rfind("/duo", 0) == 0);
    CHECK(Lines("/duo", party)[0].find("paired at random") != std::string::npos);
    CHECK(Lines("xyz", none)[0] == "No help for \"xyz\" - type /help.");
    CHECK(Unknown("/dance") == "Unknown command /dance - type /help.");
    std::printf("help: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
