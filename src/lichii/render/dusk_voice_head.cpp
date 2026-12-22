// SPDX-License-Identifier: GPL-3.0-or-later
// Voice icon over the speaker's head - see dusk_voice_head.h (OUR feature, NOT RETAIL).
#include "dusk_voice_head.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>

#include <QPainter>
#include <QPainterPath>
#include <QPen>

#include "common/fs/path_util.h"
#include "core/arm/dynarmic/dusk_chat_bridge.h"
#include "core/arm/dynarmic/dusk_voice_head.h"
#include "core/frontend/framebuffer_layout.h"
#include "lichii/bootmanager.h"

// The "speaking" colour: the chat box's /voicecolor (dusk_overlay_colors.h, branch chatbox) once that header is in
// the tree; until then the same default green.
#if __has_include("dusk_overlay_colors.h")
#include "dusk_overlay_colors.h"
#define DUSK_VOICEHEAD_HAVE_COLORS 1
#endif

namespace {
QColor IconColor() {
#ifdef DUSK_VOICEHEAD_HAVE_COLORS
    const auto c = DuskOverlayColors::VoiceColor();
    return QColor(c.r, c.g, c.b);
#else
    return QColor(124, 252, 154);
#endif
}

// ------------------------------------------------------------------ settings (Qt thread + the chat command)
struct HeadSettings {
    bool on = true;
    float height_m = 2.2f; // above the feet: NOT DETERMINED where the game's HP bar sits (a setting)
    int side_px = 60;      // right of the head point at 1080 lines (the HP bar is centred over the head)
    int size_px = 22;      // icon size at 1080 lines
    float range_m = 0;     // 0 = the relay's "silent from" distance
};
std::mutex g_mu;
HeadSettings g_set;
bool g_loaded = false;

std::filesystem::path IniPath() {
    if (const char* v = std::getenv("EDEN_NX2_DUSK_VOICEHEAD_INI"); v && *v) return std::filesystem::path{v};
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "beta" / "voicehead.ini";
}
void LoadLocked() {
    g_loaded = true;
    if (const char* v = std::getenv("EDEN_NX2_DUSK_VOICEHEAD"); v && std::string{v} == "0") g_set.on = false;
    std::error_code ec;
    const auto p = IniPath();
    if (!std::filesystem::exists(p, ec)) return;
    std::ifstream f{p};
    std::string line;
    while (std::getline(f, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);
        if (k == "on") g_set.on = v != "0";
        else if (k == "height") g_set.height_m = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.f, 5.f);
        else if (k == "side") g_set.side_px = std::clamp(std::atoi(v.c_str()), -400, 400);
        else if (k == "size") g_set.size_px = std::clamp(std::atoi(v.c_str()), 8, 96);
        else if (k == "range") g_set.range_m = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.f, 500.f);
    }
}
void SaveLocked() {
    std::error_code ec;
    const auto p = IniPath();
    std::filesystem::create_directories(p.parent_path(), ec);
    const std::filesystem::path tmp = p.string() + ".tmp";
    {
        std::ofstream f{tmp, std::ios::trunc};
        f << "# voice icon over the speaker's head (ours, not retail); chat: /voicehead\n"
          << "on=" << (g_set.on ? 1 : 0) << "\nheight=" << g_set.height_m << "\nside=" << g_set.side_px
          << "\nsize=" << g_set.size_px << "\nrange=" << g_set.range_m << "\n";
    }
    std::filesystem::rename(tmp, p, ec);
}
HeadSettings Get() {
    std::scoped_lock lk{g_mu};
    if (!g_loaded) LoadLocked();
    return g_set;
}
std::string Status(const HeadSettings& s) {
    std::ostringstream o;
    o << "Voice icon over heads: " << (s.on ? "ON" : "OFF") << " (height " << s.height_m << " m, side " << s.side_px
      << " px, size " << s.size_px << " px, range " << (s.range_m > 0 ? std::to_string(static_cast<int>(s.range_m)) + " m"
                                                                      : std::string{"= voice range"})
      << "). /voicehead on | off | height <m> | side <px> | size <px> | range <m, 0 = voice range> | reset";
    return o.str();
}
// /voicehead ... ; false = not ours
bool Command(const std::string& line, std::string& reply) {
    std::istringstream in{line};
    std::string cmd, a, b;
    in >> cmd >> a >> b;
    std::transform(cmd.begin(), cmd.end(), cmd.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (cmd != "/voicehead") return false;
    std::scoped_lock lk{g_mu};
    if (!g_loaded) LoadLocked();
    HeadSettings& s = g_set;
    const auto num = [&](float lo, float hi, float& out) {
        char* end = nullptr;
        const float v = std::strtof(b.c_str(), &end);
        if (b.empty() || end == b.c_str() || !(v >= lo && v <= hi)) return false;
        out = v;
        return true;
    };
    float v = 0;
    if (a.empty()) {
    } else if (a == "on" || a == "off") {
        s.on = a == "on";
    } else if (a == "height" && num(0.f, 5.f, v)) {
        s.height_m = v;
    } else if (a == "side" && num(-400.f, 400.f, v)) {
        s.side_px = static_cast<int>(v);
    } else if (a == "size" && num(8.f, 96.f, v)) {
        s.size_px = static_cast<int>(v);
    } else if (a == "range" && num(0.f, 500.f, v)) {
        s.range_m = v;
    } else if (a == "reset") {
        const bool on = s.on;
        s = HeadSettings{};
        s.on = on;
    } else {
        reply = Status(s);
        return true;
    }
    if (!a.empty()) SaveLocked();
    reply = Status(s);
    return true;
}

// a speaker: rounded body + cone + two sound waves, centred on (0, 0), unit size 1
void DrawIcon(QPainter& p, QPointF c, float size, const QColor& col) {
    const float u = size / 24.f;
    QPainterPath body;
    body.moveTo(c.x() - 9 * u, c.y() - 4 * u);
    body.lineTo(c.x() - 4 * u, c.y() - 4 * u);
    body.lineTo(c.x() + 2 * u, c.y() - 9 * u);
    body.lineTo(c.x() + 2 * u, c.y() + 9 * u);
    body.lineTo(c.x() - 4 * u, c.y() + 4 * u);
    body.lineTo(c.x() - 9 * u, c.y() + 4 * u);
    body.closeSubpath();
    const QColor dark(0, 0, 0, 190);
    // dark outline first (readable on bright ground), then the colour
    p.setBrush(Qt::NoBrush);
    for (int pass = 0; pass < 2; ++pass) {
        const QColor pc = pass == 0 ? dark : col;
        const float w = pass == 0 ? 4.5f * u : 2.f * u;
        p.setPen(QPen(pc, w, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawArc(QRectF(c.x() - 4 * u, c.y() - 6 * u, 12 * u, 12 * u), -45 * 16, 90 * 16);
        p.drawArc(QRectF(c.x() - 8 * u, c.y() - 10 * u, 20 * u, 20 * u), -45 * 16, 90 * 16);
        if (pass == 0) {
            p.setBrush(dark);
            p.drawPath(body);
            p.setBrush(Qt::NoBrush);
        }
    }
    p.setPen(Qt::NoPen);
    p.setBrush(col);
    p.drawPath(body);
}
} // namespace

DuskVoiceHeadOverlay::DuskVoiceHeadOverlay(QWidget* main_window, GRenderWindow* anchor_)
    : QWidget(main_window), anchor{anchor_} {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setWindowFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowDoesNotAcceptFocus |
                   Qt::WindowTransparentForInput);
    setFocusPolicy(Qt::NoFocus);
    DuskChatBridge::AddLocalCommand("voicehead", [](const std::string& line, std::string& reply) {
        return Command(line, reply);
    });
    connect(&timer, &QTimer::timeout, this, &DuskVoiceHeadOverlay::Tick);
    timer.start(33); // ~30 per second
    hide();
}

DuskVoiceHeadOverlay::~DuskVoiceHeadOverlay() {
    DuskVoiceHead::SetWanted(false);
    DuskChatBridge::AddLocalCommand("voicehead", nullptr);
}

QRect DuskVoiceHeadOverlay::PictureRect() const {
    const QRect whole(anchor->mapToGlobal(QPoint(0, 0)), anchor->size());
    const auto& l = anchor->GetFramebufferLayout();
    const qreal pr = anchor->windowPixelRatio() > 0 ? anchor->windowPixelRatio() : 1.0;
    const int w = static_cast<int>(l.screen.GetWidth() / pr), h = static_cast<int>(l.screen.GetHeight() / pr);
    if (w < 16 || h < 16) return whole;
    const QRect r(whole.x() + static_cast<int>(l.screen.left / pr), whole.y() + static_cast<int>(l.screen.top / pr), w, h);
    return r.intersected(whole).isEmpty() ? whole : r;
}

void DuskVoiceHeadOverlay::Tick() {
    const HeadSettings s = Get();
    const bool shown = anchor && anchor->isVisible() && !anchor->window()->isMinimized();
    const auto talking = DuskChatBridge::Talking(nullptr);
    // the emulation side reads the camera only while someone is heard (no cost otherwise)
    DuskVoiceHead::SetWanted(s.on && shown && !talking.empty());
    std::vector<Drawn> now;
    QRect pic;
    if (s.on && shown) {
        if (!talking.empty()) {
            const auto icons = DuskVoiceHead::Icons(talking, s.height_m, s.range_m);
            if (!icons.empty()) {
                pic = PictureRect();
                const float scale = pic.height() / 1080.f;
                icon_px = std::max(12.f, s.size_px * scale);
                for (const auto& i : icons)
                    now.push_back({i.at.u * pic.width() + s.side_px * scale + icon_px * 0.5f, i.at.v * pic.height()});
            }
        }
    }
    if (now.empty()) {
        if (isVisible()) hide();
        drawn.clear();
        return;
    }
    if (geometry() != pic) setGeometry(pic);
    drawn = std::move(now);
    if (!isVisible()) show();
    update();
}

void DuskVoiceHeadOverlay::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QColor col = IconColor();
    for (const auto& d : drawn) DrawIcon(p, QPointF(d.x, d.y), icon_px, col);
}
