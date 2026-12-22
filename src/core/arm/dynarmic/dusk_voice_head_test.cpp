// Stand-alone test of dusk_voice_head.h (not in CMake):
//   g++ -std=c++20 -Isrc/core/arm/dynarmic src/core/arm/dynarmic/dusk_voice_head_test.cpp && ./a.out
#include "dusk_voice_head.h"
#include <cstdio>
using namespace DuskVoiceHead;
static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++fails; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
static bool Near(float a, float b, float e = 1e-3f) { return std::fabs(a - b) < e; }
// a camera at pos looking along +z (depth row = +z), right = +x, up = +y
static Camera Cam(V3 pos, float depth = 1.f) {
    Camera c;
    c.m = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, depth, 0, pos.x, pos.y, pos.z, 1};
    c.fov = 0.7505f;
    c.aspect = 16.f / 9.f;
    return c;
}
int main() {
    const Camera c = Cam({0, 2, -5});
    CHECK(Sane(c));
    // straight ahead -> centre
    auto s = Project(c, 1.f, {0, 2, 10});
    CHECK(s && Near(s->u, 0.5f) && Near(s->v, 0.5f));
    // right of the axis -> right half; above -> upper half
    s = Project(c, 1.f, {3, 4, 10});
    CHECK(s && s->u > 0.5f && s->v < 0.5f);
    // behind the camera -> none
    CHECK(!Project(c, 1.f, {0, 2, -10}));
    // the top edge: y = z * tan(fov / 2) -> v = 0
    const float t = std::tan(0.5f * 0.7505f);
    s = Project(c, 1.f, {0, 2 + 10 * t, 5});
    CHECK(s && Near(s->v, 0.f));
    // the right edge: x = z * tan * aspect -> u = 1
    s = Project(c, 1.f, {10 * t * 16.f / 9.f, 2, 5});
    CHECK(s && Near(s->u, 1.f));
    // depth axis stored backwards: DepthSign from the own character in front gives the same picture
    const Camera b = Cam({0, 2, -5}, -1.f);
    CHECK(DepthSign(b, {0, 0, 0}) < 0);
    CHECK(DepthSign(c, {0, 0, 0}) > 0);
    auto s2 = Project(b, DepthSign(b, {0, 0, 0}), {3, 4, 10});
    s = Project(c, 1.f, {3, 4, 10});
    CHECK(s && s2 && Near(s->u, s2->u) && Near(s->v, s2->v));
    // 4:3 keeps the horizontal fov of 16:9: the right edge point stays at u = 1
    Camera n = c;
    n.aspect = 4.f / 3.f;
    s = Project(n, 1.f, {10 * t * 16.f / 9.f, 2, 5});
    CHECK(s && Near(s->u, 1.f, 2e-3f));
    CHECK(RenderFov(n) > n.fov);
    // not sane: zero matrix / NaN
    Camera z;
    z.m = {};
    CHECK(!Sane(z));
    Camera q = c;
    q.m[5] = NAN;
    CHECK(!Sane(q));
    // Icons: speaker near a character -> icon; far speaker / stale frame -> none
    SetFar(30.f);
    Frame f;
    f.have_cam = true;
    f.cam = c;
    f.have_own = true;
    f.own = {0, 0, 0};
    f.others = {{2002, {1, 0, 8}}, {2003, {-20, 0, 60}}};
    f.ms = NowMs();
    Publish(f);
    NoteSpeaker(7, {1.5f, 0, 8.5f}); // near 2002
    NoteSpeaker(8, {-20, 0, 60});    // 2003: 63 m away > far 30
    NoteSpeaker(9, {50, 0, 50});     // no character near
    auto icons = Icons({7, 8, 9, 10}, 2.5f, 0.f); // head 0.5 m above the camera height
    CHECK(icons.size() == 1 && icons[0].tag == 7);
    CHECK(!icons.empty() && icons[0].at.u > 0.5f && icons[0].at.v < 0.5f);
    icons = Icons({8}, 2.0f, 100.f); // a larger limit shows 2003
    CHECK(icons.size() == 1 && icons[0].tag == 8);
    f.ms = NowMs() - 2000; // stale camera
    Publish(f);
    CHECK(Icons({7}, 2.0f, 0.f).empty());
    std::printf("dusk_voice_head: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
