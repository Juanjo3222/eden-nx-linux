// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QCoreApplication>
#include <QDateTime>
#include <QFont>
#include <QLocale>
#include <QPainter>
#include <QPainterPath>
#include <QRegularExpression>
#include <QStringList>

#include "yuzu/nextendo/nextendo_ui.h"

namespace OnlineUi {

namespace {

QString Initials(const QString& name) {
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        return QStringLiteral("?");
    }
    // Usernames are one word (letters, digits, '_' or '-'): split on those separators too.
    QStringList parts = trimmed.split(QRegularExpression(QStringLiteral("[\\s_\\-.]+")),
                                      Qt::SkipEmptyParts);
    QString out;
    if (parts.size() >= 2) {
        out = parts[0].left(1) + parts[1].left(1);
    } else {
        out = trimmed.left(2);
    }
    return out.toUpper();
}

bool IsDark(const QPalette& palette) {
    return palette.color(QPalette::Window).lightness() < 128;
}

QColor Mix(const QColor& a, const QColor& b, qreal t) {
    return QColor::fromRgbF(static_cast<float>(a.redF() * (1 - t) + b.redF() * t),
                            static_cast<float>(a.greenF() * (1 - t) + b.greenF() * t),
                            static_cast<float>(a.blueF() * (1 - t) + b.blueF() * t));
}

} // Anonymous namespace

QPixmap Avatar(const QPixmap& picture, const QString& name, int size, const QPalette& palette,
               qreal device_pixel_ratio) {
    const int pixels = qRound(size * device_pixel_ratio);
    QPixmap out(pixels, pixels);
    out.fill(Qt::transparent);

    QPainter painter(&out);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);

    QPainterPath circle;
    circle.addEllipse(QRectF(0, 0, pixels, pixels));

    if (!picture.isNull()) {
        painter.setClipPath(circle);
        const QPixmap scaled = picture.scaled(pixels, pixels, Qt::KeepAspectRatioByExpanding,
                                              Qt::SmoothTransformation);
        painter.drawPixmap((pixels - scaled.width()) / 2, (pixels - scaled.height()) / 2, scaled);
    } else {
        // A soft, name-stable tint so friends are easy to tell apart without loud colors.
        const int hue = static_cast<int>(qHash(name.toLower()) % 360);
        const QColor fill = IsDark(palette) ? QColor::fromHsl(hue, 70, 78)
                                            : QColor::fromHsl(hue, 90, 205);
        const QColor ink = IsDark(palette) ? QColor::fromHsl(hue, 60, 215)
                                           : QColor::fromHsl(hue, 80, 70);
        painter.setPen(Qt::NoPen);
        painter.setBrush(fill);
        painter.drawPath(circle);

        QFont font = painter.font();
        font.setBold(true);
        font.setPixelSize(qMax(8, pixels * 2 / 5));
        painter.setFont(font);
        painter.setPen(ink);
        painter.drawText(QRectF(0, 0, pixels, pixels), Qt::AlignCenter, Initials(name));
    }
    painter.end();

    out.setDevicePixelRatio(device_pixel_ratio);
    return out;
}

QPixmap Avatar(const QByteArray& image_bytes, const QString& name, int size,
               const QPalette& palette, qreal device_pixel_ratio) {
    QPixmap picture;
    if (!image_bytes.isEmpty()) {
        picture.loadFromData(image_bytes);
    }
    return Avatar(picture, name, size, palette, device_pixel_ratio);
}

void AddStatusDot(QPixmap& avatar, int status, const QPalette& palette) {
    if (avatar.isNull()) {
        return;
    }
    const qreal pixels = avatar.deviceIndependentSize().width();
    const qreal dot = qMax<qreal>(6.0, pixels * 0.28);
    const qreal ring = qMax<qreal>(1.5, dot * 0.18);

    QPainter painter(&avatar);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF rect(pixels - dot, pixels - dot, dot, dot);
    painter.setPen(QPen(palette.color(QPalette::Base), ring));
    painter.setBrush(StatusColor(status, palette));
    painter.drawEllipse(rect.adjusted(ring / 2, ring / 2, -ring / 2, -ring / 2));
}

QColor StatusColor(int status, const QPalette& palette) {
    switch (status) {
    case 2:
        return palette.color(QPalette::Highlight);
    case 1:
        return IsDark(palette) ? QColor(76, 186, 120) : QColor(46, 160, 92);
    default:
        return Mix(palette.color(QPalette::WindowText), palette.color(QPalette::Window), 0.6);
    }
}

QColor MutedText(const QPalette& palette) {
    return Mix(palette.color(QPalette::WindowText), palette.color(QPalette::Window), 0.4);
}

QString RelativeTime(const QString& rfc3339) {
    if (rfc3339.isEmpty()) {
        return {};
    }
    const QDateTime when = QDateTime::fromString(rfc3339, Qt::ISODate);
    if (!when.isValid()) {
        return {};
    }
    const qint64 seconds = when.secsTo(QDateTime::currentDateTimeUtc());
    const auto tr = [](const char* text, int n = -1) {
        return QCoreApplication::translate("OnlineUi", text, nullptr, n);
    };
    if (seconds < 60) {
        return tr("just now");
    }
    if (seconds < 3600) {
        return tr("%n min ago", static_cast<int>(seconds / 60));
    }
    if (seconds < 86400) {
        return tr("%n h ago", static_cast<int>(seconds / 3600));
    }
    if (seconds < 7 * 86400) {
        return tr("%n day(s) ago", static_cast<int>(seconds / 86400));
    }
    return QLocale().toString(when.toLocalTime().date(), QLocale::ShortFormat);
}

} // namespace OnlineUi
