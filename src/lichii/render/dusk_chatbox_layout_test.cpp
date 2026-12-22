// Stand-alone test of dusk_chatbox_layout.h (not in CMake): g++ -std=c++20 -Isrc/lichii/render src/lichii/render/dusk_chatbox_layout_test.cpp
#include "dusk_chatbox_layout.h"
#include <cstdio>
using namespace DuskChatBox;
static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++fails; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
static bool Inside(const Box& b, int aw, int ah) { return b.x >= 0 && b.y >= 0 && b.x + b.w <= aw && b.y + b.h <= ah; }
int main() {
    // the default is the place the box always had
    const Box d = DefaultBox(1280, 720);
    CHECK(d.w == 576 && d.h == 288 && d.x == 16 && d.y == 720 - 288 - 80);
    CHECK(Resolve(Frac{}, 1280, 720) == d);
    // fractions survive a window -> fullscreen switch
    const Box b{100, 50, 400, 200};
    const Frac f = ToFrac(b, 1280, 720);
    CHECK(Resolve(f, 1280, 720) == b);
    const Box big = Resolve(f, 2560, 1440);
    CHECK(big.x == 200 && big.y == 100 && big.w == 800 && big.h == 400);
    // file round trip
    const Frac g = Parse(Format(f));
    CHECK(g.set && Resolve(g, 1280, 720) == b);
    CHECK(!Parse("").set);
    CHECK(!Parse("[chatbox]\nx=0.1\ny=0.1\nw=0.5\n").set);          // h missing
    CHECK(!Parse("x=0.1\ny=0.1\nw=0\nh=0.5").set);                    // w 0
    CHECK(!Parse("x=-0.1\ny=0.1\nw=0.5\nh=0.5").set);                 // sign
    CHECK(!Parse("x=1e-1\ny=0.1\nw=0.5\nh=0.5").set);                 // exponent
    CHECK(!Parse("x=0,1\ny=0.1\nw=0.5\nh=0.5").set);                  // comma
    CHECK(Parse("\r\n x = 0.25 \r\ny=0.5\r\nw=1\r\nh=0.3\r\nzz=7\r\n").set);
    CHECK(Format(Frac{}) == "[chatbox]\n");
    CHECK(Format(ToFrac(Box{16, 352, 576, 288}, 1280, 720)) == "[chatbox]\nx=0.0125\ny=0.4889\nw=0.4500\nh=0.4000\n");
    // moving stays inside the picture
    for (int dx : {-5000, -10, 0, 10, 5000})
        for (int dy : {-5000, -10, 0, 10, 5000}) {
            const Box m = Drag(d, Move, dx, dy, 1280, 720);
            CHECK(Inside(m, 1280, 720) && m.w == d.w && m.h == d.h);
        }
    CHECK(Drag(d, Move, 30, -20, 1280, 720) == (Box{46, 332, 576, 288}));
    // resizing: the opposite edge stays, minimum and picture limits hold
    const Box r1 = Drag(d, Right | Bottom, 100, 40, 1280, 720);
    CHECK(r1.x == d.x && r1.y == d.y && r1.w == d.w + 100 && r1.h == d.h + 40);
    CHECK(Drag(d, Bottom, 0, 500, 1280, 720).h == 720 - d.y);
    const Box r2 = Drag(d, Left | Top, 5000, 5000, 1280, 720);
    CHECK(r2.w == kMinW && r2.h == kMinH && r2.x + r2.w == d.x + d.w && r2.y + r2.h == d.y + d.h);
    const Box r3 = Drag(d, Left | Top, -5000, -5000, 1280, 720);
    CHECK(r3.x == 0 && r3.y == 0 && r3.x + r3.w == d.x + d.w && r3.y + r3.h == d.y + d.h);
    const Box r4 = Drag(d, Right, 99999, 0, 1280, 720);
    CHECK(r4.x == d.x && r4.x + r4.w == 1280);
    // a tiny picture: never outside it
    for (int aw : {50, 200, 320})
        for (int ah : {40, 150, 180}) {
            CHECK(Inside(Resolve(Frac{}, aw, ah), aw, ah) || aw < 336); // default needs 16 + 320 px
            CHECK(Inside(Resolve(f, aw, ah), aw, ah));
            CHECK(Inside(Drag(Resolve(f, aw, ah), Left | Bottom, -300, 300, aw, ah), aw, ah));
        }
    // grips
    CHECK(HitZone(395, 195, 400, 200, 20, false) == (Right | Bottom));
    CHECK(HitZone(200, 10, 400, 200, 20, false) == Move);
    CHECK(HitZone(200, 100, 400, 200, 20, false) == -1);
    CHECK(HitZone(200, 100, 400, 200, 20, true) == Move);
    CHECK(HitZone(2, 100, 400, 200, 20, false) == Left);
    CHECK(HitZone(398, 100, 400, 200, 20, false) == Right);
    CHECK(HitZone(200, 197, 400, 200, 20, false) == Bottom);
    CHECK(HitZone(200, 1, 400, 200, 20, false) == Top);
    CHECK(HitZone(-1, 1, 400, 200, 20, false) == -1);
    // scroll
    CHECK(ClampScroll(-3, 10) == 0 && ClampScroll(50, 10) == 9 && ClampScroll(5, 0) == 0 && ClampScroll(4, 10) == 4);
    std::printf("chatbox layout: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
