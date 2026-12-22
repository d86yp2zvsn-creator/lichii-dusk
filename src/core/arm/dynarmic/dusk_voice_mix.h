// Proximity voice chat, client audio core (PROTOTYPE, plans/proximity_voice_PLAN.md). NOT RETAIL: the original
// game had no voice chat. Touches no game code and no emulated audio: the mic and the voice output are separate
// host audio streams (cubeb), the game never sees them.
//
// Pure audio logic, no device, no network: voice gate (push-to-talk / voice activation), Opus encoder and
// decoder wrappers, per-speaker jitter buffer with loss concealment + FEC, stereo mixer with distance / pan.
// 48 kHz mono capture, 20 ms frames (960 samples). All of it runs on the voice thread, never an emulation thread.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <opus.h>

#include "dusk_voice.h"

namespace DuskVoice {

constexpr int kRate = 48000;
constexpr int kFrame = 960; // 20 ms

// ------------------------------------------------------------------ gate
// Push-to-talk: open while the key is held + 200 ms tail. Voice activation: open when the frame level is above
// the noise floor + margin for 2 frames, close after 400 ms below it (hangover). The noise floor follows the
// quietest frames slowly. (Noise removal - RNNoise - would run before this; not in the prototype.)
class Gate {
public:
    bool ptt_mode = true;
    float margin_db = 12.f;
    int ptt_tail_frames = 10, vad_hang_frames = 20, vad_attack_frames = 2;
    // returns true when this frame should be sent; *end = this is the last frame of a spurt.
    // force_mute = immediately gate closed (e.g. window lost focus or selected mode unavailable).
    // Never transmits a frame while force_mute is set.
    bool Push(const float* pcm, bool key_down, bool* end, bool force_mute = false) {
        if (!pcm || !end) return false;
        if (force_mute) {
            *end = was_open_;
            ForceMute();
            return false;
        }
        float e = 1e-10f;
        for (int i = 0; i < kFrame; ++i) {
            const float s = std::isfinite(pcm[i]) ? pcm[i] : 0.f;
            e += s * s;
        }
        const float db = 10.f * std::log10(e / kFrame);
        if (std::isfinite(db)) {
            floor_db_ = db < floor_db_ ? floor_db_ * 0.9f + db * 0.1f : floor_db_ + 0.05f; // fast down, slow up
            floor_db_ = std::clamp(floor_db_, -90.f, -20.f);
        }
        bool open;
        if (ptt_mode) {
            if (key_down) tail_ = ptt_tail_frames;
            open = key_down || tail_-- > 0;
        } else {
            if (std::isfinite(db) && db > floor_db_ + margin_db) {
                if (++above_ >= vad_attack_frames) tail_ = vad_hang_frames;
            } else {
                above_ = 0;
            }
            open = tail_-- > 0;
        }
        if (tail_ < 0) tail_ = 0;
        *end = was_open_ && !open;
        const bool send = open || *end; // the end frame is sent with kFlagEnd
        was_open_ = open;
        return send;
    }
    void ForceMute() {
        tail_ = 0;
        above_ = 0;
        was_open_ = false;
    }
    bool is_open() const { return was_open_; }
    float floor_db() const { return floor_db_; }

private:
    float floor_db_ = -60.f;
    int tail_ = 0, above_ = 0;
    bool was_open_ = false;
};

// ------------------------------------------------------------------ Opus
class Encoder {
public:
    explicit Encoder(int bitrate = 20000) {
        int err = 0;
        enc_ = opus_encoder_create(kRate, 1, OPUS_APPLICATION_VOIP, &err);
        if (err != OPUS_OK) {
            if (enc_) opus_encoder_destroy(enc_);
            enc_ = nullptr;
        }
        if (!enc_) return;
        opus_encoder_ctl(enc_, OPUS_SET_BITRATE(bitrate));
        opus_encoder_ctl(enc_, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc_, OPUS_SET_PACKET_LOSS_PERC(10));
        opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(5)); // slow PCs: 5 of 10 costs about half
        opus_encoder_ctl(enc_, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    }
    ~Encoder() {
        if (enc_) opus_encoder_destroy(enc_);
    }
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;
    bool ok() const { return enc_ != nullptr; }
    std::string Encode(const float* pcm) {
        if (!enc_ || !pcm) return {};
        float clean[kFrame];
        for (int i = 0; i < kFrame; ++i) {
            clean[i] = std::isfinite(pcm[i]) ? std::clamp(pcm[i], -1.f, 1.f) : 0.f;
        }
        unsigned char buf[kMaxOpus];
        const int n = opus_encode_float(enc_, clean, kFrame, buf, static_cast<opus_int32>(sizeof buf));
        return n > 0 ? std::string(reinterpret_cast<char*>(buf), static_cast<std::size_t>(n)) : std::string{};
    }

private:
    OpusEncoder* enc_ = nullptr;
};

// One speaker's receive side: jitter buffer keyed by sequence number, decoder with concealment.
class Stream {
public:
    static constexpr std::size_t kMaxBufferedPackets = 32;
    static constexpr std::size_t kMaxBufferedBytes = kMaxBufferedPackets * kMaxOpus;

    int target = 3;   // frames buffered before playing (60 ms); grows to max_target on late frames
    int max_target = 8;
    Stream() {
        int err = 0;
        dec_ = opus_decoder_create(kRate, 1, &err);
        if (err != OPUS_OK) {
            if (dec_) opus_decoder_destroy(dec_);
            dec_ = nullptr;
        }
    }
    ~Stream() {
        if (dec_) opus_decoder_destroy(dec_);
    }
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    bool ok() const { return dec_ != nullptr; }

    bool Put(const DownAudio& f, std::int64_t now_ms) {
        if (f.opus.empty() || f.opus.size() > kMaxOpus) {
            dropped_++;
            return false;
        }
        last_rx_ms_ = now_ms;
        pos = f.pos;
        channel = f.channel;
        if (playing_ && SeqLess(f.seq, next_)) { // arrived after its play time
            late_++;
            target = std::min(target + 1, max_target);
            return false;
        }
        auto existing = buf_.find(f.seq);
        if (existing != buf_.end()) {
            const std::size_t old_sz = existing->second.size();
            const std::size_t new_total = (buffered_bytes_ >= old_sz ? buffered_bytes_ - old_sz : 0) + f.opus.size();
            if (new_total > kMaxBufferedBytes) {
                dropped_++;
                return false;
            }
            existing->second = f.opus;
            buffered_bytes_ = new_total;
        } else {
            if (buf_.size() >= kMaxBufferedPackets || buffered_bytes_ + f.opus.size() > kMaxBufferedBytes) {
                dropped_++;
                return false; // a flood: ignore
            }
            buf_.emplace(f.seq, f.opus);
            buffered_bytes_ += f.opus.size();
        }
        if (f.flags & kFlagEnd) end_seq_ = f.seq;
        return true;
    }
    // 20 ms of audio into out (mono). false = nothing to play (silence, not even concealment).
    bool Pull(float* out) {
        if (!dec_ || !out) {
            if (out) std::fill(out, out + kFrame, 0.f);
            return false;
        }
        if (!playing_) {
            if (static_cast<int>(buf_.size()) < target) return false;
            next_ = Oldest();
            playing_ = true;
            concealed_run_ = 0;
        }
        auto it = buf_.find(next_);
        int n = 0;
        if (it != buf_.end()) {
            n = opus_decode_float(dec_, reinterpret_cast<const unsigned char*>(it->second.data()),
                                  static_cast<opus_int32>(it->second.size()), out, kFrame, 0);
            const std::size_t sz = it->second.size();
            buffered_bytes_ = buffered_bytes_ >= sz ? buffered_bytes_ - sz : 0;
            buf_.erase(it);
            concealed_run_ = 0;
        } else {
            lost_++;
            const auto nx = buf_.find(static_cast<std::uint16_t>(next_ + 1));
            if (nx != buf_.end()) { // the next packet carries this one's FEC copy
                n = opus_decode_float(dec_, reinterpret_cast<const unsigned char*>(nx->second.data()),
                                      static_cast<opus_int32>(nx->second.size()), out, kFrame, 1);
                fec_++;
            } else {
                n = opus_decode_float(dec_, nullptr, 0, out, kFrame, 0); // concealment
            }
            concealed_run_++;
        }
        if (n != kFrame) {
            std::fill(out, out + kFrame, 0.f);
        } else {
            for (int i = 0; i < kFrame; ++i) {
                if (!std::isfinite(out[i])) out[i] = 0.f;
            }
        }
        const bool was_end = end_seq_ && *end_seq_ == next_;
        next_++;
        // stop after the talk spurt's end frame, or after 5 concealed frames in a row with nothing buffered
        if (was_end || (buf_.empty() && concealed_run_ >= 5)) {
            playing_ = false;
            end_seq_.reset();
            if (target > 3 && late_ == 0) target--; // shrink again after a calm spurt
            late_ = 0;
        }
        played_++;
        return true;
    }
    std::int64_t last_rx_ms() const { return last_rx_ms_; }
    std::size_t buffered_packets() const { return buf_.size(); }
    std::size_t buffered_bytes() const { return buffered_bytes_; }
    bool playing() const { return playing_; }
    Vec3 pos;
    Channel channel = Channel::Near;
    std::uint64_t played_ = 0, lost_ = 0, fec_ = 0, late_ = 0, dropped_ = 0;

private:
    static bool SeqLess(std::uint16_t a, std::uint16_t b) { return static_cast<std::int16_t>(a - b) < 0; }
    std::uint16_t Oldest() const {
        std::uint16_t best = buf_.begin()->first;
        for (const auto& [s, _] : buf_)
            if (SeqLess(s, best)) best = s;
        return best;
    }
    OpusDecoder* dec_ = nullptr;
    std::map<std::uint16_t, std::string> buf_;
    std::size_t buffered_bytes_ = 0;
    std::uint16_t next_ = 0;
    bool playing_ = false;
    int concealed_run_ = 0;
    std::optional<std::uint16_t> end_seq_;
    std::int64_t last_rx_ms_ = 0;
};

// All speakers -> one stereo 20 ms block (interleaved L R), placed around the listener. Gains glide over the
// block (no clicks when someone walks past), soft limiter at the end. Per-player mute / volume is local.
class Mixer {
public:
    static constexpr std::size_t kMaxDecoders = 16;
    static constexpr std::int64_t kIdleTimeoutMs = 10000;

    float near_m = 15.f, far_m = 40.f, volume = 1.f;
    std::map<std::uint16_t, float> player_volume; // 0 = muted locally
    std::function<bool(std::uint16_t)> allow_speaker_fn;

    void SetAllowedSpeakers(const std::set<std::uint16_t>& speakers) {
        allowed_speakers_ = speakers;
        enforce_allowed_ = true;
        for (auto it = streams_.begin(); it != streams_.end();) {
            if (allowed_speakers_.count(it->first) == 0) {
                it = streams_.erase(it);
            } else {
                ++it;
            }
        }
    }
    void ClearAllowedSpeakers() {
        allowed_speakers_.clear();
        enforce_allowed_ = false;
    }
    void AddAllowedSpeaker(std::uint16_t speaker) {
        allowed_speakers_.insert(speaker);
        enforce_allowed_ = true;
    }
    void RemoveAllowedSpeaker(std::uint16_t speaker) {
        allowed_speakers_.erase(speaker);
        RemoveSpeaker(speaker);
    }
    bool IsAllowedSpeaker(std::uint16_t speaker) const {
        if (allow_speaker_fn && !allow_speaker_fn(speaker)) return false;
        if (enforce_allowed_ && allowed_speakers_.count(speaker) == 0) return false;
        return true;
    }
    bool RemoveSpeaker(std::uint16_t speaker) { return streams_.erase(speaker) > 0; }
    void ClearSpeakers() { streams_.clear(); }

    std::size_t ReapIdle(std::int64_t now_ms) {
        std::size_t reaped = 0;
        for (auto it = streams_.begin(); it != streams_.end();) {
            const std::int64_t last = it->second->st.last_rx_ms();
            if (now_ms > last && (now_ms - last) > kIdleTimeoutMs) {
                it = streams_.erase(it);
                reaped++;
            } else {
                ++it;
            }
        }
        return reaped;
    }

    bool Put(const DownAudio& f, std::int64_t now_ms) {
        if (f.opus.empty() || f.opus.size() > kMaxOpus) return false;
        if (!IsAllowedSpeaker(f.speaker)) {
            rejected_unknown_++;
            return false;
        }
        auto it = streams_.find(f.speaker);
        if (it != streams_.end()) {
            it->second->st.Put(f, now_ms);
            return true;
        }
        // Hard client-side cap on simultaneous Opus decoders: reap truly idle streams first,
        // and never evict an active/recently-active speaker when at capacity.
        if (streams_.size() >= kMaxDecoders) {
            ReapIdle(now_ms);
        }
        if (streams_.size() >= kMaxDecoders) {
            rejected_cap_++;
            return false;
        }
        auto entry = std::make_unique<Entry>();
        if (!entry->st.ok()) return false;
        entry->st.Put(f, now_ms);
        streams_.emplace(f.speaker, std::move(entry));
        return true;
    }
    // returns the number of speakers heard in this block
    // played (optional) = the speakers that produced audible sound in this block
    int Mix(const Vec3& listener, float yaw, float* stereo, std::int64_t now_ms,
            std::vector<std::uint16_t>* played = nullptr) {
        std::fill(stereo, stereo + 2 * kFrame, 0.f);
        ReapIdle(now_ms);
        float mono[kFrame];
        int heard = 0;
        const float safe_vol = std::isfinite(volume) ? std::clamp(volume, 0.f, 4.f) : 0.f;
        const float safe_near = (std::isfinite(near_m) && near_m >= 0.f) ? near_m : 15.f;
        const float safe_far = (std::isfinite(far_m) && far_m > safe_near) ? far_m : (safe_near + 25.f);
        const float safe_yaw = std::isfinite(yaw) ? yaw : 0.f;
        for (auto it = streams_.begin(); it != streams_.end(); ++it) {
            Entry& e = *it->second;
            const auto pv = player_volume.find(it->first);
            const float pvol = (pv == player_volume.end() || !std::isfinite(pv->second)) ? 1.f
                                                                                         : std::clamp(pv->second, 0.f, 4.f);
            const float vol = pvol * safe_vol;
            if (!e.st.ok() || !e.st.Pull(mono)) {
                continue;
            }
            const bool flat = e.st.channel != Channel::Near;
            Place p = Spatial(listener, safe_yaw, e.st.pos, safe_near, safe_far, flat);
            p.left = std::isfinite(p.left) ? p.left * vol : 0.f;
            p.right = std::isfinite(p.right) ? p.right * vol : 0.f;
            for (int i = 0; i < kFrame; ++i) {
                const float t = static_cast<float>(i) / kFrame;
                const float gl = e.l + (p.left - e.l) * t, gr = e.r + (p.right - e.r) * t;
                stereo[2 * i] += mono[i] * gl;
                stereo[2 * i + 1] += mono[i] * gr;
            }
            e.l = p.left;
            e.r = p.right;
            if (p.left > 0 || p.right > 0) {
                heard++;
                if (played) played->push_back(it->first);
            }
        }
        for (int i = 0; i < 2 * kFrame; ++i) {
            stereo[i] = std::isfinite(stereo[i]) ? std::tanh(stereo[i]) : 0.f; // soft limiter
        }
        return heard;
    }
    Stream* Find(std::uint16_t speaker) {
        const auto it = streams_.find(speaker);
        return it == streams_.end() ? nullptr : &it->second->st;
    }
    std::size_t DecoderCount() const { return streams_.size(); }
    std::size_t TotalBufferedPackets() const {
        std::size_t n = 0;
        for (const auto& [_, e] : streams_) n += e->st.buffered_packets();
        return n;
    }
    std::size_t TotalBufferedBytes() const {
        std::size_t n = 0;
        for (const auto& [_, e] : streams_) n += e->st.buffered_bytes();
        return n;
    }
    std::uint64_t rejected_cap() const { return rejected_cap_; }
    std::uint64_t rejected_unknown() const { return rejected_unknown_; }

private:
    struct Entry {
        Stream st;
        float l = 0, r = 0;
    };
    std::map<std::uint16_t, std::unique_ptr<Entry>> streams_;
    std::set<std::uint16_t> allowed_speakers_;
    bool enforce_allowed_ = false;
    std::uint64_t rejected_cap_ = 0;
    std::uint64_t rejected_unknown_ = 0;
};

} // namespace DuskVoice
