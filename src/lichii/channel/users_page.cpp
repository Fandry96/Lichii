// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <fmt/format.h>

#include <QApplication>
#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QLocale>
#include <QDir>
#include <QHash>
#include <QFile>
#include <QFileInfo>
#include <QKeyEvent>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QSaveFile>
#include <QtConcurrent/QtConcurrentRun>

#include "common/fs/path_util.h"
#include "common/nextendo.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/hle/service/acc/profile_manager.h"
#include "lichii/channel/canvas.h"
#include "lichii/channel/channel_art.h"
#include "lichii/channel/channel_theme.h"
#include "lichii/channel/motion.h"
#include "lichii/channel/pickers.h"
#include "lichii/channel/sounds.h"
#include "lichii/channel/users_page.h"
#include "lichii/spotlight/theme.h"
#include "qt_common/config/uisettings.h"

namespace Channel {

namespace Users {

namespace {
constexpr int ImageSize = 256;
} // namespace

QString AvatarFile(const Common::UUID& uuid) {
    const auto path =
        Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
        fmt::format("system/save/8000000000000010/su/avators/{}.jpg", uuid.FormattedString());
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

QImage DefaultAvatar(int size) {
    QImage image(size, size, QImage::Format_RGB32);
    image.fill(QColor(0xc9, 0xcc, 0xd1));
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0x95, 0x99, 0xa1));
    const qreal s = size;
    // Head.
    p.drawEllipse(QPointF(s * 0.5, s * 0.38), s * 0.17, s * 0.17);
    // Shoulders and torso, running off the bottom.
    QPainterPath torso;
    torso.addRoundedRect(QRectF(s * 0.2, s * 0.6, s * 0.6, s * 0.55), s * 0.24, s * 0.24);
    p.drawPath(torso);
    return image;
}

namespace {
// Pictures already read and scaled, so the home doesn't read the file every frame.
QHash<QString, QImage>& AvatarCache() {
    static QHash<QString, QImage> cache;
    return cache;
}
} // namespace

QImage Avatar(const Common::UUID& uuid, int size) {
    // The file's time is in the key: Settings > Profiles writes pictures without telling us.
    const QFileInfo file(AvatarFile(uuid));
    const QString key = QStringLiteral("%1:%2:%3")
                            .arg(QString::fromStdString(uuid.FormattedString()))
                            .arg(size)
                            .arg(file.exists() ? file.lastModified().toMSecsSinceEpoch() : 0);
    if (const auto it = AvatarCache().constFind(key); it != AvatarCache().cend()) {
        return *it;
    }
    QImage image(AvatarFile(uuid));
    image = image.isNull()
                ? DefaultAvatar(size)
                : image.scaled(size, size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    if (AvatarCache().size() > 64) {
        AvatarCache().clear();
    }
    AvatarCache().insert(key, image);
    return image;
}

bool SaveAvatar(const Common::UUID& uuid, const QImage& source) {
    if (source.isNull()) {
        return false;
    }
    AvatarCache().clear();
    // The middle square, so faces aren't squashed.
    const int side = std::min(source.width(), source.height());
    const QImage square =
        source.copy((source.width() - side) / 2, (source.height() - side) / 2, side, side)
            .scaled(ImageSize, ImageSize, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
            .convertToFormat(QImage::Format_RGB32);
    const QString path = AvatarFile(uuid);
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
        return false;
    }
    // Written beside the old picture and swapped in only once it is complete.
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && square.save(&file, "JPEG", 100) && file.commit();
}

void EnsureAvatars(Service::Account::ProfileManager& manager) {
    for (std::size_t i = 0; i < manager.GetUserCount(); ++i) {
        if (const auto uuid = manager.GetUser(i); uuid && !QFile::exists(AvatarFile(*uuid))) {
            SaveAvatar(*uuid, DefaultAvatar(ImageSize));
        }
    }
}

QString Name(const Service::Account::ProfileManager& manager, const Common::UUID& uuid) {
    Service::Account::ProfileBase profile{};
    if (!manager.GetProfileBase(uuid, profile)) {
        return {};
    }
    return QString::fromStdString(Common::StringFromFixedZeroTerminatedBuffer(
        reinterpret_cast<const char*>(profile.username.data()), profile.username.size()));
}

bool SetName(Service::Account::ProfileManager& manager, const Common::UUID& uuid,
             const QString& name) {
    Service::Account::ProfileBase profile{};
    if (!manager.GetProfileBase(uuid, profile)) {
        return false;
    }
    // Names hold 32 bytes of UTF-8: drop whole characters until it fits.
    QString fitted = name.trimmed();
    while (fitted.toUtf8().size() > static_cast<qsizetype>(profile.username.size())) {
        fitted.chop(1);
    }
    if (fitted.isEmpty()) {
        return false;
    }
    const Service::Account::ProfileBase before = profile;
    const QByteArray bytes = fitted.toUtf8();
    std::fill(profile.username.begin(), profile.username.end(), u8{0});
    std::copy(bytes.begin(), bytes.end(), profile.username.begin());
    if (!manager.SetProfileBase(uuid, profile)) {
        return false;
    }
    if (!manager.WriteUserSaveFile()) {
        // Not saved: the name stays as it was, rather than changing back at the next start.
        manager.SetProfileBase(uuid, before);
        return false;
    }
    return true;
}

QString NextDefaultName(const Service::Account::ProfileManager& manager) {
    for (int n = 1;; ++n) {
        const QString name = QStringLiteral("lichiuser-%1").arg(n);
        if (!manager.GetUserIndex(name.toStdString())) {
            return name;
        }
    }
}

} // namespace Users

namespace {
constexpr qint64 OpenQuietMs = 400;
}

UsersPage::UsersPage(Service::Account::ProfileManager& manager_, QWidget* parent)
    : QWidget(parent), manager(manager_) {
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    selected = std::clamp(static_cast<int>(Settings::values.current_user.GetValue()), 0,
                          std::max(0, UserCount() - 1));
    age.start();
    Announce();
}

void UsersPage::SetEditable(bool editable_) {
    editable = editable_;
    // An editor of the user's profile open now can't save any more; one waiting on a dialog of
    // its own drops its result when that dialog closes. The birthday is Lichii's own setting,
    // not the profile's: its picker stays.
    if (!editable && child && !qobject_cast<DatePicker*>(child.data()) &&
        QApplication::activeModalWidget() == nullptr) {
        Motion::FadeOutAndDelete(child);
        child = nullptr;
    }
    Announce();
    update();
}

int UsersPage::UserCount() const {
    return static_cast<int>(manager.GetUserCount());
}

int UsersPage::CardCount() const {
    const int users = UserCount();
    return users < static_cast<int>(Service::Account::MAX_USERS) ? users + 1 : users;
}

bool UsersPage::IsAddCard(int card) const {
    return card >= UserCount();
}

QRectF UsersPage::CardRect(int card) const {
    const int count = std::max(1, CardCount());
    const qreal gap = 22;
    const qreal size = std::clamp((Canvas::Width(this) - 96.0 - gap * (count - 1)) / count, 90.0, 170.0);
    const qreal total = size * count + gap * (count - 1);
    const qreal top = std::max(130.0, Canvas::Height(this) * 0.32);
    return QRectF((Canvas::Width(this) - total) / 2 + card * (size + gap), top, size, size + 44);
}

QRectF UsersPage::ActionRect(int index) const {
    const int count = static_cast<int>(Action::Count);
    const qreal gap = 16;
    const qreal w = std::clamp((Canvas::Width(this) - 64.0 - gap * (count - 1)) / count, 120.0, 250.0);
    const qreal h = 60;
    const qreal total = w * count + gap * (count - 1);
    const QRectF card = CardRect(0);
    const qreal y = std::min(card.bottom() + 70, Canvas::Height(this) - h - 48);
    return QRectF((Canvas::Width(this) - total) / 2 + index * (w + gap), y, w, h);
}

int UsersPage::CardAt(QPoint position) const {
    for (int i = 0; i < CardCount(); ++i) {
        if (CardRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

int UsersPage::ActionAt(QPoint position) const {
    for (int i = 0; i < static_cast<int>(Action::Count); ++i) {
        if (ActionRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

void UsersPage::PressCard(int card) {
    if (card < 0 || card >= CardCount()) {
        return;
    }
    selected = card;
    if (!editable) {
        Announce();
        update();
        return;
    }
    Sounds::Click();
    if (IsAddCard(card)) {
        const auto uuid = Common::UUID::MakeRandom();
        // Only a user that is saved is added: one that would be gone after a restart isn't.
        if (!manager.CreateNewUserAndSave(uuid, Users::NextDefaultName(manager).toStdString())) {
            Announce();
            update();
            return;
        }
        Users::SaveAvatar(uuid, Users::DefaultAvatar(256));
        if (const auto index = manager.GetUserIndex(uuid)) {
            selected = static_cast<int>(*index);
        }
    }
    // Pressing a user makes it the one games and menus use, and the one open on the console.
    const auto previous = manager.GetUser(Settings::values.current_user.GetValue());
    Settings::values.current_user = selected;
    if (const auto chosen = manager.GetUser(static_cast<std::size_t>(selected))) {
        if (previous && *previous != *chosen) {
            manager.CloseUser(*previous);
        }
        manager.OpenUser(*chosen);
    }
    emit Changed();
    Announce();
    update();
}

void UsersPage::RunAction(int index) {
    switch (static_cast<Action>(index)) {
    case Action::Picture:
        ChangePicture();
        break;
    case Action::RemovePicture:
        RemovePicture();
        break;
    case Action::Name:
        ChangeName();
        break;
    case Action::Delete:
        DeleteUser();
        break;
    case Action::Birthday:
        ChangeBirthday();
        break;
    case Action::Done:
        Sounds::Click();
        emit Closed();
        break;
    case Action::Count:
        break;
    }
}

void UsersPage::ChangePicture() {
    if (!editable || IsAddCard(selected)) {
        return;
    }
    const auto uuid = manager.GetUser(static_cast<std::size_t>(selected));
    if (!uuid) {
        return;
    }
    // A grid of the user's pictures, so a controller can pick one; it also opens the browser.
    auto* picker = new PicturePicker(this);
    connect(picker, &PicturePicker::Cancelled, this, &UsersPage::CloseChild);
    connect(picker, &PicturePicker::Chosen, this, [this, uuid = *uuid](const QString& path) {
        if (!editable) {
            CloseChild();
            return;
        }
        if (!Art::ConfirmLarge(this, path)) {
            return;
        }
        if (!editable) {
            CloseChild(); // Read-only since it asked.
            return;
        }
        const QImage image = Art::Load(path, QSize(1024, 1024));
        if (image.isNull() || !Users::SaveAvatar(uuid, image)) {
            QMessageBox::warning(this, tr("Picture not changed"),
                                 tr("That picture couldn't be read or saved."));
            return;
        }
        CloseChild();
        emit Changed();
    });
    OpenChild(picker);
}

void UsersPage::OpenChild(QWidget* widget) {
    CloseChild();
    child = widget;
    widget->setGeometry(rect());
    widget->show();
    widget->raise();
    widget->setFocus();
    Motion::FadeIn(widget);
}

void UsersPage::CloseChild() {
    if (child) {
        Motion::FadeOutAndDelete(child);
        child = nullptr;
    }
    setFocus();
    Announce();
    update();
}

void UsersPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    if (child) {
        child->setGeometry(rect());
    }
}

void UsersPage::RemovePicture() {
    if (!editable || IsAddCard(selected)) {
        return;
    }
    const auto uuid = manager.GetUser(static_cast<std::size_t>(selected));
    if (!uuid) {
        return;
    }
    if (Users::SaveAvatar(*uuid, Users::DefaultAvatar(256))) {
        emit Changed();
    }
    update();
}

void UsersPage::ChangeName() {
    if (!editable || IsAddCard(selected)) {
        return;
    }
    const auto uuid = manager.GetUser(static_cast<std::size_t>(selected));
    if (!uuid) {
        return;
    }
    // An on-screen keyboard, so a controller can type the name. Names hold 32 bytes of UTF-8.
    auto* entry = new TextEntry(tr("User name"), Users::Name(manager, *uuid), 32, this);
    connect(entry, &TextEntry::Cancelled, this, &UsersPage::CloseChild);
    connect(entry, &TextEntry::Accepted, this, [this, uuid = *uuid](const QString& name) {
        if (!editable) {
            CloseChild();
            return;
        }
        if (!Users::SetName(manager, uuid, name)) {
            // The keyboard stays open with the name, to try again or cancel.
            QMessageBox::warning(this, tr("Name not changed"),
                                 tr("The user list couldn't be saved, so the name stays as it "
                                    "was."));
            return;
        }
        CloseChild();
        emit Changed();
    });
    OpenChild(entry);
}

void UsersPage::ChangeBirthday() {
    const QDate saved = QDate::fromString(
        QStringLiteral("2000-") +
            QString::fromStdString(UISettings::values.channel_birthday.GetValue()),
        QStringLiteral("yyyy-MM-dd"));
    // With no birthday set the picker starts at today.
    const QDate shown = saved.isValid() ? saved : QDate::currentDate();
    auto* picker = new DatePicker(tr("Birthday"), shown.month(), shown.day(), this);
    connect(picker, &DatePicker::Cancelled, this, &UsersPage::CloseChild);
    connect(picker, &DatePicker::Accepted, this, [this](int month, int day) {
        UISettings::values.channel_birthday.SetValue(
            QStringLiteral("%1-%2")
                .arg(month, 2, 10, QLatin1Char('0'))
                .arg(day, 2, 10, QLatin1Char('0'))
                .toStdString());
        CloseChild();
        emit Changed();
    });
    OpenChild(picker);
}

void UsersPage::DeleteUser() {
    if (!editable || IsAddCard(selected) || UserCount() <= 1) {
        return;
    }
    const auto uuid = manager.GetUser(static_cast<std::size_t>(selected));
    if (!uuid) {
        return;
    }
    QMessageBox box(QMessageBox::Warning, tr("Delete user"),
                    tr("Delete %1?").arg(Users::Name(manager, *uuid)), QMessageBox::NoButton, this);
    box.setInformativeText(
        tr("The user and their picture are removed. Their game saves stay on this PC."));
    QPushButton* remove = box.addButton(tr("Delete user"), QMessageBox::DestructiveRole);
    QPushButton* cancel = box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(cancel);
    box.setEscapeButton(cancel);
    box.exec();
    if (box.clickedButton() != remove || !editable) {
        return; // Also when the page became read-only while it asked.
    }
    // As Settings > Profiles deletes a profile: sign it out of Nextendo, then remove it.
    const auto account = Common::Nextendo::LoadAccount(*uuid);
    const int index = selected;
    // Deleted only once profiles.dat holds the deletion. If it can't be saved, the users in
    // memory, the sign-in and the picture all stay as they were.
    if (!manager.RemoveProfileAndSave(static_cast<std::size_t>(index))) {
        QMessageBox::warning(this, tr("User not deleted"),
                             tr("The user list couldn't be saved, so the user was kept."));
        return;
    }
    if (account && !account->refresh_token.empty()) {
        void(QtConcurrent::run([client_id = Settings::values.nextendo_client_id.GetValue(),
                                token = account->refresh_token] {
            Common::Nextendo::RevokeToken(client_id, token);
        }));
    }
    // The current user stays the same person when one before it goes. Set before the reset,
    // which opens the current user.
    const int current = static_cast<int>(Settings::values.current_user.GetValue());
    if (current == index) {
        Settings::values.current_user = 0;
    } else if (current > index) {
        Settings::values.current_user = current - 1;
    }
    manager.ResetUserSaveFile();
    QFile::remove(Users::AvatarFile(*uuid));
    selected = std::clamp(selected, 0, std::max(0, UserCount() - 1));
    action = -1;
    emit Changed();
    Announce();
    update();
}

bool UsersPage::event(QEvent* event) {
    // Escape closes this page rather than leaving full screen.
    if (event->type() == QEvent::ShortcutOverride &&
        static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    return QWidget::event(event);
}

void UsersPage::keyPressEvent(QKeyEvent* event) {
    // Controller keys reach this page; a picker over it takes them.
    // (A key the picker ignores comes back here: don't send it round again.)
    static bool forwarding = false;
    if (child) {
        if (!forwarding) {
            forwarding = true;
            QCoreApplication::sendEvent(child, event);
            forwarding = false;
        }
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_Tab || event->key() == Qt::Key_Backtab) {
        event->accept(); // Taken here, so it never reaches what is behind and moves the focus.
        return;
    }
    const int count = static_cast<int>(Action::Count);
    const bool activate = event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter ||
                          event->key() == Qt::Key_Space;
    // The press that opened this page, and a held key's repeat (one press, one action).
    if (activate && (event->isAutoRepeat() || age.elapsed() < OpenQuietMs)) {
        event->accept();
        return;
    }
    const int before = selected * 8 + action;
    switch (event->key()) {
    case Qt::Key_Left:
        if (action >= 0) {
            action = std::max(0, action - 1);
        } else {
            selected = std::max(0, selected - 1);
        }
        break;
    case Qt::Key_Right:
        if (action >= 0) {
            action = std::min(count - 1, action + 1);
        } else {
            selected = std::min(CardCount() - 1, selected + 1);
        }
        break;
    case Qt::Key_Up:
        action = -1;
        break;
    case Qt::Key_Down:
        action = std::max(action, 0);
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        if (action >= 0) {
            RunAction(action);
        } else {
            PressCard(selected);
        }
        break;
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        // A held key's repeat backs out of nothing: the press itself may have closed a layer.
        if (!event->isAutoRepeat()) {
            Sounds::Click();
            emit Closed();
        }
        event->accept();
        return;
    default:
        QWidget::keyPressEvent(event);
        return;
    }
    if (selected * 8 + action != before) {
        Sounds::Hover();
        Announce();
    }
    event->accept();
    update();
}

void UsersPage::leaveEvent(QEvent*) {
    hover_card = -1;
    hover_action = -1;
    update();
}

void UsersPage::mouseMoveEvent(QMouseEvent* event) {
    const QPoint pos = Canvas::Map(this, event->position());
    hover_card = CardAt(pos);
    hover_action = ActionAt(pos);
    // The focus follows the mouse or pointer, so the controller's A presses what it points at.
    if (hover_card >= 0 || hover_action >= 0) {
        const int before = selected * 8 + action;
        if (hover_card >= 0) {
            selected = hover_card;
            action = -1;
        } else {
            action = hover_action;
        }
        if (selected * 8 + action != before) {
            Sounds::Hover();
            Announce();
        }
    }
    setCursor(hover_card >= 0 || hover_action >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
}

void UsersPage::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton || age.elapsed() < OpenQuietMs) {
        return;
    }
    const QPoint pos = Canvas::Map(this, event->position());
    if (const int card = CardAt(pos); card >= 0) {
        action = -1;
        PressCard(card);
    } else if (const int index = ActionAt(pos); index >= 0) {
        action = index;
        // Named before it runs: one that does nothing (read-only, say) leaves the focus here.
        Announce();
        RunAction(index);
    }
    update();
}

void UsersPage::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    Art::PaintBackdrop(p, Canvas::Rect(this));

    p.setPen(Theme::Ink());
    p.setFont(Theme::Font(28, 750));
    p.drawText(QRectF(0, 28, Canvas::Width(this), 40), Qt::AlignCenter, tr("Users"));
    p.setPen(Theme::InkSoft());
    p.setFont(Theme::Font(14, 550));
    p.drawText(QRectF(0, 68, Canvas::Width(this), 24), Qt::AlignCenter,
               editable ? tr("Pick the user to play as. Each user keeps its own saves.")
                        : tr("Close the game to switch or change users."));

    const int current = static_cast<int>(Settings::values.current_user.GetValue());
    const QColor focus_color = Theme::Focus();
    for (int i = 0; i < CardCount(); ++i) {
        const QRectF card = CardRect(i);
        const QRectF picture(card.left(), card.top(), card.width(), card.width());
        const bool focus = action < 0 && i == selected;
        const bool hovered = !focus && i == hover_card;
        QPainterPath circle;
        circle.addEllipse(picture);
        if (IsAddCard(i)) {
            Theme::PaintGlass(p, picture, picture.width() / 2, Theme::Glass(),
                              Theme::GlassEdge(), 1.5);
            p.setPen(QPen(editable ? Theme::Ink() : Theme::InkSoft(), 5, Qt::SolidLine,
                          Qt::RoundCap));
            const QPointF c = picture.center();
            const qreal arm = picture.width() * 0.16;
            p.drawLine(QPointF(c.x() - arm, c.y()), QPointF(c.x() + arm, c.y()));
            p.drawLine(QPointF(c.x(), c.y() - arm), QPointF(c.x(), c.y() + arm));
        } else if (const auto uuid = manager.GetUser(static_cast<std::size_t>(i))) {
            const int px = static_cast<int>(picture.width() * (devicePixelRatioF() * Canvas::Scale(this)));
            QImage image = Users::Avatar(*uuid, px);
            image.setDevicePixelRatio((devicePixelRatioF() * Canvas::Scale(this)));
            p.save();
            p.setClipPath(circle);
            p.drawImage(picture, image);
            p.restore();
        }
        // Current user: a solid ring; focus: the focus colour around it.
        if (!IsAddCard(i) && i == current) {
            p.setPen(QPen(Theme::Ink(), 3));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(picture.adjusted(1.5, 1.5, -1.5, -1.5));
        }
        if (focus || hovered) {
            QColor edge = focus_color;
            if (hovered) {
                edge.setAlpha(140);
            }
            p.setPen(QPen(edge, focus ? 5 : 3));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(picture.adjusted(-7, -7, 7, 7));
        }
        p.setPen(i == current && !IsAddCard(i) ? Theme::Ink() : Theme::InkSoft());
        p.setFont(Theme::Font(15, i == current ? 750 : 600));
        QString label = tr("Add user");
        if (!IsAddCard(i)) {
            if (const auto uuid = manager.GetUser(static_cast<std::size_t>(i))) {
                label = Users::Name(manager, *uuid);
            }
        }
        const QRectF text(card.left() - 10, picture.bottom() + 10, card.width() + 20, 26);
        p.drawText(text, Qt::AlignCenter,
                   p.fontMetrics().elidedText(label, Qt::ElideRight,
                                              static_cast<int>(text.width())));
    }

    // The options below act on the user with the focus.
    for (int i = 0; i < static_cast<int>(Action::Count); ++i) {
        const QRectF r = ActionRect(i);
        const bool focus = i == action;
        const bool hovered = !focus && i == hover_action;
        const bool enabled = ActionEnabled(i);
        QColor edge = focus ? focus_color : Theme::GlassEdge();
        if (hovered) {
            edge = focus_color;
            edge.setAlpha(140);
        }
        Theme::PaintGlass(p, r, r.height() / 2, Theme::Glass(), edge,
                          focus ? 4.0 : hovered ? 2.5 : 1.5);
        const QString label = ActionLabel(i);
        p.setPen(enabled ? Theme::Ink() : Theme::InkSoft());
        p.setFont(Theme::Font(16, 700));
        p.drawText(r, Qt::AlignCenter,
                   p.fontMetrics().elidedText(label, Qt::ElideRight,
                                              static_cast<int>(r.width() - 20)));
    }
}

QString UsersPage::ActionLabel(int index) const {
    const auto kind = static_cast<Action>(index);
    if (kind == Action::Picture) {
        return tr("Change picture");
    }
    if (kind == Action::RemovePicture) {
        return tr("Remove picture");
    }
    if (kind == Action::Name) {
        return tr("Change name");
    }
    if (kind == Action::Delete) {
        return tr("Delete user");
    }
    if (kind == Action::Birthday) {
        const QDate day = QDate::fromString(
            QStringLiteral("2000-") +
                QString::fromStdString(UISettings::values.channel_birthday.GetValue()),
            QStringLiteral("yyyy-MM-dd"));
        return day.isValid() ? tr("Birthday: %1").arg(QLocale().toString(day, QStringLiteral("d MMM")))
                             : tr("Birthday");
    }
    return kind == Action::Done ? tr("Done") : QString{};
}

bool UsersPage::ActionEnabled(int index) const {
    const auto kind = static_cast<Action>(index);
    // The buttons act on the user with the focus; Birthday and Done always work.
    return kind == Action::Done || kind == Action::Birthday ||
           (editable && !IsAddCard(selected) && (kind != Action::Delete || UserCount() > 1));
}

void UsersPage::Announce() {
    QString focus;
    if (action >= 0) {
        focus = tr("%1, button %2 of %3")
                    .arg(ActionLabel(action))
                    .arg(action + 1)
                    .arg(static_cast<int>(Action::Count));
        if (!ActionEnabled(action)) {
            focus = tr("%1, unavailable").arg(focus);
        }
    } else if (IsAddCard(selected)) {
        focus = tr("Add user");
    } else if (const auto uuid = manager.GetUser(static_cast<std::size_t>(selected))) {
        focus = tr("%1, user %2 of %3")
                    .arg(Users::Name(manager, *uuid))
                    .arg(selected + 1)
                    .arg(UserCount());
        if (selected == static_cast<int>(Settings::values.current_user.GetValue())) {
            focus = tr("%1, playing now").arg(focus);
        }
    }
    setAccessibleName(tr("Users: %1").arg(focus));
    setAccessibleDescription(
        editable ? tr("Left and right move between users or buttons, down goes to the buttons and "
                      "up back to the users, Enter presses.")
                 : tr("Close the game to switch or change users."));
}

} // namespace Channel
