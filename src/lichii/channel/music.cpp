// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <vector>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QObject>
#include <QSaveFile>
#include <QString>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>

#include "common/fs/path_util.h"
#include "lichii/channel/channel_art.h"
#include "lichii/channel/music.h"
#include "qt_common/config/uisettings.h"

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#endif

namespace Channel::Music {

namespace {

// The ambient loop: four slow chords, ten seconds each, with a few soft bell notes over them.
// Written by Lichii the first time it plays, so there is nothing to download or license.
constexpr int Rate = 22050;
constexpr double Length = 40.0;
constexpr double ChordLength = 10.0;
constexpr double Crossfade = 3.5;
constexpr int Version = 1;

double Midi(int note) {
    return 440.0 * std::pow(2.0, (note - 69) / 12.0);
}

// Whole cycles over the loop, so it joins up without a click.
double Looped(double frequency) {
    return std::max(1.0, std::round(frequency * Length)) / Length;
}

double Smooth(double x) {
    x = std::clamp(x, 0.0, 1.0);
    return x * x * (3 - 2 * x);
}

// Time from `from` to `t`, going round the loop.
double Since(double t, double from) {
    double d = std::fmod(t - from, Length);
    return d < 0 ? d + Length : d;
}

std::vector<char> Compose() {
    // Dmaj9, Bm11, Gmaj7(#11), A6sus: open voicings, low and soft.
    static constexpr std::array<std::array<int, 5>, 4> chords{{
        {50, 57, 61, 64, 66},
        {47, 54, 57, 62, 64},
        {43, 50, 54, 59, 61},
        {45, 52, 59, 62, 66},
    }};
    // D major pentatonic, high up, for the bells.
    static constexpr std::array<int, 6> bell_notes{74, 76, 78, 81, 83, 86};

    struct Bell {
        double start;
        double frequency;
        double pan; // 0 left, 1 right.
    };
    std::vector<Bell> bells;
    std::uint32_t seed = 0x1c4e11u;
    auto next = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) / static_cast<double>(1u << 24);
    };
    for (double t = 1.2; t < Length; t += 2.2 + next() * 2.6) {
        bells.push_back({t, Midi(bell_notes[static_cast<std::size_t>(next() * bell_notes.size())]),
                         0.2 + next() * 0.6});
    }

    const double tremolo = Looped(0.075);
    const double detune = Looped(0.45);
    const int frames = static_cast<int>(Length * Rate);
    std::vector<float> left(static_cast<std::size_t>(frames));
    std::vector<float> right(static_cast<std::size_t>(frames));
    double peak = 0;
    for (int i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / Rate;
        double l = 0;
        double r = 0;
        for (std::size_t c = 0; c < chords.size(); ++c) {
            // Each chord fades in across its start and out across its end, going round.
            // Neighbouring fades add up to one, so the level stays even.
            const double held = Since(t, c * ChordLength - Crossfade / 2);
            if (held > ChordLength + Crossfade) {
                continue;
            }
            const double weight =
                Smooth(held / Crossfade) * (1.0 - Smooth((held - ChordLength) / Crossfade));
            if (weight <= 0) {
                continue;
            }
            for (const int note : chords[c]) {
                const double f = Looped(Midi(note));
                const double phase = 2 * std::numbers::pi * f * t;
                const double spread = 2 * std::numbers::pi * detune * t;
                // A sine with a little of its octave: warm, like a soft organ pad.
                const double voice_l = std::sin(phase - spread * 0.5) + 0.22 * std::sin(2 * phase);
                const double voice_r = std::sin(phase + spread * 0.5) + 0.22 * std::sin(2 * phase);
                const double level = note < 50 ? 0.17 : 0.11;
                l += weight * level * voice_l;
                r += weight * level * voice_r;
            }
        }
        const double swell = 0.85 + 0.15 * std::sin(2 * std::numbers::pi * tremolo * t);
        l *= swell;
        r *= swell;
        for (const Bell& bell : bells) {
            const double local = Since(t, bell.start);
            if (local > 4.0) {
                continue;
            }
            const double envelope = std::min(1.0, local / 0.01) * std::exp(-local / 1.1);
            const double tone = envelope * 0.07 *
                                (std::sin(2 * std::numbers::pi * bell.frequency * local) +
                                 0.3 * std::sin(2 * std::numbers::pi * bell.frequency * 2.01 * local));
            l += tone * (1 - bell.pan);
            r += tone * bell.pan;
        }
        left[static_cast<std::size_t>(i)] = static_cast<float>(l);
        right[static_cast<std::size_t>(i)] = static_cast<float>(r);
        peak = std::max({peak, std::abs(l), std::abs(r)});
    }

    // A 16-bit stereo WAV file.
    const double gain = peak > 0 ? 0.6 / peak : 0;
    const auto data_bytes = static_cast<std::uint32_t>(frames * 4);
    std::vector<char> wav(44 + data_bytes);
    char* out = wav.data();
    const auto put32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(out + at, &v, 4); };
    const auto put16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(out + at, &v, 2); };
    std::memcpy(out, "RIFF", 4);
    put32(4, 36 + data_bytes);
    std::memcpy(out + 8, "WAVEfmt ", 8);
    put32(16, 16);
    put16(20, 1);
    put16(22, 2);
    put32(24, Rate);
    put32(28, Rate * 4);
    put16(32, 4);
    put16(34, 16);
    std::memcpy(out + 36, "data", 4);
    put32(40, data_bytes);
    for (int i = 0; i < frames; ++i) {
        const auto sample = [&](float v) {
            return static_cast<std::int16_t>(std::clamp(v * gain, -1.0, 1.0) * 32767.0);
        };
        const std::int16_t pair[2] = {sample(left[static_cast<std::size_t>(i)]),
                                      sample(right[static_cast<std::size_t>(i)])};
        std::memcpy(out + 44 + static_cast<std::size_t>(i) * 4, pair, 4);
    }
    return wav;
}

// In Lichii's own cache folder, not the temp folder other programs share.
QString AmbientFile() {
    const QDir cache(QString::fromStdString(Common::FS::PathToUTF8String(
        Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) / "channel")));
    return cache.filePath(QStringLiteral("ambient-v%1.wav").arg(Version));
}

bool WriteAmbient(const QString& path) {
    const std::vector<char> wav = Compose();
    // Written to a staging file of its own and put in place whole, so a part-written file is
    // never played.
    QSaveFile file(path);
    return QDir().mkpath(QFileInfo(path).absolutePath()) && file.open(QIODevice::WriteOnly) &&
           file.write(wav.data(), static_cast<qint64>(wav.size())) ==
               static_cast<qint64>(wav.size()) &&
           file.commit();
}

#ifdef _WIN32
bool Mci(const QString& command) {
    return mciSendStringW(reinterpret_cast<LPCWSTR>(command.utf16()), nullptr, 0, nullptr) == 0;
}
#else
bool Mci(const QString&) {
    return false;
}
#endif

// One looping track played through MCI.
class Track {
public:
    // fade_ms: how long the volume takes to rise each time the track starts or resumes.
    Track(QString alias_, int volume_, int fade_ms_)
        : alias(std::move(alias_)), volume(volume_), fade_ms(fade_ms_) {
        fade.setInterval(50);
        QObject::connect(&fade, &QTimer::timeout, [this] { StepFade(); });
    }

    const QString& Path() const {
        return path;
    }

    // A new full level (out of 1000); applied at once unless the track is still fading in.
    void SetLevel(int level) {
        level = std::clamp(level, 0, 1000);
        if (level == volume) {
            return;
        }
        volume = level;
        if (playing && !fade.isActive()) {
            SetVolume(volume);
        }
    }

    // False when the file couldn't be opened.
    bool Play(const QString& file) {
        if (file != path) {
            Close();
            if (!Mci(QStringLiteral("open \"%1\" type mpegvideo alias %2")
                         .arg(QDir::toNativeSeparators(file), alias))) {
                return false;
            }
            path = file;
        }
        if (!playing) {
            SetVolume(fade_ms > 0 ? 0 : volume);
            playing = Mci(QStringLiteral("play %1 repeat").arg(alias));
            if (playing && fade_ms > 0) {
                fade_clock.start();
                fade.start();
            }
        }
        return playing;
    }

    void Pause() {
        if (playing) {
            fade.stop();
            Mci(QStringLiteral("pause %1").arg(alias));
            playing = false;
        }
    }

    void Close() {
        fade.stop();
        if (!path.isEmpty()) {
            Mci(QStringLiteral("stop %1").arg(alias));
            Mci(QStringLiteral("close %1").arg(alias));
        }
        path.clear();
        playing = false;
    }

private:
    void SetVolume(int level) {
        Mci(QStringLiteral("setaudio %1 volume to %2").arg(alias).arg(level));
    }

    // Rises slowly from silence; eased so the start is gentle.
    void StepFade() {
        const double t = std::clamp(fade_clock.elapsed() / static_cast<double>(fade_ms), 0.0, 1.0);
        SetVolume(static_cast<int>(volume * t * t));
        if (t >= 1.0) {
            fade.stop();
        }
    }

    QString alias;
    int volume; // Out of 1000.
    int fade_ms;
    QString path;
    bool playing = false;
    QTimer fade;
    QElapsedTimer fade_clock;
};

class Player final : public QObject {
public:
    static Player& Instance() {
        static Player player;
        return player;
    }

    bool home = false;
    // Set by Release(): nothing plays again until a caller asks (Refresh(), SetHome(),
    // SetGame()), not when the ambience being composed is done, while a file is replaced or
    // Lichii quits.
    bool released = false;
    u64 game = 0;

    void Update() {
        const bool game_on = home && game != 0 && UISettings::values.channel_game_music.GetValue();
        const QString game_file = game_on ? Art::MusicPath(game) : QString{};
        const bool game_playing = !game_file.isEmpty() && game_track.Play(game_file);
        if (!game_playing) {
            game_track.Close();
        }

        const bool menu_on = home && UISettings::values.channel_music.GetValue();
        if (!menu_on) {
            menu_track.Close();
            return;
        }
        if (game_playing) {
            // The game's music takes over; the menu music carries on after it.
            menu_track.Pause();
            return;
        }
        // 50% on the slider is the level the music first came with (280 of 1000).
        menu_track.SetLevel(
            std::clamp(UISettings::values.channel_music_volume.GetValue(), 0, 100) * 280 / 50);
        // The player's own menu music, else Lichii's ambience.
        if (const QString own = Art::MenuMusicPath(); !own.isEmpty() && menu_track.Play(own)) {
            return;
        }
        const QString ambient = AmbientFile();
        if (QFileInfo::exists(ambient)) {
            menu_track.Play(ambient);
        } else if (!ambient_failed) {
            // Tried once per run: a folder that can't be written isn't composed for again.
            MakeAmbient(ambient);
        }
    }

    void Release() {
        released = true;
        game_track.Close();
        menu_track.Close();
    }

private:
    Player() {
        // Closed while the application still runs, not when statics are destroyed after it.
        if (QCoreApplication* app = QCoreApplication::instance()) {
            connect(app, &QCoreApplication::aboutToQuit, this, [this] { Release(); });
        }
    }
    ~Player() override {
        game_track.Close();
        menu_track.Close();
    }

    void MakeAmbient(const QString& path) {
        if (making) {
            return;
        }
        making = true;
        auto* watcher = new QFutureWatcher<bool>(this);
        connect(watcher, &QFutureWatcher<bool>::finished, this, [this, watcher] {
            watcher->deleteLater();
            const bool written = watcher->result();
            making = false;
            if (!written) {
                ambient_failed = true;
            } else if (!released) {
                Update();
            }
        });
        watcher->setFuture(QtConcurrent::run([path] { return WriteAmbient(path); }));
    }

    Track menu_track{QStringLiteral("lichii_menu_music"), 280, 6000};
    Track game_track{QStringLiteral("lichii_game_music"), 650, 1200};
    bool making = false;
    bool ambient_failed = false;
};

} // namespace

void SetHome(bool showing) {
    auto& player = Player::Instance();
    if (player.home != showing) {
        player.home = showing;
        player.released = false;
        player.Update();
    }
}

void SetGame(u64 program_id) {
    auto& player = Player::Instance();
    if (player.game != program_id) {
        player.game = program_id;
        player.released = false;
        player.Update();
    }
}

void Refresh() {
    auto& player = Player::Instance();
    player.released = false;
    player.Update();
}

void Release() {
    Player::Instance().Release();
}

bool CanPlay(const QString& file) {
#ifdef _WIN32
    const QString alias = QStringLiteral("lichii_music_check");
    if (!Mci(QStringLiteral("open \"%1\" type mpegvideo alias %2")
                 .arg(QDir::toNativeSeparators(file), alias))) {
        return false;
    }
    Mci(QStringLiteral("close %1").arg(alias));
    return true;
#else
    return QFileInfo(file).isFile();
#endif
}

} // namespace Channel::Music
