// Stand-alone test of dusk_overlay_colors.h (not in CMake):
// g++ -std=c++20 -DDUSK_OVERLAY_COLORS_NO_FS -Isrc/lichii/render src/lichii/render/dusk_overlay_colors_test.cpp
#include "dusk_overlay_colors.h"
#include "dusk_chatbox_layout.h"
#include <cstdio>
using namespace DuskOverlayColors;
static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++fails; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
int main() {
    Rgba c;
    CHECK(ParseColor("#55ffaa", c) && c == Make(0x55, 0xff, 0xaa));
    CHECK(ParseColor("55FFAA", c) && c == Make(0x55, 0xff, 0xaa));
    CHECK(ParseColor(" #abc ", c) && c == Make(0xaa, 0xbb, 0xcc));
    CHECK(ParseColor("#11223380", c) && c == Make(0x11, 0x22, 0x33, 0x80));
    CHECK(ParseColor("Red", c) && c.set);
    CHECK(ParseColor("green", c) && c == DefaultVoice());
    CHECK(!ParseColor("#12345", c) && !ParseColor("bogus", c) && !ParseColor("", c) && !ParseColor("#ggg", c));
    CHECK(ToHex(Make(1, 2, 3)) == "#010203" && ToHex(Make(1, 2, 3, 4), true) == "#01020304");
    // defaults: nothing set, nothing written
    Colors d;
    CHECK(Format(d).empty());
    CHECK(Parse("") == d);
    // round trip, alpha only for the background
    Colors x;
    x.text = Make(1, 2, 3);
    x.lobby = Make(0x55, 0xff, 0xaa);
    x.bg = Make(10, 20, 30, 99);
    x.voice = Make(255, 0, 0);
    CHECK(Parse(Format(x)) == x);
    CHECK(Parse("c_text=#01020380").text == Make(1, 2, 3)); // text alpha ignored
    CHECK(!Parse("c_text=nope").text.set);
    // the box place and the colours share one file and keep each other
    DuskChatBox::Frac f = DuskChatBox::ToFrac(DuskChatBox::Box{100, 50, 400, 200}, 1280, 720);
    const std::string file = Merge(DuskChatBox::Format(f), x);
    CHECK(Parse(file) == x);
    CHECK(DuskChatBox::Resolve(DuskChatBox::Parse(file), 1280, 720) == (DuskChatBox::Box{100, 50, 400, 200}));
    Colors y = x;
    y.text = Rgba{};
    const std::string file2 = Merge(file, y);
    CHECK(Parse(file2) == y && file2.find("c_text") == std::string::npos);
    CHECK(DuskChatBox::Parse(file2).set);
    CHECK(Merge("[chatbox]\nx=0.1\n\n\nc_voice=#ff0000\n", Colors{}) == "[chatbox]\nx=0.1\n");
    std::printf("overlay colors: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
