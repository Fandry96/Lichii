// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>

#include <fmt/format.h>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QFileInfo>
#include <QImageReader>
#include <QMessageBox>
#include <QMovie>
#include <QPushButton>
#include <QPainter>
#include <QSaveFile>

#include "common/fs/path_util.h"
#include "lichii/channel/channel_art.h"
#include "lichii/channel/music.h"
#include "qt_common/config/uisettings.h"
#include "lichii/channel/channel_theme.h"

namespace Channel::Art {

namespace {

constexpr std::array AnimatedSuffixes{"gif", "webp"};
constexpr std::array BackgroundSuffixes{"gif", "webp", "png", "jpg", "jpeg", "bmp"};
constexpr std::array MusicSuffixes{"mp3", "wav", "wma", "m4a", "aac"};
constexpr std::array FontSuffixes{"ttf", "otf"};

// The uploaded font, loaded the first time it is asked for.
int font_id = -1;
QString font_family;
bool font_looked = false;

void UnloadFont() {
    if (font_id >= 0) {
        QFontDatabase::removeApplicationFont(font_id);
    }
    font_id = -1;
    font_family.clear();
    font_looked = false;
}

QString Folder() {
    return QString::fromStdString(Common::FS::PathToUTF8String(
        Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "artwork" / "channel"));
}

QString Stem(u64 program_id, Slot slot) {
    return Folder() + QStringLiteral("/%1_%2")
                          .arg(QString::fromStdString(fmt::format("{:016X}", program_id)),
                               slot == Slot::Icon ? QStringLiteral("icon")
                                                  : QStringLiteral("banner"));
}

template <std::size_t N>
QString Existing(const QString& stem, const std::array<const char*, N>& suffixes) {
    for (const char* suffix : suffixes) {
        const QString path = stem + QLatin1Char('.') + QLatin1String(suffix);
        if (QFile::exists(path)) {
            return path;
        }
    }
    return {};
}

template <std::size_t N>
void RemoveAll(const QString& stem, const std::array<const char*, N>& suffixes) {
    for (const char* suffix : suffixes) {
        QFile::remove(stem + QLatin1Char('.') + QLatin1String(suffix));
    }
}

// Copies source to stem.<its suffix>, removing earlier copies under other suffixes.
template <std::size_t N>
bool CopyTo(const QString& stem, const std::array<const char*, N>& suffixes,
            const QString& source) {
    QString suffix = QFileInfo(source).suffix().toLower();
    if (std::none_of(suffixes.begin(), suffixes.end(),
                     [&](const char* s) { return suffix == QLatin1String(s); })) {
        return false;
    }
    if (!QDir().mkpath(Folder())) {
        return false;
    }
    const QString target = stem + QLatin1Char('.') + suffix;
    // Written beside the earlier file and swapped in at once: until then, and if anything
    // fails, the earlier file stays as it was.
    QFile in(source);
    QSaveFile out(target);
    if (!in.open(QIODevice::ReadOnly) || !out.open(QIODevice::WriteOnly)) {
        return false;
    }
    while (!in.atEnd()) {
        const QByteArray chunk = in.read(qint64{1} << 20);
        if (chunk.isEmpty() || out.write(chunk) != chunk.size()) {
            out.cancelWriting();
            break;
        }
    }
    if (!out.commit()) {
        return false;
    }
    // Copies under the other suffixes go only now that the new file is in place.
    for (const char* other : suffixes) {
        if (suffix != QLatin1String(other)) {
            QFile::remove(stem + QLatin1Char('.') + QLatin1String(other));
        }
    }
    return true;
}

// The first bytes of a file, read without a decoder.
QByteArray Head(const QString& path, qint64 bytes) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.read(bytes) : QByteArray{};
}

bool IsWebp(const QByteArray& head) {
    return head.size() >= 12 && head.startsWith("RIFF") && head.mid(8, 4) == "WEBP";
}

// A GIF's logical screen: its decoder's canvas has that size, whatever its first frame's.
QSize GifScreen(const QByteArray& head) {
    if (head.size() < 10 || !(head.startsWith("GIF87a") || head.startsWith("GIF89a"))) {
        return {};
    }
    const auto byte = [&head](int i) { return static_cast<int>(static_cast<uchar>(head[i])); };
    return QSize(byte(6) | (byte(7) << 8), byte(8) | (byte(9) << 8));
}

constexpr qint64 MaxWebpBytes = qint64{64} * 1024 * 1024;

} // namespace

bool TooBigToOpen(const QString& path) {
    return QFileInfo(path).size() > MaxWebpBytes && IsWebp(Head(path, 12));
}

QImage Load(const QString& path, QSize fit) {
    if (TooBigToOpen(path)) {
        return {};
    }
    QImageReader reader(path);
    reader.setAutoTransform(true);
    reader.setDecideFormatFromContent(true);
    const QSize size = reader.size();
    if (size.isValid() && fit.isValid() &&
        (size.width() > fit.width() || size.height() > fit.height())) {
        reader.setScaledSize(size.scaled(fit, Qt::KeepAspectRatio).expandedTo(QSize(1, 1)));
    }
    // Qt's allocation limit stays on: some formats (PNG) decode at full size before scaling, so
    // a picture too big for it fails to load instead of using gigabytes.
    QImage image = reader.read();
    if (!image.isNull() && fit.isValid() &&
        (image.width() > fit.width() || image.height() > fit.height())) {
        image = image.scaled(fit, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    return image;
}

bool IsAnimated(const QString& path) {
    if (TooBigToOpen(path)) {
        return false;
    }
    QImageReader reader(path);
    reader.setDecideFormatFromContent(true);
    return reader.supportsAnimation() && reader.imageCount() != 1;
}

QString Filter() {
    return QObject::tr("Images (*.png *.jpg *.jpeg *.bmp *.webp *.gif);;All Files (*)");
}

bool ConfirmLarge(QWidget* parent, const QString& path) {
    constexpr qint64 MaxBytes = 8LL * 1024 * 1024;
    constexpr int Wide = 3840;
    constexpr int Tall = 2160;
    const qint64 bytes = QFileInfo(path).size();
    if (TooBigToOpen(path)) {
        QMessageBox::warning(parent, QObject::tr("Large Image"),
                             QObject::tr("This picture is too large to use: %1 MB. WebP "
                                         "pictures can be up to 64 MB.")
                                 .arg(bytes / (1024.0 * 1024.0), 0, 'f', 1));
        return false;
    }
    QImageReader reader(path);
    reader.setDecideFormatFromContent(true);
    const QSize size = reader.size();
    // 4K either way round: a tall picture counts the same as a wide one.
    const int longer = size.isValid() ? std::max(size.width(), size.height()) : 0;
    const int shorter = size.isValid() ? std::min(size.width(), size.height()) : 0;
    const bool big_file = bytes > MaxBytes;
    const bool big_picture = longer > Wide || shorter > Tall;
    if (!big_file && !big_picture) {
        return true;
    }
    QStringList reasons;
    if (big_file) {
        reasons << QObject::tr("%1 MB (over 8 MB)").arg(bytes / (1024.0 * 1024.0), 0, 'f', 1);
    }
    if (big_picture) {
        reasons << QObject::tr("%1 x %2 pixels (bigger than 4K)")
                       .arg(size.width())
                       .arg(size.height());
    }
    QMessageBox box(parent);
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle(QObject::tr("Large Image"));
    box.setText(QObject::tr("This picture is large: %1.").arg(reasons.join(QObject::tr(", "))));
    box.setInformativeText(QObject::tr("Large pictures take longer to load and use more "
                                       "memory. Continue?"));
    auto* go_on = box.addButton(QObject::tr("Continue"), QMessageBox::AcceptRole);
    auto* back = box.addButton(QObject::tr("Back"), QMessageBox::RejectRole);
    box.setDefaultButton(back);
    box.setEscapeButton(back);
    box.exec();
    return box.clickedButton() == go_on;
}

QString AnimatedPath(u64 program_id, Slot slot) {
    return program_id == 0 ? QString{} : Existing(Stem(program_id, slot), AnimatedSuffixes);
}

bool SetAnimated(u64 program_id, Slot slot, const QString& source) {
    // An open movie keeps its file open, and Windows won't replace an open file.
    Player::Instance().Reload();
    const bool ok = program_id != 0 && CopyTo(Stem(program_id, slot), AnimatedSuffixes, source);
    Player::Instance().Reload();
    return ok;
}

void ClearAnimated(u64 program_id, Slot slot) {
    Player::Instance().Reload();
    if (program_id != 0) {
        RemoveAll(Stem(program_id, slot), AnimatedSuffixes);
    }
    Player::Instance().Reload();
}

QString FontPath() {
    return Existing(Folder() + QStringLiteral("/font"), FontSuffixes);
}

QString FontFamily() {
    if (!font_looked) {
        font_looked = true;
        if (const QString path = FontPath(); !path.isEmpty()) {
            font_id = QFontDatabase::addApplicationFont(path);
            if (font_id >= 0) {
                const QStringList families = QFontDatabase::applicationFontFamilies(font_id);
                if (!families.isEmpty()) {
                    font_family = families.front();
                }
            }
        }
    }
    return font_family;
}

bool SetFont(const QString& source) {
    // A file Qt can't read as a font never replaces the one in use.
    const int test_id = QFontDatabase::addApplicationFont(source);
    if (test_id < 0) {
        return false;
    }
    const bool usable = !QFontDatabase::applicationFontFamilies(test_id).isEmpty();
    QFontDatabase::removeApplicationFont(test_id);
    if (!usable) {
        return false;
    }
    UnloadFont();
    const bool copied = CopyTo(Folder() + QStringLiteral("/font"), FontSuffixes, source);
    if (!copied) {
        // The earlier font file is untouched; FontFamily() loads it again when asked.
        return false;
    }
    if (FontFamily().isEmpty()) {
        UnloadFont();
        RemoveAll(Folder() + QStringLiteral("/font"), FontSuffixes);
        return false;
    }
    return true;
}

void ClearFont() {
    UnloadFont();
    RemoveAll(Folder() + QStringLiteral("/font"), FontSuffixes);
}

QStringList CustomOrder() {
    QFile file(Folder() + QStringLiteral("/order.txt"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    return QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

void SetCustomOrder(const QStringList& paths) {
    if (!QDir().mkpath(Folder())) {
        return;
    }
    // Swapped in once complete, so a failed write keeps the earlier order.
    QSaveFile file(Folder() + QStringLiteral("/order.txt"));
    if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        file.write(paths.join(QLatin1Char('\n')).toUtf8());
        file.commit();
    }
}

static QString MusicStem(u64 program_id) {
    return Folder() + QStringLiteral("/%1_music")
                          .arg(QString::fromStdString(fmt::format("{:016X}", program_id)));
}

QString MusicPath(u64 program_id) {
    return program_id == 0 ? QString{} : Existing(MusicStem(program_id), MusicSuffixes);
}

bool SetMusic(u64 program_id, const QString& source) {
    // Checked first, so a file that won't play never replaces one that does.
    return program_id != 0 && Music::CanPlay(source) &&
           CopyTo(MusicStem(program_id), MusicSuffixes, source);
}

void ClearMusic(u64 program_id) {
    if (program_id != 0) {
        RemoveAll(MusicStem(program_id), MusicSuffixes);
    }
}

QString MenuMusicPath() {
    return Existing(Folder() + QStringLiteral("/menu_music"), MusicSuffixes);
}

bool SetMenuMusic(const QString& source) {
    return Music::CanPlay(source) &&
           CopyTo(Folder() + QStringLiteral("/menu_music"), MusicSuffixes, source);
}

void ClearMenuMusic() {
    RemoveAll(Folder() + QStringLiteral("/menu_music"), MusicSuffixes);
}

QString MusicFilter() {
    return QObject::tr("Music (*.mp3 *.wav *.wma *.m4a *.aac);;All Files (*)");
}

QString BackgroundPath() {
    return Existing(Folder() + QStringLiteral("/background"), BackgroundSuffixes);
}

bool SetBackground(const QString& source) {
    Player::Instance().Reload();
    const bool ok = CopyTo(Folder() + QStringLiteral("/background"), BackgroundSuffixes, source);
    Player::Instance().Reload();
    return ok;
}

void ClearBackground() {
    Player::Instance().Reload();
    RemoveAll(Folder() + QStringLiteral("/background"), BackgroundSuffixes);
    Player::Instance().Reload();
}

Player& Player::Instance() {
    static Player* player = new Player(nullptr);
    return *player;
}

namespace {
// A moving picture nothing asked a frame of for this long stops decoding until it shows again.
constexpr qint64 UnseenMs = 1500;
// The decoded pictures kept for reuse. Past this the least recently shown, of those not showing
// now, are read again when they next show; a moving picture without room beside what shows
// stays still.
constexpr qsizetype EntryBudget = qsizetype{256} * 1024 * 1024;
} // namespace

Player::Player(QObject* parent) : QObject(parent) {
    clock.start();
    sweep.setInterval(1000);
    connect(&sweep, &QTimer::timeout, this, &Player::PauseUnseen);
}

void Player::FrameReady() {
    if (frame_pending) {
        return;
    }
    frame_pending = true;
    QTimer::singleShot(Theme::FrameMs(), this, [this] {
        frame_pending = false;
        emit FrameChanged();
    });
}

void Player::PauseUnseen() {
    const qint64 now = clock.elapsed();
    bool any_running = false;
    for (const auto& entry : entries) {
        if (entry->movie == nullptr || entry->idle) {
            continue;
        }
        if (now - entry->last_used > UnseenMs && entry->movie->state() == QMovie::Running) {
            entry->movie->setPaused(true);
            entry->idle = true;
        } else {
            any_running = true;
        }
    }
    if (!any_running) {
        sweep.stop();
    }
}

Player::~Player() = default;

Player::Entry& Player::Find(const QString& key, const QString& path, int max_side) {
    auto it = entries.find(key);
    if (it != entries.end()) {
        return **it;
    }
    const qint64 now = clock.elapsed();
    // Room for `extra` more bytes, made by dropping the least recently shown of what doesn't
    // show now: pictures on screen together never evict each other. True if it fits.
    const auto make_room = [this, now](qsizetype extra) {
        while (entry_bytes + extra > EntryBudget) {
            auto oldest = entries.end();
            for (auto other = entries.begin(); other != entries.end(); ++other) {
                if (now - (*other)->last_used > UnseenMs &&
                    (oldest == entries.end() || (*other)->last_used < (*oldest)->last_used)) {
                    oldest = other;
                }
            }
            if (oldest == entries.end()) {
                return false;
            }
            entry_bytes -= (*oldest)->bytes;
            entries.erase(oldest);
        }
        return true;
    };
    auto entry = std::make_shared<Entry>();
    qsizetype decoder_bytes = 0;
    if (!path.isEmpty()) {
        const QSize fit(max_side, max_side);
        if (IsAnimated(path)) {
            QImageReader reader(path);
            reader.setDecideFormatFromContent(true);
            const QSize size = reader.size();
            // A decoder keeps a canvas at full size (a GIF's as big as its logical screen),
            // and the WebP one keeps the whole file too.
            const QByteArray head = Head(path, 12);
            const QSize canvas = size.expandedTo(GifScreen(head)); // Either may be unknown (-1).
            qsizetype cost =
                canvas.isValid() ? qsizetype{canvas.width()} * canvas.height() * 4 : 0;
            if (IsWebp(head)) {
                cost += static_cast<qsizetype>(QFileInfo(path).size());
            }
            // Opened only with room beside what shows; otherwise its first frame stays still.
            if (make_room(cost)) {
                auto movie = std::make_unique<QMovie>(path);
                movie->setCacheMode(QMovie::CacheNone);
                if (size.isValid() && (size.width() > max_side || size.height() > max_side)) {
                    movie->setScaledSize(size.scaled(fit, Qt::KeepAspectRatio));
                }
                if (movie->isValid()) {
                    connect(movie.get(), &QMovie::frameChanged, this, &Player::FrameReady);
                    movie->jumpToFrame(0);
                    entry->still = movie->currentImage();
                    if (active) {
                        movie->start();
                        sweep.start();
                    }
                    decoder_bytes = cost;
                    entry->movie = std::move(movie);
                    entry->missing = false;
                }
            }
        }
        if (entry->movie == nullptr) {
            entry->still = Load(path, fit);
            entry->missing = entry->still.isNull();
        }
    }
    entry->last_used = now;
    entry->bytes = entry->still.sizeInBytes() + decoder_bytes;
    make_room(entry->bytes); // A first frame is kept even past the budget while it shows.
    entry_bytes += entry->bytes;
    return **entries.insert(key, std::move(entry));
}

QImage Player::FrameOf(Entry& entry) const {
    entry.last_used = clock.elapsed();
    if (entry.missing) {
        return {};
    }
    if (entry.movie != nullptr) {
        if (entry.idle && active) {
            // Shown again: it plays on.
            entry.idle = false;
            entry.movie->setPaused(false);
            if (!sweep.isActive()) {
                const_cast<QTimer&>(sweep).start();
            }
        }
        const QImage frame = entry.movie->currentImage();
        return frame.isNull() ? entry.still : frame;
    }
    return entry.still;
}

QImage Player::Icon(u64 program_id) {
    if (program_id == 0) {
        return {};
    }
    const QString key = QStringLiteral("i%1").arg(program_id);
    return FrameOf(Find(key, entries.contains(key) ? QString{} : AnimatedPath(program_id, Slot::Icon), 512));
}

QImage Player::Banner(u64 program_id) {
    if (program_id == 0) {
        return {};
    }
    const QString key = QStringLiteral("b%1").arg(program_id);
    return FrameOf(Find(key, entries.contains(key) ? QString{} : AnimatedPath(program_id, Slot::Banner), 1280));
}

QImage Player::Background() {
    const QString key = QStringLiteral("background");
    return FrameOf(Find(key, entries.contains(key) ? QString{} : BackgroundPath(), 2560));
}

void Player::SetActive(bool active_) {
    if (active == active_) {
        return;
    }
    active = active_;
    if (active) {
        sweep.start();
    } else {
        sweep.stop();
    }
    for (const auto& entry : entries) {
        if (entry->movie == nullptr) {
            continue;
        }
        entry->idle = false;
        entry->last_used = clock.elapsed();
        if (active) {
            if (entry->movie->state() == QMovie::NotRunning) {
                entry->movie->start();
            } else {
                entry->movie->setPaused(false);
            }
        } else if (entry->movie->state() == QMovie::Running) {
            entry->movie->setPaused(true);
        }
    }
}

void Player::Reload() {
    entries.clear();
    entry_bytes = 0;
    emit FrameChanged();
}

void PaintBackdrop(QPainter& painter, const QRectF& area) {
    const QImage image = Player::Instance().Background();
    if (image.isNull()) {
        Theme::PaintBackdrop(painter, area);
        return;
    }
    painter.save();
    painter.setClipRect(area, Qt::IntersectClip);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    // The picture over the plain backdrop, as strongly as Settings says (100% as before).
    const qreal opacity =
        std::clamp(UISettings::values.channel_background_opacity.GetValue(), 0, 100) / 100.0;
    if (opacity < 1.0) {
        Theme::PaintBackdrop(painter, area);
    }
    painter.setOpacity(opacity);
    // Scaled to the window once, not every frame.
    Theme::PaintCached(painter, area, image);
    painter.setOpacity(1.0);
    // A wash over the picture so the tiles and text stay easy to read.
    QLinearGradient wash(area.topLeft(), area.bottomLeft());
    QColor top = Theme::Backdrop();
    QColor bottom = Theme::BackdropLow();
    top.setAlpha(Theme::Light() ? 120 : 110);
    bottom.setAlpha(Theme::Light() ? 150 : 150);
    wash.setColorAt(0.0, top);
    wash.setColorAt(1.0, bottom);
    painter.fillRect(area, wash);
    painter.restore();
}

} // namespace Channel::Art
