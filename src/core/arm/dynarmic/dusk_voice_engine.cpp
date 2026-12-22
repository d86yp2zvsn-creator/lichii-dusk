// Proximity voice chat, client engine (PROTOTYPE). NOT RETAIL: the original game had no voice chat.
// See dusk_voice_engine.h for the start settings and dusk_voice_settings.h for voice.ini + the chat commands.
// Threads: cubeb's two audio callbacks (copy samples only), the voice worker (20 ms ticks: settings, gate, Opus,
// send, receive, mix), NetShare's network thread (queues incoming frames) and the UI thread (chat commands).
// Log lines start with "Dusk voice:" (warning level, so the light build shows them too).
#include "core/arm/dynarmic/dusk_voice_engine.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <objbase.h>
#include <windows.h>
#endif

#include <cubeb/cubeb.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/arm/dynarmic/dusk_chat_bridge.h"
#include "core/arm/dynarmic/dusk_voice_head.h"
#include "core/arm/dynarmic/dusk_voice.h"
#include "core/arm/dynarmic/dusk_voice_mix.h"
#include "core/arm/dynarmic/dusk_voice_settings.h"
#include "core/arm/dynarmic/net_share.h"

namespace DuskVoice {
namespace {

std::string Env(const char* n) {
    const char* v = std::getenv(n);
    return v ? std::string{v} : std::string{};
}
int EnvInt(const char* n, int def, int lo, int hi) {
    const std::string v = Env(n);
    if (v.empty()) return def;
    return std::clamp(std::atoi(v.c_str()), lo, hi);
}
long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string PathUtf8(const std::filesystem::path& p) {
#ifdef _WIN32
    const std::wstring& w = p.native();
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
#else
    return p.string();
#endif
}

// ---------------------------------------------------------------- push-to-talk key (Windows; read only)
#ifdef _WIN32
int VirtualKey(const std::string& name) {
    const std::string k = NormalKey(name).empty() ? std::string{"B"} : NormalKey(name);
    if (k.size() == 1) return k[0];
    if (k[0] == 'F' && k.size() <= 3) return VK_F1 + std::atoi(k.c_str() + 1) - 1;
    if (k == "CAPSLOCK") return VK_CAPITAL;
    if (k == "TAB") return VK_TAB;
    if (k == "LALT") return VK_LMENU;
    if (k == "MOUSE4") return VK_XBUTTON1;
    if (k == "MOUSE5") return VK_XBUTTON2;
    return 'B';
}
bool OurWindowInFront() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}
#endif

// ---------------------------------------------------------------- sample rings (audio callbacks <-> worker)
struct Ring {
    std::mutex mu;
    std::deque<float> q;
    std::size_t cap;
    std::uint64_t overruns = 0, underruns = 0;
    explicit Ring(std::size_t c) : cap{c} {}
    void Push(const float* p, std::size_t n) {
        std::lock_guard lk{mu};
        q.insert(q.end(), p, p + n);
        if (q.size() > cap) {
            q.erase(q.begin(), q.begin() + static_cast<long>(q.size() - cap));
            overruns++;
        }
    }
    bool Pop(float* p, std::size_t n) {
        std::lock_guard lk{mu};
        if (q.size() < n) return false;
        std::copy(q.begin(), q.begin() + static_cast<long>(n), p);
        q.erase(q.begin(), q.begin() + static_cast<long>(n));
        return true;
    }
    // for the output callback: whatever is there, zeros for the rest
    void PopOrSilence(float* p, std::size_t n) {
        std::lock_guard lk{mu};
        const std::size_t k = std::min(n, q.size());
        std::copy(q.begin(), q.begin() + static_cast<long>(k), p);
        q.erase(q.begin(), q.begin() + static_cast<long>(k));
        if (k < n) {
            std::fill(p + k, p + n, 0.f);
            if (k > 0) underruns++;
        }
    }
    void Clear() {
        std::lock_guard lk{mu};
        q.clear();
    }
    std::size_t Size() {
        std::lock_guard lk{mu};
        return q.size();
    }
};

struct Engine {
    Core::DuskHost::NetShare* net = nullptr;
    std::atomic<bool> running{false};
    std::mutex stop_mu;
    std::condition_variable stop_cv;
    std::thread worker;
    // live mic state exposed to callers / UI
    std::mutex mic_state_mu;
    MicLiveState mic_state;
    // settings: changed by the UI thread (chat commands) and by voice.ini; the worker applies them every tick
    std::mutex set_mu;
    Settings set;
    std::filesystem::path ini;
    std::filesystem::file_time_type ini_time{};
    std::uintmax_t ini_size = static_cast<std::uintmax_t>(-1);
    std::string in_now, out_now;                    // devices in use (names), for /voice
    std::vector<std::string> in_list, out_list;     // devices seen at the last open, for /voice devices
    std::set<std::uint16_t> muted;
    // overlay hooks
    std::mutex ui_mu;
    std::vector<std::pair<std::uint16_t, bool>> mute_ops; // queued mute / unmute (UI thread -> worker)
    std::function<void(std::uint16_t, bool)> on_talking;
    std::set<std::uint16_t> talking_now;
    // relay config
    std::mutex cfg_mu;
    std::optional<DownConfig> cfg;
    // incoming frames (network thread -> worker)
    std::mutex in_mu;
    std::vector<DownAudio> incoming;
    // session peers & link lifecycle (network thread -> worker)
    std::mutex peer_mu;
    bool allowed_dirty = false;
    bool allowed_enforce = false;
    std::set<std::uint16_t> allowed_speakers;
    std::vector<std::uint16_t> remove_speakers;
    bool link_reset_pending = false;
    // listener (emulation thread -> worker)
    std::mutex lis_mu;
    Vec3 lis_pos;
    std::optional<float> lis_yaw;
    long long lis_ms = -1;
    // audio
    cubeb* ctx = nullptr;
    cubeb_stream* in_st = nullptr;
    cubeb_stream* out_st = nullptr;
    Ring mic{kRate / 2};          // 0.5 s
    Ring spk{2 * kRate * 3 / 10}; // 0.3 s stereo
    // stats
    std::uint64_t sent = 0, sent_bytes = 0, recv = 0, spurts = 0;
    double work_ms = 0;
    std::uint64_t ticks = 0;
};
Engine* g_engine = nullptr;
std::once_flag g_once;

long InCb(cubeb_stream*, void* user, const void* input, void*, long nframes) {
    auto* e = static_cast<Engine*>(user);
    if (input && nframes > 0) e->mic.Push(static_cast<const float*>(input), static_cast<std::size_t>(nframes));
    return nframes;
}
long OutCb(cubeb_stream*, void* user, const void*, void* output, long nframes) {
    auto* e = static_cast<Engine*>(user);
    if (output && nframes > 0) e->spk.PopOrSilence(static_cast<float*>(output), static_cast<std::size_t>(nframes) * 2);
    return nframes;
}
void StateCb(cubeb_stream*, void*, cubeb_state s) {
    if (s == CUBEB_STATE_ERROR) LOG_WARNING(Core_ARM, "Dusk voice: audio device error (device removed?)");
}

// the device whose name contains `part` ("" or not found = the default: nullptr); fills `names` with all of them
cubeb_devid FindDevice(cubeb* ctx, cubeb_device_type type, const std::string& part, std::vector<std::string>& names,
                       std::string& chosen) {
    names.clear();
    cubeb_device_collection col{};
    if (cubeb_enumerate_devices(ctx, type, &col) != CUBEB_OK) return nullptr;
    cubeb_devid id = nullptr;
    std::string def;
    for (std::size_t i = 0; i < col.count; ++i) {
        const auto& d = col.device[i];
        if (!d.friendly_name || !d.friendly_name[0]) continue;
        names.emplace_back(d.friendly_name);
        if (!part.empty() && !id && settings_detail::Lower(d.friendly_name).find(settings_detail::Lower(part)) !=
                                        std::string::npos) {
            id = d.devid;
            chosen = d.friendly_name;
        }
        if ((d.preferred & CUBEB_DEVICE_PREF_VOICE) || (def.empty() && (d.preferred & CUBEB_DEVICE_PREF_ALL)))
            def = d.friendly_name;
    }
    cubeb_device_collection_destroy(ctx, &col);
    if (!id) chosen = def.empty() ? std::string{"default"} : "default (" + def + ")";
    if (!part.empty())
        LOG_WARNING(Core_ARM, "Dusk voice: {} device \"{}\": {}", type == CUBEB_DEVICE_TYPE_INPUT ? "input" : "output",
                    part, id ? chosen : std::string{"not found, using the default"});
    return id;
}

void CloseStreams(Engine& e) {
    if (e.in_st) {
        cubeb_stream_stop(e.in_st);
        cubeb_stream_destroy(e.in_st);
        e.in_st = nullptr;
    }
    if (e.out_st) {
        cubeb_stream_stop(e.out_st);
        cubeb_stream_destroy(e.out_st);
        e.out_st = nullptr;
    }
    e.mic.Clear();
    e.spk.Clear();
    std::lock_guard lk{e.set_mu};
    e.in_now.clear();
    e.out_now.clear();
}

bool OpenStreams(Engine& e, const Settings& s) {
    cubeb_stream_params in{};
    in.format = CUBEB_SAMPLE_FLOAT32NE;
    in.rate = kRate;
    in.channels = 1;
    in.layout = CUBEB_LAYOUT_MONO;
    in.prefs = s.sysproc ? CUBEB_STREAM_PREF_VOICE : CUBEB_STREAM_PREF_NONE;
    in.input_params = CUBEB_INPUT_PROCESSING_PARAM_NONE;
    if (s.sysproc) {
        cubeb_input_processing_params have = CUBEB_INPUT_PROCESSING_PARAM_NONE;
        if (cubeb_get_supported_input_processing_params(e.ctx, &have) == CUBEB_OK) {
            in.input_params = static_cast<cubeb_input_processing_params>(
                have & (CUBEB_INPUT_PROCESSING_PARAM_ECHO_CANCELLATION | CUBEB_INPUT_PROCESSING_PARAM_NOISE_SUPPRESSION |
                        CUBEB_INPUT_PROCESSING_PARAM_AUTOMATIC_GAIN_CONTROL));
        }
        LOG_WARNING(Core_ARM, "Dusk voice: system mic processing: echo cancel {}, noise suppression {}, auto gain {}",
                    (in.input_params & CUBEB_INPUT_PROCESSING_PARAM_ECHO_CANCELLATION) ? "on" : "not offered",
                    (in.input_params & CUBEB_INPUT_PROCESSING_PARAM_NOISE_SUPPRESSION) ? "on" : "not offered",
                    (in.input_params & CUBEB_INPUT_PROCESSING_PARAM_AUTOMATIC_GAIN_CONTROL) ? "on" : "not offered");
    }
    cubeb_stream_params out{};
    out.format = CUBEB_SAMPLE_FLOAT32NE;
    out.rate = kRate;
    out.channels = 2;
    out.layout = CUBEB_LAYOUT_STEREO;
    out.prefs = CUBEB_STREAM_PREF_NONE;
    std::uint32_t lat = 0;
    if (cubeb_get_min_latency(e.ctx, &out, &lat) != CUBEB_OK) lat = 480;
    lat = std::max<std::uint32_t>(lat, 480); // >= 10 ms
    std::vector<std::string> in_list, out_list;
    std::string in_name, out_name;
    const cubeb_devid in_dev = FindDevice(e.ctx, CUBEB_DEVICE_TYPE_INPUT, s.input, in_list, in_name);
    const cubeb_devid out_dev = FindDevice(e.ctx, CUBEB_DEVICE_TYPE_OUTPUT, s.output, out_list, out_name);
    if (cubeb_stream_init(e.ctx, &e.in_st, "Duskbloods voice mic", in_dev, &in, nullptr, nullptr, lat, InCb, StateCb,
                          &e) != CUBEB_OK) {
        // a device without the voice preference / processing: plain capture
        in.prefs = CUBEB_STREAM_PREF_NONE;
        in.input_params = CUBEB_INPUT_PROCESSING_PARAM_NONE;
        if (cubeb_stream_init(e.ctx, &e.in_st, "Duskbloods voice mic", in_dev, &in, nullptr, nullptr, lat, InCb,
                              StateCb, &e) != CUBEB_OK) {
            LOG_WARNING(Core_ARM, "Dusk voice: no microphone could be opened: listening only");
            e.in_st = nullptr;
            in_name.clear();
        } else {
            LOG_WARNING(Core_ARM, "Dusk voice: microphone opened without system processing");
        }
    }
    if (cubeb_stream_init(e.ctx, &e.out_st, "Duskbloods voice", nullptr, nullptr, out_dev, &out, lat, OutCb, StateCb,
                          &e) != CUBEB_OK) {
        LOG_WARNING(Core_ARM, "Dusk voice: the voice output could not be opened");
        e.out_st = nullptr;
        out_name.clear();
    }
    if (e.in_st) cubeb_stream_start(e.in_st);
    if (e.out_st) cubeb_stream_start(e.out_st);
    {
        std::lock_guard lk{e.set_mu};
        e.in_now = in_name;
        e.out_now = out_name;
        e.in_list = std::move(in_list);
        e.out_list = std::move(out_list);
    }
    LOG_WARNING(Core_ARM, "Dusk voice: audio open (mic {}, output {}, latency {} frames)",
                e.in_st ? in_name : std::string{"NONE"}, e.out_st ? out_name : std::string{"NONE"}, lat);
    return e.out_st != nullptr || e.in_st != nullptr;
}

// ---------------------------------------------------------------- voice.ini
std::filesystem::path IniPath() {
#ifdef _WIN32
    if (const wchar_t* w = _wgetenv(L"EDEN_NX2_DUSK_VOICE_INI"); w != nullptr && *w != L'\0') {
        return std::filesystem::path{w};
    }
#else
    if (const std::string p = Env("EDEN_NX2_DUSK_VOICE_INI"); !p.empty()) return std::filesystem::path{p};
#endif
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "beta" / "voice.ini";
}
// re-read when the file changed (size or time); true + s updated if its settings differ
bool IniPoll(Engine& e, Settings& s) {
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(e.ini, ec);
    if (ec) return false; // no file: keep what we have
    const auto size = std::filesystem::file_size(e.ini, ec);
    if (ec || (t == e.ini_time && size == e.ini_size)) return false;
    e.ini_time = t;
    e.ini_size = size;
    std::ifstream f{e.ini, std::ios::binary};
    const std::string text{std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{}};
    Settings n = s;
    ParseIni(text, n);
    if (n == s) return false;
    s = n;
    return true;
}
void IniSave(Engine& e, const Settings& s) { // set_mu held
    std::error_code ec;
    std::filesystem::create_directories(e.ini.parent_path(), ec);
    std::filesystem::path tmp = e.ini;
    tmp += ".tmp";
    {
        std::ofstream f{tmp, std::ios::binary | std::ios::trunc};
        f << FormatIni(s);
    }
    std::filesystem::rename(tmp, e.ini, ec);
    if (ec) {
        LOG_WARNING(Core_ARM, "Dusk voice: could not save {}: {}", PathUtf8(e.ini), ec.message());
        return;
    }
    e.ini_time = std::filesystem::last_write_time(e.ini, ec); // our own write is not a change from outside
    e.ini_size = std::filesystem::file_size(e.ini, ec);
}

// a chat line from the overlay (UI thread): true + reply when it is a voice command
bool ChatCommand(Engine& e, const std::string& line, std::string& reply) {
    std::lock_guard lk{e.set_mu};
    CommandResult r = Command(line, e.set);
    if (!r.handled) return false;
    if (r.changed) IniSave(e, e.set);
    if (r.list_devices) {
        std::string o = "Mics: ";
        for (std::size_t i = 0; i < e.in_list.size(); ++i) o += (i ? " | " : "") + e.in_list[i];
        if (e.in_list.empty()) o += "(none seen; voice off?)";
        o += ". Outputs: ";
        for (std::size_t i = 0; i < e.out_list.size(); ++i) o += (i ? " | " : "") + e.out_list[i];
        if (e.out_list.empty()) o += "(none seen)";
        reply = o + ". Pick one with /voice in <part of the name> or /voice out <part of the name>.";
    } else if (r.reply == "?") {
        reply = Describe(e.set, e.in_now, e.out_now) + " " + CommandHelp();
    } else {
        reply = r.reply;
    }
    return true;
}

void Work(Engine& e) {
#ifdef _WIN32
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED); // cubeb needs COM on the thread that calls cubeb_init
#endif
    if (cubeb_init(&e.ctx, "Duskbloods voice", nullptr) != CUBEB_OK) {
        LOG_WARNING(Core_ARM, "Dusk voice: cubeb_init failed: voice off");
        e.running = false;
        return;
    }
    Gate gate;
    Encoder enc;
    if (!enc.ok()) {
        LOG_WARNING(Core_ARM, "Dusk voice: Opus encoder creation failed; microphone transmission disabled");
    }
    Mixer mix;
    for (const auto t : e.muted) mix.player_volume[t] = 0.f;
    Mixer self_mix; // the mic test: own voice back through the codec, flat
    std::deque<std::pair<long long, DownAudio>> self_delay;
    std::uint16_t seq = 0, self_seq = 0;
    bool talking = false, open = false, said_off = false;
    bool latched = false, key_was_down = false; // toggle talk mode: mic latched on by one press of the talk key
    bool mode_was_down = false; // the MODE key (owner 2026-11-29): push-to-talk <-> open mic
    auto set_latch = [&](bool on, const Settings& st, const char* why) {
        latched = on;
        DuskChatBridge::SetMicLatched(on, st.ptt_key);
        DuskChatBridge::PostNotice(on ? "Mic ON - players near you hear you. Press " + st.ptt_key + " again to turn it off."
                                      : std::string{"Mic off."});
        LOG_WARNING(Core_ARM, "Dusk voice: talk toggle: mic {} ({})", on ? "ON" : "off", why);
    };
    Settings cur; // what the audio streams were opened with
    bool first = true;
    long long next_state = 0, next_stats = NowMs() + 60000, next_ini = 0;
    std::map<std::uint16_t, long long> last_heard;
    auto tick = std::chrono::steady_clock::now();
    std::vector<float> pcm(kFrame);
    float stereo[2 * kFrame];
    float stereo2[2 * kFrame];
    while (e.running.load(std::memory_order_acquire)) {
        tick += std::chrono::milliseconds(20);
        {
            std::unique_lock lk{e.stop_mu};
            if (e.stop_cv.wait_until(lk, tick, [&] { return !e.running.load(std::memory_order_acquire); })) {
                break;
            }
        }
        if (std::chrono::steady_clock::now() - tick > std::chrono::milliseconds(200))
            tick = std::chrono::steady_clock::now(); // the PC slept / stalled: do not run 100 ticks at once
        const auto t0 = std::chrono::steady_clock::now();
        const long long now = NowMs();
#ifdef _WIN32
        const bool focused = OurWindowInFront();
#else
        const bool focused = true;
#endif
        // 0a. settings: voice.ini every 2 s (the launcher's Voice & Audio window), chat commands any time
        Settings s;
        {
            std::lock_guard lk{e.set_mu};
            if (now >= next_ini) {
                next_ini = now + 2000;
                if (IniPoll(e, e.set)) LOG_WARNING(Core_ARM, "Dusk voice: settings from {}: {}", PathUtf8(e.ini),
                                                    Describe(e.set, e.in_now, e.out_now));
            }
#ifdef _WIN32
            // Mode key (disabled by default): never silently switches into open-mic VAD or persists
            // voice activation to voice.ini. When configured, toggles hold <-> toggle (or returns
            // from VAD to PTT) for the current session only.
            if (!e.set.mode_key.empty()) {
                const bool down = focused && !DuskChatBridge::Typing() &&
                                  (GetAsyncKeyState(VirtualKey(e.set.mode_key)) & 0x8000) != 0;
                if (down && !mode_was_down) {
                    if (!e.set.ptt) {
                        e.set.ptt = true;
                        e.set.toggle = e.set.back_toggle;
                    } else {
                        e.set.toggle = !e.set.toggle;
                        e.set.back_toggle = e.set.toggle;
                    }
                    const std::string note = ModeNotice(e.set);
                    DuskChatBridge::PostNotice(note + " (session only; use /ptt off to enable open mic).");
                    DuskChatBridge::PostStrip("VOICE: " + note);
                    LOG_WARNING(Core_ARM, "Dusk voice: mode key {}: {}", e.set.mode_key, note);
                }
                mode_was_down = down;
            }
#endif
            s = e.set;
        }
#ifdef _WIN32
        const bool mode_unavailable = false;
#else
        const bool mode_unavailable = s.ptt; // PTT hotkeys unavailable on non-Windows: stay muted/gated
#endif
        if (first || s.enabled != cur.enabled || (s.enabled && s.DevicesDiffer(cur))) {
            if (open) CloseStreams(e);
            open = false;
            if (s.enabled) open = OpenStreams(e, s);
            if (!first) LOG_WARNING(Core_ARM, "Dusk voice: {}", s.enabled ? "on (audio reopened)" : "OFF (mic closed)");
            said_off = false;
        }
        if (first || s.ptt != cur.ptt || s.toggle != cur.toggle || s.mictest != cur.mictest)
            LOG_WARNING(Core_ARM, "Dusk voice: {}{}",
                        !s.ptt ? std::string{"voice activation"}
                               : (s.toggle ? "talk toggle " : "push-to-talk (hold) ") + s.ptt_key,
                        s.mictest ? ", MIC TEST (nothing is sent)" : "");
        first = false;
        cur = s;
        gate.ptt_mode = s.ptt;
        // toggle talk mode: the latch lives only while toggle mode is on, voice is on and no mic test runs
        if (latched && (!s.ptt || !s.toggle || !s.enabled || s.mictest)) set_latch(false, s, "mode / voice changed");
        mix.volume = s.volume / 100.f;
        const float mic_gain = s.mic_volume / 100.f;
#ifdef _WIN32
        const int vk = VirtualKey(s.ptt_key);
#endif
        std::optional<DownConfig> cfg;
        {
            std::lock_guard lk{e.cfg_mu};
            cfg = e.cfg;
        }
        if (cfg) {
            mix.near_m = cfg->near_m;
            mix.far_m = cfg->far_m;
        }
        const bool linked = cfg && cfg->enabled && e.net != nullptr;
        const bool can_send = linked && s.enabled && !s.mictest;
        Vec3 me;
        std::optional<float> yaw;
        bool have_pos;
        {
            std::lock_guard lk{e.lis_mu};
            me = e.lis_pos;
            yaw = e.lis_yaw;
            have_pos = e.lis_ms >= 0 && now - e.lis_ms < 2000;
        }
        // 0b. session peer allowlist / disconnects / link resets from the network thread
        {
            bool do_link_reset = false;
            bool do_allowed = false;
            bool enforce_allowed = false;
            std::set<std::uint16_t> allowed_copy;
            std::vector<std::uint16_t> to_remove;
            {
                std::lock_guard lk{e.peer_mu};
                do_link_reset = e.link_reset_pending;
                e.link_reset_pending = false;
                if (e.allowed_dirty) {
                    do_allowed = true;
                    enforce_allowed = e.allowed_enforce;
                    allowed_copy = e.allowed_speakers;
                    e.allowed_dirty = false;
                }
                to_remove.swap(e.remove_speakers);
            }
            if (do_link_reset) {
                mix.ClearSpeakers();
                mix.ClearAllowedSpeakers();
                gate.ForceMute();
                talking = false;
                if (latched) set_latch(false, s, "link down");
                self_delay.clear();
                said_off = false;
            }
            if (do_allowed) {
                if (enforce_allowed) mix.SetAllowedSpeakers(allowed_copy);
                else mix.ClearAllowedSpeakers();
            }
            for (const auto tag : to_remove) {
                mix.RemoveSpeaker(tag);
            }
        }
        // 0c. mutes from the overlay: local silence + tell the relay (reliable)
        {
            std::vector<std::pair<std::uint16_t, bool>> ops;
            {
                std::lock_guard lk{e.ui_mu};
                ops.swap(e.mute_ops);
            }
            for (const auto& [tag, m] : ops) {
                mix.player_volume[tag] = m ? 0.f : 1.f;
                if (linked) {
                    UpControl k;
                    k.op = m ? 1 : 2;
                    k.tag = tag;
                    e.net->VoiceSend(Encode(k), true);
                }
                LOG_WARNING(Core_ARM, "Dusk voice: speaker {} {}", tag, m ? "muted" : "unmuted");
            }
        }
        // 1. the listener's state to the relay, 4 times a second (it decides who hears whom); voice off or mic test =
        //    one "not listening" so the relay stops sending to us
        if (linked && now >= next_state) {
            next_state = now + 250;
            if (can_send || !said_off) {
                UpState st;
                st.listen = can_send;
                st.have_pos = have_pos;
                st.pos = me;
                e.net->VoiceSend(Encode(st), false);
                said_off = !can_send;
            }
        }
        if (!s.enabled) { // voice off: nothing captured, nothing played
            std::vector<DownAudio> drop;
            std::lock_guard lk{e.in_mu};
            e.incoming.swap(drop);
            mix.ClearSpeakers();
            gate.ForceMute();
            talking = false;
        }
        // 2. the microphone: gate -> Opus -> relay (or back to oneself in the mic test)
        const bool force_mute = !focused || mode_unavailable || !enc.ok();
        if (force_mute) {
            gate.ForceMute();
            talking = false;
        }
        while (s.enabled && e.in_st && e.mic.Pop(pcm.data(), kFrame)) {
            for (float& v : pcm) v = std::isfinite(v) ? std::clamp(v * mic_gain, -1.f, 1.f) : 0.f;
            bool key = false;
#ifdef _WIN32
            if (s.ptt) {
                // the talk key counts only with the emulator window in front and the chat box closed
                const bool down =
                    focused && !DuskChatBridge::Typing() && (GetAsyncKeyState(vk) & 0x8000) != 0;
                if (s.toggle) {
                    if (down && !key_was_down) set_latch(!latched, s, "key press"); // one press = on, next = off
                    key = latched && focused;
                } else {
                    key = down; // hold to talk
                }
                key_was_down = down;
            }
#endif
            bool end = false;
            if (!gate.Push(pcm.data(), key, &end, force_mute)) continue;
            if (!talking) {
                talking = true;
                e.spurts++;
            }
            if (end) talking = false;
            if (!enc.ok()) continue;
            UpAudio up;
            up.seq = seq++;
            up.flags = static_cast<std::uint8_t>((end ? kFlagEnd : 0) | (s.ptt ? kFlagPtt : 0));
            up.pos = me;
            up.opus = enc.Encode(pcm.data());
            if (up.opus.empty()) continue;
            if (s.mictest) {
                DownAudio d;
                d.speaker = 0xffff;
                d.seq = self_seq++;
                d.flags = up.flags;
                d.channel = Channel::Team; // flat, no placement
                d.opus = up.opus;
                self_delay.emplace_back(now + 300, std::move(d));
            } else if (can_send) {
                const std::string f = Encode(up);
                if (e.net->VoiceSend(f, false)) {
                    e.sent++;
                    e.sent_bytes += f.size();
                }
            }
        }
        {
            MicEvalInput eval;
            eval.enabled = s.enabled;
            eval.focused = focused;
            eval.ptt = s.ptt;
            eval.toggle = s.toggle;
#ifdef _WIN32
            eval.ptt_supported = true;
#else
            eval.ptt_supported = false;
#endif
            eval.encoder_ok = enc.ok();
            eval.linked = linked;
            eval.mictest = s.mictest;
            eval.talking = talking;
            std::lock_guard lk{e.mic_state_mu};
            e.mic_state = EvaluateMicState(eval);
        }
        while (!self_delay.empty() && self_delay.front().first <= now) {
            if (s.mictest) self_mix.Put(self_delay.front().second, now);
            self_delay.pop_front();
        }
        // 3. frames from the relay -> jitter buffers
        {
            std::vector<DownAudio> got;
            {
                std::lock_guard lk{e.in_mu};
                got.swap(e.incoming);
            }
            for (const DownAudio& d : got) {
                e.recv++;
                mix.Put(d, now);
            }
        }
        // 4. mix 20 ms (keep about 60 ms queued at the output)
        std::vector<std::uint16_t> played;
        if (s.enabled && e.out_st && e.spk.Size() < static_cast<std::size_t>(2 * kFrame * 3)) {
            const float y = yaw ? *yaw * (s.pan < 0 ? -1.f : 1.f) : 0.f;
            if (s.pan == 0 || !yaw) {
                // no facing known: no left / right, distance only (all speakers "in front")
                mix.Mix(me, 0.f, stereo, now, &played);
                for (int i = 0; i < kFrame; ++i) stereo[2 * i] = stereo[2 * i + 1] = 0.5f * (stereo[2 * i] + stereo[2 * i + 1]);
            } else {
                mix.Mix(me, y, stereo, now, &played);
            }
            if (s.mictest) {
                self_mix.Mix({}, 0.f, stereo2, now);
                for (int i = 0; i < 2 * kFrame; ++i) stereo[i] = std::tanh(stereo[i] + stereo2[i]);
            }
            e.spk.Push(stereo, 2 * kFrame);
        }
        // talking notices for the overlay (speakers heard in this block; 0 = own mic sending), with a 300 ms tail
        {
            for (const auto t : played) last_heard[t] = now;
            if (talking && !force_mute && can_send) last_heard[0] = now;
            std::function<void(std::uint16_t, bool)> fn;
            {
                std::lock_guard lk{e.ui_mu};
                fn = e.on_talking;
            }
            for (auto it = last_heard.begin(); it != last_heard.end();) {
                const bool on = now - it->second <= 300;
                const bool was = e.talking_now.count(it->first) != 0;
                if (on && !was) {
                    e.talking_now.insert(it->first);
                    if (fn) fn(it->first, true);
                } else if (!on && was) {
                    e.talking_now.erase(it->first);
                    if (fn) fn(it->first, false);
                }
                it = on ? std::next(it) : last_heard.erase(it);
            }
        }
        e.work_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        e.ticks++;
        if (now >= next_stats) {
            next_stats = now + 60000;
            LOG_WARNING(Core_ARM,
                        "Dusk voice: {} s: {}sent {} frames ({:.1f} kbit/s avg), {} talk spurts, got {} frames; mic "
                        "overruns {}, output gaps {}; worker {:.2f} ms per 20 ms tick; position {}, facing {}",
                        60, s.enabled ? "" : "(voice OFF) ", e.sent, e.sent_bytes * 8.0 / 60000.0, e.spurts, e.recv,
                        e.mic.overruns, e.spk.underruns, e.ticks ? e.work_ms / e.ticks : 0.0,
                        have_pos ? "known" : "NOT known", yaw ? "known" : "not known (no left / right)");
            e.sent = e.sent_bytes = e.recv = e.spurts = 0;
            e.work_ms = 0;
            e.ticks = 0;
        }
    }
    {
        std::lock_guard lk{e.mic_state_mu};
        e.mic_state = MicLiveState{};
    }
    if (latched) DuskChatBridge::SetMicLatched(false, cur.ptt_key);
    {
        std::function<void(std::uint16_t, bool)> fn;
        {
            std::lock_guard lk{e.ui_mu};
            fn = e.on_talking;
        }
        for (const auto tag : e.talking_now) {
            if (fn) fn(tag, false);
        }
        e.talking_now.clear();
    }
    if (open) CloseStreams(e);
    cubeb_destroy(e.ctx);
    e.ctx = nullptr;
}

} // namespace

void EngineStart(Core::DuskHost::NetShare* net) {
    const std::string on = Env("EDEN_NX2_DUSK_VOICE");
    if (on.empty() || on == "0") {
        // voice is not in this start (the link did not ask the server for voice): the chat commands say so
        DuskChatBridge::SetLocalCommand([](const std::string& line, std::string& reply) {
            Settings dummy;
            if (!Command(line, dummy).handled) return false;
            reply = "Voice is not on in this start. Turn it on in the launcher's Voice & Audio window (or "
                    "EDEN_NX2_DUSK_VOICE=1); it takes effect at the next start.";
            return true;
        });
        return;
    }
    std::call_once(g_once, [net] {
        auto* e = new Engine; // lives for the process (the audio callbacks hold it)
        e->net = net;
        // start settings: the environment (older packages), then voice.ini over it
        Settings& s = e->set;
        s.ptt = Env("EDEN_NX2_DUSK_VOICE_MODE") != "vad";
        s.toggle = Env("EDEN_NX2_DUSK_VOICE_MODE") == "toggle";
        s.mictest = Env("EDEN_NX2_DUSK_VOICE_MICTEST") == "1";
        s.sysproc = Env("EDEN_NX2_DUSK_VOICE_SYSPROC") != "0";
        s.pan = EnvInt("EDEN_NX2_DUSK_VOICE_PAN", 1, -1, 1);
        s.volume = EnvInt("EDEN_NX2_DUSK_VOICE_VOLUME", 100, 0, 200);
        s.mic_volume = EnvInt("EDEN_NX2_DUSK_VOICE_MIC_VOLUME", 100, 0, 400);
        s.input = Env("EDEN_NX2_DUSK_VOICE_IN");
        s.output = Env("EDEN_NX2_DUSK_VOICE_OUT");
        if (const std::string k = NormalKey(Env("EDEN_NX2_DUSK_VOICE_PTT")); !k.empty()) s.ptt_key = k;
        e->ini = IniPath();
        if (IniPoll(*e, s)) LOG_WARNING(Core_ARM, "Dusk voice: settings from {}", PathUtf8(e->ini));
#ifndef _WIN32
        if (s.ptt) {
            LOG_WARNING(Core_ARM,
                        "Dusk voice: push-to-talk keys are Windows-only; microphone stays muted/gated "
                        "(explicitly select voice activation via voice.ini or /ptt off to transmit)");
        }
#endif
        {
            const std::string m = Env("EDEN_NX2_DUSK_VOICE_MUTE");
            std::size_t at = 0;
            while (at < m.size()) {
                const std::size_t c = m.find(',', at);
                const int t = std::atoi(m.substr(at, c == std::string::npos ? std::string::npos : c - at).c_str());
                if (t > 0 && t < 65536) e->muted.insert(static_cast<std::uint16_t>(t));
                if (c == std::string::npos) break;
                at = c + 1;
            }
        }
        if (net) {
            net->SetVoiceReceiver([e](std::string_view f) {
                switch (KindOf(f)) {
                case kDownConfig: {
                    DownConfig c;
                    if (!Decode(f, c)) return;
                    {
                        std::lock_guard lk{e->cfg_mu};
                        e->cfg = c;
                    }
                    DuskVoiceHead::SetFar(c.far_m); // the voice icon shows up to the "silent from" distance
                    LOG_WARNING(Core_ARM,
                                "Dusk voice: the server offers voice: {} (own tag {}, full volume to {:.0f} m, silent "
                                "from {:.0f} m, {} speakers at once)",
                                c.enabled ? "on" : "off", c.own_tag, c.near_m, c.far_m, c.max_streams);
                    return;
                }
                case kDownAudio: {
                    DownAudio d;
                    if (!Decode(f, d)) return;
                    DuskVoiceHead::NoteSpeaker(d.speaker, {d.pos.x, d.pos.y, d.pos.z}); // the voice icon (ours)
                    std::lock_guard lk{e->in_mu};
                    if (e->incoming.size() < 256) e->incoming.push_back(std::move(d));
                    return;
                }
                default: return;
                }
            });
        }
        DuskChatBridge::SetLocalCommand(
            [e](const std::string& line, std::string& reply) { return ChatCommand(*e, line, reply); });
        LOG_WARNING(Core_ARM, "Dusk voice: ready (prototype, not retail): {}, link {}; settings file {}",
                    s.enabled ? "on" : "OFF", net ? "yes" : "NO (mic test only)", PathUtf8(e->ini));
        e->running = true;
        e->worker = std::thread([e] { Work(*e); });
        g_engine = e;
    });
}

void EngineListener(float x, float y, float z, std::optional<float> yaw) {
    Engine* e = g_engine;
    if (!e || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return;
    if (yaw && !std::isfinite(*yaw)) yaw.reset();
    std::lock_guard lk{e->lis_mu};
    e->lis_pos = {x, y, z};
    e->lis_yaw = yaw;
    e->lis_ms = NowMs();
}

void EngineMute(std::uint16_t tag, bool mute) {
    Engine* e = g_engine;
    if (!e) return;
    std::lock_guard lk{e->ui_mu};
    e->mute_ops.emplace_back(tag, mute);
}

void EngineOnTalking(std::function<void(std::uint16_t tag, bool talking)> fn) {
    Engine* e = g_engine;
    if (!e) return;
    std::lock_guard lk{e->ui_mu};
    e->on_talking = std::move(fn);
}

std::optional<std::uint16_t> EngineOwnTag() {
    Engine* e = g_engine;
    if (!e) return std::nullopt;
    std::lock_guard lk{e->cfg_mu};
    if (!e->cfg || !e->cfg->enabled) return std::nullopt;
    return e->cfg->own_tag;
}

MicLiveState EngineMicState() {
    Engine* e = g_engine;
    if (!e) return {};
    std::lock_guard lk{e->mic_state_mu};
    return e->mic_state;
}

void EngineSetAllowedSpeakers(std::vector<std::uint16_t> speakers) {
    Engine* e = g_engine;
    if (!e) return;
    std::lock_guard lk{e->peer_mu};
    e->allowed_speakers.clear();
    for (const auto tag : speakers) e->allowed_speakers.insert(tag);
    e->allowed_enforce = true;
    e->allowed_dirty = true;
}

void EngineClearAllowedSpeakers() {
    Engine* e = g_engine;
    if (!e) return;
    std::lock_guard lk{e->peer_mu};
    e->allowed_speakers.clear();
    e->allowed_enforce = false;
    e->allowed_dirty = true;
}

void EngineRemoveSpeaker(std::uint16_t tag) {
    Engine* e = g_engine;
    if (!e) return;
    std::lock_guard lk{e->peer_mu};
    e->allowed_speakers.erase(tag);
    e->remove_speakers.push_back(tag);
}

void EngineOnLink(bool up) {
    Engine* e = g_engine;
    if (!e) return;
    if (!up) {
        {
            std::lock_guard lk{e->cfg_mu};
            e->cfg.reset();
        }
        {
            std::lock_guard lk{e->in_mu};
            e->incoming.clear();
        }
        {
            std::lock_guard lk{e->peer_mu};
            e->allowed_speakers.clear();
            e->allowed_enforce = false;
            e->allowed_dirty = false;
            e->remove_speakers.clear();
            e->link_reset_pending = true;
        }
        {
            std::lock_guard lk{e->mic_state_mu};
            e->mic_state.live = false;
        }
    }
}

void EngineStop() {
    Engine* e = g_engine;
    if (!e) return;
    if (e->net) e->net->SetVoiceReceiver(nullptr);
    DuskChatBridge::SetLocalCommand(nullptr);
    {
        std::lock_guard lk{e->stop_mu};
        e->running.store(false, std::memory_order_release);
    }
    e->stop_cv.notify_all();
    if (e->worker.joinable()) e->worker.join();
    {
        std::lock_guard lk{e->mic_state_mu};
        e->mic_state = MicLiveState{};
    }
    DuskChatBridge::SetSelfTalking(false);
    DuskChatBridge::SetMicLatched(false, {});
}

} // namespace DuskVoice
