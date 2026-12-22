// Tests of dusk_voice_settings.h (PROTOTYPE proximity voice; NOT RETAIL): voice.ini parse / write and the in-game
// chat commands /voice /vol /mic /ptt. No audio, no files.
#include <cstdio>
#include <string>

#include "../../src/core/arm/dynarmic/dusk_voice_settings.h"

using namespace DuskVoice;
static int g_pass = 0, g_fail = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (c) g_pass++;                                                      \
        else {                                                                \
            g_fail++;                                                         \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
        }                                                                     \
    } while (0)
static bool Has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

int main() {
    // ---- ini round trip + defaults
    {
        Settings d;
        CHECK(d.enabled && d.ptt && d.ptt_key == "B" && d.volume == 100 && d.mic_volume == 100 && d.sysproc &&
              d.pan == 1 && !d.mictest && d.input.empty());
        Settings s;
        s.enabled = false;
        s.ptt = false;
        s.ptt_key = "MOUSE4";
        s.volume = 150;
        s.mic_volume = 250;
        s.input = "AIR 192";
        s.output = "Headphones (USB)";
        s.sysproc = false;
        s.pan = -1;
        s.mictest = true;
        Settings back;
        ParseIni(FormatIni(s), back);
        CHECK(back == s);
    }
    // ---- lenient parsing: CRLF, comments, section, spaces, case, bad values keep the old one, unknown keys ignored
    {
        Settings s;
        ParseIni("; comment\r\n[voice]\r\n  Volume = 80 \r\nMIC_VOLUME=9999\r\nmode=VAD\r\nptt_key=f5\r\n"
                 "enabled=off\r\npan=7\r\nnonsense=1\r\nmic_test=yes ; trailing\r\ninput= Mic (Realtek) \r\n",
                 s);
        CHECK(s.volume == 80);
        CHECK(s.mic_volume == 100); // 9999 out of range: unchanged
        CHECK(!s.ptt && s.ptt_key == "F5" && !s.enabled);
        CHECK(s.pan == 1); // 7 invalid
        CHECK(s.mictest);
        CHECK(s.input == "Mic (Realtek)");
        Settings t;
        ParseIni("ptt_key=ESCAPE\nvolume=abc\n", t);
        CHECK(t.ptt_key == "B" && t.volume == 100);
        ParseIni("", t); // empty file: nothing changes
        CHECK(t == Settings{});
    }
    // ---- keys
    {
        CHECK(NormalKey("b") == "B" && NormalKey(" f12 ") == "F12" && NormalKey("F13").empty() && NormalKey("F0").empty());
        CHECK(NormalKey("capslock") == "CAPSLOCK" && NormalKey("Mouse5") == "MOUSE5" && NormalKey("SPACE").empty());
        CHECK(KeyUsedByGameByDefault("V") && KeyUsedByGameByDefault("T") && !KeyUsedByGameByDefault("B"));
    }
    // ---- chat commands
    {
        Settings s;
        auto r = Command("hello", s);
        CHECK(!r.handled);
        r = Command("/mute bob", s); // a chat command, not ours
        CHECK(!r.handled);
        r = Command("/vol 150", s);
        CHECK(r.handled && r.changed && s.volume == 150 && Has(r.reply, "150 %"));
        r = Command("/vol 150", s);
        CHECK(r.handled && !r.changed);
        r = Command("/vol 300", s);
        CHECK(r.handled && !r.changed && s.volume == 150 && Has(r.reply, "0-200"));
        r = Command("/VOL", s);
        CHECK(r.handled && Has(r.reply, "now 150"));
        r = Command("/mic 400", s);
        CHECK(r.changed && s.mic_volume == 400);
        r = Command("/ptt off", s);
        CHECK(r.changed && !s.ptt && Has(r.reply, "Voice activation"));
        r = Command("/ptt on", s);
        CHECK(r.changed && s.ptt && Has(r.reply, "hold B"));
        r = Command("/ptt mouse4", s);
        CHECK(r.changed && s.ptt_key == "MOUSE4" && s.ptt);
        r = Command("/ptt v", s);
        CHECK(s.ptt_key == "V" && Has(r.reply, "game key"));
        r = Command("/ptt banana", s);
        CHECK(r.handled && !r.changed && s.ptt_key == "V");
        r = Command("/voice off", s);
        CHECK(r.changed && !s.enabled && Has(r.reply, "mic is closed"));
        r = Command("/voice on", s);
        CHECK(r.changed && s.enabled);
        r = Command("/voice", s);
        CHECK(r.handled && !r.changed && r.reply == "?");
        r = Command("/voice devices", s);
        CHECK(r.handled && r.list_devices);
        r = Command("/voice test on", s);
        CHECK(r.changed && s.mictest);
        r = Command("/voice test off", s);
        CHECK(r.changed && !s.mictest);
        r = Command("/voice in AIR 192", s);
        CHECK(r.changed && s.input == "AIR 192" && Has(r.reply, "switching now"));
        Settings before = s;
        CHECK(!before.DevicesDiffer(s));
        r = Command("/voice out default", s);
        CHECK(s.output.empty() && !r.changed); // was already default
        r = Command("/voice in default", s);
        CHECK(r.changed && s.input.empty() && before.DevicesDiffer(s));
        r = Command("/voice what", s);
        CHECK(r.handled && !r.changed && Has(r.reply, "/vol 0-200"));
        // what the engine shows for /voice
        const std::string d = Describe(s, "Microphone (AIR 192)", "default (Speakers)");
        CHECK(Has(d, "Voice ON") && Has(d, "push-to-talk V") && Has(d, "volume 150 %") && Has(d, "AIR 192"));
    }
    // ---- toggle talk mode (owner 2026-11-27): /ptt toggle | hold, mode=toggle in voice.ini
    {
        Settings s;
        CHECK(!s.toggle);
        auto r = Command("/ptt toggle", s);
        CHECK(r.handled && r.changed && s.ptt && s.toggle && Has(r.reply, "press B once") && Has(r.reply, "again"));
        CHECK(Has(FormatIni(s), "mode=toggle"));
        Settings back;
        ParseIni(FormatIni(s), back);
        CHECK(back == s && back.toggle);
        CHECK(Has(Describe(s, "m", "o"), "talk toggle B"));
        r = Command("/ptt f2", s); // a new key keeps toggle
        CHECK(s.toggle && s.ptt_key == "F2" && Has(r.reply, "Talk toggle key F2"));
        r = Command("/ptt hold", s);
        CHECK(r.changed && s.ptt && !s.toggle && Has(r.reply, "hold F2"));
        CHECK(Has(FormatIni(s), "mode=ptt") && Has(Describe(s, "m", "o"), "push-to-talk F2 (hold)"));
        Command("/ptt toggle", s);
        r = Command("/ptt off", s); // voice activation ends toggle
        CHECK(!s.ptt && !s.toggle && Has(FormatIni(s), "mode=vad"));
        r = Command("/ptt on", s); // back to a talk key: hold (toggle was cleared)
        CHECK(s.ptt && !s.toggle);
        Settings i;
        ParseIni("mode=toggle\n", i);
        CHECK(i.ptt && i.toggle);
        ParseIni("mode=hold\n", i);
        CHECK(i.ptt && !i.toggle);
        ParseIni("mode=toggle\nmode=vad\n", i);
        CHECK(!i.ptt && !i.toggle);
        CHECK(Has(CommandHelp(), "/ptt hold | toggle | off"));
    }
    // ---- the MODE key (owner 2026-11-29): push-to-talk <-> open mic, toggle -> vad -> toggle
    {
        Settings s;
        CHECK(s.mode_key == "F3" && !s.back_toggle && Has(FormatIni(s), "modekey=F3") && Has(FormatIni(s), "ptt_kind=hold"));
        CHECK(Has(Describe(s, "m", "o"), "F3 = switch push-to-talk / open mic"));
        std::string n = FlipMode(s); // hold -> open mic
        CHECK(!s.ptt && !s.toggle && n == "Open mic - players near you hear you whenever you speak");
        n = FlipMode(s); // -> back to hold
        CHECK(s.ptt && !s.toggle && n == "Push-to-talk ON - hold B to talk");
        Command("/ptt toggle", s);
        n = FlipMode(s); // toggle -> open mic
        CHECK(!s.ptt && !s.toggle && s.back_toggle);
        Settings back;
        ParseIni(FormatIni(s), back); // the remembered kind sticks through voice.ini
        CHECK(back == s && Has(FormatIni(s), "mode=vad") && Has(FormatIni(s), "ptt_kind=toggle"));
        n = FlipMode(back); // -> back to toggle
        CHECK(back.ptt && back.toggle && Has(n, "Talk toggle ON - press B"));
        // /ptt off from toggle remembers toggle too
        Settings t;
        Command("/ptt toggle", t);
        Command("/ptt off", t);
        FlipMode(t);
        CHECK(t.ptt && t.toggle);
        // configure
        CommandResult r = Command("/ptt modekey f8", s);
        CHECK(r.changed && s.mode_key == "F8" && Has(r.reply, "Mode key F8") && Has(FormatIni(s), "modekey=F8"));
        r = Command("/ptt modekey b", s); // the talk key
        CHECK(!r.changed && s.mode_key == "F8" && Has(r.reply, "talk key"));
        r = Command("/ptt f8", s); // talk key = the mode key: refused
        CHECK(!r.changed && s.ptt_key == "B" && Has(r.reply, "mode key"));
        r = Command("/ptt modekey xyz", s);
        CHECK(!r.changed && Has(r.reply, "now F8"));
        r = Command("/ptt modekey off", s);
        CHECK(r.changed && s.mode_key.empty() && Has(FormatIni(s), "modekey=off") && Has(Describe(s, "m", "o"), "no mode key"));
        Settings i;
        ParseIni("modekey=F12\nptt_kind=toggle\n", i);
        CHECK(i.mode_key == "F12" && i.back_toggle);
        ParseIni("modekey=nonsense\n", i);
        CHECK(i.mode_key == "F12"); // a bad value keeps the old one
        ParseIni("modekey=off\n", i);
        CHECK(i.mode_key.empty());
        CHECK(Has(CommandHelp(), "/ptt modekey"));
        CHECK(!KeyUsedByGameByDefault("F3"));
    }
    std::printf("voice_settings_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
