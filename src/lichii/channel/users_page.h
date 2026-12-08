// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QPointer>
#include <QString>
#include <QWidget>

#include "common/uuid.h"

namespace Service::Account {
class ProfileManager;
}

namespace Channel {

// The console's user profiles, as the Channel home shows them. Each user keeps its own saves.
namespace Users {

// Where a user's picture is kept.
QString AvatarFile(const Common::UUID& uuid);
// The picture games and menus show for a user: its saved image, else the grey default.
QImage Avatar(const Common::UUID& uuid, int size);
// The default picture: a greyed-out head and shoulders on a light grey square.
QImage DefaultAvatar(int size);
// Saves a picture as the user's image (cut to a square, 256 px, JPEG). False when it couldn't.
bool SaveAvatar(const Common::UUID& uuid, const QImage& image);
// Gives every user without an image the default picture, so games show it too.
void EnsureAvatars(Service::Account::ProfileManager& manager);
QString Name(const Service::Account::ProfileManager& manager, const Common::UUID& uuid);
bool SetName(Service::Account::ProfileManager& manager, const Common::UUID& uuid,
             const QString& name);
// "lichiuser-N" with the first N no user has.
QString NextDefaultName(const Service::Account::ProfileManager& manager);

} // namespace Users

// Full-screen page for choosing the current user, adding one, and changing a user's picture and
// name. Opened from the user button at the top left of the Channel home.
class UsersPage final : public QWidget {
    Q_OBJECT

public:
    UsersPage(Service::Account::ProfileManager& manager, QWidget* parent);

    // Users can't be switched, added or changed while a game runs or is suspended.
    void SetEditable(bool editable);

signals:
    // The current user, or a user's picture or name, changed.
    void Changed();
    void Closed();

protected:
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    // Tab is a key like the others here: it never moves the focus to what is behind.
    bool focusNextPrevChild(bool) override {
        return false;
    }
    void leaveEvent(QEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    enum class Action { Picture, RemovePicture, Name, Delete, Birthday, Done, Count };

    int UserCount() const;
    // Cards: one per user, then "Add user" while there's room.
    int CardCount() const;
    bool IsAddCard(int card) const;
    QRectF CardRect(int card) const;
    QRectF ActionRect(int action) const;
    int CardAt(QPoint position) const;
    int ActionAt(QPoint position) const;
    void PressCard(int card);
    void RunAction(int action);
    QString ActionLabel(int action) const;
    bool ActionEnabled(int action) const;
    // The card or button with the focus, as the page's accessible name and description.
    void Announce();
    void ChangePicture();
    // Back to the grey default picture.
    void RemovePicture();
    void ChangeName();
    // The player's birthday (one for everyone, as in Settings), with a month and day picker.
    void ChangeBirthday();
    // Asks first; never the last user.
    void DeleteUser();
    // Shows a picker over this page (keyboard or pictures) and gives it the keys.
    void OpenChild(QWidget* widget);
    void CloseChild();

    Service::Account::ProfileManager& manager;
    bool editable = true;
    int selected = 0; // The card with the focus.
    int action = -1;  // The action button with the focus, or -1 for the cards.
    int hover_card = -1;
    int hover_action = -1;
    QPointer<QWidget> child; // The on-screen keyboard or picture picker, while open.
    QElapsedTimer age; // The press that opened the page doesn't also press a card.
};

} // namespace Channel
