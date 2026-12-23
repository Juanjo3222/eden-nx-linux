// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "yuzu/online/online_firewall.h"

#include <QCoreApplication>
#include <QDir>
#include <QProcess>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace OnlineFirewall {

namespace {

// The executable path as a PowerShell single-quoted literal.
[[maybe_unused]] QString QuotedExe() {
    QString exe = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
    exe.replace(QStringLiteral("'"), QStringLiteral("''"));
    return QStringLiteral("'%1'").arg(exe);
}

// -EncodedCommand takes base64 of UTF-16LE, which sidesteps every quoting rule.
[[maybe_unused]] QString Encode(const QString& script) {
    const QByteArray utf16(reinterpret_cast<const char*>(script.utf16()),
                           static_cast<int>(script.size() * 2));
    return QString::fromLatin1(utf16.toBase64());
}

} // Anonymous namespace

State Query() {
#ifdef _WIN32
    const QString script =
        QStringLiteral("$p=%1;"
                       "$r=Get-NetFirewallApplicationFilter|Where-Object{$_.Program -eq $p}|"
                       "Get-NetFirewallRule|Where-Object{$_.Enabled -eq 'True' -and "
                       "$_.Direction -eq 'Inbound'};"
                       "if(-not $r){'none'}elseif($r|Where-Object{$_.Action -eq 'Block'})"
                       "{'blocked'}else{'allowed'}")
            .arg(QuotedExe());
    QProcess ps;
    ps.start(QStringLiteral("powershell.exe"),
             {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
              QStringLiteral("-EncodedCommand"), Encode(script)});
    if (!ps.waitForFinished(20000) || ps.exitCode() != 0) {
        ps.kill();
        return State::Unknown;
    }
    const QString out = QString::fromLocal8Bit(ps.readAllStandardOutput()).trimmed();
    if (out == QStringLiteral("blocked")) {
        return State::Blocked;
    }
    if (out == QStringLiteral("none")) {
        return State::NoRule;
    }
    if (out == QStringLiteral("allowed")) {
        return State::Allowed;
    }
#endif
    return State::Unknown;
}

bool Allow() {
#ifdef _WIN32
    const QString script =
        QStringLiteral("$p=%1;"
                       "$f=Get-NetFirewallApplicationFilter|Where-Object{$_.Program -eq $p};"
                       "$f|Get-NetFirewallRule|Where-Object{$_.Action -eq 'Block'}|"
                       "Set-NetFirewallRule -Action Allow -Profile Private,Public;"
                       "if(-not($f|Get-NetFirewallRule|Where-Object{$_.Action -eq 'Allow' -and "
                       "$_.Direction -eq 'Inbound'})){"
                       "New-NetFirewallRule -DisplayName 'Eden' -Direction Inbound -Program $p "
                       "-Action Allow -Profile Private,Public|Out-Null}")
            .arg(QuotedExe());
    const QString args =
        QStringLiteral("-NoProfile -NonInteractive -WindowStyle Hidden -EncodedCommand ") +
        Encode(script);
    const std::wstring params = args.toStdWString();

    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"runas";
    info.lpFile = L"powershell.exe";
    info.lpParameters = params.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || info.hProcess == nullptr) {
        return false; // declined at the UAC prompt
    }
    WaitForSingleObject(info.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    return code == 0;
#else
    return false;
#endif
}

} // namespace OnlineFirewall
