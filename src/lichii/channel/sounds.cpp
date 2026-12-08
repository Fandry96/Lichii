// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <vector>

#include <QElapsedTimer>

#include "lichii/channel/sounds.h"
#include "qt_common/config/uisettings.h"

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#endif

namespace Channel::Sounds {

namespace {

constexpr int Rate = 22050;

struct Note {
    double frequency;
    double start; // Seconds.
    double length;
    double volume;
};

// A mono 16-bit WAV file in memory, built from a few decaying sine notes.
std::vector<char> Synthesise(std::initializer_list<Note> notes, double length) {
    const int samples = static_cast<int>(length * Rate);
    std::vector<short> pcm(static_cast<std::size_t>(samples));
    for (int i = 0; i < samples; ++i) {
        const double t = static_cast<double>(i) / Rate;
        double value = 0;
        for (const Note& note : notes) {
            const double local = t - note.start;
            if (local < 0 || local > note.length) {
                continue;
            }
            // A quick fade in avoids a click; the exponential tail sounds like a soft bell.
            const double attack = std::min(1.0, local / 0.003);
            const double decay = std::exp(-local / (note.length * 0.28));
            value += note.volume * attack * decay *
                     std::sin(2 * std::numbers::pi * note.frequency * local);
        }
        pcm[static_cast<std::size_t>(i)] =
            static_cast<short>(std::clamp(value, -1.0, 1.0) * 32767.0);
    }
    const auto data_bytes = static_cast<std::uint32_t>(pcm.size() * sizeof(short));
    std::vector<char> wav(44 + data_bytes);
    char* out = wav.data();
    const auto put32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(out + at, &v, 4); };
    const auto put16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(out + at, &v, 2); };
    std::memcpy(out, "RIFF", 4);
    put32(4, 36 + data_bytes);
    std::memcpy(out + 8, "WAVEfmt ", 8);
    put32(16, 16);
    put16(20, 1);         // PCM
    put16(22, 1);         // mono
    put32(24, Rate);
    put32(28, Rate * 2);  // bytes per second
    put16(32, 2);         // block align
    put16(34, 16);        // bits per sample
    std::memcpy(out + 36, "data", 4);
    put32(40, data_bytes);
    std::memcpy(out + 44, pcm.data(), data_bytes);
    return wav;
}

const std::vector<char>& HoverSound() {
    static const auto wav = Synthesise({{3135.96, 0.0, 0.032, 0.06}, {6271.9, 0.0, 0.012, 0.012}}, 0.036);
    return wav;
}

const std::vector<char>& ClickSound() {
    static const auto wav =
        Synthesise({{1760, 0.0, 0.05, 0.1}, {2637, 0.035, 0.07, 0.09}, {5274, 0.035, 0.025, 0.015}},
                   0.11);
    return wav;
}

void Play(const std::vector<char>& wav) {
    if (!UISettings::values.channel_sounds.GetValue()) {
        return;
    }
#ifdef _WIN32
    PlaySoundA(wav.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
#else
    (void)wav;
#endif
}

} // namespace

void Hover() {
    // Many moves in a row (a sweep of the pointer) tick at most this often.
    static QElapsedTimer last;
    if (last.isValid() && last.elapsed() < 45) {
        return;
    }
    last.start();
    Play(HoverSound());
}

void Click() {
    Play(ClickSound());
}

} // namespace Channel::Sounds
