// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vector>

#include <QElapsedTimer>
#include <QImage>
#include <QString>
#include <QStringList>
#include <QWidget>

namespace Channel {

// Full-page on-screen keyboard, so a name can be typed with a controller. A physical keyboard
// types into it too. B (Escape) cancels.
class TextEntry final : public QWidget {
    Q_OBJECT

public:
    TextEntry(const QString& title, const QString& text, int max_bytes, QWidget* parent);

signals:
    void Accepted(const QString& text);
    void Cancelled();

protected:
    bool event(QEvent* event) override;
    void inputMethodEvent(QInputMethodEvent* event) override;
    QVariant inputMethodQuery(Qt::InputMethodQuery query) const override;
    void keyPressEvent(QKeyEvent* event) override;
    // Tab is a key like the others here: it never moves the focus to what is behind.
    bool focusNextPrevChild(bool) override {
        return false;
    }
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    enum Special { Shift = -1, Space = -2, Back = -3, Done = -4 };

    int RowCount() const;
    int ColumnCount(int row) const;
    QRectF KeyRect(int row, int column) const;
    // A letter key's character, or a Special for the bottom row.
    int KeyAt(int row, int column) const;
    bool Hit(QPoint position, int& row, int& column) const;
    void Press(int row, int column);
    void Insert(const QString& characters);

    QString title;
    QString text;
    QString preedit; // What an input method is composing, shown but not yet part of `text`.
    QRectF caret_rect; // Where the caret was painted, in canvas units.
    int max_bytes;
    bool shift = false;
    int row = 1;
    int column = 0;
    int hover_row = -1;
    int hover_column = -1;
    QElapsedTimer age;
};

// Full-page grid of the pictures in the user's Pictures, Desktop and Downloads folders, so a
// picture can be chosen with a controller. Its first card opens the file browser.
class PicturePicker final : public QWidget {
    Q_OBJECT

public:
    explicit PicturePicker(QWidget* parent);

signals:
    void Chosen(const QString& path);
    void Cancelled();

protected:
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    // Tab is a key like the others here: it never moves the focus to what is behind.
    bool focusNextPrevChild(bool) override {
        return false;
    }
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;

private:
    struct Thumb {
        QString path;
        QImage image;
    };

    int Columns() const;
    int CardCount() const;
    QRectF CardRect(int card) const;
    QRectF ViewArea() const;
    int CardAt(QPoint position) const;
    void Press(int card);
    void KeepVisible();

    std::vector<Thumb> thumbs;
    bool loading = true;
    int selected = 0;
    int hover = -1;
    qreal scroll = 0;
    QElapsedTimer age;
};

// Full-page month and day chooser, for the birthday. Left and right pick the month, the day or
// OK; up and down change the value; A saves and B cancels. The mouse uses the arrows and wheel.
class DatePicker final : public QWidget {
    Q_OBJECT

public:
    DatePicker(const QString& title, int month, int day, QWidget* parent);

signals:
    void Accepted(int month, int day);
    void Cancelled();

protected:
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    // Tab is a key like the others here: it never moves the focus to what is behind.
    bool focusNextPrevChild(bool) override {
        return false;
    }
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;

private:
    enum Part { Month, Day, Ok, PartCount };

    QRectF PartRect(int part) const;
    // The arrow above (`up`) or below the month or day.
    QRectF ArrowRect(int part, bool up) const;
    // The part under `position`; `arrow` is +1 or -1 on an arrow, else 0.
    int PartAt(QPoint position, int& arrow) const;
    void Step(int part, int delta);
    void Accept();

    QString title;
    int month;
    int day;
    int focus = Month;
    int hover = -1;
    int hover_arrow = 0;
    QElapsedTimer age;
};

} // namespace Channel
