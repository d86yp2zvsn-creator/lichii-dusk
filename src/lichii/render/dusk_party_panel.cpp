// SPDX-License-Identifier: GPL-3.0-or-later
// Party panel - see dusk_party_panel.h. TEMPORARY / NOT RETAIL (original: 2-player Duo via Switch friend invites).
#include "dusk_party_panel.h"

#include <algorithm>

#include <QFontMetrics>
#include <QPainter>

#include "dusk_duo_pick.h"

namespace {
namespace P = DuskParty;
constexpr qint64 kNoteMs = 8000;
constexpr qint64 kFadeMs = 1000;

QString Utf8(const std::string& s) { return QString::fromUtf8(s.data(), static_cast<int>(s.size())); }

QColor StateColor(P::State s) {
    switch (s) {
    case P::State::Hub: return QColor(240, 240, 240);
    case P::State::Searching: return QColor(124, 252, 154);
    case P::State::InMatch: return QColor(142, 201, 255);
    case P::State::Gone: return QColor(150, 150, 150);
    default: return QColor(255, 211, 107); // starting
    }
}
} // namespace

DuskPartyPanel::DuskPartyPanel(QWidget* main_window, QWidget* anchor_) : QWidget(main_window), anchor{anchor_} {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setWindowFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowDoesNotAcceptFocus |
                   Qt::WindowTransparentForInput);
    setFocusPolicy(Qt::NoFocus);
    hide();
}

void DuskPartyPanel::SetStatus(const P::Status& s, qint64 now_ms) {
    const QString n = Utf8(s.note);
    if (!n.isEmpty() && (n != note || s.tag != status.tag)) note_at = now_ms;
    note = n;
    status = s;
    update();
}

void DuskPartyPanel::Tick(qint64 now_ms) {
    now = now_ms;
    const bool note_young = note_at >= 0 && now - note_at < kNoteMs + kFadeMs && !note.isEmpty();
    // a note also shows when not in a party (e.g. "You were removed from the party")
    const bool want = DuskPartyPanelRule::Want(anchor && anchor->isVisible(), InParty(), shown, in_match, match_override, note_young);
    if (!want) {
        if (isVisible()) hide();
        return;
    }
    // DUOPICK (ours, NOT RETAIL): one more row for the console's own Duo pick line when there is one
    const int duo_row = InParty() && !DuskDuoPick::Summary(status).empty() ? 1 : 0;
    const int rows = (InParty() ? 1 + static_cast<int>(status.members.size()) + duo_row : 0) + (note_young ? 1 : 0);
    const int lh = std::clamp(anchor->height() / 30, 15, 22);
    const int w = std::clamp(anchor->width() * 30 / 100, 260, 420);
    const QPoint top_left = anchor->mapToGlobal(QPoint(0, 0));
    const QRect want_rect(top_left.x() + 16, top_left.y() + 16, w, rows * lh + 12);
    if (geometry() != want_rect) setGeometry(want_rect);
    if (!isVisible()) show();
    update();
}

void DuskPartyPanel::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::TextAntialiasing);
    const int lh = std::clamp(anchor ? anchor->height() / 30 : 18, 15, 22);
    QFont font = p.font();
    font.setPixelSize(lh - 4);
    font.setBold(true);
    p.setFont(font);
    const QFontMetrics fm(font);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, 140));
    p.drawRoundedRect(rect(), 6, 6);
    int y = 6;
    const int x = 10, tw = width() - 20;
    if (InParty()) {
        QString lead;
        for (const auto& m : status.members)
            if (m.is_leader) lead = Utf8(m.name);
        const QString head =
            QStringLiteral("Party (%1, %2)").arg(QString::fromLatin1(P::ModeName(status.mode)),
                                                 QString::fromLatin1(P::FillName(status.fill))) +
            (lead.isEmpty() ? QString{} : QStringLiteral(" - leader: ") + lead) +
            (status.you_lead ? QStringLiteral(" (you)") : QString{});
        p.setPen(QColor(255, 211, 107));
        p.drawText(QRect(x, y, tw, lh), Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(head, Qt::ElideRight, tw));
        y += lh;
        // DUOPICK (ours, NOT RETAIL): "Duo: paired with X" / "you picked X" / "X picked you"
        if (const std::string duo = DuskDuoPick::Summary(status); !duo.empty()) {
            p.setPen(QColor(255, 160, 200));
            p.drawText(QRect(x, y, tw, lh), Qt::AlignVCenter | Qt::AlignLeft,
                       fm.elidedText(Utf8(duo), Qt::ElideRight, tw));
            y += lh;
        }
        for (std::size_t i = 0; i < status.members.size(); ++i) {
            const auto& m = status.members[i];
            const std::string mark = DuskDuoPick::Mark(status, i); // DUOPICK: "your duo" / "your pick" / ...
            const QString name = (m.is_leader ? QStringLiteral("* ") : QStringLiteral("  ")) + Utf8(m.name) +
                                 (mark.empty() ? QString{} : QStringLiteral(" [") + Utf8(mark) + QStringLiteral("]"));
            const QString state = QString::fromLatin1(P::StateName(m.state));
            const int sw = fm.horizontalAdvance(state);
            p.setPen(Qt::white);
            p.drawText(QRect(x, y, tw - sw - 8, lh), Qt::AlignVCenter | Qt::AlignLeft,
                       fm.elidedText(name, Qt::ElideRight, tw - sw - 8));
            p.setPen(StateColor(m.state));
            p.drawText(QRect(x, y, tw, lh), Qt::AlignVCenter | Qt::AlignRight, state);
            y += lh;
        }
    }
    if (note_at >= 0 && !note.isEmpty() && now - note_at < kNoteMs + kFadeMs) {
        const qint64 age = now - note_at;
        p.setOpacity(age > kNoteMs ? 1.0 - static_cast<qreal>(age - kNoteMs) / kFadeMs : 1.0);
        p.setPen(QColor(190, 190, 190));
        p.drawText(QRect(x, y, tw, lh), Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(note, Qt::ElideRight, tw));
        p.setOpacity(1.0);
    }
}
