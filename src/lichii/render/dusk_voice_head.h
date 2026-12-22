// SPDX-License-Identifier: GPL-3.0-or-later
// Voice icon over the speaker's head (owner 2026-11-30; OUR feature, NOT RETAIL: the original game had no voice
// chat; thin client builds only). A frameless see-through window over the game picture, built like the chat
// overlay: it never takes focus or mouse input. While a player is heard, a small speaker icon is drawn next to
// that player's head (beside the game's HP bar) in the "speaking" colour (/voicecolor, dusk_overlay_colors.h).
// The game is only READ (camera + characters, core/arm/dynarmic/dusk_voice_head.h); nothing is written to it.
// Chat commands (local, never sent): /voicehead [on|off|height <m>|side <px>|size <px>|range <m>|reset];
// saved in user\beta\voicehead.ini. Start value: EDEN_NX2_DUSK_VOICEHEAD=0 = off (default on).
#pragma once

#include <QTimer>
#include <QWidget>
#include <vector>

class GRenderWindow;

class DuskVoiceHeadOverlay : public QWidget {
    Q_OBJECT

public:
    DuskVoiceHeadOverlay(QWidget* main_window, GRenderWindow* anchor);
    ~DuskVoiceHeadOverlay() override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    struct Drawn {
        float x = 0, y = 0; // icon centre in this widget
    };
    void Tick();
    QRect PictureRect() const; // the game picture, global coordinates

    GRenderWindow* anchor = nullptr;
    QTimer timer;
    std::vector<Drawn> drawn;
    float icon_px = 22;
};
