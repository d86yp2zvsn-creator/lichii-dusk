// SPDX-License-Identifier: GPL-3.0-or-later
// Text chat overlay - see dusk_chat_overlay.h.
#include "dusk_chat_overlay.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <QApplication>
#include <QClipboard>
#include <QElapsedTimer>
#include <QFontMetrics>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QStringList>
#include <QWheelEvent>

#include "common/fs/path_util.h"
#include "core/arm/dynarmic/dusk_chat.h"
#include "core/arm/dynarmic/dusk_chat_bridge.h"
#include "core/arm/dynarmic/dusk_party.h"
#include "dusk_duo_pick.h"
#include "dusk_party_panel.h"
#include "dusk_chat_help.h"
#include "dusk_overlay_colors.h"

namespace {
namespace C = DuskChat;
DuskChatOverlay* g_instance = nullptr;

constexpr int kKeep = 300;          // lines kept (scroll back while open; owner 2026-11-30)
constexpr int kShowClosed = 6;      // rows shown while closed
constexpr qint64 kVisibleMs = 10000; // a new line stays this long while closed
constexpr qint64 kFadeMs = 1000;
constexpr int kWheelStep = 3;       // lines per wheel notch

namespace B = DuskChatBox;

// a line split into rows that fit `width` (word wrap; a word longer than a row is cut). Each row = start, length.
std::vector<std::pair<int, int>> Wrap(const QFontMetrics& fm, const QString& s, int width) {
    std::vector<std::pair<int, int>> rows;
    width = std::max(width, 20);
    const int n = static_cast<int>(s.size());
    int at = 0;
    while (at < n) {
        while (at < n && s.at(at) == QLatin1Char(' ') && !rows.empty()) ++at; // no leading space on a new row
        if (at >= n) break;
        int end = at, last_space = -1, px = 0;
        while (end < n) {
            const int w = fm.horizontalAdvance(s.at(end));
            if (px + w > width && end > at) break;
            if (s.at(end) == QLatin1Char(' ')) last_space = end;
            px += w;
            ++end;
        }
        if (end < n && last_space > at) end = last_space; // break at the last space that fits
        rows.emplace_back(at, end - at);
        at = end;
    }
    if (rows.empty()) rows.emplace_back(0, 0);
    return rows;
}

QElapsedTimer& Clock() {
    static QElapsedTimer t = [] {
        QElapsedTimer e;
        e.start();
        return e;
    }();
    return t;
}

int OpenKeyFromEnv() {
    const char* v = std::getenv("DUSK_CHAT_KEY");
    const std::string s = v ? v : "";
    if (s == "t" || s == "T") return Qt::Key_T;
    if (s == "y" || s == "Y") return Qt::Key_Y;
    if (s == "slash" || s == "/") return Qt::Key_Slash;
    return Qt::Key_Return; // default: Enter (Key_Enter on the number pad counts too)
}

namespace OC = DuskOverlayColors;
QColor Pick(const OC::Rgba& c, const QColor& def) { return c.set ? QColor(c.r, c.g, c.b, c.a) : def; }

// the channel colour (tag + name); the player's /chatcolor <channel> choice over the default
QColor ChannelColor(quint8 ch) {
    const OC::Colors& oc = OC::Current();
    const OC::Rgba* pick = ch == 1 ? &oc.team : ch == 2 ? &oc.all : ch == 3 ? &oc.lobby : ch == 4 ? &oc.server
                         : ch == 5 ? &oc.hub : nullptr;
    if (pick && pick->set) return Pick(*pick, {});
    switch (ch) {
    case 1: return QColor(124, 252, 154); // Team
    case 3: return QColor(142, 201, 255); // Lobby
    case 4: return QColor(255, 211, 107); // Server
    case 5: return QColor(214, 176, 255); // Hub (hubchat; ours, NOT RETAIL)
    default: return QColor(240, 240, 240); // All
    }
}
QString Tag(quint8 ch) { return QStringLiteral("[") + QString::fromLatin1(C::ChannelName(ch)) + QStringLiteral("]"); }
// the player channels in Tab order (Hub 5 = hubchat: every console in the hub / searching, build 5+)
constexpr quint8 kCycle[] = {1, 2, 3, 5};
constexpr int kCycleN = 4;
constexpr qint64 kBannerMs = 15000; // a Server line also shows as a strip on top for this long
} // namespace

DuskChatOverlay::DuskChatOverlay(QWidget* main_window, QWidget* anchor_) : QWidget(main_window), anchor{anchor_} {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setWindowFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowDoesNotAcceptFocus |
                   Qt::WindowTransparentForInput);
    setFocusPolicy(Qt::NoFocus);
    open_key = OpenKeyFromEnv();
    LoadLayout();
    g_instance = this;
    party = new DuskPartyPanel(main_window, anchor); // TEMPORARY / NOT RETAIL: party panel
    connect(&timer, &QTimer::timeout, this, &DuskChatOverlay::Tick);
    timer.start(50);
    hide();
}

DuskChatOverlay::~DuskChatOverlay() {
    delete party;
    if (g_instance == this) g_instance = nullptr;
}

DuskChatOverlay* DuskChatOverlay::Instance() {
    return g_instance;
}

qint64 DuskChatOverlay::NowMs() const {
    return Clock().elapsed();
}

// ------------------------------------------------------------------ incoming
void DuskChatOverlay::Tick() {
    std::vector<std::string> got;
    DuskChatBridge::TakeIncoming(got);
    bool changed = !got.empty();
    for (const auto& m : got) Receive(m);

    {
        bool self = false;
        auto t = DuskChatBridge::Talking(&self);
        std::vector<quint32> now_talking(t.begin(), t.end());
        if (now_talking != talking || self != self_talking) changed = true;
        talking = std::move(now_talking);
        self_talking = self;
        // voice toggle mode: the latched mic + the engine's short notices ("Mic ON ...")
        std::string key;
        mic_latched = DuskChatBridge::MicLatched(&key);
        mic_key = QString::fromStdString(key);
        std::vector<std::string> notes;
        DuskChatBridge::TakeNotices(notes);
        for (const auto& n : notes) Notice(QString::fromStdString(n));
        // voice mode key (owner 2026-11-29): the new mode as the strip on top
        if (const std::string st = DuskChatBridge::TakeStrip(); !st.empty()) {
            banner = QString::fromStdString(st);
            banner_until = NowMs() + kBannerMs;
            changed = true;
        }
    }
    const qint64 now = NowMs();
    if (party) party->Tick(now);
    bool young = !talking.empty() || self_talking || mic_latched || now < banner_until;
    for (const auto& l : lines)
        if (now - l.at_ms < kVisibleMs + kFadeMs) young = true;
    const bool want = (open || young) && anchor && anchor->isVisible();
    if (want) {
        Place();
        if (!isVisible()) show();
        update(); // the fade
    } else if (isVisible()) {
        hide();
    }
    (void)changed;
}

QRect DuskChatOverlay::AnchorRect() const {
    return QRect(anchor->mapToGlobal(QPoint(0, 0)), anchor->size());
}

// default: bottom left (as always); moved / resized: the stored fractions of the picture, clamped inside it
void DuskChatOverlay::Place() {
    const QRect a = AnchorRect();
    const B::Box b = B::Resolve(layout, a.width(), a.height());
    const QRect want(a.x() + b.x, a.y() + b.y, b.w, b.h);
    if (geometry() != want) setGeometry(want);
}

void DuskChatOverlay::LoadLayout() {
    layout = B::Parse(OC::ReadFile());
}

// the place lines + the colour choices (dusk_overlay_colors.h) in one file; /chatreset keeps the colours
void DuskChatOverlay::SaveLayout() {
    OC::WriteFile(OC::Merge(B::Format(layout), OC::Current()));
}

void DuskChatOverlay::Push(Line l) {
    lines.push_back(std::move(l));
    if (open && scroll > 0) { // scrolled up: the view stays on the same lines, the hint counts the new ones
        ++scroll;
        ++unseen;
    }
    while (static_cast<int>(lines.size()) > kKeep) lines.pop_front();
    scroll = B::ClampScroll(scroll, static_cast<int>(lines.size()));
}

void DuskChatOverlay::ScrollBy(int lines_up) {
    scroll = B::ClampScroll(scroll + lines_up, static_cast<int>(lines.size()));
    if (scroll == 0) unseen = 0; // back at the newest: follow again
    update();
}

void DuskChatOverlay::Receive(const std::string& raw) {
    // TEMPORARY / NOT RETAIL: the party panel's PartyStatus 133 (dusk_party.h)
    if (!raw.empty() && DuskParty::IsPartyType(static_cast<std::uint8_t>(raw[0]))) {
        DuskParty::Message pm;
        if (party && DuskParty::Decode(raw, pm) == DuskParty::DecodeStatus::Ok)
            if (const auto* ps = std::get_if<DuskParty::Status>(&pm)) party->SetStatus(*ps, NowMs());
        return;
    }
    C::Message m;
    if (C::Decode(raw, m) != C::DecodeStatus::Ok) return;
    if (const auto* d = std::get_if<C::Deliver>(&m)) {
        Line l;
        l.channel = d->channel;
        l.name = QString::fromUtf8(d->name.data(), static_cast<int>(d->name.size()));
        l.text = QString::fromUtf8(d->text.data(), static_cast<int>(d->text.size()));
        l.own = (d->flags & C::Own) != 0;
        l.filtered = (d->flags & C::Filtered) != 0;
        l.at_ms = NowMs();
        // server notices (search paused / update / search back up): also a strip on top for kBannerMs
        if (l.channel == static_cast<quint8>(C::Channel::Server)) {
            banner = QStringLiteral("SERVER: ") + l.text;
            banner_until = l.at_ms + kBannerMs;
        }
        Push(std::move(l));
    } else if (const auto* s = std::get_if<C::Status>(&m)) {
        if (s->result != C::Result::Sent && !s->text.empty())
            Notice(QString::fromUtf8(s->text.data(), static_cast<int>(s->text.size())));
    } else if (const auto* r = std::get_if<C::Roster>(&m)) {
        open_channels = r->open;
        // TEMPORARY / NOT RETAIL party panel: All (2) / Team (1) exist only in a match -> hide the panel there
        if (party) party->SetInMatch(DuskPartyPanelRule::InMatch(open_channels));
        roster.clear();
        for (const auto& e : r->members)
            roster.push_back({e.tag, e.channels, e.muted != 0,
                              QString::fromUtf8(e.name.data(), static_cast<int>(e.name.size()))});
        // the channel closed (match start / end): All in a match, Hub in the hub, else Team / Lobby; a player who
        // chose Lobby keeps it while it stays open (Tab or /l switches)
        if (!ChannelOpen(channel)) {
            for (quint8 ch : {quint8{2}, quint8{5}, quint8{1}, quint8{3}})
                if (ChannelOpen(ch)) { channel = ch; break; }
        }
    }
}

void DuskChatOverlay::Notice(const QString& text) {
    Line l;
    l.notice = true;
    l.text = text;
    l.at_ms = NowMs();
    Push(std::move(l));
}

bool DuskChatOverlay::ChannelOpen(quint8 ch) const {
    return (open_channels >> ch) & 1;
}

// ------------------------------------------------------------------ keys
void DuskChatOverlay::SetOpen(bool on) {
    open = on;
    DuskChatBridge::SetTyping(on); // voice push-to-talk ignores its key while the chat box takes the keys
    if (on && !rules_shown) {
        rules_shown = true;
        Notice(QStringLiteral("Chat: be kind. Tab = channel, Esc = close, /mute <name>, /report <name>, /help."));
    }
    if (on && !DuskChatBridge::LinkUp()) Notice(QStringLiteral("Chat is not connected to the server yet."));
    if (on && open_channels == 0)
        Notice(QStringLiteral("No chat channel here yet (All = in a match, Team = duo partner, Lobby = your lobby, "
                              "Hub = everyone in the hub)."));
    if (!on) {
        input.clear();
        EndDrag();
        scroll = 0; // closed: the newest lines, as always
        unseen = 0;
    }
    SetMouse(on);
    Tick();
}

// Open: the box takes the mouse (wheel, move, resize) - still never the keyboard focus (Qt::Tool +
// WindowDoesNotAcceptFocus + WA_ShowWithoutActivating: a click does not activate it). Closed: see-through for the
// mouse so clicks reach the game window. Changing the window flags re-creates the native window hidden, so it is
// shown again here (without activation).
void DuskChatOverlay::SetMouse(bool on) {
    if (mouse_on == on) return;
    mouse_on = on;
    const bool was_shown = isVisible();
    setAttribute(Qt::WA_TransparentForMouseEvents, !on);
    Qt::WindowFlags f = Qt::FramelessWindowHint | Qt::Tool | Qt::WindowDoesNotAcceptFocus;
    if (!on) f |= Qt::WindowTransparentForInput;
    setWindowFlags(f);
    setMouseTracking(on);
    if (!on) unsetCursor();
    if (was_shown && anchor && anchor->isVisible()) {
        Place();
        show();
    }
}

void DuskChatOverlay::EndDrag() {
    if (drag_zone < 0) return;
    drag_zone = -1;
    SaveLayout();
    // the game window keeps its keys: if the press moved the focus anywhere, give it back
    if (focus_before && QApplication::focusWidget() != focus_before) focus_before->setFocus(Qt::OtherFocusReason);
    focus_before = nullptr;
}

int DuskChatOverlay::StripHeight() const {
    const int base = anchor ? B::DefaultBox(anchor->width(), anchor->height()).h : height();
    return std::clamp(base / 14, 13, 18) + 6;
}

// ------------------------------------------------------------------ mouse (only while open)
namespace {
Qt::CursorShape ZoneCursor(int zone) {
    if (zone < 0) return Qt::ArrowCursor;
    if (zone == B::Move) return Qt::SizeAllCursor;
    const bool l = zone & B::Left, r = zone & B::Right, t = zone & B::Top, b = zone & B::Bottom;
    if ((l && t) || (r && b)) return Qt::SizeFDiagCursor;
    if ((r && t) || (l && b)) return Qt::SizeBDiagCursor;
    if (l || r) return Qt::SizeHorCursor;
    return Qt::SizeVerCursor;
}
} // namespace

void DuskChatOverlay::mousePressEvent(QMouseEvent* event) {
    if (!open || !anchor || event->button() != Qt::LeftButton) {
        event->ignore();
        return;
    }
    const QPoint p = event->position().toPoint();
    const int zone = B::HitZone(p.x(), p.y(), width(), height(), StripHeight(),
                                (event->modifiers() & Qt::AltModifier) != 0);
    if (zone < 0) {
        event->accept();
        return;
    }
    focus_before = QApplication::focusWidget();
    drag_zone = zone;
    drag_from = event->globalPosition().toPoint();
    const QRect a = AnchorRect();
    drag_box = B::Resolve(layout, a.width(), a.height());
    setCursor(ZoneCursor(zone));
    event->accept();
}

void DuskChatOverlay::mouseMoveEvent(QMouseEvent* event) {
    if (!open || !anchor) return;
    if (drag_zone < 0) { // hover: show what a press would do
        const QPoint p = event->position().toPoint();
        setCursor(ZoneCursor(B::HitZone(p.x(), p.y(), width(), height(), StripHeight(),
                                        (event->modifiers() & Qt::AltModifier) != 0)));
        return;
    }
    if (!(event->buttons() & Qt::LeftButton)) { // the release went elsewhere (e.g. Alt+Tab mid-drag)
        EndDrag();
        return;
    }
    const QPoint d = event->globalPosition().toPoint() - drag_from;
    const QRect a = AnchorRect();
    const B::Box b = B::Drag(drag_box, static_cast<unsigned>(drag_zone), d.x(), d.y(), a.width(), a.height());
    layout = B::ToFrac(b, a.width(), a.height());
    Place();
    update();
    event->accept();
}

void DuskChatOverlay::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) EndDrag();
    event->accept();
}

void DuskChatOverlay::wheelEvent(QWheelEvent* event) {
    if (!open) {
        event->ignore();
        return;
    }
    wheel_rest += event->angleDelta().y();
    const int notches = wheel_rest / 120;
    wheel_rest -= notches * 120;
    if (notches != 0) ScrollBy(notches * kWheelStep); // wheel up (+) = older lines
    event->accept();
}

// Tab = next open channel, Shift+Tab = previous. Every press gives feedback (owner, v430: with one open channel
// Tab did nothing visible and read as broken): the prompt changes, or a notice says what is open and why the
// others are not.
void DuskChatOverlay::NextChannel(bool back) {
    const quint8 before = channel;
    int at = 0;
    for (int i = 0; i < kCycleN; ++i)
        if (kCycle[i] == channel) at = i;
    for (int i = 1; i <= kCycleN; ++i) {
        const int step = back ? kCycleN - i : i;
        const quint8 ch = kCycle[(at + step) % kCycleN];
        if (ChannelOpen(ch)) {
            channel = ch;
            break;
        }
    }
    if (channel != before && ChannelOpen(channel)) return; // the prompt shows the new channel
    QString open_list;
    for (quint8 ch : kCycle)
        if (ChannelOpen(ch)) open_list += (open_list.isEmpty() ? QString{} : QStringLiteral(" ")) + Tag(ch);
    QString missing;
    if (!ChannelOpen(1)) missing += QStringLiteral(" [Team] = duo matches only.");
    if (!ChannelOpen(2)) missing += QStringLiteral(" [All] = in a match.");
    if (!ChannelOpen(3)) missing += QStringLiteral(" [Lobby] = in a lobby (/lobby <code> makes or joins one).");
    if (!ChannelOpen(5)) missing += QStringLiteral(" [Hub] = in the hub (not in a match).");
    Notice((open_list.isEmpty() ? QStringLiteral("No chat channel open here.")
                                : QStringLiteral("Only ") + open_list + QStringLiteral(" open here.")) +
           missing);
}

DuskChatOverlay::Key DuskChatOverlay::HandleKey(QKeyEvent* event) {
    const int k = event->key();
    if (!open) {
        const bool is_open_key = k == open_key || (open_key == Qt::Key_Return && k == Qt::Key_Enter);
        const bool plain = (event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) == 0;
        if (is_open_key && plain && !event->isAutoRepeat()) {
            SetOpen(true);
            return Key::Opened;
        }
        return Key::Pass;
    }
    // open: every key is the chat's
    if (k == Qt::Key_Escape) {
        SetOpen(false);
    } else if (k == Qt::Key_Return || k == Qt::Key_Enter) {
        if (!event->isAutoRepeat()) {
            keep_open = false;
            Submit();
            if (keep_open) input.clear(); // /help: the box stays open so every help line is shown (no fade)
            else SetOpen(false);
        }
    } else if (k == Qt::Key_Tab || k == Qt::Key_Backtab) {
        NextChannel(k == Qt::Key_Backtab);
    } else if (k == Qt::Key_Backspace) {
        if (!input.isEmpty()) input.chop(1);
    } else if (k == Qt::Key_PageUp || k == Qt::Key_PageDown) { // scroll a page (owner 2026-11-30)
        const int page = std::max(1, shown_entries - 1);
        ScrollBy(k == Qt::Key_PageUp ? page : -page);
    } else if ((k == Qt::Key_Up || k == Qt::Key_Down) && (event->modifiers() & Qt::ShiftModifier)) {
        ScrollBy(k == Qt::Key_Up ? 1 : -1);
    } else if (k == Qt::Key_Home) {
        ScrollBy(static_cast<int>(lines.size()));
    } else if (k == Qt::Key_End) {
        ScrollBy(-scroll);
    } else if (k == Qt::Key_Up) {
        input = last_sent;
    } else if (event->matches(QKeySequence::Paste)) {
        input += QApplication::clipboard()->text().simplified();
    } else {
        const QString t = event->text();
        if (!t.isEmpty() && t.at(0).isPrint()) input += t;
    }
    if (input.size() > static_cast<int>(C::kMaxTextChars)) input.truncate(static_cast<int>(C::kMaxTextChars));
    update();
    return Key::Used;
}

const DuskChatOverlay::Member* DuskChatOverlay::FindMember(const QString& name) const {
    const Member* prefix = nullptr;
    int prefix_hits = 0;
    for (const auto& m : roster) {
        if (m.name.compare(name, Qt::CaseInsensitive) == 0) return &m;
        if (m.name.startsWith(name, Qt::CaseInsensitive)) {
            prefix = &m;
            ++prefix_hits;
        }
    }
    return prefix_hits == 1 ? prefix : nullptr;
}

bool DuskChatOverlay::Command(const QString& text) {
    if (!text.startsWith(QLatin1Char('/'))) return false;
    { // proximity voice settings (/voice, /vol, /mic, /ptt) are handled in the client, never sent (PROTOTYPE)
        std::string reply;
        if (DuskChatBridge::LocalCommand(text.toStdString(), reply)) {
            Notice(QString::fromStdString(reply));
            return true;
        }
    }
    const QString cmd = text.section(QLatin1Char(' '), 0, 0).toLower();
    const QString rest = text.section(QLatin1Char(' '), 1).trimmed();
    auto control = [](C::ControlOp op, quint32 tag) { DuskChatBridge::ToServer(C::Encode(C::Control{op, tag})); };
    auto send_on = [&](quint8 ch) {
        if (rest.isEmpty()) {
            if (ChannelOpen(ch)) channel = ch;
            else Notice(Tag(ch) + QStringLiteral(" is not open here."));
            return;
        }
        // Hub (5): a relay without the Hub channel drops it unanswered - say so here (hubchat)
        if (ch == static_cast<quint8>(C::Channel::Hub) && !ChannelOpen(ch)) {
            Notice(QStringLiteral("[Hub] is not open here: it is the chat of everyone in the hub (not in a match)."));
            return;
        }
        const QByteArray u = rest.toUtf8();
        DuskChatBridge::ToServer(C::Encode(C::Send{ch, next_id++, std::string(u.constData(), u.size())}));
    };
    if (cmd == QStringLiteral("/t") || cmd == QStringLiteral("/team")) send_on(1);
    else if (cmd == QStringLiteral("/a") || cmd == QStringLiteral("/all")) send_on(2);
    else if (cmd == QStringLiteral("/l")) send_on(3);
    else if (cmd == QStringLiteral("/h") || cmd == QStringLiteral("/hub")) send_on(5);
    else if (cmd == QStringLiteral("/lobby")) LobbyCommand(rest);
    else if (cmd == QStringLiteral("/mute") || cmd == QStringLiteral("/unmute") || cmd == QStringLiteral("/report")) {
        const Member* m = FindMember(rest);
        if (!m) {
            Notice(QStringLiteral("No player called \"") + rest + QStringLiteral("\" (/who lists them)."));
        } else {
            control(cmd == QStringLiteral("/mute")     ? C::ControlOp::Mute
                    : cmd == QStringLiteral("/unmute") ? C::ControlOp::Unmute
                                                       : C::ControlOp::Report,
                    m->tag);
        }
    } else if (cmd == QStringLiteral("/who")) {
        QString who;
        for (const auto& m : roster) {
            if (!who.isEmpty()) who += QStringLiteral(", ");
            who += m.name + (m.muted ? QStringLiteral(" (muted)") : QString{});
        }
        Notice(who.isEmpty() ? QStringLiteral("Nobody else here.") : QStringLiteral("Here: ") + who);
    } else if (cmd == QStringLiteral("/rank")) {
        // ranked ladder (ours, NOT RETAIL: the game's Ranked card is locked): the relay answers from the front
        // door's ladder (one or more status lines); a relay without it does not answer
        QString w = rest.toLower().simplified();
        // /rank duo [top | history] = the ranked DUOS ladder (targets 5-7; hubchat)
        if (w == QStringLiteral("duo") || w.startsWith(QStringLiteral("duo "))) {
            w = w.mid(3).trimmed();
            control(C::ControlOp::Rank, w == QStringLiteral("top")       ? C::kRankDuoTop
                                        : w == QStringLiteral("history") ? C::kRankDuoHistory
                                                                         : C::kRankDuoOwn);
            return true;
        }
        control(C::ControlOp::Rank, w == QStringLiteral("top")       ? C::kRankTop
                                    : w == QStringLiteral("history") ? C::kRankHistory
                                    : w == QStringLiteral("hide")    ? C::kRankHide    // off the public lists
                                    : w == QStringLiteral("show")    ? C::kRankShow
                                                                     : C::kRankOwn);
    } else if (cmd == QStringLiteral("/party") || cmd == QStringLiteral("/p")) {
        PartyCommand(rest);
    } else if (cmd == QStringLiteral("/duo")) {
        DuoCommand(rest);
    } else if (cmd == QStringLiteral("/chatcolor") || cmd == QStringLiteral("/chatcolour") ||
               cmd == QStringLiteral("/chatbg") || cmd == QStringLiteral("/voicecolor") ||
               cmd == QStringLiteral("/voicecolour")) {
        ColorCommand(cmd, rest);
    } else if (cmd == QStringLiteral("/chatreset")) {
        // ours, NOT RETAIL: the chat box back to its normal place and size (forgets user\beta\chatbox.ini)
        EndDrag();
        layout = B::Frac{};
        SaveLayout();
        if (anchor) Place();
        Notice(QStringLiteral("Chat box back in its normal place and size."));
    } else if (cmd == QStringLiteral("/chat")) {
        control(rest.toLower() == QStringLiteral("off") ? C::ControlOp::ChatOff : C::ControlOp::ChatOn, 0);
    } else if (cmd == QStringLiteral("/help") || cmd == QStringLiteral("/?") || cmd == QStringLiteral("/commands")) {
        // TEMPORARY / NOT RETAIL: answered here, never sent (dusk_chat_help.h)
        DuskChatHelp::Context ctx;
        ctx.in_party = party && party->InParty();
        // /rank lines only once the ranked ladder is live: the channel's client_env.cmd sets EDEN_NX2_DUSK_RANKED=1
        ctx.ranked = qEnvironmentVariableIntValue("EDEN_NX2_DUSK_RANKED") == 1;
        for (const auto& l : DuskChatHelp::Lines(rest.toStdString(), ctx)) Notice(QString::fromStdString(l));
        keep_open = true;
    } else {
        Notice(QString::fromStdString(DuskChatHelp::Unknown(cmd.toStdString())));
    }
    return true;
}

// ours, NOT RETAIL (owner 2026-11-30): the player's colours, answered here, never sent; saved with the box place
// (dusk_overlay_colors.h). /chatcolor [target] <colour | reset>, /chatbg <colour> [opacity %] | reset,
// /voicecolor <colour | reset>. Colour = #rrggbb, #rgb or a name.
void DuskChatOverlay::ColorCommand(const QString& cmd, const QString& rest) {
    OC::Colors c = OC::Current();
    const QStringList w = rest.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const QString names = QStringLiteral("white, grey, red, orange, yellow, gold, lime, green, cyan, sky, blue, purple, "
                                         "pink, black");
    auto parse = [&](const QString& t, OC::Rgba& out) {
        if (OC::ParseColor(t.toStdString(), out)) return true;
        Notice(QStringLiteral("\"") + t + QStringLiteral("\" is not a colour: #rrggbb (e.g. #55ffaa) or ") + names +
               QStringLiteral("."));
        return false;
    };
    auto is_reset = [](const QString& t) {
        return t.compare(QStringLiteral("reset"), Qt::CaseInsensitive) == 0 ||
               t.compare(QStringLiteral("default"), Qt::CaseInsensitive) == 0;
    };
    if (cmd.startsWith(QStringLiteral("/voice"))) {
        if (w.isEmpty()) {
            Notice(QStringLiteral("Speaking colour: ") + QString::fromStdString(OC::ToHex(OC::VoiceColor())) +
                   QStringLiteral(". /voicecolor <#rrggbb | name | reset>"));
            return;
        }
        if (is_reset(w[0])) c.voice = {};
        else if (!parse(w[0], c.voice)) return;
        c.voice.a = 255;
        OC::SetCurrent(c);
        Notice(c.voice.set ? QStringLiteral("Speaking colour set.") : QStringLiteral("Speaking colour back to green."));
        return;
    }
    if (cmd == QStringLiteral("/chatbg")) {
        if (w.isEmpty()) {
            Notice(QStringLiteral("/chatbg <#rrggbb | name> [opacity 0-100 %], /chatbg reset (black, 59 %)"));
            return;
        }
        if (is_reset(w[0])) {
            c.bg = {};
        } else {
            OC::Rgba v;
            if (!parse(w[0], v)) return;
            int alpha = c.bg.set ? c.bg.a : 150;
            if (w.size() > 1) {
                bool ok = false;
                QString n = w[1];
                n.remove(QLatin1Char('%'));
                const int pct = n.toInt(&ok);
                if (!ok || pct < 0 || pct > 100) {
                    Notice(QStringLiteral("Opacity is 0-100 %, e.g. /chatbg #202040 70"));
                    return;
                }
                alpha = (pct * 255 + 50) / 100;
            }
            v.a = static_cast<std::uint8_t>(alpha);
            c.bg = v;
        }
        OC::SetCurrent(c);
        Notice(c.bg.set ? QStringLiteral("Chat background set.") : QStringLiteral("Chat background back to normal."));
        update();
        return;
    }
    // /chatcolor
    struct Target { const char* names; OC::Rgba OC::Colors::*m; const char* what; };
    static const Target kTargets[] = {
        {" text msg messages ", &OC::Colors::text, "Message text"},
        {" own me mine ", &OC::Colors::own, "Your own lines"},
        {" notice notices help system ", &OC::Colors::notice, "Notice"},
        {" all match ", &OC::Colors::all, "[All]"},
        {" team duo ", &OC::Colors::team, "[Team]"},
        {" lobby party ", &OC::Colors::lobby, "[Lobby] (party)"},
        {" hub ", &OC::Colors::hub, "[Hub]"},
        {" server ", &OC::Colors::server, "[Server]"},
    };
    if (w.isEmpty()) {
        Notice(QStringLiteral("/chatcolor <colour> = message text; /chatcolor all | team | party | hub | server | own | "
                              "notice <colour>; /chatcolor [target] reset. Colour = #rrggbb or ") + names +
               QStringLiteral("."));
        return;
    }
    if (w.size() == 1 && is_reset(w[0])) { // every chat colour back (the background and the speaking colour stay)
        const OC::Rgba bg = c.bg, voice = c.voice;
        c = OC::Colors{};
        c.bg = bg;
        c.voice = voice;
        OC::SetCurrent(c);
        Notice(QStringLiteral("Chat colours back to normal (/chatbg reset, /voicecolor reset for the others)."));
        update();
        return;
    }
    const Target* target = nullptr;
    const std::string first = " " + w[0].toLower().toStdString() + " ";
    for (const Target& t : kTargets)
        if (std::string(t.names).find(first) != std::string::npos) target = &t;
    QString value;
    if (target) {
        if (w.size() < 2) {
            Notice(QStringLiteral("/chatcolor ") + w[0] + QStringLiteral(" <#rrggbb | name | reset>"));
            return;
        }
        value = w[1];
    } else if (w.size() == 1) {
        target = &kTargets[0]; // /chatcolor <colour> = the message text
        value = w[0];
    } else {
        Notice(QStringLiteral("No chat colour \"") + w[0] +
               QStringLiteral("\": text, own, notice, all, team, party, hub, server."));
        return;
    }
    OC::Rgba& slot = c.*(target->m);
    if (is_reset(value)) slot = {};
    else if (!parse(value, slot)) return;
    slot.a = 255;
    OC::SetCurrent(c);
    Notice(QString::fromLatin1(target->what) +
           (slot.set ? QStringLiteral(" colour set.") : QStringLiteral(" colour back to normal.")));
    update();
}

// TEMPORARY / NOT RETAIL (the original had only 2-player Duo parties via Switch friend invites): party commands,
// parsed here and sent as PartyCommand 30, never as chat. Who may do what (leader only) is the front door's call;
// its answer comes back as the status note.
void DuskChatOverlay::PartyCommand(const QString& rest) {
    namespace P = DuskParty;
    const QString word = rest.section(QLatin1Char(' '), 0, 0).toLower();
    const QString arg = rest.section(QLatin1Char(' '), 1).trimmed();
    auto send = [](P::Op op, const QString& a) {
        const QByteArray u = a.toUtf8();
        DuskChatBridge::ToServer(P::Encode(P::Command{op, std::string(u.constData(), u.size())}));
    };
    // a member's full name from what was typed (exact, else the one member it starts)
    auto member = [&](const QString& typed) {
        if (!party) return typed;
        QString hit;
        int hits = 0;
        for (const auto& m : party->Current().members) {
            const QString n = QString::fromUtf8(m.name.data(), static_cast<int>(m.name.size()));
            if (n.compare(typed, Qt::CaseInsensitive) == 0) return n;
            if (n.startsWith(typed, Qt::CaseInsensitive)) { hit = n; ++hits; }
        }
        return hits == 1 ? hit : typed;
    };
    const bool in_party = party && party->InParty();
    auto need_party = [&] {
        if (!in_party) Notice(QStringLiteral("You are not in a party: /lobby <code> makes or joins one."));
        return in_party;
    };
    if (word.isEmpty()) {
        if (party) party->Toggle();
        send(P::Op::Refresh, {});
    } else if (word == QStringLiteral("refresh")) {
        send(P::Op::Refresh, {});
    } else if (word == QStringLiteral("duo")) {
        if (need_party()) send(P::Op::Mode, QStringLiteral("duo"));
    } else if (word == QStringLiteral("standard") || word == QStringLiteral("std")) {
        if (need_party()) send(P::Op::Mode, QStringLiteral("std"));
    } else if (word == QStringLiteral("premades") || word == QStringLiteral("parties")) {
        if (need_party()) send(P::Op::Fill, QStringLiteral("premades"));
    } else if (word == QStringLiteral("fill") || word == QStringLiteral("randoms")) {
        if (need_party()) send(P::Op::Fill, QStringLiteral("fill"));
    } else if (word == QStringLiteral("closed") || word == QStringLiteral("alone") || word == QStringLiteral("only")) {
        if (need_party()) send(P::Op::Fill, QStringLiteral("closed"));
    } else if ((word == QStringLiteral("leader") || word == QStringLiteral("kick")) && !arg.isEmpty()) {
        if (need_party()) send(word == QStringLiteral("leader") ? P::Op::Leader : P::Op::Kick, member(arg));
    } else if (word == QStringLiteral("pairs") && arg.contains(QLatin1Char('+'))) {
        if (need_party()) {
            QStringList pairs;
            for (const QString& pr : arg.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
                const QStringList ab = pr.split(QLatin1Char('+'));
                QStringList full;
                for (const QString& n : ab) full << member(n.trimmed());
                pairs << full.join(QLatin1Char('+'));
            }
            send(P::Op::Pairs, pairs.join(QLatin1Char(' ')));
        }
    } else {
        Notice(QStringLiteral("/party = show / hide the panel; leader: /party duo | standard, /party fill | only | "
                              "premades, /party leader <name>, /party pairs a+b c+d, /party kick <name>"));
    }
}

// DUOPICK (owner 2026-12-04; ours, NOT RETAIL - the original made Duo partners only through Switch friend invites):
// /duo <name | panel number>, /duo off, /duo. Parsed in dusk_duo_pick.h, sent as PartyCommand op 4 "pick ...";
// the front door answers in the panel note, the picks show in the panel (PartyStatus pver 2).
void DuskChatOverlay::DuoCommand(const QString& rest) {
    std::vector<std::string> names;
    if (party)
        for (const auto& m : party->Current().members) names.push_back(m.name);
    const QByteArray r = rest.toUtf8();
    const auto d = DuskDuoPick::Parse(std::string(r.constData(), r.size()), names, party && party->InParty());
    if (!d.notice.empty()) Notice(QString::fromStdString(d.notice));
    if (!d.send) return;
    if (d.show_panel && party && !party->Shown()) party->Toggle();
    DuskChatBridge::ToServer(
        DuskParty::Encode(DuskParty::Command{DuskParty::Op::Pairs, d.arg.substr(0, DuskParty::kMaxArgBytes)}));
}

// TEMPORARY / NOT RETAIL. Lobby features in the game (owner 2026-11-27 morning: the launcher is setup-only):
// /lobby <code> = create or join (the first one in leads), /lobby leave, /lobby = show code + members. Sent as
// PartyCommand 30 ops 7 / 8 / 5; the front door changes the lobby as a check-in would, the next search uses it, and
// the answer comes back in the party panel (status note).
void DuskChatOverlay::LobbyCommand(const QString& rest) {
    namespace P = DuskParty;
    const QString word = rest.section(QLatin1Char(' '), 0, 0);
    auto send = [](P::Op op, const QString& a) {
        const QByteArray u = a.toUtf8();
        DuskChatBridge::ToServer(P::Encode(P::Command{op, std::string(u.constData(), u.size())}));
    };
    const bool in_party = party && party->InParty();
    if (word.isEmpty()) {
        if (party && !party->Shown()) party->Toggle();
        if (!in_party) Notice(QStringLiteral("Not in a lobby. /lobby <code> (4-8 letters or digits) makes or joins one; "
                                             "your friends type the same code."));
        send(P::Op::Refresh, {});
    } else if (word.compare(QStringLiteral("leave"), Qt::CaseInsensitive) == 0) {
        if (!in_party) {
            Notice(QStringLiteral("You are not in a lobby."));
            return;
        }
        send(P::Op::Leave, {});
        Notice(QStringLiteral("Leaving the lobby - your next search is a normal one."));
    } else {
        bool code_ok = word.size() >= 4 && word.size() <= 8;
        for (const QChar c : word)
            code_ok = code_ok && c.unicode() < 128 && c.isLetterOrNumber();
        if (!code_ok) {
            Notice(QStringLiteral("A lobby code is 4-8 letters or digits, e.g. /lobby FRND12. /lobby leave leaves."));
            return;
        }
        if (party && !party->Shown()) party->Toggle();
        send(P::Op::Join, word.toUpper());
        Notice(QStringLiteral("Lobby ") + word.toUpper() +
               QStringLiteral(": joining (the first one in leads). Search when everyone is in."));
    }
}

void DuskChatOverlay::Submit() {
    const QString text = input.simplified();
    if (text.isEmpty()) return;
    last_sent = text;
    scroll = 0; // sending (or a command's answer): back to the newest lines
    unseen = 0;
    if (Command(text)) return;
    if (!ChannelOpen(channel)) {
        Notice(Tag(channel) + QStringLiteral(" is not open here."));
        return;
    }
    const QByteArray u = text.toUtf8();
    DuskChatBridge::ToServer(C::Encode(C::Send{channel, next_id++, std::string(u.constData(), u.size())}));
}

// ------------------------------------------------------------------ drawing
void DuskChatOverlay::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::TextAntialiasing);
    QFont font = p.font();
    // the text size follows the picture (as before), not the box: a bigger box shows more lines, not bigger ones
    const int base_h = anchor ? B::DefaultBox(anchor->width(), anchor->height()).h : height();
    font.setPixelSize(std::clamp(base_h / 14, 13, 18));
    font.setBold(true);
    p.setFont(font);
    const QFontMetrics fm(font);
    const int lh = fm.height() + 4;
    const qint64 now = NowMs();
    const int strip = open ? StripHeight() : 0;
    // the player's colours (/chatcolor, /chatbg, /voicecolor); unset = the look it always had
    const OC::Colors& oc = OC::Current();
    const QColor bg_open = Pick(oc.bg, QColor(0, 0, 0, 150));
    QColor bg_closed = bg_open; // the backs of single lines while closed: a little lighter than the open box
    bg_closed.setAlpha(oc.bg.set ? oc.bg.a * 4 / 5 : 120);
    const OC::Rgba voice = OC::VoiceColor();

    if (open) {
        p.setPen(Qt::NoPen);
        p.setBrush(bg_open);
        p.drawRoundedRect(rect(), 6, 6);
        // title strip: drag here to move (or Alt + drag anywhere)
        p.setBrush(QColor(255, 255, 255, 26));
        p.drawRoundedRect(QRect(2, 2, width() - 4, strip - 2), 5, 5);
        QFont small = font;
        small.setBold(false);
        small.setPixelSize(std::max(11, font.pixelSize() - 3));
        p.setFont(small);
        const QFontMetrics sfm(small);
        p.setPen(QColor(200, 200, 200));
        p.drawText(QRect(10, 2, width() - 20, strip - 2), Qt::AlignVCenter | Qt::AlignLeft,
                   sfm.elidedText(QStringLiteral("Chat - drag here to move, corner to resize, wheel / PgUp to scroll"),
                                  Qt::ElideRight, width() - 20));
        p.setFont(font);
        // resize grip, bottom right
        p.setPen(QPen(QColor(220, 220, 220, 170), 1.5));
        for (int i = 0; i < 3; ++i) {
            const int off = 4 + i * 4;
            p.drawLine(QPointF(width() - 3, height() - 3 - off), QPointF(width() - 3 - off, height() - 3));
        }
    }
    // proximity voice: who is talking, along the top edge
    int top = strip;
    if (!talking.empty() || self_talking || mic_latched) {
        QString who;
        auto add = [&](const QString& n) { who += (who.isEmpty() ? QString{} : QStringLiteral("   ")) + QString(QChar(0x25CF)) + QStringLiteral(" ") + n; };
        // toggle talk mode: a latched mic is always shown first, orange, until the next press turns it off
        if (mic_latched) add(QStringLiteral("MIC ON (") + mic_key + QStringLiteral(" = off)"));
        else if (self_talking) add(QStringLiteral("You"));
        for (quint32 tag : talking) {
            QString n = QStringLiteral("?");
            for (const auto& m : roster)
                if (m.tag == tag) n = m.name;
            add(n);
        }
        const QString shown = fm.elidedText(who, Qt::ElideRight, width() - 20);
        p.setPen(Qt::NoPen);
        p.setBrush(bg_closed);
        p.drawRoundedRect(QRect(6, top + 4, fm.horizontalAdvance(shown) + 14, lh), 4, 4);
        p.setPen(mic_latched ? QColor(255, 170, 60) : QColor(voice.r, voice.g, voice.b));
        p.drawText(QRect(13, top + 4, width() - 20, lh), Qt::AlignVCenter | Qt::AlignLeft, shown);
        top += lh + 8;
    }
    // server notice strip (search paused / server update / search back up), amber, for kBannerMs
    if (now < banner_until && !banner.isEmpty()) {
        const QString shown = fm.elidedText(banner, Qt::ElideRight, width() - 24);
        const qreal left = static_cast<qreal>(banner_until - now);
        p.setOpacity(left < kFadeMs ? left / kFadeMs : 1.0);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(120, 80, 0, 215));
        p.drawRoundedRect(QRect(6, top + 4, fm.horizontalAdvance(shown) + 16, lh + 4), 5, 5);
        p.setPen(QColor(255, 225, 140));
        p.drawText(QRect(14, top + 4, width() - 22, lh + 4), Qt::AlignVCenter | Qt::AlignLeft, shown);
        p.setOpacity(1.0);
        top += lh + 12;
    }

    int y = height() - 8;
    if (open) {
        // input line (it leaves the resize grip free)
        const QString prompt = Tag(channel) + QStringLiteral(" ");
        QRect box(6, y - lh, width() - 24, lh);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 255, 255, 40));
        p.drawRoundedRect(box, 4, 4);
        p.setPen(ChannelColor(channel));
        p.drawText(box.adjusted(6, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, prompt);
        p.setPen(Qt::white);
        const int px = 6 + 6 + fm.horizontalAdvance(prompt);
        const QString shown = fm.elidedText(input, Qt::ElideLeft, box.right() - px - 14);
        const bool caret = (now / 500) % 2 == 0;
        p.drawText(QRect(px, box.y(), box.right() - px, lh), Qt::AlignVCenter | Qt::AlignLeft,
                   shown + (caret ? QStringLiteral("_") : QString{}));
        y -= lh + 6;
    }
    const int text_bottom = y; // the scroll bar runs from the strip down to here

    // scrolled up: say so (and how many new lines wait below); End / scrolling down follows the newest again
    if (open && scroll > 0) {
        const int n = std::min(unseen, scroll);
        const QString hint = n > 0 ? QStringLiteral("%1 new message%2 below - End or scroll down")
                                         .arg(n)
                                         .arg(n == 1 ? QString{} : QStringLiteral("s"))
                                   : QStringLiteral("Scrolled up - End = newest");
        const QString shown = fm.elidedText(hint, Qt::ElideRight, width() - 40);
        p.setPen(Qt::NoPen);
        p.setBrush(n > 0 ? QColor(40, 90, 150, 220) : QColor(255, 255, 255, 40));
        p.drawRoundedRect(QRect(6, y - lh, fm.horizontalAdvance(shown) + 14, lh), 4, 4);
        p.setPen(n > 0 ? QColor(200, 230, 255) : QColor(200, 200, 200));
        p.drawText(QRect(13, y - lh, width() - 40, lh), Qt::AlignVCenter | Qt::AlignLeft, shown);
        y -= lh + 4;
    }

    // the lines, newest at the bottom; a line longer than the box wraps onto more rows (head = channel + name in
    // the channel colour, the text in white, own lines slightly dimmer, notices grey)
    const int tw = width() - (open ? 30 : 20); // open: room for the scroll bar
    const int max_rows = open ? 100000 : kShowClosed;
    const int n_lines = static_cast<int>(lines.size());
    const int skip = open ? std::min(scroll, n_lines) : 0;
    int rows_drawn = 0, entries = 0;
    bool full_box = false;
    for (auto it = lines.rbegin() + skip; it != lines.rend() && !full_box; ++it) {
        if (rows_drawn >= max_rows || y - lh < top) break;
        const Line& l = *it;
        qreal alpha = 1.0;
        if (!open) {
            const qint64 age = now - l.at_ms;
            if (age >= kVisibleMs + kFadeMs) break;
            if (age > kVisibleMs) alpha = 1.0 - static_cast<qreal>(age - kVisibleMs) / kFadeMs;
        }
        const QString head = l.notice ? QString{} : Tag(l.channel) + QStringLiteral(" ") + l.name + QStringLiteral(": ");
        const QString full = head + l.text;
        const auto rows = Wrap(fm, full, tw);
        const QColor body = l.notice ? Pick(oc.notice, QColor(190, 190, 190))
                            : l.own  ? Pick(oc.own, QColor(215, 215, 215))
                                     : Pick(oc.text, QColor(Qt::white));
        p.setOpacity(alpha);
        for (int i = static_cast<int>(rows.size()) - 1; i >= 0; --i) {
            if (rows_drawn >= max_rows || y - lh < top) {
                full_box = true;
                break;
            }
            const int start = rows[i].first;
            const QString part = full.mid(start, rows[i].second);
            if (!open) {
                p.setPen(Qt::NoPen);
                p.setBrush(bg_closed);
                p.drawRoundedRect(QRect(6, y - lh, fm.horizontalAdvance(part) + 14, lh), 4, 4);
            }
            int x = 13;
            QString rest = part;
            if (start < head.size()) {
                const QString hp = part.left(static_cast<int>(head.size()) - start);
                p.setPen(ChannelColor(l.channel));
                p.drawText(QRect(x, y - lh, tw, lh), Qt::AlignVCenter | Qt::AlignLeft, hp);
                x += fm.horizontalAdvance(hp);
                rest = part.mid(hp.size());
            }
            if (!rest.isEmpty() && x - 13 < tw) {
                p.setPen(body);
                p.drawText(QRect(x, y - lh, tw - (x - 13), lh), Qt::AlignVCenter | Qt::AlignLeft,
                           fm.elidedText(rest, Qt::ElideRight, tw - (x - 13)));
            }
            y -= lh + 2;
            ++rows_drawn;
        }
        p.setOpacity(1.0);
        ++entries;
    }
    if (open) shown_entries = std::max(1, entries);

    // scroll bar: only when there is more than fits
    if (open && n_lines > 0 && (entries < n_lines || full_box)) {
        const int t0 = strip + 4, t1 = text_bottom - 2;
        const int track = t1 - t0;
        if (track > 20) {
            const int thumb = std::max(12, track * std::max(1, entries) / n_lines);
            const int range = std::max(1, n_lines - std::max(1, entries));
            const int from_bottom = (track - thumb) * std::min(scroll, range) / range;
            const int tx = width() - 10;
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(255, 255, 255, 30));
            p.drawRoundedRect(QRect(tx, t0, 4, track), 2, 2);
            p.setBrush(QColor(255, 255, 255, 150));
            p.drawRoundedRect(QRect(tx, t1 - from_bottom - thumb, 4, thumb), 2, 2);
        }
    }
}
