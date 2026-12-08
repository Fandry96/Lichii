// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QImageReader>
#include <QInputMethod>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QStandardPaths>
#include <QWheelEvent>
#include <QTextBoundaryFinder>
#include <QtConcurrent/QtConcurrentRun>

#include "lichii/channel/canvas.h"
#include "lichii/channel/channel_art.h"
#include "lichii/channel/channel_theme.h"
#include "lichii/channel/pickers.h"
#include "lichii/channel/sounds.h"
#include "lichii/spotlight/theme.h"

namespace Channel {

namespace {

constexpr qint64 OpenQuietMs = 350;

// The letter rows; the bottom row is Shift, Space, Back and Done.
constexpr std::array<const char*, 4> Rows{"1234567890", "qwertyuiop", "asdfghjkl-",
                                          "zxcvbnm_.!"};
constexpr int BottomKeys = 4;
constexpr qreal KeySize = 96;
constexpr qreal KeyGap = 12;

// Removes the last character as people see it: a whole emoji, with its skin tone or joined
// parts, as well as a plain letter.
void ChopCharacter(QString& text) {
    if (text.isEmpty()) {
        return;
    }
    QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, text);
    finder.toEnd();
    const qsizetype start = finder.toPreviousBoundary();
    text.truncate(start >= 0 ? start : text.size() - 1);
}

bool IsActivate(int key) {
    return key == Qt::Key_Return || key == Qt::Key_Enter;
}

} // namespace

TextEntry::TextEntry(const QString& title_, const QString& text_, int max_bytes_,
                     QWidget* parent)
    : QWidget(parent), title(title_), text(text_), max_bytes(max_bytes_) {
    setAttribute(Qt::WA_OpaquePaintEvent);
    // Names in scripts typed through an input method (Japanese, Chinese, Korean) arrive as
    // committed text, not key presses.
    setAttribute(Qt::WA_InputMethodEnabled);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    age.start();
}

int TextEntry::RowCount() const {
    return static_cast<int>(Rows.size()) + 1;
}

int TextEntry::ColumnCount(int r) const {
    return r < static_cast<int>(Rows.size()) ? 10 : BottomKeys;
}

QRectF TextEntry::KeyRect(int r, int c) const {
    const qreal total = 10 * KeySize + 9 * KeyGap;
    const qreal left = (Canvas::Width(this) - total) / 2;
    const qreal top = std::max(330.0, Canvas::Height(this) / 2 - 150);
    const qreal y = top + r * (KeySize + KeyGap);
    if (r < static_cast<int>(Rows.size())) {
        return QRectF(left + c * (KeySize + KeyGap), y, KeySize, KeySize);
    }
    // Shift and Back two keys wide, Space four, Done two.
    static constexpr std::array<int, BottomKeys> spans{2, 4, 2, 2};
    int start = 0;
    for (int i = 0; i < c; ++i) {
        start += spans[i];
    }
    return QRectF(left + start * (KeySize + KeyGap), y,
                  spans[c] * KeySize + (spans[c] - 1) * KeyGap, KeySize);
}

int TextEntry::KeyAt(int r, int c) const {
    if (r < static_cast<int>(Rows.size())) {
        const QChar ch = QLatin1Char(Rows[r][c]);
        return (shift ? ch.toUpper() : ch).unicode();
    }
    static constexpr std::array<int, BottomKeys> keys{Shift, Space, Back, Done};
    return keys[c];
}

bool TextEntry::Hit(QPoint position, int& r, int& c) const {
    for (int i = 0; i < RowCount(); ++i) {
        for (int j = 0; j < ColumnCount(i); ++j) {
            if (KeyRect(i, j).contains(position)) {
                r = i;
                c = j;
                return true;
            }
        }
    }
    return false;
}

void TextEntry::Insert(const QString& characters) {
    const QString longer = text + characters;
    if (longer.toUtf8().size() <= max_bytes) {
        text = longer;
    }
}

void TextEntry::inputMethodEvent(QInputMethodEvent* event) {
    // The commit may replace text before the caret (the end) as well as add to it.
    QString result = text;
    if (event->replacementLength() > 0 || event->replacementStart() != 0) {
        const qsizetype start =
            std::clamp<qsizetype>(text.size() + event->replacementStart(), 0, text.size());
        const qsizetype length =
            std::clamp<qsizetype>(event->replacementLength(), 0, text.size() - start);
        result.replace(start, length, event->commitString());
    } else {
        result += event->commitString();
    }
    if (result.toUtf8().size() <= max_bytes) {
        text = result;
    }
    preedit = event->preeditString();
    update();
    event->accept();
}

QVariant TextEntry::inputMethodQuery(Qt::InputMethodQuery query) const {
    if (query == Qt::ImEnabled) {
        return true;
    }
    if (query == Qt::ImSurroundingText) {
        return text;
    }
    if (query == Qt::ImCursorPosition || query == Qt::ImAnchorPosition) {
        return static_cast<int>(text.size());
    }
    if (query == Qt::ImCursorRectangle) {
        // The input method's candidate list opens by the caret.
        return QRectF(Canvas::ToReal(this, caret_rect));
    }
    return QWidget::inputMethodQuery(query);
}

void TextEntry::Press(int r, int c) {
    Sounds::Click();
    switch (const int key = KeyAt(r, c)) {
    case Shift:
        shift = !shift;
        break;
    case Space:
        Insert(QStringLiteral(" "));
        break;
    case Back:
        ChopCharacter(text);
        break;
    case Done:
        if (!preedit.isEmpty()) {
            // What an input method is still composing becomes part of the text first.
            QGuiApplication::inputMethod()->commit();
            if (!preedit.isEmpty()) {
                return; // Still composing: the name is taken once that ends.
            }
        }
        if (!text.trimmed().isEmpty()) {
            emit Accepted(text.trimmed());
        }
        return;
    default:
        Insert(QString(QChar(key)));
        break;
    }
    update();
}

bool TextEntry::event(QEvent* event) {
    if (event->type() == QEvent::ShortcutOverride &&
        static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    return QWidget::event(event);
}

void TextEntry::keyPressEvent(QKeyEvent* event) {
    // The press that opened this, and a held key's repeat (one press, one action).
    if (IsActivate(event->key()) && (event->isAutoRepeat() || age.elapsed() < OpenQuietMs)) {
        event->accept();
        return;
    }
    const int before_row = row;
    const int before_column = column;
    // Moving between the letter rows and the wider bottom row keeps the position across.
    auto move_row = [this](int to) {
        const qreal x = KeyRect(row, column).center().x();
        row = std::clamp(to, 0, RowCount() - 1);
        int best = 0;
        qreal best_distance = 1e9;
        for (int c = 0; c < ColumnCount(row); ++c) {
            const qreal distance = std::abs(KeyRect(row, c).center().x() - x);
            if (distance < best_distance) {
                best_distance = distance;
                best = c;
            }
        }
        column = best;
    };
    switch (event->key()) {
    case Qt::Key_Left:
        column = (column + ColumnCount(row) - 1) % ColumnCount(row);
        break;
    case Qt::Key_Right:
        column = (column + 1) % ColumnCount(row);
        break;
    case Qt::Key_Up:
        move_row(row - 1);
        break;
    case Qt::Key_Down:
        move_row(row + 1);
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
        Press(row, column);
        event->accept();
        return;
    case Qt::Key_Backspace:
        ChopCharacter(text);
        break;
    case Qt::Key_Escape:
        // A held key's repeat backs out of nothing: the press itself may have closed a layer.
        if (!event->isAutoRepeat()) {
            Sounds::Click();
            emit Cancelled();
        }
        event->accept();
        return;
    default:
        if (const QString typed = event->text(); !typed.isEmpty() && typed.at(0).isPrint()) {
            Insert(typed);
            break;
        }
        QWidget::keyPressEvent(event);
        return;
    }
    if (row != before_row || column != before_column) {
        Sounds::Hover();
    }
    event->accept();
    update();
}

void TextEntry::mouseMoveEvent(QMouseEvent* event) {
    int r = -1;
    int c = -1;
    Hit(Canvas::Map(this, event->position()), r, c);
    hover_row = r;
    hover_column = c;
    if (r >= 0 && (r != row || c != column)) {
        // The focus follows the mouse or pointer, so the controller's A presses that key.
        row = r;
        column = c;
        Sounds::Hover();
    }
    setCursor(r >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
}

void TextEntry::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton || age.elapsed() < OpenQuietMs) {
        return;
    }
    int r = -1;
    int c = -1;
    if (Hit(Canvas::Map(this, event->position()), r, c)) {
        row = r;
        column = c;
        Press(r, c);
    }
}

void TextEntry::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    Art::PaintBackdrop(p, Canvas::Rect(this));
    const qreal w = Canvas::Width(this);

    p.setPen(Theme::Ink());
    p.setFont(Theme::Font(28, 750));
    p.drawText(QRectF(0, 40, w, 40), Qt::AlignCenter, title);
    p.setPen(Theme::InkSoft());
    p.setFont(Theme::Font(14, 550));
    p.drawText(QRectF(0, 82, w, 24), Qt::AlignCenter,
               tr("Choose letters with the controller or type. B cancels."));

    // The text so far, with a caret.
    const qreal field_w = 10 * KeySize + 9 * KeyGap;
    const QRectF field((w - field_w) / 2, KeyRect(0, 0).top() - 130, field_w, 84);
    Theme::PaintGlass(p, field, 18, Theme::Glass(), Theme::GlassEdge(), 1.5);
    p.setPen(Theme::Ink());
    p.setFont(Theme::Font(34, 650));
    const QString shown = p.fontMetrics().elidedText(text + preedit, Qt::ElideLeft,
                                                     static_cast<int>(field.width() - 60));
    const QRectF text_rect = field.adjusted(28, 0, -28, 0);
    p.drawText(text_rect, Qt::AlignVCenter | Qt::AlignLeft, shown);
    const qreal shown_end = text_rect.left() + p.fontMetrics().horizontalAdvance(shown);
    if (!preedit.isEmpty()) {
        // Text an input method is still composing is underlined.
        const qreal start =
            std::max(text_rect.left(), shown_end - p.fontMetrics().horizontalAdvance(preedit));
        p.fillRect(QRectF(start, field.center().y() + 20, shown_end - start, 2), Theme::Ink());
    }
    const QRectF caret(shown_end + 3, field.center().y() - 22, 3, 44);
    p.fillRect(caret, Theme::Focus());
    if (caret != caret_rect) {
        caret_rect = caret;
        if (hasFocus()) {
            QGuiApplication::inputMethod()->update(Qt::ImCursorRectangle);
        }
    }

    for (int r = 0; r < RowCount(); ++r) {
        for (int c = 0; c < ColumnCount(r); ++c) {
            const QRectF key = KeyRect(r, c);
            const bool focus = r == row && c == column;
            const bool hovered = !focus && r == hover_row && c == hover_column;
            QColor edge = focus ? Theme::Focus() : Theme::GlassEdge();
            if (hovered) {
                edge = Theme::Focus();
                edge.setAlpha(140);
            }
            const int code = KeyAt(r, c);
            const bool lit = code == Shift && shift;
            Theme::PaintGlass(p, key, 16, lit ? Theme::Focus() : Theme::Glass(), edge,
                              focus ? 5.0 : hovered ? 2.5 : 1.5);
            QString label;
            switch (code) {
            case Shift:
                label = tr("Shift");
                break;
            case Space:
                label = tr("Space");
                break;
            case Back:
                label = tr("Delete");
                break;
            case Done:
                label = tr("OK");
                break;
            default:
                label = QString(QChar(code));
                break;
            }
            p.setPen(lit ? QColor(Qt::white) : Theme::Ink());
            p.setFont(Theme::Font(code < 0 ? 22 : 32, 700));
            p.drawText(key, Qt::AlignCenter, label);
        }
    }
}

// Picture picker.

namespace {

constexpr int MaxPictures = 60;
constexpr qreal ThumbSize = 220;
constexpr qreal ThumbGap = 26;

std::vector<QString> FindPictures() {
    QStringList filters;
    for (const char* extension : {"png", "jpg", "jpeg", "bmp", "gif", "webp"}) {
        filters << QStringLiteral("*.%1").arg(QLatin1String(extension));
    }
    std::vector<QFileInfo> found;
    for (const auto location : {QStandardPaths::PicturesLocation,
                                QStandardPaths::DesktopLocation,
                                QStandardPaths::DownloadLocation}) {
        const QString folder = QStandardPaths::writableLocation(location);
        if (folder.isEmpty()) {
            continue;
        }
        // The folder and the folders directly in it, so a Screenshots folder counts too.
        QDirIterator files(folder, filters, QDir::Files, QDirIterator::NoIteratorFlags);
        while (files.hasNext()) {
            found.push_back(QFileInfo(files.next()));
        }
        const QDir dir(folder);
        for (const QString& sub : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            QDirIterator inner(dir.filePath(sub), filters, QDir::Files);
            while (inner.hasNext()) {
                found.push_back(QFileInfo(inner.next()));
            }
        }
    }
    // Newest first.
    std::sort(found.begin(), found.end(), [](const QFileInfo& a, const QFileInfo& b) {
        return a.lastModified() > b.lastModified();
    });
    std::vector<QString> paths;
    for (const QFileInfo& info : found) {
        const QString path = info.absoluteFilePath();
        if (std::find(paths.begin(), paths.end(), path) == paths.end()) {
            paths.push_back(path);
        }
        if (static_cast<int>(paths.size()) >= MaxPictures) {
            break;
        }
    }
    return paths;
}

QImage LoadThumb(const QString& path, int side) {
    if (Art::TooBigToOpen(path)) {
        return {};
    }
    QImageReader reader(path);
    reader.setAutoTransform(true);
    const QSize size = reader.size();
    if (size.isValid()) {
        // The middle square, cropped before it is scaled: a very long picture never scales to a
        // huge copy first, and keeps no pixels the card doesn't show.
        const int square = std::max(1, std::min(size.width(), size.height()));
        reader.setClipRect(QRect((size.width() - square) / 2, (size.height() - square) / 2,
                                 square, square));
        reader.setScaledSize(QSize(side, side));
    }
    return reader.read();
}

} // namespace

PicturePicker::PicturePicker(QWidget* parent) : QWidget(parent) {
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    age.start();

    using Result = std::vector<Thumb>;
    auto* watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcher<Result>::finished, this, [this, watcher] {
        thumbs = watcher->result();
        loading = false;
        watcher->deleteLater();
        update();
    });
    watcher->setFuture(QtConcurrent::run([] {
        Result result;
        for (const QString& path : FindPictures()) {
            QImage image = LoadThumb(path, 2 * static_cast<int>(ThumbSize));
            if (!image.isNull()) {
                result.push_back({path, std::move(image)});
            }
        }
        return result;
    }));
}

int PicturePicker::Columns() const {
    return std::max(1, static_cast<int>((Canvas::Width(this) - 160 + ThumbGap) /
                                        (ThumbSize + ThumbGap)));
}

int PicturePicker::CardCount() const {
    // "Browse files", then the pictures.
    return 1 + static_cast<int>(thumbs.size());
}

QRectF PicturePicker::ViewArea() const {
    return QRectF(0, 150, Canvas::Width(this), Canvas::Height(this) - 230);
}

QRectF PicturePicker::CardRect(int card) const {
    const int columns = Columns();
    const qreal total = columns * ThumbSize + (columns - 1) * ThumbGap;
    const qreal left = (Canvas::Width(this) - total) / 2;
    const int r = card / columns;
    const int c = card % columns;
    return QRectF(left + c * (ThumbSize + ThumbGap),
                  ViewArea().top() + 16 + r * (ThumbSize + ThumbGap) - scroll, ThumbSize,
                  ThumbSize);
}

int PicturePicker::CardAt(QPoint position) const {
    if (!ViewArea().contains(position)) {
        return -1;
    }
    for (int i = 0; i < CardCount(); ++i) {
        if (CardRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

void PicturePicker::KeepVisible() {
    const QRectF view = ViewArea();
    const QRectF card = CardRect(selected);
    if (card.top() < view.top() + 16) {
        scroll -= view.top() + 16 - card.top();
    } else if (card.bottom() > view.bottom() - 16) {
        scroll += card.bottom() - (view.bottom() - 16);
    }
    scroll = std::max(0.0, scroll);
}

void PicturePicker::Press(int card) {
    if (card < 0 || card >= CardCount()) {
        return;
    }
    Sounds::Click();
    if (card == 0) {
        if (findChild<QFileDialog*>(QString{}, Qt::FindDirectChildrenOnly) != nullptr) {
            return;
        }
        // Opened without waiting on it: a controller's press comes from the pointer layer's poll,
        // which keeps running so the controller moves through the dialog and B cancels it. Qt's
        // own dialog, since a native one doesn't take the keys sent to it.
        auto* dialog = new QFileDialog(this, tr("Choose a picture"), QString{}, Art::Filter());
        dialog->setOption(QFileDialog::DontUseNativeDialog);
        dialog->setFileMode(QFileDialog::ExistingFile);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        // Queued: what is chosen may close this picker, the dialog's parent.
        connect(dialog, &QFileDialog::fileSelected, this, [this](const QString& path) {
            if (!path.isEmpty()) {
                emit Chosen(path);
            }
        }, Qt::QueuedConnection);
        dialog->open();
        return;
    }
    emit Chosen(thumbs[static_cast<std::size_t>(card - 1)].path);
}

bool PicturePicker::event(QEvent* event) {
    if (event->type() == QEvent::ShortcutOverride &&
        static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    return QWidget::event(event);
}

void PicturePicker::keyPressEvent(QKeyEvent* event) {
    // The press that opened this, and a held key's repeat (one press, one action).
    if (IsActivate(event->key()) && (event->isAutoRepeat() || age.elapsed() < OpenQuietMs)) {
        event->accept();
        return;
    }
    const int columns = Columns();
    const int before = selected;
    switch (event->key()) {
    case Qt::Key_Left:
        selected = std::max(0, selected - 1);
        break;
    case Qt::Key_Right:
        selected = std::min(CardCount() - 1, selected + 1);
        break;
    case Qt::Key_Up:
        selected = std::max(0, selected - columns);
        break;
    case Qt::Key_Down:
        selected = std::min(CardCount() - 1, selected + columns);
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        if (!event->isAutoRepeat() && age.elapsed() >= OpenQuietMs) {
            Press(selected);
        }
        event->accept();
        return;
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        // A held key's repeat backs out of nothing: the press itself may have closed a layer.
        if (!event->isAutoRepeat()) {
            Sounds::Click();
            emit Cancelled();
        }
        event->accept();
        return;
    default:
        QWidget::keyPressEvent(event);
        return;
    }
    if (selected != before) {
        Sounds::Hover();
        KeepVisible();
    }
    event->accept();
    update();
}

void PicturePicker::mouseMoveEvent(QMouseEvent* event) {
    hover = CardAt(Canvas::Map(this, event->position()));
    if (hover >= 0 && hover != selected) {
        selected = hover;
        Sounds::Hover();
    }
    setCursor(hover >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
}

void PicturePicker::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton || age.elapsed() < OpenQuietMs) {
        return;
    }
    if (const int card = CardAt(Canvas::Map(this, event->position())); card >= 0) {
        selected = card;
        Press(card);
    }
}

void PicturePicker::wheelEvent(QWheelEvent* event) {
    const int rows = (CardCount() + Columns() - 1) / Columns();
    const qreal content = rows * (ThumbSize + ThumbGap) + 32;
    const qreal most = std::max(0.0, content - ViewArea().height());
    scroll = std::clamp(scroll - event->angleDelta().y() / 120.0 * 90, 0.0, most);
    update();
}

void PicturePicker::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    Art::PaintBackdrop(p, Canvas::Rect(this));
    const qreal w = Canvas::Width(this);

    p.setPen(Theme::Ink());
    p.setFont(Theme::Font(28, 750));
    p.drawText(QRectF(0, 40, w, 40), Qt::AlignCenter, tr("Choose a picture"));
    p.setPen(Theme::InkSoft());
    p.setFont(Theme::Font(14, 550));
    p.drawText(QRectF(0, 82, w, 24), Qt::AlignCenter,
               loading ? tr("Looking in Pictures, Desktop and Downloads...")
                       : tr("Pictures from Pictures, Desktop and Downloads. B goes back."));

    p.save();
    p.setClipRect(ViewArea());
    for (int i = 0; i < CardCount(); ++i) {
        const QRectF card = CardRect(i);
        if (!card.intersects(ViewArea())) {
            continue;
        }
        QPainterPath shape;
        shape.addRoundedRect(card, 20, 20);
        if (i == 0) {
            Theme::PaintGlass(p, card, 20, Theme::Glass(), Theme::GlassEdge(), 1.5);
            p.setPen(Theme::Ink());
            p.setFont(Theme::Font(20, 700));
            p.drawText(card.adjusted(16, 0, -16, 0), Qt::AlignCenter | Qt::TextWordWrap,
                       tr("Browse files..."));
        } else {
            const QImage& image = thumbs[static_cast<std::size_t>(i - 1)].image;
            const QSizeF fill = QSizeF(image.size()).scaled(card.size(),
                                                            Qt::KeepAspectRatioByExpanding);
            const QRectF target(card.center().x() - fill.width() / 2,
                                card.center().y() - fill.height() / 2, fill.width(),
                                fill.height());
            p.save();
            p.setClipPath(shape, Qt::IntersectClip);
            p.drawImage(target, image);
            p.restore();
        }
        const bool focus = i == selected;
        const bool hovered = !focus && i == hover;
        if (focus || hovered) {
            QColor edge = Theme::Focus();
            if (hovered) {
                edge.setAlpha(140);
            }
            p.setPen(QPen(edge, focus ? 6 : 3));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(card.adjusted(-5, -5, 5, 5), 24, 24);
        }
    }
    p.restore();

    if (!loading && thumbs.empty()) {
        p.setPen(Theme::InkSoft());
        p.setFont(Theme::Font(16, 550));
        p.drawText(QRectF(0, CardRect(0).bottom() + 30, w, 30), Qt::AlignCenter,
                   tr("No pictures found there. Use Browse files to pick one."));
    }
}

// Date picker.

namespace {

int DaysIn(int month) {
    return QDate(2000, month, 1).daysInMonth(); // A leap year, so 29 February can be chosen.
}

} // namespace

DatePicker::DatePicker(const QString& title_, int month_, int day_, QWidget* parent)
    : QWidget(parent), title(title_), month(std::clamp(month_, 1, 12)),
      day(std::clamp(day_, 1, DaysIn(std::clamp(month_, 1, 12)))) {
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    age.start();
}

QRectF DatePicker::PartRect(int part) const {
    static constexpr std::array<qreal, PartCount> widths{380, 220, 220};
    constexpr qreal gap = 40;
    const qreal total = widths[0] + widths[1] + widths[2] + gap * 2;
    qreal x = (Canvas::Width(this) - total) / 2;
    for (int i = 0; i < part; ++i) {
        x += widths[i] + gap;
    }
    const qreal h = 170;
    const qreal top = std::max(280.0, Canvas::Height(this) / 2 - h / 2);
    return QRectF(x, top, widths[part], h);
}

QRectF DatePicker::ArrowRect(int part, bool up) const {
    const QRectF box = PartRect(part);
    return up ? QRectF(box.left(), box.top() - 76, box.width(), 64)
              : QRectF(box.left(), box.bottom() + 12, box.width(), 64);
}

int DatePicker::PartAt(QPoint position, int& arrow) const {
    arrow = 0;
    for (int part = 0; part < PartCount; ++part) {
        if (PartRect(part).contains(position)) {
            return part;
        }
        if (part == Ok) {
            continue;
        }
        if (ArrowRect(part, true).contains(position)) {
            arrow = 1;
            return part;
        }
        if (ArrowRect(part, false).contains(position)) {
            arrow = -1;
            return part;
        }
    }
    return -1;
}

void DatePicker::Step(int part, int delta) {
    if (part == Month) {
        month = ((month - 1 + delta) % 12 + 12) % 12 + 1;
        day = std::min(day, DaysIn(month));
    } else if (part == Day) {
        const int days = DaysIn(month);
        day = ((day - 1 + delta) % days + days) % days + 1;
    } else {
        return;
    }
    Sounds::Hover();
    update();
}

void DatePicker::Accept() {
    Sounds::Click();
    emit Accepted(month, day);
}

bool DatePicker::event(QEvent* event) {
    if (event->type() == QEvent::ShortcutOverride &&
        static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    return QWidget::event(event);
}

void DatePicker::keyPressEvent(QKeyEvent* event) {
    const bool activate = IsActivate(event->key()) || event->key() == Qt::Key_Space;
    // The press that opened this, and a held key's repeat (one press, one action).
    if (activate && (event->isAutoRepeat() || age.elapsed() < OpenQuietMs)) {
        event->accept();
        return;
    }
    const int before = focus;
    switch (event->key()) {
    case Qt::Key_Left:
        focus = std::max(0, focus - 1);
        break;
    case Qt::Key_Right:
        focus = std::min(static_cast<int>(Ok), focus + 1);
        break;
    case Qt::Key_Up:
        Step(focus, 1);
        break;
    case Qt::Key_Down:
        Step(focus, -1);
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        // With the pointer on an arrow, A turns it; anywhere else A saves.
        if (hover_arrow != 0 && hover == focus) {
            Step(focus, hover_arrow);
        } else {
            Accept();
        }
        event->accept();
        return;
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        // A held key's repeat backs out of nothing: the press itself may have closed a layer.
        if (!event->isAutoRepeat()) {
            Sounds::Click();
            emit Cancelled();
        }
        event->accept();
        return;
    default:
        QWidget::keyPressEvent(event);
        return;
    }
    if (focus != before) {
        Sounds::Hover();
    }
    event->accept();
    update();
}

void DatePicker::mouseMoveEvent(QMouseEvent* event) {
    int arrow = 0;
    const int part = PartAt(Canvas::Map(this, event->position()), arrow);
    hover = part;
    hover_arrow = arrow;
    if (part >= 0 && part != focus) {
        focus = part;
        Sounds::Hover();
    }
    setCursor(part >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
}

void DatePicker::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::RightButton || event->button() == Qt::BackButton) {
        Sounds::Click();
        emit Cancelled();
        return;
    }
    if (event->button() != Qt::LeftButton || age.elapsed() < OpenQuietMs) {
        return;
    }
    int arrow = 0;
    const int part = PartAt(Canvas::Map(this, event->position()), arrow);
    if (part < 0) {
        return;
    }
    focus = part;
    if (arrow != 0) {
        Step(part, arrow);
    } else if (part == Ok) {
        Accept();
        return;
    }
    update();
}

void DatePicker::wheelEvent(QWheelEvent* event) {
    int arrow = 0;
    const int part = PartAt(Canvas::Map(this, event->position().toPoint()), arrow);
    const int target = part >= 0 && part != Ok ? part : focus;
    if (event->angleDelta().y() != 0) {
        Step(target, event->angleDelta().y() > 0 ? 1 : -1);
    }
    event->accept();
}

void DatePicker::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    Art::PaintBackdrop(p, Canvas::Rect(this));
    const qreal w = Canvas::Width(this);

    p.setPen(Theme::Ink());
    p.setFont(Theme::Font(28, 750));
    p.drawText(QRectF(0, 40, w, 40), Qt::AlignCenter, title);
    p.setPen(Theme::InkSoft());
    p.setFont(Theme::Font(14, 550));
    p.drawText(QRectF(0, 82, w, 24), Qt::AlignCenter,
               tr("Left and right choose, up and down change it. A saves, B cancels."));

    const QLocale locale;
    for (int part = 0; part < PartCount; ++part) {
        const QRectF r = PartRect(part);
        const bool focused = part == focus;
        const bool hovered = !focused && part == hover;
        QColor edge = focused ? Theme::Focus() : Theme::GlassEdge();
        if (hovered) {
            edge = Theme::Focus();
            edge.setAlpha(140);
        }
        Theme::PaintGlass(p, r, 22, Theme::Glass(), edge, focused ? 5.0 : hovered ? 2.5 : 1.5);
        if (part == Ok) {
            p.setPen(Theme::Ink());
            p.setFont(Theme::Font(30, 750));
            p.drawText(r, Qt::AlignCenter, tr("OK"));
            continue;
        }
        p.setPen(Theme::InkSoft());
        p.setFont(Theme::Font(14, 650));
        p.drawText(r.adjusted(0, 14, 0, 0), Qt::AlignHCenter | Qt::AlignTop,
                   part == Month ? tr("Month") : tr("Day"));
        p.setPen(Theme::Ink());
        p.setFont(Theme::Font(part == Month ? 38 : 50, 750));
        p.drawText(r.adjusted(10, 20, -10, 0), Qt::AlignCenter,
                   part == Month ? locale.standaloneMonthName(month)
                                 : QString::number(day));
        // The arrows that change it.
        for (const bool up : {true, false}) {
            const QRectF a = ArrowRect(part, up);
            const bool lit = hover == part && hover_arrow == (up ? 1 : -1);
            QColor colour = focused || lit ? Theme::Focus() : Theme::InkSoft();
            if (!lit && !focused) {
                colour.setAlpha(150);
            }
            const QPointF c = a.center();
            const qreal s = lit ? 22 : 18;
            QPolygonF triangle;
            if (up) {
                triangle << QPointF(c.x() - s, c.y() + s / 2) << QPointF(c.x() + s, c.y() + s / 2)
                         << QPointF(c.x(), c.y() - s / 2);
            } else {
                triangle << QPointF(c.x() - s, c.y() - s / 2) << QPointF(c.x() + s, c.y() - s / 2)
                         << QPointF(c.x(), c.y() + s / 2);
            }
            p.setPen(Qt::NoPen);
            p.setBrush(colour);
            p.drawPolygon(triangle);
        }
    }
}

} // namespace Channel
