// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>

#include <QPixmap>
#include <QPointer>
#include <QRectF>
#include <QVariantAnimation>
#include <QWidget>

namespace Channel {

// The startup animation: the Lichii logo pops up on its own over the desktop (no window yet),
// shakes, then flies into its place in the Channel header while the window and the home fade in.
// A key, a click or a button skips it.
class Intro final : public QWidget {
    Q_OBJECT

public:
    // `window` is the Lichii window to fade in; `target` gives the header logo's place, in
    // global (screen) coordinates, as it is now.
    Intro(QWidget* window, std::function<QRectF()> target);
    ~Intro() override;

    void Skip();

signals:
    void Finished();

protected:
    void keyPressEvent(QKeyEvent* event) override;
    // Tab is a key like the others here: it never moves the focus to what is behind.
    bool focusNextPrevChild(bool) override {
        return false;
    }
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    void Tick();
    void End();

    QPointer<QWidget> window;
    std::function<QRectF()> target;
    QPixmap logo;
    QVariantAnimation clock;
    bool done = false;
};

} // namespace Channel
