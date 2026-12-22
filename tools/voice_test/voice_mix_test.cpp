// End-to-end test of the PROTOTYPE proximity voice (NOT RETAIL): synthetic speech -> gate -> real Opus ->
// Up frame -> relay Router -> Down frame -> lossy / jittery network -> jitter buffer + decoder -> stereo mixer.
// No audio device, no emulator, no network. Prints bandwidth, loss repair and CPU cost per stream.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "../../src/core/arm/dynarmic/dusk_voice_mix.h"

using namespace DuskVoice;

static int g_pass = 0, g_fail = 0;
#define CHECK(c)                                                                      \
    do {                                                                              \
        if (c) g_pass++;                                                              \
        else {                                                                        \
            g_fail++;                                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                  \
        }                                                                             \
    } while (0)

// "speech": a 140 Hz voice with falling harmonics, syllables at 4 Hz, 2 s talk / 1 s pause, faint room noise
static std::vector<float> Speech(int seconds, std::uint32_t seed) {
    std::mt19937 rng{seed};
    std::normal_distribution<float> noise{0.f, 0.0015f};
    std::vector<float> s(static_cast<std::size_t>(seconds) * kRate);
    const double tau = 6.283185307;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const double t = static_cast<double>(i) / kRate;
        const bool talk = std::fmod(t, 3.0) < 2.0;
        double v = 0;
        if (talk) {
            const double f0 = 140 + 20 * std::sin(tau * 0.7 * t);
            for (int h = 1; h <= 12; ++h) v += std::sin(tau * f0 * h * t) / (h * 1.2);
            v *= 0.12 * (0.55 + 0.45 * std::sin(tau * 4 * t)) * 0.9;
        }
        s[i] = static_cast<float>(v) + noise(rng);
    }
    return s;
}
static float FrameDb(const float* p, int n, int stride = 1) {
    double e = 1e-12;
    for (int i = 0; i < n; ++i) e += double(p[i * stride]) * p[i * stride];
    return static_cast<float>(10 * std::log10(e / n));
}

struct Net {
    struct Pkt {
        std::int64_t at_ms;
        std::uint16_t to;
        std::string bytes;
    };
    std::vector<Pkt> q;
    std::mt19937 rng{7};
    double loss = 0.05;
    int jitter_ms = 40, base_ms = 30;
    void Send(std::uint16_t to, std::string b, std::int64_t now) {
        std::uniform_real_distribution<double> u{0, 1};
        if (u(rng) < loss) return;
        std::uniform_int_distribution<int> j{0, jitter_ms};
        q.push_back({now + base_ms + j(rng), to, std::move(b)});
    }
    template <class F> void Deliver(std::int64_t now, F f) {
        for (auto it = q.begin(); it != q.end();) {
            if (it->at_ms <= now) {
                f(it->to, it->bytes);
                it = q.erase(it);
            } else {
                ++it;
            }
        }
    }
};

struct Result {
    double up_bytes = 0;
    int sent = 0, frames = 0;
    double env_corr = 0;
    double right_db = -200, left_db = -200;
    std::uint64_t lost = 0, fec = 0, late = 0;
    double enc_ms = 0, dec_ms = 0;
    int heard_frames = 0;
};

// One speaker (tag 1) at spk_pos talks; one listener (tag 2) at the origin facing +z.
static Result Run(Vec3 spk_pos, bool ptt, double loss, float mute_vol = 1.f, int seconds = 12) {
    Result r;
    const auto pcm = Speech(seconds, 1);
    Gate gate;
    gate.ptt_mode = ptt;
    Encoder enc;
    Router router;
    router.rules().enabled = true;
    for (std::uint16_t t : {1, 2}) {
        router.Add(t).group = "m1";
        UpState st;
        st.listen = true;
        st.have_pos = true;
        st.pos = t == 1 ? spk_pos : Vec3{};
        router.OnState(t, st, 0);
    }
    Mixer mix;
    mix.player_volume[1] = mute_vol;
    Net net;
    net.loss = loss;
    std::vector<float> outL, outR;
    std::uint16_t seq = 0;
    const int frames = seconds * 50;
    r.frames = frames;
    using clk = std::chrono::steady_clock;
    for (int f = 0; f < frames; ++f) {
        const std::int64_t now = f * 20;
        if (f % 12 == 0) { // listeners refresh their position 4 times a second
            UpState st;
            st.listen = true;
            st.have_pos = true;
            router.OnState(2, st, now);
        }
        const float* in = &pcm[static_cast<std::size_t>(f) * kFrame];
        // push-to-talk "key" held exactly while talking
        const bool key = std::fmod(f * 0.02, 3.0) < 2.0;
        bool end = false;
        if (gate.Push(in, key, &end)) {
            const auto t0 = clk::now();
            UpAudio up;
            up.seq = seq++;
            up.flags = static_cast<std::uint8_t>((end ? kFlagEnd : 0) | (ptt ? kFlagPtt : 0));
            up.pos = spk_pos;
            up.opus = enc.Encode(in);
            r.enc_ms += std::chrono::duration<double, std::milli>(clk::now() - t0).count();
            const std::string wire = Encode(up);
            r.up_bytes += static_cast<double>(wire.size());
            r.sent++;
            UpAudio got;
            if (Decode(wire, got)) {
                for (const auto& o : router.Route(1, got, now)) {
                    DownAudio d;
                    d.speaker = 1;
                    d.seq = got.seq;
                    d.flags = got.flags;
                    d.channel = got.channel;
                    d.pos = got.pos;
                    d.opus = got.opus;
                    net.Send(o.to, Encode(d), now);
                }
            }
        }
        net.Deliver(now, [&](std::uint16_t, const std::string& b) {
            DownAudio d;
            if (Decode(b, d)) mix.Put(d, now);
        });
        float stereo[2 * kFrame];
        const auto t1 = clk::now();
        if (mix.Mix({0, 0, 0}, 0.f, stereo, now) > 0) r.heard_frames++;
        r.dec_ms += std::chrono::duration<double, std::milli>(clk::now() - t1).count();
        for (int i = 0; i < kFrame; ++i) {
            outL.push_back(stereo[2 * i]);
            outR.push_back(stereo[2 * i + 1]);
        }
    }
    if (const Stream* s = mix.Find(1)) {
        r.lost = s->lost_;
        r.fec = s->fec_;
        r.late = s->late_;
    }
    r.left_db = FrameDb(outL.data(), static_cast<int>(outL.size()));
    r.right_db = FrameDb(outR.data(), static_cast<int>(outR.size()));
    // envelope correlation (20 ms frames) between input and output, best lag 0..15 frames
    std::vector<double> ein, eout;
    for (int f = 0; f < frames; ++f) {
        ein.push_back(FrameDb(&pcm[static_cast<std::size_t>(f) * kFrame], kFrame));
        double e = 1e-12;
        for (int i = 0; i < kFrame; ++i) {
            const double m = outL[f * kFrame + i] + outR[f * kFrame + i];
            e += m * m;
        }
        eout.push_back(10 * std::log10(e / kFrame));
    }
    double best = -1;
    for (int lag = 0; lag <= 15; ++lag) {
        double sa = 0, sb = 0, sab = 0, saa = 0, sbb = 0;
        int n = 0;
        for (int f = 0; f + lag < frames; ++f) {
            const double a = std::max(ein[f], -70.0), b = std::max(eout[f + lag], -70.0);
            sa += a, sb += b, sab += a * b, saa += a * a, sbb += b * b, n++;
        }
        const double c = (sab - sa * sb / n) / std::sqrt((saa - sa * sa / n) * (sbb - sb * sb / n) + 1e-12);
        best = std::max(best, c);
    }
    r.env_corr = best;
    return r;
}

static void Print(const char* name, const Result& r, int seconds = 12) {
    std::printf("%-34s sent %4d/%d frames, up %.1f kbit/s while talking, %.1f kbit/s average, env corr %.3f, "
                "L %.1f dB R %.1f dB, lost %llu (FEC %llu) late %llu, enc %.3f ms/frame, mix+dec %.3f ms/frame\n",
                name, r.sent, r.frames, r.sent ? r.up_bytes * 8 / (r.sent * 0.02) / 1000 : 0.0,
                r.up_bytes * 8 / seconds / 1000, r.env_corr, r.left_db, r.right_db,
                static_cast<unsigned long long>(r.lost), static_cast<unsigned long long>(r.fec),
                static_cast<unsigned long long>(r.late), r.sent ? r.enc_ms / r.sent : 0.0, r.dec_ms / r.frames);
}

int main() {
    {
        Encoder e;
        CHECK(e.ok());
        std::printf("opus: %s\n", opus_get_version_string());
    }
    // 1) speaker 10 m to the right, PTT, 5 % loss + 0-40 ms jitter
    const Result a = Run({10, 0, 0}, true, 0.05);
    Print("10 m right, PTT, 5% loss", a);
    CHECK(a.env_corr > 0.85);
    CHECK(a.right_db > a.left_db + 3);
    CHECK(a.sent < a.frames * 0.75);            // nothing sent in the pauses
    CHECK(a.up_bytes * 8 / (a.sent * 0.02) < 32000); // under 32 kbit/s while talking (incl. our header)
    CHECK(a.fec > 0);                           // FEC repaired some lost frames
    // 2) voice activation instead of PTT
    const Result b = Run({0, 0, 10}, false, 0.05);
    Print("10 m ahead, voice activation", b);
    CHECK(b.env_corr > 0.85);
    CHECK(b.sent < b.frames * 0.85 && b.sent > b.frames * 0.55);
    CHECK(std::fabs(b.right_db - b.left_db) < 1.5);
    // 3) 20 % loss: still intelligible-ish envelope
    const Result c = Run({10, 0, 0}, true, 0.20);
    Print("10 m right, PTT, 20% loss", c);
    CHECK(c.env_corr > 0.7);
    // 4) out of range: the relay sends nothing
    const Result d = Run({45, 0, 0}, true, 0.0);
    Print("45 m (out of range)", d);
    CHECK(d.heard_frames == 0);
    // 5) muted locally
    const Result m = Run({5, 0, 0}, true, 0.0, 0.f);
    Print("5 m, muted", m);
    CHECK(m.right_db < -100 && m.left_db < -100);
    // 6) distance: 30 m quieter than 5 m by > 15 dB
    const Result n5 = Run({0, 0, 5}, true, 0.0), n30 = Run({0, 0, 30}, true, 0.0);
    Print("5 m", n5);
    Print("30 m", n30);
    CHECK(n5.left_db - n30.left_db > 15);
    // 7) CPU on a busy listener: 3 speakers decoding + mixing for 60 s
    {
        using clk = std::chrono::steady_clock;
        const auto pcm = Speech(60, 3);
        Encoder enc;
        std::vector<std::string> pk;
        const auto t0 = clk::now();
        for (int f = 0; f < 60 * 50; ++f) pk.push_back(enc.Encode(&pcm[static_cast<std::size_t>(f) * kFrame]));
        const double enc_ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
        Mixer mix;
        float st[2 * kFrame];
        const auto t1 = clk::now();
        for (int f = 0; f < 60 * 50; ++f) {
            for (std::uint16_t s = 1; s <= 3; ++s) {
                DownAudio d;
                d.speaker = s;
                d.seq = static_cast<std::uint16_t>(f);
                d.pos = {static_cast<float>(5 * s), 0, 3};
                d.opus = pk[f];
                mix.Put(d, f * 20);
            }
            mix.Mix({0, 0, 0}, 0.f, st, f * 20);
        }
        const double dec_ms = std::chrono::duration<double, std::milli>(clk::now() - t1).count();
        std::printf("CPU, 60 s of audio: encode %.0f ms (%.2f %% of one core), 3-speaker decode+mix %.0f ms (%.2f %%)\n",
                    enc_ms, enc_ms / 600.0, dec_ms, dec_ms / 600.0);
        CHECK(enc_ms / 600.0 < 3.0);
        CHECK(dec_ms / 600.0 < 5.0);
    }
    std::printf("voice_mix_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
