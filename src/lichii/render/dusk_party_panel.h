// SPDX-License-Identifier: GPL-3.0-or-later
// Party panel (PARTY_LOBBIES_PLAN, 2026-11-27; thin client builds only). TEMPORARY / NOT RETAIL: the original
// Network Test had only 2-player Duo parties made through Switch friend invites; parties of up to 8 through a
// lobby code are ours. A small frameless see-through box at the top left of the game picture: the leader's
// choices, the members and their state, and the last answer to this console's own /party command. Owned and fed
// by DuskChatOverlay (dusk_chat_overlay.cpp: PartyStatus 133 in, /party commands -> PartyCommand 30 out). Never
// takes focus, never touches the game.
#pragma once

#include <QString>
#include <QWidget>
#include <vector>

#include "core/arm/dynarmic/dusk_party.h"
#include "dusk_party_panel_rule.h"

class DuskPartyPanel : public QWidget {
    Q_OBJECT

public:
    DuskPartyPanel(QWidget* main_window, QWidget* anchor);

    void SetStatus(const DuskParty::Status& status, qint64 now_ms);
    // owner 2026-11-27: the panel disappears when the console enters a match and comes back in the hub. In a
    // match `/party` shows / hides it for that match only.
    void Toggle() {
        if (in_match) match_override = !match_override;
        else shown = !shown;
    }
    bool Shown() const { return in_match ? match_override : shown; }
    void SetInMatch(bool m) {
        if (m != in_match) match_override = false;
        in_match = m;
    }
    bool InMatch() const { return in_match; }

    bool InParty() const { return !status.tag.empty(); }
    bool YouLead() const { return status.you_lead != 0; }
    const DuskParty::Status& Current() const { return status; }
    // from the chat overlay's timer: place / show / hide
    void Tick(qint64 now_ms);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    QWidget* anchor = nullptr;
    DuskParty::Status status;
    QString note;
    qint64 note_at = -1; // when the note last changed (it shows for kNoteMs)
    qint64 now = 0;
    bool shown = true; // `/party` alone toggles it (in the hub)
    bool in_match = false;        // the chat roster has the match channels (All / Team) open
    bool match_override = false;  // `/party` typed during this match: show it anyway
};
