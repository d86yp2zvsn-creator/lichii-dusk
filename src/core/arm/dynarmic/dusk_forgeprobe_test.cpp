// Stand-alone test of dusk_forgeprobe.h (not in CMake; needs fmt headers):
//   g++ -std=c++20 -Isrc/core/arm/dynarmic -I<fmt>/include -DFMT_HEADER_ONLY src/core/arm/dynarmic/dusk_forgeprobe_test.cpp
#include "dusk_forgeprobe.h"
#include <cstdio>
#include <cstring>
#include <map>
using namespace DuskForgeProbe;
static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++fails; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

// sparse fake guest memory, 1 byte cells; untouched = unreadable
struct Mem {
    std::map<std::uint64_t, std::uint8_t> b;
    void Fill(std::uint64_t a, std::uint64_t n) { for (std::uint64_t i = 0; i < n; ++i) b.try_emplace(a + i, 0); }
    void W64(std::uint64_t a, std::uint64_t v) { for (int i = 0; i < 8; ++i) b[a + i] = std::uint8_t(v >> (8 * i)); }
    void W32(std::uint64_t a, std::uint32_t v) { for (int i = 0; i < 4; ++i) b[a + i] = std::uint8_t(v >> (8 * i)); }
    void W16(std::uint64_t a, std::uint16_t v) { b[a] = std::uint8_t(v); b[a + 1] = std::uint8_t(v >> 8); }
    bool Ok(std::uint64_t a, std::uint64_t n) const { for (std::uint64_t i = 0; i < n; ++i) if (!b.count(a + i)) return false; return true; }
    std::uint64_t R64(std::uint64_t a) const { std::uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= std::uint64_t(b.at(a + i)) << (8 * i); return v; }
    std::uint32_t R32(std::uint64_t a) const { std::uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= std::uint32_t(b.at(a + i)) << (8 * i); return v; }
};

static void Ent(Mem& m, std::uint64_t e, std::int32_t id, std::uint64_t row, std::uint64_t next, std::int32_t rc = 1) {
    m.Fill(e, 0x90);
    m.W32(e + 0x78, std::uint32_t(id));
    m.W32(e + 0x74, std::uint32_t(rc));
    m.W64(e + 0x80, row);
    m.W64(e + 0x88, next);
}

int main() {
    CHECK(Classify(27000) == Kind::Iron && Classify(27005) == Kind::Iron && Classify(27006) == Kind::Other);
    CHECK(Classify(22400) == Kind::Affinity && Classify(23495) == Kind::Affinity && Classify(20490) == Kind::Affinity);
    CHECK(Classify(22496) == Kind::Other && Classify(-1) == Kind::Other);

    Mem m;
    const std::uint64_t own = 0x1000, cd = 0x2000, list = 0x3000, b2 = 0x3800, set = 0x4000, keys = 0x4100;
    const std::uint64_t iron_row = 0x5000, aff_row = 0x5400, other_row = 0x5800;
    m.Fill(own, 0x2500);
    m.W64(own + 0x20, cd);
    m.Fill(cd, 0x100);
    m.W64(cd + 0x90, list);
    m.Fill(list, 0x40);
    m.Fill(b2, 0x40);
    m.W64(list + 8 + 0x18, b2); // bucket 1 -> bucket 2
    m.Fill(iron_row, 0x200); m.W16(iron_row + 0x12e, 10);
    m.Fill(aff_row, 0x200); m.W16(aff_row + 0x12e, 0);
    m.Fill(other_row, 0x200); m.W16(other_row + 0x12e, 3);
    // bucket 1: iron 27001 -> other 100; bucket 2: iron 27002 (rc 2) -> affinity 22491 -> no-row entry 27003
    Ent(m, 0x6000, 27001, iron_row, 0x6100);
    Ent(m, 0x6100, 100, other_row, 0);
    m.W64(list + 8, 0x6000);
    Ent(m, 0x6200, 27002, iron_row, 0x6300, 2);
    Ent(m, 0x6300, 22491, aff_row, 0x6400);
    Ent(m, 0x6400, 27003, 0, 0); // row 0 -> id counts as -1 (game rule)
    m.W64(b2, 0x6200);
    m.W64(own + 0x24e0, set);
    m.Fill(set, 0x20);
    m.W64(set + 0x10, list);
    m.W64(set + 0x18, keys);
    m.Fill(keys, 24);
    for (int i = 0; i < 6; ++i) m.W32(keys + 4 * i, i == 0 ? 1000002u : 0xffffffffu);

    const auto ok = [&](std::uint64_t a, std::uint64_t n) { return m.Ok(a, n); };
    const auto r64 = [&](std::uint64_t a) { return m.R64(a); };
    const auto r32 = [&](std::uint64_t a) { return m.R32(a); };
    Snapshot s = Read(own, ok, r64, r32);
    CHECK(s.have_chr && s.have_list && s.list == list);
    CHECK(s.total == 5 && !s.truncated);
    CHECK(s.iron.size() == 2 && s.iron[0].id == 27001 && s.iron[1].id == 27002 && s.iron[1].refcount == 2);
    CHECK(s.iron[0].category == 10);
    CHECK(s.affinity.size() == 1 && s.affinity[0].id == 22491 && s.affinity[0].category == 0);
    CHECK(s.have_set && s.set_list == list && s.keys.size() == 6 && s.keys[0] == 1000002u);
    const std::string line = Line(s);
    std::printf("%s\n", line.c_str());
    CHECK(line.find("iron=2 [27001 rc1 cat10") == 0);
    CHECK(line.find("set+0x10==list: yes") != std::string::npos);
    CHECK(line.find("rskeys=[1000002,4294967295") != std::string::npos);

    // key: same content at other addresses = same key; a refcount change = new key
    const std::string k1 = Key(s);
    m.W32(0x6200 + 0x74, 1);
    CHECK(Key(Read(own, ok, r64, r32)) != k1);

    // set points elsewhere
    m.W64(set + 0x10, 0x9999000);
    CHECK(Line(Read(own, ok, r64, r32)).find("set+0x10==list: NO") != std::string::npos);

    // a loop in the chain stops at the cap, no hang
    m.W64(0x6100 + 0x88, 0x6000);
    Snapshot loop = Read(own, ok, r64, r32);
    CHECK(loop.truncated && loop.total == kMaxEntries + 1);

    // unreadable character / list
    CHECK(!Read(0, ok, r64, r32).have_chr);
    CHECK(Line(Read(0, ok, r64, r32)) == "no own character");
    m.W64(cd + 0x90, 0);
    Snapshot nolist = Read(own, ok, r64, r32);
    CHECK(nolist.have_chr && !nolist.have_list && nolist.total == 0);
    // misaligned entry pointer = truncated, not read
    m.W64(cd + 0x90, list);
    m.W64(list + 8, 0x6003);
    m.W64(b2, 0);
    Snapshot bad = Read(own, ok, r64, r32);
    CHECK(bad.truncated && bad.total == 0);

    std::printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
