// dusk-relay peer datagrams (BETA_SERVER_PLAN.md step 3, PEER_DESIGN.md): the virtual network the
// game's peer UDP is addressed in, the virtual address of a player, and the peer frame. Shared by
// dusk-relay, NetShare / PeerTunnel and the tests. No GNS and no emulator dependency.
//
// Peer frame (one GNS message, lane 1, unreliable):  u8 kFramePeer | u32 addr | u16 src_port |
// u16 dst_port | payload.  client -> server: addr = destination virtual address; server -> client:
// addr = the source virtual address as the receiver must see it. Integers little-endian.
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace DuskPeer {

constexpr std::uint8_t kFramePeer = 3;
constexpr std::size_t kHeaderBytes = 1 + 4 + 2 + 2;
constexpr std::size_t kMaxPayload = 1472;          // largest UDP payload in a 1500 B Ethernet frame
constexpr std::uint32_t kDefaultNet = 0xC6120000u; // 198.18.0.0
constexpr int kDefaultBits = 15;
constexpr int kLane = 1;                           // GNS lane of peer frames (lane 0 = share traffic)

// ---------------------------------------------------------------- addresses (host byte order)
inline std::string AddrText(std::uint32_t a) {
    return std::to_string(a >> 24) + "." + std::to_string((a >> 16) & 255) + "." + std::to_string((a >> 8) & 255) +
           "." + std::to_string(a & 255);
}
inline std::optional<std::uint32_t> ParseAddr(std::string_view s) {
    std::uint32_t out = 0;
    int parts = 0;
    std::size_t at = 0;
    while (parts < 4) {
        std::size_t end = s.find('.', at);
        if (end == std::string_view::npos) end = s.size();
        const std::string_view p = s.substr(at, end - at);
        if (p.empty() || p.size() > 3) return std::nullopt;
        unsigned v = 0;
        for (const char c : p) {
            if (c < '0' || c > '9') return std::nullopt;
            v = v * 10 + static_cast<unsigned>(c - '0');
        }
        if (v > 255) return std::nullopt;
        out = (out << 8) | v;
        ++parts;
        at = end + 1;
        if (end == s.size()) break;
    }
    if (parts != 4 || at <= s.size()) return std::nullopt;
    return out;
}
// "a.b.c.d/bits" (bits 8..24); false on anything else.
inline bool ParseNet(std::string_view s, std::uint32_t& net, int& bits) {
    const std::size_t slash = s.find('/');
    if (slash == std::string_view::npos) return false;
    const auto a = ParseAddr(s.substr(0, slash));
    const std::string_view b = s.substr(slash + 1);
    if (!a || b.empty() || b.size() > 2) return false;
    int v = 0;
    for (const char c : b) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    if (v < 8 || v > 24) return false;
    const std::uint32_t mask = ~0u << (32 - v);
    if ((*a & ~mask) != 0) return false;
    net = *a;
    bits = v;
    return true;
}
inline bool InNet(std::uint32_t a, std::uint32_t net, int bits) {
    if (bits < 1 || bits > 32) return false;
    const std::uint32_t mask = ~0u << (32 - bits);
    return (a & mask) == net;
}

// ---------------------------------------------------------------- SHA-256 / HMAC (FIPS 180-4, RFC 2104)
class Sha256 {
public:
    Sha256() { Reset(); }
    void Reset() {
        static constexpr std::uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                                  0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        std::memcpy(h, init, sizeof h);
        len = 0;
        fill = 0;
    }
    void Update(std::string_view d) {
        for (const char c : d) {
            buf[fill++] = static_cast<std::uint8_t>(c);
            if (fill == 64) {
                Block();
                fill = 0;
            }
        }
        len += d.size();
    }
    std::array<std::uint8_t, 32> Final() {
        const std::uint64_t bits = len * 8;
        buf[fill++] = 0x80;
        if (fill > 56) {
            while (fill < 64) buf[fill++] = 0;
            Block();
            fill = 0;
        }
        while (fill < 56) buf[fill++] = 0;
        for (int i = 7; i >= 0; --i) buf[fill++] = static_cast<std::uint8_t>(bits >> (8 * i));
        Block();
        std::array<std::uint8_t, 32> out{};
        for (int i = 0; i < 8; ++i) {
            for (int j = 0; j < 4; ++j) out[4 * i + j] = static_cast<std::uint8_t>(h[i] >> (24 - 8 * j));
        }
        return out;
    }

private:
    static std::uint32_t R(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void Block() {
        static constexpr std::uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (std::uint32_t{buf[4 * i]} << 24) | (std::uint32_t{buf[4 * i + 1]} << 16) |
                   (std::uint32_t{buf[4 * i + 2]} << 8) | buf[4 * i + 3];
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = R(w[i - 15], 7) ^ R(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = R(w[i - 2], 17) ^ R(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t t1 = hh + (R(e, 6) ^ R(e, 11) ^ R(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const std::uint32_t t2 = (R(a, 2) ^ R(a, 13) ^ R(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    }
    std::uint32_t h[8];
    std::uint8_t buf[64];
    std::uint64_t len;
    std::size_t fill;
};

inline std::array<std::uint8_t, 32> HmacSha256(std::string_view key, std::string_view msg) {
    std::string k{key};
    if (k.size() > 64) {
        Sha256 s;
        s.Update(k);
        const auto d = s.Final();
        k.assign(reinterpret_cast<const char*>(d.data()), d.size());
    }
    k.resize(64, '\0');
    std::string ipad(64, '\0'), opad(64, '\0');
    for (int i = 0; i < 64; ++i) {
        ipad[i] = static_cast<char>(k[i] ^ 0x36);
        opad[i] = static_cast<char>(k[i] ^ 0x5c);
    }
    Sha256 in;
    in.Update(ipad);
    in.Update(msg);
    const auto inner = in.Final();
    Sha256 out;
    out.Update(opad);
    out.Update(std::string_view{reinterpret_cast<const char*>(inner.data()), inner.size()});
    return out.Final();
}

// The secret as both sides read it: the file's bytes without surrounding whitespace.
inline std::string TrimSecret(std::string_view s) {
    const char* ws = " \t\r\n";
    const std::size_t b = s.find_first_not_of(ws);
    if (b == std::string_view::npos) return {};
    const std::size_t e = s.find_last_not_of(ws);
    return std::string{s.substr(b, e - b + 1)};
}

// A player's virtual address (PEER_DESIGN.md 3.3). ip_text: dotted IPv4, or IPv6 as Python's
// ipaddress module writes it (the caller turns an IPv4-mapped IPv6 into the IPv4 first).
inline std::uint32_t PeerAddress(std::string_view secret, std::string_view ip_text,
                                 std::uint32_t net = kDefaultNet, int bits = kDefaultBits) {
    const auto h = HmacSha256(secret, ip_text);
    const std::uint32_t n = (std::uint32_t{h[0]} << 24) | (std::uint32_t{h[1]} << 16) | (std::uint32_t{h[2]} << 8) | h[3];
    const std::uint64_t blocks = (std::uint64_t{1} << (32 - bits)) / 256;
    const std::uint64_t host = n % (blocks * 254);
    return net + static_cast<std::uint32_t>((host / 254) * 256 + host % 254 + 1);
}

// ---------------------------------------------------------------- the frame
struct Frame {
    std::uint32_t addr = 0;
    std::uint16_t src_port = 0, dst_port = 0;
    std::string_view payload;
};
inline std::string Encode(std::uint32_t addr, std::uint16_t src_port, std::uint16_t dst_port,
                          std::string_view payload) {
    std::string f;
    f.resize(kHeaderBytes + payload.size());
    f[0] = static_cast<char>(kFramePeer);
    std::memcpy(f.data() + 1, &addr, 4); // little-endian hosts only (as dusk_wire.h)
    std::memcpy(f.data() + 5, &src_port, 2);
    std::memcpy(f.data() + 7, &dst_port, 2);
    if (!payload.empty()) std::memcpy(f.data() + kHeaderBytes, payload.data(), payload.size());
    return f;
}
inline bool Decode(std::string_view m, Frame& out) {
    if (m.size() < kHeaderBytes || static_cast<std::uint8_t>(m[0]) != kFramePeer) return false;
    std::memcpy(&out.addr, m.data() + 1, 4);
    std::memcpy(&out.src_port, m.data() + 5, 2);
    std::memcpy(&out.dst_port, m.data() + 7, 2);
    out.payload = m.substr(kHeaderBytes);
    return true;
}

} // namespace DuskPeer
