// Stand-alone check of the party panel show / hide rule (not built by CMake).
// Build + run: clang++ -std=c++20 src/lichii/render/dusk_party_panel_rule_test.cpp -o rule_test && ./rule_test
#include <cstdio>

#include "dusk_party_panel_rule.h"

int main() {
    using namespace DuskPartyPanelRule;
    int fails = 0;
    auto check = [&](const char* name, bool ok) {
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", name);
        fails += ok ? 0 : 1;
    };
    check("hub, in a party: shown", Want(true, true, true, false, false, false));
    check("hub, /party hid it: hidden", !Want(true, true, false, false, false, false));
    check("match: hidden (owner)", !Want(true, true, true, true, false, false));
    check("match + /party typed: shown", Want(true, true, true, true, true, false));
    check("match, a young note: shown", Want(true, true, true, true, false, true));
    check("not in a party: hidden", !Want(true, false, true, false, false, false));
    check("game picture not visible: hidden", !Want(false, true, true, false, true, true));
    check("roster: All open = in a match", InMatch(1u << 2));
    check("roster: Team open = in a match", InMatch(1u << 1));
    check("roster: only Lobby open = hub", !InMatch(1u << 3));
    check("roster: nothing open = hub", !InMatch(0));
    std::printf("%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
