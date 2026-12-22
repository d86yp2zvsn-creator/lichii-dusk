// SPDX-License-Identifier: GPL-3.0-or-later
// Text chat overlay (TEXT_CHAT_PLAN, 2026-11-27; thin client builds only). A frameless see-through window on
// top of the game picture, built like PerformanceOverlay. It never takes focus from the game window: the game
// window's key handler (GRenderWindow::keyPressEvent) offers each key to HandleKey first. Messages go through
// core/arm/dynarmic/dusk_chat_bridge.h to the server; the game never sees any of it (no game patch).
// Base for the party panel / voice strip: placement, fade and the key grab live here.
// While OPEN (owner 2026-11-30) the box takes the MOUSE (never the keyboard focus): wheel = scroll, the top bar (or
// Alt + anywhere) = move, corners / edges = resize; place + size are kept as fractions of the picture in
// user\beta\chatbox.ini (dusk_chatbox_layout.h). Closed it is see-through for the mouse again.
#pragma once

#include <deque>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QWidget>
#include <vector>

#include "dusk_chatbox_layout.h"

class QKeyEvent;
class DuskPartyPanel; // TEMPORARY / NOT RETAIL party panel (dusk_party_panel.h)

class DuskChatOverlay : public QWidget {
    Q_OBJECT

public:
    enum class Key { Pass, Used, Opened };

    // anchor = the widget the game picture is drawn in (the render window)
    DuskChatOverlay(QWidget* main_window, QWidget* anchor);
    ~DuskChatOverlay() override;

    static DuskChatOverlay* Instance(); // the running one (null when no game runs)

    // From the game window's key handler. Pass = give it to the game; Used = swallowed; Opened = swallowed and
    // the box just opened (the caller releases the game's held keys).
    Key HandleKey(QKeyEvent* event);
    bool IsOpen() const { return open; }

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;

private:
    struct Line {
        quint8 channel = 0;
        QString name, text;
        bool own = false, filtered = false, notice = false;
        qint64 at_ms = 0; // local steady time it arrived
    };
    struct Member {
        quint32 tag = 0;
        quint8 channels = 0;
        bool muted = false;
        QString name;
    };

    void Tick();
    void Place();
    void Receive(const std::string& raw);
    void Submit();
    bool Command(const QString& text);
    void PartyCommand(const QString& rest);
    void ColorCommand(const QString& cmd, const QString& rest); // /chatcolor /chatbg /voicecolor (ours)
    void LobbyCommand(const QString& rest); // TEMPORARY / NOT RETAIL // TEMPORARY / NOT RETAIL: /party ... -> PartyCommand 30
    void DuoCommand(const QString& rest);   // DUOPICK (ours, NOT RETAIL): /duo <name> = Duo partner pick
    void Notice(const QString& text);
    void SetOpen(bool on);
    void NextChannel(bool back = false);
    bool ChannelOpen(quint8 ch) const;
    const Member* FindMember(const QString& name) const;
    qint64 NowMs() const;
    void Push(Line l);            // add a line (keeps the view still while scrolled up)
    void ScrollBy(int lines_up);  // + = older, - = newer
    void SetMouse(bool on);       // the box takes mouse input (open) or lets it through (closed)
    void EndDrag();
    void LoadLayout();
    void SaveLayout();
    int StripHeight() const;      // the title strip (drag to move) while open
    QRect AnchorRect() const;     // the game picture, global coordinates

    QWidget* anchor = nullptr;
    QTimer timer;
    std::deque<Line> lines;  // newest last, at most kKeep
    std::vector<Member> roster;
    quint8 open_channels = 0; // bit n = channel n (dusk_chat.h)
    quint8 channel = 2;       // All
    bool open = false;
    bool rules_shown = false;
    bool keep_open = false;   // set by /help: Enter leaves the box open
    QString input, last_sent;
    quint32 next_id = 1;
    int open_key = 0;         // Qt::Key
    bool was_visible = false;
    std::vector<quint32> talking; // proximity voice: roster tags talking now (dusk_chat_bridge.h SetTalking)
    bool self_talking = false;
    bool mic_latched = false; // voice toggle mode: mic latched on (dusk_chat_bridge.h SetMicLatched)
    QString mic_key;
    QString banner;            // the newest Server line (hubchat): a strip on top until banner_until
    qint64 banner_until = 0;
    DuskPartyPanel* party = nullptr; // TEMPORARY / NOT RETAIL: party panel, fed from Receive()
    // scroll / move / resize (owner 2026-11-30)
    int scroll = 0;          // newest lines hidden below the view (0 = follow the newest)
    int unseen = 0;          // lines that arrived while scrolled up
    int shown_entries = 1;   // lines that fitted at the last paint (PageUp / PageDown step)
    int wheel_rest = 0;      // wheel delta below one step
    DuskChatBox::Frac layout; // custom place (set = false: the default place)
    bool mouse_on = false;
    int drag_zone = -1;      // DuskChatBox::Edge bits while dragging, -1 = no drag
    QPoint drag_from;        // global mouse position at the press
    DuskChatBox::Box drag_box; // the box at the press (anchor coordinates)
    QPointer<QWidget> focus_before; // focus at the press, given back after the drag
};
