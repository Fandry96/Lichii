// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/channel/host_checks.h"

#ifdef _WIN32
#include <QSettings>
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace Channel::HostChecks {

bool SteamRunning() {
#ifdef _WIN32
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok && !found;
         ok = Process32NextW(snapshot, &entry)) {
        found = _wcsicmp(entry.szExeFile, L"steam.exe") == 0;
    }
    CloseHandle(snapshot);
    return found;
#else
    return false;
#endif
}

bool GameBarTakesGuide() {
#ifdef _WIN32
    // Windows' own default is on when the value is missing.
    const QSettings game_bar(QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\GameBar"),
                             QSettings::NativeFormat);
    return game_bar.value(QStringLiteral("UseNexusForGameBarEnabled"), 1).toInt() != 0;
#else
    return false;
#endif
}

} // namespace Channel::HostChecks
