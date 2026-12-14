// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QByteArray>
#include <QColor>
#include <QPalette>
#include <QPixmap>
#include <QString>

// Small drawing helpers shared by the Online window, the menu bar entry and the toasts. All
// colors come from the palette (light/dark aware) except the conventional "online" green.
namespace OnlineUi {

// The picture cut to a circle, or the player's initials on a soft tinted disc when there is no
// picture. size is in device-independent pixels; the pixmap is rendered for device_pixel_ratio.
QPixmap Avatar(const QByteArray& image_bytes, const QString& name, int size,
               const QPalette& palette, qreal device_pixel_ratio = 1.0);
QPixmap Avatar(const QPixmap& picture, const QString& name, int size, const QPalette& palette,
               qreal device_pixel_ratio = 1.0);

// Draws a presence dot (with a ring in the window color) at the bottom-right of an avatar.
void AddStatusDot(QPixmap& avatar, int status, const QPalette& palette);

// 0 offline, 1 online, 2 playing.
QColor StatusColor(int status, const QPalette& palette);

// "just now", "5 min ago", "3 h ago", "2 days ago", or a date.
QString RelativeTime(const QString& rfc3339);

// The palette's text color blended toward the window color, for secondary lines.
QColor MutedText(const QPalette& palette);

} // namespace OnlineUi
