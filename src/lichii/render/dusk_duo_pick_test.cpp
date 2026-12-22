// Stand-alone test of DUOPICK (ours, NOT RETAIL): dusk_duo_pick.h (/duo parsing, panel marks / summary) and the
// PartyStatus pver 2 wire of dusk_party.h. Not built by CMake. From the repo root:
//   clang++ -std=c++20 -Isrc -Isrc/core/arm/dynarmic src/lichii/render/dusk_duo_pick_test.cpp -o duo_pick_test
#include <cstdio>

#include "dusk_duo_pick.h"

using namespace DuskDuoPick;
static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++fails; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static P::Status Lobby(std::vector<std::uint8_t> picks, std::uint8_t you) {
    P::Status s;
    s.tag = "ab12cd34";
    const char* names[] = {"Alice", "Bob", "Carl", "Dana", "Bobby"};
    for (std::size_t i = 0; i < picks.size(); ++i) {
        P::Member m;
        m.name = names[i];
        m.state = P::State::Hub;
        m.pick = picks[i];
        s.members.push_back(m);
    }
    s.picks = true;
    s.you = you;
    return s;
}

int main() {
    const std::vector<std::string> names = {"Alice", "Bob", "Carl", "Bobby"};
    // ---- /duo parsing
    {
        auto d = Parse("Bob", names, false);
        CHECK(!d.send && d.notice.find("join a lobby") != std::string::npos);
        d = Parse("", names, true);
        CHECK(d.send && d.arg == "pick" && d.show_panel);
        d = Parse("  off ", names, true);
        CHECK(d.send && d.arg == "pick off");
        d = Parse("CLEAR", names, true);
        CHECK(d.arg == "pick off");
        d = Parse("bob", names, true); // exact (any case) wins over the prefix of Bobby
        CHECK(d.send && d.arg == "pick Bob");
        d = Parse("ca", names, true); // unique prefix
        CHECK(d.arg == "pick Carl");
        d = Parse("Zed", names, true); // unknown: as typed, the front door answers
        CHECK(d.send && d.arg == "pick Zed");
        d = Parse("2", names, true); // panel number -> the name
        CHECK(d.arg == "pick Bob");
        d = Parse("9", names, true);
        CHECK(!d.send && d.notice.find("No member 9") != std::string::npos);
        d = Parse("0", names, true);
        CHECK(!d.send);
        const std::vector<std::string> twins = {"Hunter-ab12", "Hunter-ab12"};
        d = Parse("2", twins, true); // the same name twice: send the number
        CHECK(d.arg == "pick 2");
        d = Parse("help", names, false);
        CHECK(!d.send && d.notice.rfind("/duo", 0) == 0);
        CHECK(Parse("Alice Smith", names, true).arg == "pick Alice Smith");
    }
    // ---- panel marks + summary (you = index 0, Alice)
    {
        auto s = Lobby({1, 0, 3, 2}, 0); // Alice<->Bob, Carl<->Dana
        CHECK(Mark(s, 0).empty());
        CHECK(Mark(s, 1) == "your duo");
        CHECK(Mark(s, 2) == "paired" && Mark(s, 3) == "paired");
        CHECK(Summary(s) == "Duo: paired with Bob");
        s = Lobby({1, P::kNoIndex, 0, P::kNoIndex}, 0); // Alice picked Bob, Carl picked Alice
        CHECK(Mark(s, 1) == "your pick");
        CHECK(Mark(s, 2) == "picks you");
        CHECK(Summary(s) == "Duo: you picked Bob (waiting for them); Carl picked you");
        s = Lobby({P::kNoIndex, 0, 0, P::kNoIndex}, 0);
        CHECK(Summary(s) == "Duo: Bob, Carl picked you - /duo NAME");
        s = Lobby({P::kNoIndex, P::kNoIndex, P::kNoIndex}, 0);
        CHECK(Summary(s).empty() && Mark(s, 1).empty());
        s = Lobby({1, 0}, P::kNoIndex); // own row unknown: only absolute marks
        CHECK(Summary(s).empty() && Mark(s, 0) == "paired");
        s.picks = false; // a pver 1 status: nothing
        CHECK(Mark(s, 0).empty() && Summary(s).empty());
    }
    // ---- wire: pver 1 unchanged, pver 2 = pver 1 + you + picks
    {
        auto s = Lobby({1, 0, P::kNoIndex}, 2);
        s.note = "hi";
        const std::string v1 = P::Encode(s), v2 = P::EncodeV2(s);
        CHECK(static_cast<std::uint8_t>(v1[0]) == 133 && v1[1] == 1 && v2[1] == 2);
        CHECK(v2.size() == v1.size() + 1 + 3);
        CHECK(v2.substr(2, v1.size() - 2) == v1.substr(2));
        CHECK(static_cast<std::uint8_t>(v2[v1.size()]) == 2 && static_cast<std::uint8_t>(v2.back()) == 0xff);
        P::Message m;
        CHECK(P::Decode(v1, m) == P::DecodeStatus::Ok);
        const auto& a = std::get<P::Status>(m);
        CHECK(!a.picks && a.you == P::kNoIndex && a.members[0].pick == P::kNoIndex && a.note == "hi");
        CHECK(P::Decode(v2, m) == P::DecodeStatus::Ok);
        const auto& b = std::get<P::Status>(m);
        CHECK(b.picks && b.you == 2 && b.members[0].pick == 1 && b.members[1].pick == 0 &&
              b.members[2].pick == P::kNoIndex);
        // an index past the list is refused; out-of-range picks are sent as none
        std::string bad = v2;
        bad[v1.size() + 1] = 7;
        CHECK(P::Decode(bad, m) == P::DecodeStatus::BadValue);
        bad = v2;
        bad.pop_back();
        CHECK(P::Decode(bad, m) == P::DecodeStatus::Truncated);
        auto t = s;
        t.members[2].pick = 9;
        CHECK(P::Decode(P::EncodeV2(t), m) == P::DecodeStatus::Ok && std::get<P::Status>(m).members[2].pick == 0xff);
        // commands stay pver 1; a pver 2 command is refused
        std::string c = P::Encode(P::Command{P::Op::Pairs, "pick Bob"});
        CHECK(c[1] == 1 && P::Decode(c, m) == P::DecodeStatus::Ok && std::get<P::Command>(m).arg == "pick Bob");
        c[1] = 2;
        CHECK(P::Decode(c, m) == P::DecodeStatus::BadVersion);
        // an old (pver 1 only) decoder refuses ver 2 and trailing bytes: the relay sends pver 2 only to build 6+
        CHECK(P::kDuoPickMinClientBuild > P::kPartyMinClientBuild);
    }
    std::printf("duo pick: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
