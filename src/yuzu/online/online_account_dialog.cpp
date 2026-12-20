// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <thread>
#include <vector>

#include <QAbstractButton>
#include <QAction>
#include <QBuffer>
#include <QButtonGroup>
#include <QClipboard>
#include <QCursor>
#include <QDesktopServices>
#include <QEvent>
#include <QFileDialog>
#include <QFontMetrics>
#include <QFrame>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QImage>
#include <QImageReader>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QScrollBar>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include "common/online_account.h"
#include "core/core.h"
#include "hid_core/hid_core.h"
#include "qt_common/config/uisettings.h"
#include "yuzu/online/online_account_dialog.h"
#include "yuzu/online/online_controller.h"
#include "yuzu/online/online_games_widget.h"
#include "yuzu/online/online_ui.h"

namespace Api = WebService::OnlineApi;

// ---------------------------------------------------------------------------------------------
// Look
//
// The same colors as the website (src/assets/css/base.css there). The window is always dark,
// like the site, whatever theme the rest of Eden uses.

namespace {
namespace Theme {

constexpr const char* Paper = "#0b0b10";
constexpr const char* Raised = "#17171f";
constexpr const char* Surface = "#121219";
constexpr const char* Hover = "#14141c";
constexpr const char* Ink = "#f3f3f7";
constexpr const char* Ink2 = "#a9a9b8";
constexpr const char* Ink3 = "#74748a";
constexpr const char* InkHover = "#d9d9e3";
constexpr const char* OnInk = "#0b0b10";
constexpr const char* Line = "#24242f";
constexpr const char* Line2 = "#33334a";
constexpr const char* Accent = "#8b5cf6";
constexpr const char* AccentInk = "#c4b0ff";
constexpr const char* DangerInk = "#ff9aa9";
constexpr const char* DangerLine = "#4d2230";
constexpr const char* DangerTint = "#2a1418";

QColor Color(const char* hex) {
    return QColor(QString::fromLatin1(hex));
}

} // namespace Theme
} // Anonymous namespace

// Three dots between Eden and the site, as on the website's /connect page. While the browser is
// open they pulse from Eden towards the site.
class OnlineLinkDots : public QWidget {
public:
    explicit OnlineLinkDots(QWidget* parent) : QWidget(parent) {
        setFixedSize(42, 12);
    }

    void SetPhase(int new_phase) {
        phase = new_phase;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        for (int i = 0; i < 3; ++i) {
            const bool lit = phase == i;
            QColor color = Theme::Color(lit ? Theme::Accent : Theme::Ink3);
            color.setAlphaF(lit ? 1.0f : 0.55f);
            painter.setBrush(color);
            const qreal size = lit ? 7.0 : 6.0;
            const QPointF center(6 + i * 15, height() / 2.0);
            painter.drawEllipse(center, size / 2, size / 2);
        }
    }

private:
    int phase = -1; // -1: resting, 0..2: the lit dot
};

namespace {

constexpr int kBioMaxChars = 160;
constexpr int kBioMaxLines = 3;
constexpr int kFriendAvatarSize = 40;
constexpr int kRowAvatarSize = 40;
constexpr int kRailAvatarSize = 36;
constexpr int kProfileAvatarSize = 88;
constexpr int kPreviewAvatarSize = 64;
constexpr int kDetailAvatarSize = 96;

constexpr int PidRole = Qt::UserRole + 1;
constexpr int NameRole = Qt::UserRole + 2;
constexpr int CodeRole = Qt::UserRole + 3;
constexpr int SubtitleRole = Qt::UserRole + 4;
constexpr int StatusRole = Qt::UserRole + 5;
constexpr int AvatarRole = Qt::UserRole + 6;
constexpr int HeaderRole = Qt::UserRole + 7; // group headings in the friends list
constexpr int TickRole = Qt::UserRole + 8;

QLabel* Text(const QString& text, const char* role, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    if (role) {
        label->setProperty("role", QString::fromLatin1(role));
    }
    return label;
}

QPushButton* Button(const QString& text, const char* kind, QWidget* parent) {
    auto* button = new QPushButton(text, parent);
    button->setProperty("kind", QString::fromLatin1(kind));
    button->setCursor(Qt::PointingHandCursor);
    button->setAutoDefault(false);
    return button;
}

QFrame* Card(QWidget* parent, const char* name = "OnlineCard") {
    auto* card = new QFrame(parent);
    card->setObjectName(QString::fromLatin1(name));
    card->setAttribute(Qt::WA_StyledBackground);
    return card;
}

QFrame* Divider(QWidget* parent) {
    auto* line = new QFrame(parent);
    line->setObjectName(QStringLiteral("OnlineDivider"));
    line->setFixedHeight(1);
    return line;
}

// "Friends" with a quiet line under it, and optional actions on the right.
QWidget* PageHeader(const QString& title, QLabel** lede_out, const QString& lede,
                    QWidget* actions, QWidget* parent) {
    auto* header = new QWidget(parent);
    auto* text = new QVBoxLayout;
    text->setSpacing(4);
    text->addWidget(Text(title, "title", header));
    auto* lede_label = Text(lede, "muted", header);
    text->addWidget(lede_label);
    if (lede_out) {
        *lede_out = lede_label;
    }

    auto* layout = new QHBoxLayout(header);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(16);
    layout->addLayout(text, 1);
    if (actions) {
        actions->setParent(header);
        layout->addWidget(actions, 0, Qt::AlignBottom);
    }
    return header;
}

QLabel* EdenMark(int size, QWidget* parent) {
    auto* mark = new QLabel(parent);
    mark->setPixmap(QIcon(QStringLiteral(":/icons/default/256x256/eden.png"))
                        .pixmap(QSize(size, size), parent->devicePixelRatioF()));
    mark->setFixedSize(size, size);
    return mark;
}

// The website's mark: a violet rounded square with a white one inside.
QLabel* SiteMark(int size, QWidget* parent) {
    const qreal ratio = parent->devicePixelRatioF();
    QPixmap pixmap(qRound(size * ratio), qRound(size * ratio));
    pixmap.fill(Qt::transparent);
    pixmap.setDevicePixelRatio(ratio);

    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    const qreal unit = size / 32.0;
    painter.setBrush(Theme::Color(Theme::Accent));
    painter.drawRoundedRect(QRectF(0, 0, size, size), 9 * unit, 9 * unit);
    painter.setBrush(Qt::white);
    painter.drawRoundedRect(QRectF(9 * unit, 9 * unit, 14 * unit, 14 * unit), 4 * unit, 4 * unit);
    painter.end();

    auto* mark = new QLabel(parent);
    mark->setPixmap(pixmap);
    mark->setFixedSize(size, size);
    return mark;
}

// An on/off switch like the website's settings toggles.
class Switch : public QAbstractButton {
public:
    explicit Switch(QWidget* parent) : QAbstractButton(parent) {
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
    }

    QSize sizeHint() const override {
        return QSize(42, 24);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const QRectF track = QRectF(rect()).adjusted(1, 1, -1, -1);
        painter.setPen(hasFocus() ? QPen(Theme::Color(Theme::AccentInk), 1.5)
                                  : QPen(Qt::NoPen));
        painter.setBrush(Theme::Color(isChecked() ? Theme::Accent : Theme::Line2));
        painter.drawRoundedRect(track, track.height() / 2, track.height() / 2);

        const qreal knob = track.height() - 6;
        const qreal x = isChecked() ? track.right() - 3 - knob : track.left() + 3;
        painter.setPen(Qt::NoPen);
        painter.setBrush(Qt::white);
        painter.drawEllipse(QRectF(x, track.top() + 3, knob, knob));
    }
};

// Match Pando's badge colors while keeping the staff badge in the theme accent.
QColor TickColor(const QString& tick) {
    if (tick == QLatin1String("gold")) {
        return QColor(0xe8, 0xb4, 0x3a);
    }
    if (tick == QLatin1String("silver")) {
        return QColor(0xa9, 0xb0, 0xbc);
    }
    if (tick == QLatin1String("blue")) {
        return QColor(0x16, 0x88, 0xd6);
    }
    return Theme::Color(Theme::Accent);
}

void PaintBadge(QPainter& painter, const QRectF& box, const QString& tick) {
    if (tick.isEmpty()) {
        return;
    }
    static const QPointF rosette[] = {
        {10.0, 1.5},  {12.2, 3.1},  {14.9, 3.0},  {15.8, 5.6},  {18.0, 7.2},
        {17.2, 9.8},  {18.0, 12.4}, {15.8, 14.0}, {14.9, 16.6}, {12.2, 16.5},
        {10.0, 18.5}, {7.8, 16.9},  {5.1, 17.0},  {4.2, 14.4},  {2.0, 12.8},
        {2.8, 10.2},  {2.0, 7.6},   {4.2, 6.0},   {5.1, 3.4},   {7.8, 3.5},
    };
    const qreal unit = box.width() / 20.0;
    const auto at = [&box, unit](qreal x, qreal y) {
        return box.topLeft() + QPointF(x * unit, y * unit);
    };

    QPolygonF shape;
    for (const QPointF& point : rosette) {
        shape << at(point.x(), point.y());
    }
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(TickColor(tick));
    painter.drawPolygon(shape);

    const bool light = tick == QLatin1String("gold") || tick == QLatin1String("silver");
    QPen pen(light ? Theme::Color(Theme::Paper) : QColor(Qt::white), 1.9 * unit);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    QPolygonF mark;
    mark << at(6.6, 10.2) << at(8.9, 12.5) << at(13.5, 7.6);
    painter.drawPolyline(mark);
    painter.restore();
}

QString TickLabel(const QString& tick) {
    if (tick == QLatin1String("gold")) {
        return OnlineAccountDialog::tr("Founder");
    }
    if (tick == QLatin1String("silver")) {
        return OnlineAccountDialog::tr("Admin");
    }
    if (tick == QLatin1String("accent")) {
        return OnlineAccountDialog::tr("Staff");
    }
    return OnlineAccountDialog::tr("Verified");
}

// A small label holding the badge, placed after a name. Hidden when there is no badge.
QLabel* BadgeLabel(int size, QWidget* parent) {
    auto* label = new QLabel(parent);
    label->setFixedSize(size, size);
    label->hide();
    return label;
}

void SetBadge(QLabel* label, const std::string& tick_text) {
    if (!label) {
        return;
    }
    const QString tick = QString::fromStdString(tick_text);
    label->setVisible(!tick.isEmpty());
    if (tick.isEmpty()) {
        return;
    }
    const qreal ratio = label->devicePixelRatioF();
    const int size = label->width();
    QPixmap pixmap(qRound(size * ratio), qRound(size * ratio));
    pixmap.fill(Qt::transparent);
    pixmap.setDevicePixelRatio(ratio);
    QPainter painter(&pixmap);
    PaintBadge(painter, QRectF(0, 0, size, size), tick);
    painter.end();
    label->setPixmap(pixmap);
    label->setToolTip(TickLabel(tick));
}

// "name ✓" on one line: the name label, its badge, then nothing.
QHBoxLayout* NameWithBadge(QLabel* name, QLabel* badge) {
    auto* row = new QHBoxLayout;
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(6);
    row->addWidget(name);
    row->addWidget(badge, 0, Qt::AlignVCenter);
    row->addStretch(1);
    return row;
}

// Line icons for the rail, drawn like the website's (24-unit box, 1.7 stroke, round ends).
enum class NavGlyph { Friends, Requests, AddFriend, Profile, CurrentRoom, Games };

QPixmap NavIconPixmap(NavGlyph glyph, const QColor& color, int size, qreal ratio) {
    QPixmap pixmap(qRound(size * ratio), qRound(size * ratio));
    pixmap.fill(Qt::transparent);
    pixmap.setDevicePixelRatio(ratio);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(size / 24.0, size / 24.0);
    QPen pen(color, 1.7);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);

    switch (glyph) {
    case NavGlyph::Games:
        painter.drawRoundedRect(QRectF(2.5, 7, 19, 12), 4, 4);
        painter.drawLine(QPointF(6, 13), QPointF(12, 13));
        painter.drawLine(QPointF(9, 10), QPointF(9, 16));
        painter.drawEllipse(QPointF(16, 11.5), 0.7, 0.7);
        painter.drawEllipse(QPointF(18.5, 14), 0.7, 0.7);
        break;
    case NavGlyph::CurrentRoom:
        painter.drawRoundedRect(QRectF(3, 4, 18, 13), 2.5, 2.5);
        painter.drawLine(QPointF(8, 21), QPointF(16, 21));
        painter.drawLine(QPointF(12, 17), QPointF(12, 21));
        break;
    case NavGlyph::Friends:
        painter.drawEllipse(QPointF(9, 8), 3.4, 3.4);
        painter.drawArc(QRectF(2.5, 13.5, 13, 11), 0, 180 * 16);
        painter.drawEllipse(QPointF(16.5, 8.5), 2.6, 2.6);
        painter.drawArc(QRectF(13.5, 14, 8.5, 9), 0, 110 * 16);
        break;
    case NavGlyph::Requests: {
        painter.drawRoundedRect(QRectF(3.5, 5, 17, 14), 2.5, 2.5);
        QPainterPath tray;
        tray.moveTo(3.5, 13);
        tray.lineTo(8, 13);
        tray.lineTo(9.5, 15.5);
        tray.lineTo(14.5, 15.5);
        tray.lineTo(16, 13);
        tray.lineTo(20.5, 13);
        painter.drawPath(tray);
        break;
    }
    case NavGlyph::AddFriend:
        painter.drawEllipse(QPointF(10, 8), 3.4, 3.4);
        painter.drawArc(QRectF(3.5, 13.5, 13, 11), 0, 180 * 16);
        painter.drawLine(QPointF(19, 7), QPointF(19, 13));
        painter.drawLine(QPointF(16, 10), QPointF(22, 10));
        break;
    case NavGlyph::Profile:
        painter.drawEllipse(QPointF(12, 12), 9, 9);
        painter.drawEllipse(QPointF(12, 10), 3, 3);
        painter.drawArc(QRectF(6.8, 14.6, 10.4, 9), 35 * 16, 110 * 16);
        break;
    }
    painter.end();
    return pixmap;
}

QIcon NavIcon(NavGlyph glyph, qreal ratio) {
    QIcon icon;
    icon.addPixmap(NavIconPixmap(glyph, Theme::Color(Theme::Ink2), 18, ratio), QIcon::Normal,
                   QIcon::Off);
    icon.addPixmap(NavIconPixmap(glyph, Theme::Color(Theme::Ink), 18, ratio), QIcon::Normal,
                   QIcon::On);
    return icon;
}

// A round picture with a ring in the card's color, so it can sit over the profile cover.
QPixmap Ringed(const QPixmap& avatar, int size, int ring, qreal ratio) {
    const int outer = size + ring * 2;
    QPixmap pixmap(qRound(outer * ratio), qRound(outer * ratio));
    pixmap.fill(Qt::transparent);
    pixmap.setDevicePixelRatio(ratio);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Theme::Color(Theme::Surface));
    painter.drawEllipse(QRectF(0, 0, outer, outer));
    painter.drawPixmap(QRect(ring, ring, size, size), avatar);
    painter.end();
    return pixmap;
}

// The welcome page: the window's color with a soft violet light from the top, as on the
// website's hero.
class GlowPage : public QWidget {
public:
    using QWidget::QWidget;

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        const QPointF center(width() / 2.0, -height() * 0.1);
        QRadialGradient glow(center, std::max(width(), height()) * 0.75);
        QColor violet = Theme::Color(Theme::Accent);
        violet.setAlphaF(0.22f);
        glow.setColorAt(0.0, violet);
        violet.setAlphaF(0.06f);
        glow.setColorAt(0.5, violet);
        violet.setAlphaF(0.0f);
        glow.setColorAt(1.0, violet);
        painter.fillRect(rect(), glow);
    }
};

// The band across the top of the profile card: the site's violet fading into the card, with
// rounded top corners to fit inside it.
class ProfileCover : public QWidget {
public:
    using QWidget::QWidget;

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const qreal band = 84;
        const qreal radius = 15;
        QPainterPath path;
        path.moveTo(0, band);
        path.lineTo(0, radius);
        path.quadTo(0, 0, radius, 0);
        path.lineTo(width() - radius, 0);
        path.quadTo(width(), 0, width(), radius);
        path.lineTo(width(), band);
        path.closeSubpath();
        QLinearGradient fill(0, 0, width(), band);
        fill.setColorAt(0.0, Theme::Color(Theme::Accent));
        fill.setColorAt(0.55, QColor(0x4b, 0x2e, 0x9a));
        fill.setColorAt(1.0, QColor(0x1e, 0x16, 0x36));
        painter.fillPath(path, fill);

        // A few faint rings, like light on the band.
        painter.setClipPath(path);
        painter.setPen(QPen(QColor(255, 255, 255, 18), 1.2));
        painter.setBrush(Qt::NoBrush);
        for (int i = 0; i < 4; ++i) {
            const qreal r = 60 + i * 34;
            painter.drawEllipse(QPointF(width() - 70, 10), r, r);
        }
    }
};

// One friend: round picture with a presence dot, name, and what they're doing. Group headings
// ("ONLINE 2") are drawn as small muted labels.
class FriendDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override {
        return QSize(option.rect.width(), index.data(HeaderRole).toBool() ? 38 : 62);
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);

        if (index.data(HeaderRole).toBool()) {
            QFont font = option.font;
            font.setPixelSize(11);
            font.setWeight(QFont::DemiBold);
            font.setLetterSpacing(QFont::AbsoluteSpacing, 1.0);
            painter->setFont(font);
            painter->setPen(Theme::Color(Theme::Ink3));
            painter->drawText(option.rect.adjusted(12, 0, -12, -6),
                              Qt::AlignLeft | Qt::AlignBottom,
                              index.data(Qt::DisplayRole).toString());
            painter->restore();
            return;
        }

        const QRect row = option.rect.adjusted(0, 1, 0, -1);
        const bool hovered = option.state.testFlag(QStyle::State_MouseOver);
        const bool selected = option.state.testFlag(QStyle::State_Selected);
        if (selected) {
            painter->setPen(QPen(Theme::Color(Theme::Line2), 1));
            painter->setBrush(Theme::Color(Theme::Raised));
            painter->drawRoundedRect(QRectF(row).adjusted(0.5, 0.5, -0.5, -0.5), 12, 12);
            painter->setPen(Qt::NoPen);
            painter->setBrush(Theme::Color(Theme::Accent));
            painter->drawRoundedRect(QRectF(row.left() + 1, row.top() + 16, 3, row.height() - 32),
                                     1.5, 1.5);
        } else if (hovered) {
            painter->setPen(Qt::NoPen);
            painter->setBrush(Theme::Color(Theme::Hover));
            painter->drawRoundedRect(row, 12, 12);
        }

        const QPixmap avatar = index.data(AvatarRole).value<QPixmap>();
        const QRect avatar_rect(row.left() + 12, row.center().y() - kFriendAvatarSize / 2 + 1,
                                kFriendAvatarSize, kFriendAvatarSize);
        painter->drawPixmap(avatar_rect, avatar);

        // A "more" hint on the right while hovering: clicking it opens the friend's menu.
        const int more_width = hovered ? 40 : 0;
        if (hovered) {
            painter->setPen(Qt::NoPen);
            painter->setBrush(Theme::Color(Theme::Ink2));
            const QPointF center(row.right() - 22, row.center().y() + 1);
            for (int i = -1; i <= 1; ++i) {
                painter->drawEllipse(center + QPointF(i * 6, 0), 1.8, 1.8);
            }
        }

        const int text_left = avatar_rect.right() + 14;
        const int text_width = row.right() - text_left - 12 - more_width;

        QFont name_font = option.font;
        name_font.setPixelSize(14);
        name_font.setWeight(QFont::DemiBold);
        QFont sub_font = option.font;
        sub_font.setPixelSize(13);
        const QFontMetrics name_metrics(name_font);
        const QFontMetrics sub_metrics(sub_font);
        const int total = name_metrics.height() + 2 + sub_metrics.height();
        const int top = row.center().y() - total / 2 + 1;

        const QString tick = index.data(TickRole).toString();
        const int badge_room = tick.isEmpty() ? 0 : 22;
        const QString name = name_metrics.elidedText(index.data(NameRole).toString(),
                                                     Qt::ElideRight, text_width - badge_room);
        painter->setFont(name_font);
        painter->setPen(Theme::Color(Theme::Ink));
        painter->drawText(QRect(text_left, top, text_width, name_metrics.height()),
                          Qt::AlignLeft | Qt::AlignVCenter, name);
        if (!tick.isEmpty()) {
            const qreal x = text_left + name_metrics.horizontalAdvance(name) + 5;
            const qreal y = top + (name_metrics.height() - 15) / 2.0;
            PaintBadge(*painter, QRectF(x, y, 15, 15), tick);
        }

        const int status = index.data(StatusRole).toInt();
        painter->setFont(sub_font);
        painter->setPen(Theme::Color(status == 2   ? Theme::AccentInk
                                     : status == 1 ? Theme::Ink2
                                                   : Theme::Ink3));
        painter->drawText(QRect(text_left, top + name_metrics.height() + 2, text_width,
                                sub_metrics.height()),
                          Qt::AlignLeft | Qt::AlignVCenter,
                          sub_metrics.elidedText(index.data(SubtitleRole).toString(),
                                                 Qt::ElideRight, text_width));
        painter->restore();
    }
};

// "Playing Mario Kart 8 Deluxe on the Nintendo Switch" / "Online on the Eden Emulator" /
// "Last seen 3 h ago", worded like the website.
QString PresenceLine(const Api::Friend& person, const QString& game_name) {
    const bool on_switch = person.device == "Nintendo Switch";
    const bool on_eden = person.device == "Eden Emulator" ||
                         (person.device.empty() && person.where == "app");

    if (person.presence_status == 2 && !game_name.isEmpty()) {
        if (on_switch) {
            return OnlineAccountDialog::tr("Playing %1 on the Nintendo Switch").arg(game_name);
        }
        if (on_eden) {
            return OnlineAccountDialog::tr("Playing %1 on the Eden Emulator").arg(game_name);
        }
        return OnlineAccountDialog::tr("Playing %1").arg(game_name);
    }

    switch (person.presence_status) {
    case 1:
    case 2:
        if (on_switch) {
            return OnlineAccountDialog::tr("Online on the Nintendo Switch");
        }
        if (on_eden) {
            return OnlineAccountDialog::tr("Online on the Eden Emulator");
        }
        if (person.where == "web") {
            return OnlineAccountDialog::tr("Online on the website");
        }
        return OnlineAccountDialog::tr("Online");
    default: {
        const QString when = OnlineUi::RelativeTime(QString::fromStdString(person.last_seen));
        return when.isEmpty() ? OnlineAccountDialog::tr("Offline")
                              : OnlineAccountDialog::tr("Last seen %1").arg(when);
    }
    }
}

QByteArray ToBytes(const std::vector<u8>& data) {
    return QByteArray(reinterpret_cast<const char*>(data.data()),
                      static_cast<qsizetype>(data.size()));
}

void Restyle(QWidget* widget) {
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
}

void ClearRows(QVBoxLayout* layout) {
    while (QLayoutItem* item = layout->takeAt(0)) {
        delete item->widget();
        delete item;
    }
}

// A page that scrolls when the window is small, with the website's thin scrollbar.
QScrollArea* Scrolling(QWidget* body, QWidget* parent) {
    auto* scroll = new QScrollArea(parent);
    scroll->setObjectName(QStringLiteral("OnlineScroll"));
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    body->setObjectName(QStringLiteral("OnlineScrollBody"));
    body->setAttribute(Qt::WA_StyledBackground);
    scroll->setWidget(body);
    return scroll;
}

} // Anonymous namespace

OnlineAccountDialog::OnlineAccountDialog(OnlineController* controller_,
                                             Core::System& system_, QWidget* parent,
                                             int initial_page)
    : QDialog(parent), controller(controller_), system(system_) {
    setObjectName(QStringLiteral("OnlineWindow"));
    setWindowTitle(tr("Online"));
    setWindowIcon(QIcon(QStringLiteral(":/icons/default/256x256/eden.png")));
    setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
    setAttribute(Qt::WA_StyledBackground);
    resize(1060, 680);
    setMinimumSize(900, 580);

    ApplyStyle();

    root = new QStackedWidget(this);
    // Painted with the window's colour, so the emulator's theme never shows through.
    root->setObjectName(QStringLiteral("OnlineRoot"));
    root->setAttribute(Qt::WA_StyledBackground);
    root->addWidget(BuildWelcome());
    root->addWidget(BuildSignedIn());

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(root);

    message_timer.setSingleShot(true);
    connect(&message_timer, &QTimer::timeout, this, [this] {
        message_label->hide();
        welcome_notice->hide();
    });

    dots_timer.setInterval(260);
    connect(&dots_timer, &QTimer::timeout, this, [this] {
        dots_phase = (dots_phase + 1) % 3;
        welcome_dots->SetPhase(dots_phase);
    });

    connect(controller, &OnlineController::AccountLinked, this,
            &OnlineAccountDialog::OnLinkStateChanged);
    connect(controller, &OnlineController::AccountUnlinked, this,
            &OnlineAccountDialog::OnLinkStateChanged);
    connect(controller, &OnlineController::AccountUpdated, this, [this] {
        UpdateAccount();
        LoadProfileFields();
    });
    connect(controller, &OnlineController::FriendsUpdated, this, [this] {
        UpdateFriends();
        UpdateRequests();
        UpdateCounts();
        UpdateCurrentRoom();
    });
    connect(controller, &OnlineController::StatusChanged, this,
            [this](const QString& message) { ShowMessage(message); });
    connect(controller, &OnlineController::SignInUrlReady, this, [this](const QString& url) {
        sign_in_url = url;
        reopen_sign_in_link->show();
        if (copy_sign_in_when_ready) {
            CopySignInLink();
        }
    });
    connect(controller, &OnlineController::SignInFinished, this, [this] {
        sign_in_url.clear();
        copy_sign_in_when_ready = false;
        SetWaitingForBrowser(false);
    });

    // Friends refresh a little faster while the window is open.
    refresh_timer.setInterval(15000);
    connect(&refresh_timer, &QTimer::timeout, controller, &OnlineController::RefreshFriendCache);
    connect(&refresh_timer, &QTimer::timeout, this, &OnlineAccountDialog::RefreshActivity);
    refresh_timer.start();

    OnLinkStateChanged();
    ShowPage(initial_page);
    controller->RefreshAccount();
    controller->RefreshFriendCache();
}

OnlineAccountDialog::~OnlineAccountDialog() {
    system.HIDCore().SetGuestInputSuspended(false);
}

void OnlineAccountDialog::changeEvent(QEvent* event) {
    // Otherwise the same physical controller drives this window and a running game at once.
    // The window is modeless, so only while it has the focus.
    if (event->type() == QEvent::ActivationChange) {
        system.HIDCore().SetGuestInputSuspended(isActiveWindow());
    }
    QDialog::changeEvent(event);
}

void OnlineAccountDialog::ShowPage(int page) {
    if (!nav || !nav->button(page)) {
        return;
    }
    nav->button(page)->setChecked(true);
    pages->setCurrentIndex(page);
    if (auto* scroll = qobject_cast<QScrollArea*>(pages->widget(page))) {
        scroll->verticalScrollBar()->setValue(0);
    }
    if (page == kProfilePage) {
        LoadProfileFields();
    } else if (page == kCurrentRoomPage) {
        RefreshActivity();
    } else if (page == kGamesPage) {
        RefreshActivity();
    }
}

void OnlineAccountDialog::ApplyStyle() {
    QFont base = font();
    base.setFamilies({QStringLiteral("Segoe UI Variable Text"), QStringLiteral("Segoe UI"),
                      QStringLiteral("Inter"), QStringLiteral("Noto Sans")});
    base.setPixelSize(14);
    setFont(base);

    // The avatars draw their presence ring in the Base color and the "playing" dot in Highlight.
    QPalette colors = palette();
    colors.setColor(QPalette::Window, Theme::Color(Theme::Paper));
    colors.setColor(QPalette::Base, Theme::Color(Theme::Paper));
    colors.setColor(QPalette::WindowText, Theme::Color(Theme::Ink));
    colors.setColor(QPalette::Text, Theme::Color(Theme::Ink));
    colors.setColor(QPalette::PlaceholderText, Theme::Color(Theme::Ink3));
    colors.setColor(QPalette::Highlight, Theme::Color(Theme::Accent));
    colors.setColor(QPalette::HighlightedText, Qt::white);
    setPalette(colors);

    QString sheet = QStringLiteral(R"(
        #OnlineWindow, #OnlineRoot, #OnlinePage { background: $paper$; }
        #OnlinePage QWidget { background: transparent; }
        #OnlineWindow QLabel { color: $ink$; background: transparent; border: none; }
        #OnlineWindow QLabel[role="muted"] { color: $ink2$; }
        #OnlineWindow QLabel[role="faint"] { color: $ink3$; font-size: 13px; }
        #OnlineWindow QLabel[role="title"] { font-size: 26px; font-weight: 600; }
        #OnlineWindow QLabel[role="hero"] { font-size: 30px; font-weight: 600; }
        #OnlineWindow QLabel[role="name"] { font-size: 20px; font-weight: 600; }
        #OnlineWindow QLabel[role="strong"] { font-size: 14px; font-weight: 600; }
        #OnlineWindow QLabel[role="eyebrow"] {
            color: $ink3$; font-size: 11px; font-weight: 600; letter-spacing: 1px;
        }
        #OnlineWindow QLabel[role="code"] {
            font-family: "Cascadia Mono", Consolas, monospace; font-size: 18px; font-weight: 600;
        }
        #OnlineWindow QLabel[role="error"] { color: $dangerink$; font-size: 13px; }

        #OnlineWindow #OnlineRail { background: $paper$; border-right: 1px solid $line$; }
        #OnlineWindow #OnlineWordmark { font-size: 17px; font-weight: 600; }

        #OnlineWindow QPushButton#OnlineNavButton {
            text-align: left; padding: 0 14px; min-height: 40px; border: none;
            border-radius: 10px; color: $ink2$; background: transparent; font-size: 14px;
            font-weight: 500;
        }
        #OnlineWindow QPushButton#OnlineNavButton:hover { background: $hover$; color: $ink$; }
        #OnlineWindow #OnlineListCard { background: $surface$; border: 1px solid $line$; border-radius: 16px; }
        #OnlineWindow #OnlineDetail { background: $surface$; border: 1px solid $line$; border-radius: 16px; }
        #OnlineWindow QPushButton#OnlineNavButton:checked {
            background: $raised$; color: $ink$; font-weight: 600;
        }
        #OnlineWindow #OnlineBadge {
            background: $accent$; color: #ffffff; border-radius: 9px; padding: 0 6px;
            min-height: 18px; max-height: 18px; font-size: 11px; font-weight: 700;
        }

        #OnlineWindow QPushButton#OnlineMe {
            background: transparent; border: 1px solid $line$; border-radius: 14px;
            min-height: 56px; padding: 0; text-align: left;
        }
        #OnlineWindow QPushButton#OnlineMe:hover { background: $hover$; border-color: $line2$; }

        #OnlineWindow QPushButton {
            min-height: 38px; padding: 0 18px; border-radius: 19px;
            font-size: 13px; font-weight: 600;
        }
        #OnlineWindow QPushButton[size="large"] {
            min-height: 48px; border-radius: 24px; font-size: 14px;
        }
        #OnlineWindow QPushButton#OnlineFavorite {
            min-height: 28px; min-width: 28px; max-width: 28px;
            padding: 0; border-radius: 14px; font-size: 20px; color: $accentink$;
        }
        #OnlineWindow QPushButton#OnlineFavorite:disabled { color: $ink3$; }
        #OnlineWindow QPushButton[kind="primary"] {
            background: $ink$; color: $onink$; border: none;
        }
        #OnlineWindow QPushButton[kind="primary"]:hover { background: $inkhover$; }
        #OnlineWindow QPushButton[kind="primary"]:disabled { background: $line2$; color: $ink2$; }
        #OnlineWindow QPushButton[kind="line"] {
            background: transparent; color: $ink$; border: 1px solid $line2$;
        }
        #OnlineWindow QPushButton[kind="line"]:hover { background: $hover$; border-color: $ink3$; }
        #OnlineWindow QPushButton[kind="line"]:disabled { color: $ink3$; border-color: $line$; }
        #OnlineWindow QPushButton[kind="ghost"] {
            background: transparent; color: $ink2$; border: none; padding: 0 10px;
        }
        #OnlineWindow QPushButton[kind="ghost"]:hover { color: $ink$; }
        #OnlineWindow QPushButton[kind="ghost"]:disabled { color: $ink3$; }
        #OnlineWindow QPushButton[kind="danger"] {
            background: transparent; color: $dangerink$; border: 1px solid $dangerline$;
        }
        #OnlineWindow QPushButton[kind="danger"]:hover { background: $dangertint$; }
        #OnlineWindow QPushButton:focus { outline: none; }
        #OnlineWindow QPushButton[kind="line"]:focus, #OnlineWindow QPushButton[kind="ghost"]:focus,
        #OnlineWindow QPushButton[kind="danger"]:focus { border: 1px solid $accent$; }

        #OnlineWindow #OnlineSegment {
            background: $surface$; border: 1px solid $line$; border-radius: 21px;
        }
        #OnlineWindow QPushButton[kind="segment"] {
            min-height: 32px; border-radius: 16px; padding: 0 16px; background: transparent;
            color: $ink2$; border: none;
        }
        #OnlineWindow QPushButton[kind="segment"]:hover { color: $ink$; }
        #OnlineWindow QPushButton[kind="segment"]:checked { background: $raised$; color: $ink$; }

        #OnlineWindow QLineEdit, #OnlineWindow QPlainTextEdit {
            background: $surface$; color: $ink$; border: 1px solid $line2$; border-radius: 12px;
            padding: 0 14px; min-height: 44px; font-size: 14px;
            selection-background-color: $accent$; selection-color: #ffffff;
        }
        #OnlineWindow QLineEdit[shape="pill"] { border-radius: 22px; padding: 0 18px; }
        #OnlineWindow QPlainTextEdit { padding: 8px 10px; }
        #OnlineWindow QLineEdit:focus, #OnlineWindow QPlainTextEdit:focus {
            border-color: $accent$;
        }

        #OnlineWindow #OnlineCard { background: $surface$; border: 1px solid $line$; border-radius: 16px; }
        #OnlineWindow #OnlineRow { background: $surface$; border: 1px solid $line$; border-radius: 14px; }
        #OnlineWindow #OnlineDivider { background: $line$; border: none; }
        #OnlineWindow #OnlineEmpty {
            color: $ink2$; border: 1px dashed $line2$; border-radius: 16px; padding: 28px;
        }
        #OnlineWindow #OnlineBanner {
            background: $raised$; border: 1px solid $line2$; border-radius: 12px;
            padding: 10px 14px; color: $ink$;
        }
        #OnlineWindow #OnlineBanner[error="true"] {
            background: $dangertint$; border-color: $dangerline$; color: $dangerink$;
        }

        #OnlineWindow #OnlineList { background: transparent; border: none; outline: none; }
        #OnlineWindow #OnlineScroll { background: transparent; border: none; }
        #OnlineWindow QScrollBar:vertical {
            background: transparent; width: 10px; margin: 4px 2px;
        }
        #OnlineWindow QScrollBar::handle:vertical {
            background: $line2$; border-radius: 3px; min-height: 32px;
        }
        #OnlineWindow QScrollBar::handle:vertical:hover { background: $ink3$; }
        #OnlineWindow QScrollBar::add-line, #OnlineWindow QScrollBar::sub-line { height: 0; }
        #OnlineWindow QScrollBar::add-page, #OnlineWindow QScrollBar::sub-page {
            background: none;
        }

        #OnlineWindow QMenu {
            background: $raised$; color: $ink$; border: 1px solid $line2$; border-radius: 10px;
            padding: 6px;
        }
        #OnlineWindow QMenu::item { padding: 8px 18px; border-radius: 6px; }
        #OnlineWindow QMenu::item:selected { background: $line2$; }
        #OnlineWindow QMenu::item:disabled { color: $ink2$; }
        #OnlineWindow QMenu::separator { height: 1px; background: $line2$; margin: 5px 8px; }
        #OnlineWindow QMessageBox { background: $raised$; }
        #OnlineWindow QToolTip {
            background: $raised$; color: $ink$; border: 1px solid $line2$; padding: 6px 8px;
        }
    )");

    const std::pair<const char*, const char*> tokens[] = {
        {"$paper$", Theme::Paper},          {"$raised$", Theme::Raised},
        {"$surface$", Theme::Surface},      {"$hover$", Theme::Hover},
        {"$ink$", Theme::Ink},              {"$ink2$", Theme::Ink2},
        {"$ink3$", Theme::Ink3},            {"$inkhover$", Theme::InkHover},
        {"$onink$", Theme::OnInk},          {"$line$", Theme::Line},
        {"$accentink$", Theme::AccentInk},
        {"$line2$", Theme::Line2},          {"$accent$", Theme::Accent},
        {"$dangerink$", Theme::DangerInk},  {"$dangerline$", Theme::DangerLine},
        {"$dangertint$", Theme::DangerTint},
    };
    for (const auto& [token, value] : tokens) {
        sheet.replace(QString::fromLatin1(token), QString::fromLatin1(value));
    }
    setStyleSheet(sheet);
}

// ---------------------------------------------------------------------------------------------
// Welcome (signed out)

QWidget* OnlineAccountDialog::BuildWelcome() {
    auto* page = new GlowPage;
    page->setObjectName(QStringLiteral("OnlinePage"));
    page->setAttribute(Qt::WA_StyledBackground);

    auto* column = new QWidget(page);
    column->setFixedWidth(400);

    welcome_dots = new OnlineLinkDots(column);
    auto* pair = new QHBoxLayout;
    pair->setSpacing(14);
    pair->addStretch(1);
    pair->addWidget(EdenMark(56, column));
    pair->addWidget(welcome_dots);
    pair->addWidget(SiteMark(52, column));
    pair->addStretch(1);

    welcome_title = Text(QString{}, "hero", column);
    welcome_title->setAlignment(Qt::AlignCenter);
    welcome_lede = Text(QString{}, "muted", column);
    welcome_lede->setAlignment(Qt::AlignCenter);

    sign_in_button = Button(tr("Sign in with browser"), "primary", column);
    sign_in_button->setProperty("size", QStringLiteral("large"));
    sign_in_button->setDefault(true);
    connect(sign_in_button, &QPushButton::clicked, this, [this] {
        SetWaitingForBrowser(true);
        controller->SignIn();
    });

    auto* create_button = Button(tr("Create an account"), "line", column);
    create_button->setProperty("size", QStringLiteral("large"));
    // Same browser flow as signing in, so Eden ends up signed in to the new account (and a
    // player already signed in on the website is not offered a second account).
    connect(create_button, &QPushButton::clicked, this, [this] {
        SetWaitingForBrowser(true);
        controller->SignIn(/*create_account=*/true);
    });

    // The manual path uses the same live authorization attempt and loopback callback.
    welcome_browser_options = new QWidget(column);
    auto* help = Text(tr("Having trouble? Copy this link into your browser."), "faint",
                      welcome_browser_options);
    help->setAlignment(Qt::AlignCenter);
    reopen_sign_in_link = Button(tr("Open the page again"), "ghost", welcome_browser_options);
    copy_sign_in_link = Button(tr("Copy sign-in link"), "line", welcome_browser_options);
    copy_sign_in_link->setFixedHeight(44);
    connect(reopen_sign_in_link, &QPushButton::clicked, this,
            [this] { QDesktopServices::openUrl(QUrl(sign_in_url)); });
    connect(copy_sign_in_link, &QPushButton::clicked, this, &OnlineAccountDialog::CopySignInLink);
    auto* options = new QVBoxLayout(welcome_browser_options);
    options->setContentsMargins(0, 0, 0, 4);
    options->setSizeConstraint(QLayout::SetMinimumSize);
    options->setSpacing(8);
    options->addWidget(help);
    options->addWidget(copy_sign_in_link);
    options->addWidget(reopen_sign_in_link);
    reopen_sign_in_link->hide();

    welcome_notice = Text(QString{}, "muted", column);
    welcome_notice->setAlignment(Qt::AlignCenter);
    welcome_notice->hide();

    auto* footnote = Text(tr("Eden never sees your password or e-mail."), "faint", column);
    footnote->setAlignment(Qt::AlignCenter);

    auto* layout = new QVBoxLayout(column);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addLayout(pair);
    layout->addSpacing(28);
    layout->addWidget(welcome_title);
    layout->addSpacing(10);
    layout->addWidget(welcome_lede);
    layout->addSpacing(30);
    layout->addWidget(sign_in_button);
    layout->addSpacing(10);
    layout->addWidget(create_button);
    layout->addSpacing(24);
    layout->addWidget(welcome_browser_options);
    layout->addWidget(welcome_notice);
    layout->addSpacing(22);
    layout->addWidget(footnote);

    auto* outer = new QVBoxLayout(page);
    outer->setContentsMargins(32, 32, 32, 32);
    outer->addStretch(1);
    outer->addWidget(column, 0, Qt::AlignHCenter);
    outer->addStretch(1);
    return page;
}

void OnlineAccountDialog::CopySignInLink() {
    if (sign_in_url.isEmpty()) {
        copy_sign_in_when_ready = true;
        copy_sign_in_link->setEnabled(false);
        copy_sign_in_link->setText(tr("Preparing link…"));
        SetWaitingForBrowser(true);
        if (!controller->SignInInProgress()) {
            controller->SignIn(/*create_account=*/true, /*open_browser=*/false);
        }
        return;
    }
    QUrl url(sign_in_url);
    QUrlQuery query(url);
    query.removeAllQueryItems(QStringLiteral("signup"));
    query.addQueryItem(QStringLiteral("signup"), QStringLiteral("1"));
    url.setQuery(query);
    QGuiApplication::clipboard()->setText(url.toString(QUrl::FullyEncoded));
    copy_sign_in_when_ready = false;
    copy_sign_in_link->setEnabled(true);
    copy_sign_in_link->setText(tr("Copy sign-in link"));
    ShowMessage(tr("Link copied. Paste it in your browser and keep Eden open."));
}

void OnlineAccountDialog::SetWaitingForBrowser(bool waiting) {
    sign_in_button->setEnabled(!waiting);
    sign_in_button->setText(waiting ? tr("Waiting for the browser…") : tr("Sign in with browser"));
    welcome_title->setText(waiting ? tr("Continue in your browser") : tr("Sign in to play online"));
    welcome_lede->setText(
        waiting ? tr("Approve Eden on the website. This window updates by itself.")
                : tr("Play online, see your friends and edit your profile from Eden. You approve "
                     "it on the website."));
    if (waiting) {
        dots_timer.start();
    } else {
        dots_timer.stop();
        welcome_dots->SetPhase(-1);
        reopen_sign_in_link->hide();
        copy_sign_in_link->setEnabled(true);
        copy_sign_in_link->setText(tr("Copy sign-in link"));
    }
}

// ---------------------------------------------------------------------------------------------
// Signed in: rail on the left, pages on the right

QWidget* OnlineAccountDialog::BuildRail() {
    auto* rail = new QFrame;
    rail->setObjectName(QStringLiteral("OnlineRail"));
    rail->setAttribute(Qt::WA_StyledBackground);
    rail->setFixedWidth(236);

    auto* wordmark = new QLabel(tr("Online"), rail);
    wordmark->setObjectName(QStringLiteral("OnlineWordmark"));
    auto* brand = new QHBoxLayout;
    brand->setContentsMargins(6, 0, 0, 0);
    brand->setSpacing(10);
    brand->addWidget(EdenMark(28, rail));
    brand->addWidget(wordmark, 1);

    nav = new QButtonGroup(this);
    nav->setExclusive(true);
    auto* links = new QVBoxLayout;
    links->setSpacing(2);
    struct NavigationItem {
        int page;
        QString label;
        NavGlyph glyph;
    };
    const NavigationItem navigation[] = {
        {kFriendsPage, tr("Friends"), NavGlyph::Friends},
        {kGamesPage, tr("Games"), NavGlyph::Games},
        {kCurrentRoomPage, tr("Current Room"), NavGlyph::CurrentRoom},
        {kRequestsPage, tr("Requests"), NavGlyph::Requests},
        {kAddFriendPage, tr("Add a friend"), NavGlyph::AddFriend},
        {kProfilePage, tr("Profile"), NavGlyph::Profile},
    };
    for (const auto& entry : navigation) {
        auto* link = new QPushButton(QStringLiteral(" ") + entry.label, rail);
        link->setObjectName(QStringLiteral("OnlineNavButton"));
        link->setIcon(NavIcon(entry.glyph, devicePixelRatioF()));
        link->setIconSize(QSize(18, 18));
        link->setCheckable(true);
        link->setCursor(Qt::PointingHandCursor);
        link->setAutoDefault(false);
        nav->addButton(link, entry.page);
        links->addWidget(link);
        if (entry.page == kRequestsPage) {
            requests_badge = new QLabel(link);
            requests_badge->setObjectName(QStringLiteral("OnlineBadge"));
            requests_badge->setAlignment(Qt::AlignCenter);
            requests_badge->setAttribute(Qt::WA_TransparentForMouseEvents);
            requests_badge->hide();
            auto* inside = new QHBoxLayout(link);
            inside->setContentsMargins(0, 0, 12, 0);
            inside->addStretch(1);
            inside->addWidget(requests_badge);
        }
    }
    connect(nav, &QButtonGroup::idClicked, this, &OnlineAccountDialog::ShowPage);

    // Who is signed in; opens the profile.
    auto* me = new QPushButton(rail);
    me->setObjectName(QStringLiteral("OnlineMe"));
    me->setCursor(Qt::PointingHandCursor);
    me->setAutoDefault(false);
    me->setToolTip(tr("Your profile"));
    connect(me, &QPushButton::clicked, this, [this] { ShowPage(kProfilePage); });
    me_avatar = new QLabel(me);
    me_avatar->setFixedSize(kRailAvatarSize, kRailAvatarSize);
    me_name = Text(QString{}, "strong", me);
    me_name->setWordWrap(false);
    me_badge = BadgeLabel(14, me);
    me_status = Text(QString{}, "faint", me);
    me_status->setWordWrap(false);
    me_status->setTextFormat(Qt::RichText);
    for (QWidget* child : {static_cast<QWidget*>(me_avatar), static_cast<QWidget*>(me_name),
                           static_cast<QWidget*>(me_badge), static_cast<QWidget*>(me_status)}) {
        child->setAttribute(Qt::WA_TransparentForMouseEvents);
    }
    auto* me_text = new QVBoxLayout;
    me_text->setSpacing(1);
    me_text->addLayout(NameWithBadge(me_name, me_badge));
    me_text->addWidget(me_status);
    auto* me_layout = new QHBoxLayout(me);
    me_layout->setContentsMargins(10, 9, 10, 9);
    me_layout->setSpacing(10);
    me_layout->addWidget(me_avatar);
    me_layout->addLayout(me_text, 1);

    auto* layout = new QVBoxLayout(rail);
    layout->setContentsMargins(14, 22, 14, 16);
    layout->setSpacing(0);
    layout->addLayout(brand);
    layout->addSpacing(26);
    layout->addLayout(links);
    layout->addStretch(1);
    game_count_button = Button(tr("Loading online players…"), "ghost", rail);
    game_count_button->setEnabled(false);
    game_count_button->setToolTip(tr("Players in games, on Eden and Nintendo Switch"));
    connect(game_count_button, &QPushButton::clicked, this, &OnlineAccountDialog::ShowGameCounts);
    connection_status = Text(tr("Checking connection…"), "faint", rail);
    connection_status->setToolTip(
        tr("HTTPS response time to Pando's server, not latency to another player."));
    layout->addWidget(game_count_button);
    layout->addWidget(connection_status);
    layout->addSpacing(14);
    layout->addWidget(me);
    return rail;
}

QWidget* OnlineAccountDialog::BuildSignedIn() {
    auto* page = new QWidget;
    page->setObjectName(QStringLiteral("OnlinePage"));
    page->setAttribute(Qt::WA_StyledBackground);

    pages = new QStackedWidget(page);
    pages->addWidget(BuildFriendsPage());
    pages->addWidget(BuildRequestsPage());
    pages->addWidget(BuildAddFriendPage());
    pages->addWidget(BuildProfilePage());
    pages->addWidget(BuildCurrentRoomPage());
    pages->addWidget(BuildGamesPage());

    message_label = new QLabel(page);
    message_label->setObjectName(QStringLiteral("OnlineBanner"));
    message_label->setTextFormat(Qt::PlainText);
    message_label->setWordWrap(true);
    message_label->hide();

    auto* body = new QVBoxLayout;
    body->setContentsMargins(36, 30, 36, 24);
    body->setSpacing(16);
    body->addWidget(message_label);
    body->addWidget(pages, 1);

    auto* layout = new QHBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(BuildRail());
    layout->addLayout(body, 1);
    return page;
}

QWidget* OnlineAccountDialog::BuildGamesPage() {
    auto* page = new QWidget;
    auto* header = PageHeader(tr("Games"), nullptr,
        tr("Live activity across Pando, on Eden and Nintendo Switch."), nullptr, page);
    games_widget = new OnlineGamesWidget(page);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(22);
    layout->addWidget(header);
    layout->addWidget(games_widget, 1);
    return page;
}

QWidget* OnlineAccountDialog::BuildCurrentRoomPage() {
    auto* body = new QWidget;
    auto* header = PageHeader(tr("Current Room"), &room_lede,
                             tr("Players sharing your current online session."), nullptr, body);
    auto* members = new QWidget(body);
    room_rows = new QVBoxLayout(members);
    room_rows->setContentsMargins(0, 0, 0, 0);
    room_rows->setSpacing(8);
    room_empty = Text(tr("Join an online session to see the other players here."), nullptr, body);
    room_empty->setObjectName(QStringLiteral("OnlineEmpty"));
    room_empty->setAlignment(Qt::AlignCenter);
    auto* layout = new QVBoxLayout(body);
    layout->setContentsMargins(0, 0, 6, 0);
    layout->setSpacing(0);
    layout->addWidget(header);
    layout->addSpacing(26);
    layout->addWidget(room_empty);
    layout->addWidget(members);
    layout->addStretch(1);
    return Scrolling(body, nullptr);
}

void OnlineAccountDialog::RefreshActivity() {
    if (activity_loading) {
        return;
    }
    activity_loading = true;
    const auto account = Common::OnlineAccount::GetPid();
    const auto title = controller->GetLocalAppId();
    if (activity_account != account || activity_title != title) {
        current_room = {};
        UpdateCurrentRoom();
    }

    struct Activity {
        std::optional<int> latency;
        Api::OnlineGameList games;
        Api::CurrentRoom room;
    };
    auto* task = new QFutureWatcher<Activity>(this);
    connect(task, &QFutureWatcher<Activity>::finished, this, [this, task, account, title] {
        auto result = task->result();
        task->deleteLater();
        activity_loading = false;
        if (account != Common::OnlineAccount::GetPid() || title != controller->GetLocalAppId()) {
            RefreshActivity();
            return;
        }
        connection_status->setText(result.latency ? tr("Connected · %1 ms").arg(*result.latency)
                                                 : tr("Server unreachable"));
        qint64 total = 0;
        for (const auto& game : result.games.games) {
            total += game.players;
        }
        game_count_button->setText(result.games.ok ? tr("%1 playing online").arg(total)
                                                 : tr("Player count unavailable"));
        game_count_button->setEnabled(true);
        games_widget->SetGames(std::move(result.games));
        activity_account = account;
        activity_title = title;
        current_room = std::move(result.room);
        UpdateCurrentRoom();
    });
    task->setFuture(QtConcurrent::run([account, title] {
        Activity result;
        result.latency = Api::PingBackend();
        result.games = Api::GetOnlineGames();
        if (account != 0) {
            result.room = Api::GetCurrentRoom(title);
        }
        return result;
    }));
}

void OnlineAccountDialog::ShowGameCounts() {
    ShowPage(kGamesPage);
}

void OnlineAccountDialog::UpdateCurrentRoom() {
    if (!room_rows) {
        return;
    }
    ClearRows(room_rows);
    room_lede->setText(tr("Players sharing your current online session."));
    room_empty->show();
    if (!controller->IsLinked() || controller->GetLocalAppId().empty()) {
        room_empty->setText(tr("Join an online session to see the other players here."));
        return;
    }
    if (!current_room.queried) {
        room_empty->setText(current_room.error.empty() ? tr("Loading room information…")
                                                      : QString::fromStdString(current_room.error));
        return;
    }
    if (current_room.players.empty()) {
        room_empty->setText(current_room.reported
            ? tr("No session reported yet. Join an online session, then wait for the next update.")
            : tr("Room information is not available for this game right now."));
        return;
    }

    QString mode = tr("Online room");
    if (current_room.mode == "arena") {
        mode = tr("Battle Arena");
    } else if (current_room.mode == "quickplay") {
        mode = tr("Quickplay");
    } else if (current_room.mode == "tournament") {
        mode = tr("Online Tourney");
    }
    QString room_name = current_room.private_room ? tr("Private room") : tr("Public room");
    if (!current_room.private_room && !current_room.join_code.empty()) {
        room_name = tr("Room: %1").arg(QString::fromStdString(current_room.join_code));
    }
    room_lede->setText(tr("%1 · %2 · %n player(s)", nullptr,
                          static_cast<int>(current_room.players.size())).arg(mode, room_name));
    room_empty->hide();
    const auto& friends = controller->Friends();
    for (const auto& person : current_room.players) {
        const auto matches = [&person](const Api::Friend& entry) { return entry.pid == person.pid; };
        const auto friend_entry = std::find_if(friends.friends.begin(), friends.friends.end(), matches);
        const bool is_friend = friend_entry != friends.friends.end();
        const bool is_me = person.pid == Common::OnlineAccount::GetPid();
        const bool received = std::any_of(friends.requests.begin(), friends.requests.end(), matches);
        const bool sent = std::any_of(friends.sent.begin(), friends.sent.end(), matches);
        auto* row = Card(nullptr, "OnlineRow");
        auto* avatar = new QLabel(row);
        avatar->setFixedSize(kRowAvatarSize, kRowAvatarSize);
        avatar->setPixmap(AvatarFor(person, kRowAvatarSize));
        auto* name = Text(QString::fromStdString(person.name), "strong", row);
        auto* badge = BadgeLabel(14, row);
        SetBadge(badge, is_friend ? friend_entry->tick : std::string{});
        auto* description = Text(is_me ? tr("You") : QString::fromStdString(person.device), "faint", row);
        auto* identity = new QVBoxLayout;
        identity->setSpacing(3);
        identity->addLayout(NameWithBadge(name, badge));
        identity->addWidget(description);
        auto* view = Button(tr("View profile"), "line", row);
        connect(view, &QPushButton::clicked, this, [this, username = person.name] {
            OpenProfileOnWebsite(QString::fromStdString(username));
        });
        auto* layout = new QHBoxLayout(row);
        layout->setContentsMargins(18, 16, 18, 16);
        layout->setSpacing(12);
        layout->addWidget(avatar);
        layout->addLayout(identity, 1);
        layout->addWidget(view);
        if (!is_me) {
            const QString label = is_friend ? tr("Friends") : sent ? tr("Request sent")
                                  : received ? tr("Accept request") : tr("Add friend");
            auto* action = Button(label, "primary", row);
            action->setEnabled(!is_friend && !sent);
            connect(action, &QPushButton::clicked, this, [this, pid = person.pid, received, action] {
                action->setEnabled(false);
                RunAsync([pid, received] {
                    return received ? Api::AcceptFriend(pid) : Api::AddFriendByPid(pid);
                }, [this, button = QPointer<QPushButton>(action)](const QString& error) {
                    if (button) {
                        button->setEnabled(!error.isEmpty());
                        if (error.isEmpty()) {
                            button->setText(tr("Done"));
                        }
                    }
                    ShowMessage(error.isEmpty() ? tr("Saved.") : error, !error.isEmpty());
                });
            });
            layout->addWidget(action);
        }
        room_rows->addWidget(row);
    }
}

void OnlineAccountDialog::SetFavorite(u64 pid, bool favorite) {
    if (!favorite_updates.insert(pid).second) {
        return;
    }
    ShowFriendDetail();
    RunAsync([pid, favorite] { return Api::SetFriendFavorite(pid, favorite); },
        [this, pid](const QString& error) {
            favorite_updates.erase(pid);
            ShowFriendDetail();
            if (!error.isEmpty()) {
                ShowMessage(error, true);
            }
        });
}

QWidget* OnlineAccountDialog::BuildFriendsPage() {
    auto* page = new QWidget;

    auto* add_friend = Button(tr("Add a friend"), "primary", nullptr);
    connect(add_friend, &QPushButton::clicked, this, [this] {
        ShowPage(kAddFriendPage);
        lookup_input->setFocus();
    });
    auto* header = PageHeader(tr("Friends"), &friends_lede, QString{}, add_friend, page);

    friend_search = new QLineEdit(page);
    friend_search->setProperty("shape", QStringLiteral("pill"));
    friend_search->setPlaceholderText(tr("Search by name or friend code"));
    friend_search->setAccessibleName(tr("Search friends"));
    friend_search->setClearButtonEnabled(true);
    connect(friend_search, &QLineEdit::textChanged, this,
            &OnlineAccountDialog::ApplyFriendFilter);

    // All / Online, like the filter pills on the website's People page.
    auto* segment = Card(page, "OnlineSegment");
    show_all = Button(tr("All"), "segment", segment);
    show_online = Button(tr("Online"), "segment", segment);
    show_all->setCheckable(true);
    show_online->setCheckable(true);
    show_all->setChecked(true);
    auto* filter = new QButtonGroup(segment);
    filter->addButton(show_all);
    filter->addButton(show_online);
    connect(show_online, &QPushButton::toggled, this, &OnlineAccountDialog::ApplyFriendFilter);
    auto* segment_layout = new QHBoxLayout(segment);
    segment_layout->setContentsMargins(4, 4, 4, 4);
    segment_layout->setSpacing(2);
    segment_layout->addWidget(show_all);
    segment_layout->addWidget(show_online);

    auto* toolbar = new QHBoxLayout;
    toolbar->setSpacing(10);
    toolbar->addWidget(friend_search, 1);
    toolbar->addWidget(segment);

    friends_list = new QListWidget(page);
    friends_list->setObjectName(QStringLiteral("OnlineList"));
    friends_list->setFrameShape(QFrame::NoFrame);
    friends_list->setItemDelegate(new FriendDelegate(friends_list));
    friends_list->setMouseTracking(true);
    friends_list->setSelectionMode(QAbstractItemView::SingleSelection);
    friends_list->setFocusPolicy(Qt::NoFocus);
    friends_list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    friends_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(friends_list, &QListWidget::customContextMenuRequested, this,
            &OnlineAccountDialog::ShowFriendMenu);
    connect(friends_list, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        if (item->data(HeaderRole).toBool()) {
            return;
        }
        selected_friend = item->data(PidRole).toULongLong();
        ShowFriendDetail();
        // The dots on the right of a hovered row open its menu.
        const QPoint pos = friends_list->viewport()->mapFromGlobal(QCursor::pos());
        if (pos.x() > friends_list->viewport()->width() - 48) {
            ShowFriendMenu(pos);
        }
    });
    connect(friends_list, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        if (!item->data(HeaderRole).toBool()) {
            OpenProfileOnWebsite(item->data(NameRole).toString());
        }
    });

    friends_empty = Text(QString{}, nullptr, page);
    friends_empty->setObjectName(QStringLiteral("OnlineEmpty"));
    friends_empty->setAlignment(Qt::AlignCenter);

    friend_results = new QStackedWidget(page);
    friend_results->addWidget(friends_list);
    auto* empty_page = new QWidget(friend_results);
    auto* empty_layout = new QVBoxLayout(empty_page);
    empty_layout->setContentsMargins(0, 8, 0, 0);
    empty_layout->addWidget(friends_empty);
    empty_layout->addStretch(1);
    friend_results->addWidget(empty_page);

    // The list sits in a card; the friend picked in it shows on the right.
    auto* list_card = Card(page, "OnlineListCard");
    auto* list_layout = new QVBoxLayout(list_card);
    list_layout->setContentsMargins(8, 6, 8, 8);
    list_layout->addWidget(friend_results);

    auto* columns = new QHBoxLayout;
    columns->setSpacing(14);
    columns->addWidget(list_card, 1);
    columns->addWidget(BuildFriendDetail(page));

    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(header);
    layout->addSpacing(22);
    layout->addLayout(toolbar);
    layout->addSpacing(14);
    layout->addLayout(columns, 1);
    return page;
}

QWidget* OnlineAccountDialog::BuildFriendDetail(QWidget* parent) {
    friend_detail = Card(parent, "OnlineDetail");
    friend_detail->setFixedWidth(272);

    detail_stack = new QStackedWidget(friend_detail);

    // Nothing picked yet.
    auto* none = new QWidget(detail_stack);
    auto* none_text = Text(tr("Pick a friend to see what they're up to."), "faint", none);
    none_text->setAlignment(Qt::AlignCenter);
    auto* none_layout = new QVBoxLayout(none);
    none_layout->setContentsMargins(20, 20, 20, 20);
    none_layout->addStretch(1);
    none_layout->addWidget(none_text);
    none_layout->addStretch(1);

    auto* card = new QWidget(detail_stack);
    detail_avatar = new QLabel(card);
    detail_avatar->setFixedSize(kDetailAvatarSize, kDetailAvatarSize);
    detail_name = Text(QString{}, "name", card);
    detail_name->setWordWrap(false);
    detail_badge = BadgeLabel(18, card);
    detail_favorite = Button(QStringLiteral("☆"), "ghost", card);
    detail_favorite->setObjectName(QStringLiteral("OnlineFavorite"));
    connect(detail_favorite, &QPushButton::clicked, this, [this] {
        if (const auto* person = SelectedFriend()) {
            SetFavorite(person->pid, !person->favorite);
        }
    });
    detail_code = Text(QString{}, "faint", card);
    detail_code->setTextInteractionFlags(Qt::TextSelectableByMouse);
    detail_code->setAlignment(Qt::AlignCenter);
    detail_status = Text(QString{}, "muted", card);
    detail_status->setTextFormat(Qt::RichText);
    detail_status->setAlignment(Qt::AlignCenter);
    detail_about = Text(tr("ABOUT"), "eyebrow", card);
    detail_bio = Text(QString{}, "muted", card);

    auto* name_row = new QHBoxLayout;
    name_row->setSpacing(6);
    name_row->addStretch(1);
    name_row->addWidget(detail_name);
    name_row->addWidget(detail_badge, 0, Qt::AlignVCenter);
    name_row->addWidget(detail_favorite, 0, Qt::AlignVCenter);
    name_row->addStretch(1);

    auto* view = Button(tr("View profile"), "primary", card);
    auto* copy = Button(tr("Copy friend code"), "line", card);
    detail_remove = Button(tr("Remove friend"), "ghost", card);
    connect(view, &QPushButton::clicked, this, [this] {
        if (const auto* person = SelectedFriend()) {
            OpenProfileOnWebsite(QString::fromStdString(person->name));
        }
    });
    connect(copy, &QPushButton::clicked, this, [this] {
        if (const auto* person = SelectedFriend()) {
            QGuiApplication::clipboard()->setText(QString::fromStdString(person->friend_code));
            ShowMessage(tr("Friend code copied."));
        }
    });
    connect(detail_remove, &QPushButton::clicked, this, [this] {
        if (const auto* person = SelectedFriend()) {
            RemoveFriend(person->pid, QString::fromStdString(person->name));
        }
    });

    auto* layout = new QVBoxLayout(card);
    layout->setContentsMargins(20, 24, 20, 18);
    layout->setSpacing(0);
    layout->addWidget(detail_avatar, 0, Qt::AlignHCenter);
    layout->addSpacing(14);
    layout->addLayout(name_row);
    layout->addSpacing(2);
    layout->addWidget(detail_code);
    layout->addSpacing(10);
    layout->addWidget(detail_status);
    layout->addSpacing(18);
    layout->addWidget(Divider(card));
    layout->addSpacing(14);
    layout->addWidget(detail_about);
    layout->addSpacing(6);
    layout->addWidget(detail_bio);
    layout->addStretch(1);
    layout->addWidget(view);
    layout->addSpacing(8);
    layout->addWidget(copy);
    layout->addSpacing(4);
    layout->addWidget(detail_remove);

    detail_stack->addWidget(none);
    detail_stack->addWidget(card);

    auto* outer = new QVBoxLayout(friend_detail);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->addWidget(detail_stack);
    return friend_detail;
}

const Api::Friend* OnlineAccountDialog::SelectedFriend() const {
    if (selected_friend == 0) {
        return nullptr;
    }
    for (const auto& person : controller->Friends().friends) {
        if (person.pid == selected_friend) {
            return &person;
        }
    }
    return nullptr;
}

void OnlineAccountDialog::ShowFriendDetail() {
    if (!detail_stack) {
        return;
    }
    const Api::Friend* person = SelectedFriend();
    if (!person) {
        detail_stack->setCurrentIndex(0);
        return;
    }
    QPixmap avatar = AvatarFor(*person, kDetailAvatarSize);
    OnlineUi::AddStatusDot(avatar, person->presence_status, palette());
    detail_avatar->setPixmap(avatar);

    const QString name = QString::fromStdString(person->name);
    detail_name->setText(QFontMetrics(detail_name->font()).elidedText(name, Qt::ElideRight, 150));
    detail_name->setToolTip(name);
    SetBadge(detail_badge, person->tick);
    detail_favorite->setText(person->favorite ? QStringLiteral("★") : QStringLiteral("☆"));
    const QString favorite_label = person->favorite ? tr("Remove from favorites")
                                                   : tr("Add to favorites");
    detail_favorite->setToolTip(favorite_label);
    detail_favorite->setAccessibleName(favorite_label);
    detail_favorite->setEnabled(!favorite_updates.contains(person->pid));
    detail_code->setText(QString::fromStdString(person->friend_code));

    const QString game = controller->ResolveGameName(person->app_id, person->app_name);
    detail_status->setText(
        QStringLiteral("<span style='color:%1'>&#9679;</span>&nbsp;%2")
            .arg(OnlineUi::StatusColor(person->presence_status, palette()).name(),
                 PresenceLine(*person, game).toHtmlEscaped()));

    const bool has_bio = !person->bio.empty();
    detail_about->setVisible(has_bio);
    detail_bio->setVisible(has_bio);
    detail_bio->setText(QString::fromStdString(person->bio));
    detail_stack->setCurrentIndex(1);
}

void OnlineAccountDialog::RemoveFriend(u64 pid, const QString& name) {
    if (QMessageBox::question(this, tr("Remove friend"),
                              tr("Remove %1 from your friends?").arg(name),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) != QMessageBox::Yes) {
        return;
    }
    if (detail_remove) {
        detail_remove->setEnabled(false);
    }
    RunAsync([pid] { return Api::RemoveFriend(pid); },
             [this, name](const QString& error) {
                 ShowMessage(error.isEmpty() ? tr("%1 was removed from your friends.").arg(name)
                                             : error,
                             !error.isEmpty());
                 if (detail_remove) {
                     detail_remove->setEnabled(true);
                 }
             });
}

QWidget* OnlineAccountDialog::BuildRequestsPage() {
    auto* body = new QWidget;

    auto* header = PageHeader(tr("Requests"), &requests_lede, QString{}, nullptr, body);

    auto* incoming = new QWidget(body);
    incoming_rows = new QVBoxLayout(incoming);
    incoming_rows->setContentsMargins(0, 0, 0, 0);
    incoming_rows->setSpacing(8);
    incoming_empty = Text(tr("No one is waiting for an answer. Requests you receive show up "
                             "here and on the website."),
                          nullptr, body);
    incoming_empty->setObjectName(QStringLiteral("OnlineEmpty"));
    incoming_empty->setAlignment(Qt::AlignCenter);

    sent_section = new QWidget(body);
    auto* sent = new QWidget(sent_section);
    sent_rows = new QVBoxLayout(sent);
    sent_rows->setContentsMargins(0, 0, 0, 0);
    sent_rows->setSpacing(8);
    auto* sent_layout = new QVBoxLayout(sent_section);
    sent_layout->setContentsMargins(0, 0, 0, 0);
    sent_layout->setSpacing(10);
    sent_layout->addWidget(Text(tr("SENT"), "eyebrow", sent_section));
    sent_layout->addWidget(sent);

    auto* layout = new QVBoxLayout(body);
    layout->setContentsMargins(0, 0, 6, 0);
    layout->setSpacing(0);
    layout->addWidget(header);
    layout->addSpacing(26);
    layout->addWidget(Text(tr("RECEIVED"), "eyebrow", body));
    layout->addSpacing(10);
    layout->addWidget(incoming);
    layout->addWidget(incoming_empty);
    layout->addSpacing(28);
    layout->addWidget(sent_section);
    layout->addStretch(1);
    return Scrolling(body, nullptr);
}

QWidget* OnlineAccountDialog::BuildAddFriendPage() {
    auto* body = new QWidget;

    auto* header = PageHeader(tr("Add a friend"), nullptr,
                              tr("Find someone by their friend code or username."), nullptr, body);

    lookup_input = new QLineEdit(body);
    lookup_input->setProperty("shape", QStringLiteral("pill"));
    lookup_input->setPlaceholderText(tr("SW-1234-5678-9012 or username"));
    lookup_input->setAccessibleName(tr("Friend code or username"));
    lookup_input->setClearButtonEnabled(true);
    lookup_button = Button(tr("Search"), "primary", body);
    lookup_button->setMinimumWidth(104);
    connect(lookup_button, &QPushButton::clicked, this, &OnlineAccountDialog::LookupPlayer);
    connect(lookup_input, &QLineEdit::returnPressed, this, &OnlineAccountDialog::LookupPlayer);
    auto* search = new QHBoxLayout;
    search->setSpacing(10);
    search->addWidget(lookup_input, 1);
    search->addWidget(lookup_button);

    // The player found, with what can be done.
    preview_card = Card(body);
    preview_avatar = new QLabel(preview_card);
    preview_avatar->setFixedSize(kPreviewAvatarSize, kPreviewAvatarSize);
    preview_name = Text(QString{}, "name", preview_card);
    preview_name->setWordWrap(false);
    preview_badge = BadgeLabel(18, preview_card);
    preview_code = Text(QString{}, "faint", preview_card);
    preview_bio = Text(QString{}, "muted", preview_card);
    preview_action = Button(QString{}, "primary", preview_card);
    connect(preview_action, &QPushButton::clicked, this,
            &OnlineAccountDialog::SendRequestToPreview);
    auto* preview_text = new QVBoxLayout;
    preview_text->setSpacing(3);
    preview_text->addLayout(NameWithBadge(preview_name, preview_badge));
    preview_text->addWidget(preview_code);
    preview_text->addSpacing(4);
    preview_text->addWidget(preview_bio);
    auto* preview_layout = new QHBoxLayout(preview_card);
    preview_layout->setContentsMargins(20, 18, 20, 18);
    preview_layout->setSpacing(18);
    preview_layout->addWidget(preview_avatar, 0, Qt::AlignTop);
    preview_layout->addLayout(preview_text, 1);
    preview_layout->addWidget(preview_action, 0, Qt::AlignVCenter);
    preview_card->hide();

    // Your own code, to give to others.
    auto* yours = Card(body);
    own_code = Text(QString{}, "code", yours);
    own_code->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto* copy = Button(tr("Copy"), "line", yours);
    connect(copy, &QPushButton::clicked, this, [this] {
        QGuiApplication::clipboard()->setText(
            QString::fromStdString(Common::OnlineAccount::GetFriendCode()));
        ShowMessage(tr("Friend code copied."));
    });
    auto* yours_text = new QVBoxLayout;
    yours_text->setSpacing(4);
    yours_text->addWidget(Text(tr("YOUR FRIEND CODE"), "eyebrow", yours));
    yours_text->addWidget(own_code);
    yours_text->addWidget(Text(tr("Share it so friends can add you."), "faint", yours));
    auto* yours_layout = new QHBoxLayout(yours);
    yours_layout->setContentsMargins(20, 18, 20, 18);
    yours_layout->addLayout(yours_text, 1);
    yours_layout->addWidget(copy, 0, Qt::AlignVCenter);

    auto* layout = new QVBoxLayout(body);
    layout->setContentsMargins(0, 0, 6, 0);
    layout->setSpacing(0);
    layout->addWidget(header);
    layout->addSpacing(22);
    layout->addLayout(search);
    layout->addSpacing(14);
    layout->addWidget(preview_card);
    layout->addSpacing(28);
    layout->addWidget(yours);
    layout->addStretch(1);
    return Scrolling(body, nullptr);
}

QWidget* OnlineAccountDialog::BuildProfilePage() {
    auto* body = new QWidget;

    auto* header =
        PageHeader(tr("Profile"), nullptr,
                   tr("This is how other players see you, in Eden and on the website."), nullptr,
                   body);

    // Picture over a violet cover, then name, code and the picture buttons.
    auto* identity = Card(body);
    auto* cover = new ProfileCover(identity);
    cover->setFixedHeight(146);
    profile_avatar = new QLabel(cover);
    profile_avatar->setFixedSize(kProfileAvatarSize + 10, kProfileAvatarSize + 10);
    profile_name = Text(QString{}, "name", cover);
    profile_name->setWordWrap(false);
    profile_badge = BadgeLabel(18, cover);
    profile_code = Text(QString{}, "faint", cover);
    auto* change_picture = Button(tr("Change picture"), "line", cover);
    connect(change_picture, &QPushButton::clicked, this, &OnlineAccountDialog::ChoosePicture);
    remove_picture_button = Button(tr("Remove"), "ghost", cover);
    connect(remove_picture_button, &QPushButton::clicked, this,
            &OnlineAccountDialog::RemovePicture);
    auto* picture_actions = new QHBoxLayout;
    picture_actions->setSpacing(6);
    picture_actions->addWidget(change_picture);
    picture_actions->addWidget(remove_picture_button);
    auto* picture_column = new QVBoxLayout;
    picture_column->addStretch(1);
    picture_column->addLayout(picture_actions);
    auto* identity_text = new QVBoxLayout;
    identity_text->setSpacing(2);
    identity_text->addSpacing(58);
    identity_text->addLayout(NameWithBadge(profile_name, profile_badge));
    identity_text->addWidget(profile_code);
    identity_text->addStretch(1);
    auto* cover_layout = new QHBoxLayout(cover);
    cover_layout->setContentsMargins(22, 34, 22, 0);
    cover_layout->setSpacing(18);
    cover_layout->addWidget(profile_avatar, 0, Qt::AlignTop);
    cover_layout->addLayout(identity_text, 1);
    cover_layout->addLayout(picture_column);
    auto* identity_layout = new QVBoxLayout(identity);
    identity_layout->setContentsMargins(1, 1, 1, 18);
    identity_layout->setSpacing(0);
    identity_layout->addWidget(cover);

    // Username and bio.
    auto* details = Card(body);
    username_edit = new QLineEdit(details);
    username_edit->setMaxLength(16);
    username_edit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[A-Za-z0-9_-]{0,16}")), username_edit));
    username_save = Button(tr("Save"), "line", details);
    username_save->setEnabled(false);
    connect(username_edit, &QLineEdit::textEdited, this, [this](const QString& text) {
        username_save->setEnabled(
            text.size() >= 3 && text != QString::fromStdString(Common::OnlineAccount::GetUsername()));
    });
    connect(username_save, &QPushButton::clicked, this, &OnlineAccountDialog::SaveUsername);
    connect(username_edit, &QLineEdit::returnPressed, this, [this] {
        if (username_save->isEnabled()) {
            SaveUsername();
        }
    });
    auto* username_row = new QHBoxLayout;
    username_row->setSpacing(10);
    username_row->addWidget(username_edit, 1);
    username_row->addWidget(username_save);

    bio_edit = new QPlainTextEdit(details);
    bio_edit->setPlaceholderText(tr("A few words about you"));
    bio_edit->setTabChangesFocus(true);
    bio_edit->setFixedHeight(96);
    bio_counter = Text(QString{}, "faint", details);
    bio_save = Button(tr("Save"), "line", details);
    bio_save->setEnabled(false);
    connect(bio_edit, &QPlainTextEdit::textChanged, this,
            &OnlineAccountDialog::UpdateBioCounter);
    connect(bio_save, &QPushButton::clicked, this, &OnlineAccountDialog::SaveBio);
    auto* bio_row = new QHBoxLayout;
    bio_row->addWidget(bio_counter, 1);
    bio_row->addWidget(bio_save);

    auto* username_label = Text(tr("Username"), "strong", details);
    auto* bio_label = Text(tr("Bio"), "strong", details);
    auto* details_layout = new QVBoxLayout(details);
    details_layout->setContentsMargins(22, 20, 22, 20);
    details_layout->setSpacing(8);
    details_layout->addWidget(username_label);
    details_layout->addLayout(username_row);
    details_layout->addWidget(Text(tr("3 to 16 characters: letters, digits, _ or -."), "faint",
                                   details));
    details_layout->addSpacing(14);
    details_layout->addWidget(Divider(details));
    details_layout->addSpacing(14);
    details_layout->addWidget(bio_label);
    details_layout->addWidget(bio_edit);
    details_layout->addLayout(bio_row);

    // Notifications.
    auto* alerts = Card(body);
    auto* toggle = new Switch(alerts);
    notifications_switch = toggle;
    toggle->setAccessibleName(tr("Friend notifications"));
    toggle->setChecked(UISettings::values.online_notifications_enabled.GetValue());
    connect(toggle, &QAbstractButton::toggled, this, [toggle](bool checked) {
        UISettings::values.online_notifications_enabled.SetValue(checked);
        toggle->update();
    });
    auto* alerts_text = new QVBoxLayout;
    alerts_text->setSpacing(3);
    alerts_text->addWidget(Text(tr("Friend notifications"), "strong", alerts));
    alerts_text->addWidget(
        Text(tr("A small notice when a friend comes online or sends you a request."), "muted",
             alerts));
    auto* alerts_layout = new QHBoxLayout(alerts);
    alerts_layout->setContentsMargins(22, 18, 22, 18);
    alerts_layout->setSpacing(18);
    alerts_layout->addLayout(alerts_text, 1);
    alerts_layout->addWidget(toggle, 0, Qt::AlignVCenter);

    // Everything else lives on the website.
    auto* website = Button(tr("Account settings on the website"), "line", body);
    connect(website, &QPushButton::clicked, this,
            [this] { OpenWebsite(QStringLiteral("/account")); });
    auto* sign_out = Button(tr("Sign out"), "danger", body);
    connect(sign_out, &QPushButton::clicked, this, &OnlineAccountDialog::SignOut);
    auto* account_row = new QHBoxLayout;
    account_row->setSpacing(10);
    account_row->addWidget(
        Text(tr("Password, e-mail and privacy are on the website."), "muted", body), 1);
    account_row->addWidget(website);
    account_row->addWidget(sign_out);

    auto* layout = new QVBoxLayout(body);
    layout->setContentsMargins(0, 0, 6, 8);
    layout->setSpacing(0);
    layout->addWidget(header);
    layout->addSpacing(22);
    layout->addWidget(identity);
    layout->addSpacing(14);
    layout->addWidget(details);
    layout->addSpacing(14);
    layout->addWidget(alerts);
    layout->addSpacing(22);
    layout->addLayout(account_row);
    layout->addStretch(1);
    return Scrolling(body, nullptr);
}

// ---------------------------------------------------------------------------------------------
// State

void OnlineAccountDialog::OnLinkStateChanged() {
    const bool linked = Common::OnlineAccount::IsLinked();
    sign_in_url = controller->SignInUrl();
    reopen_sign_in_link->setVisible(!sign_in_url.isEmpty());
    root->setCurrentIndex(linked ? 1 : 0);
    if (!linked) {
        avatars.clear();
        preview = {};
        preview_card->hide();
        lookup_input->clear();
        username_edit->clear();
        username_save->setEnabled(false);
        bio_edit->clear();
        SetWaitingForBrowser(controller->SignInInProgress());
        sign_in_button->setFocus();
    }
    UpdateAccount();
    UpdateFriends();
    UpdateRequests();
    UpdateCounts();
    LoadProfileFields();
    current_room = {};
    activity_account = 0;
    activity_title.clear();
    UpdateCurrentRoom();
    RefreshActivity();
}

void OnlineAccountDialog::ShowMessage(const QString& text, bool error) {
    if (controller->IsLinked()) {
        message_label->setProperty("error", error);
        Restyle(message_label);
        message_label->setText(text);
        message_label->setVisible(!text.isEmpty());
    } else {
        welcome_notice->setProperty("role", error ? QStringLiteral("error")
                                                  : QStringLiteral("muted"));
        Restyle(welcome_notice);
        welcome_notice->setText(text);
        welcome_notice->setVisible(!text.isEmpty());
    }
    message_timer.start(error ? 10000 : 5000);
}

QPixmap OnlineAccountDialog::AvatarFor(const Api::Friend& person, int size) {
    auto& cached = avatars[person.pid];
    if (cached.version != person.avatar_version || cached.picture.isNull()) {
        cached.version = person.avatar_version;
        cached.picture = {};
        if (!person.image_base64.empty()) {
            cached.picture.loadFromData(
                QByteArray::fromBase64(QByteArray::fromStdString(person.image_base64)));
        }
    }
    return OnlineUi::Avatar(cached.picture, QString::fromStdString(person.name), size, palette(),
                            devicePixelRatioF());
}

void OnlineAccountDialog::UpdateAccount() {
    if (!me_name) {
        return;
    }
    const auto& account = controller->Account();
    const QString name = QString::fromStdString(
        account.username.empty() ? Common::OnlineAccount::GetUsername() : account.username);
    const QString code = QString::fromStdString(Common::OnlineAccount::GetFriendCode());

    const bool playing = system.IsPoweredOn();
    const int status = playing ? 2 : account.appear_offline ? 0 : 1;
    QPixmap avatar = OnlineUi::Avatar(controller->OwnAvatar(), name, kRailAvatarSize, palette(),
                                      devicePixelRatioF());
    OnlineUi::AddStatusDot(avatar, status, palette());
    me_avatar->setPixmap(avatar);
    me_name->setText(QFontMetrics(me_name->font()).elidedText(name, Qt::ElideRight, 120));
    SetBadge(me_badge, account.tick);
    SetBadge(profile_badge, account.tick);

    const QString text =
        playing ? tr("Playing %1").arg(controller->ResolveGameName(controller->GetLocalAppId()))
        : account.appear_offline ? tr("Appearing offline")
                                 : tr("Online");
    const QString elided =
        QFontMetrics(me_status->font()).elidedText(text, Qt::ElideRight, 140);
    me_status->setText(QStringLiteral("<span style='color:%1'>&#9679;</span>&nbsp;%2")
                           .arg(OnlineUi::StatusColor(status, palette()).name(),
                                elided.toHtmlEscaped()));
    me_status->setToolTip(text);

    profile_name->setText(name);
    profile_code->setText(code);
    own_code->setText(code);
}

void OnlineAccountDialog::UpdateCounts() {
    if (!requests_badge) {
        return;
    }
    const auto& list = controller->Friends();
    const int incoming = controller->PendingRequests();
    requests_badge->setText(QString::number(incoming));
    requests_badge->setVisible(incoming > 0);

    const auto total = static_cast<int>(list.friends.size());
    const auto online = static_cast<int>(
        std::count_if(list.friends.begin(), list.friends.end(),
                      [](const Api::Friend& f) { return f.presence_status != 0; }));
    if (!list.ok) {
        friends_lede->setText(tr("Loading your friends…"));
    } else if (total == 0) {
        friends_lede->setText(tr("Play with people you know."));
    } else {
        friends_lede->setText(tr("%1 online · %2 in total").arg(online).arg(total));
    }

    requests_lede->setText(incoming == 0 ? tr("Friend requests you send and receive.")
                                         : tr("%n waiting for your answer.", nullptr, incoming));
}

void OnlineAccountDialog::UpdateFriends() {
    if (!friends_list) {
        return;
    }
    const auto& list = controller->Friends();
    std::vector<const Api::Friend*> sorted;
    for (const auto& person : list.friends) {
        sorted.push_back(&person);
    }
    std::sort(sorted.begin(), sorted.end(), [](const Api::Friend* a, const Api::Friend* b) {
        const bool a_online = a->presence_status != 0;
        const bool b_online = b->presence_status != 0;
        if (a_online != b_online) {
            return a_online;
        }
        if (a->presence_status != b->presence_status) {
            return a->presence_status > b->presence_status;
        }
        if (a->favorite != b->favorite) {
            return a->favorite;
        }
        return QString::fromStdString(a->name).compare(QString::fromStdString(b->name),
                                                       Qt::CaseInsensitive) < 0;
    });

    const int scroll = friends_list->verticalScrollBar()->value();
    friends_list->clear();

    // A heading goes before each group; ApplyFriendFilter() fills in the counts.
    const auto add_heading = [this](int status) {
        auto* heading = new QListWidgetItem(friends_list);
        heading->setData(HeaderRole, true);
        heading->setData(StatusRole, status);
        heading->setFlags(Qt::NoItemFlags);
    };

    int group = -1;
    for (const Api::Friend* person : sorted) {
        const int person_group = person->presence_status != 0 ? 1 : 0;
        if (person_group != group) {
            group = person_group;
            add_heading(group);
        }
        const QString game = controller->ResolveGameName(person->app_id, person->app_name);
        QPixmap avatar = AvatarFor(*person, kFriendAvatarSize);
        OnlineUi::AddStatusDot(avatar, person->presence_status, palette());

        auto* item = new QListWidgetItem(friends_list);
        item->setData(PidRole, static_cast<qulonglong>(person->pid));
        item->setData(NameRole, QString::fromStdString(person->name));
        item->setData(CodeRole, QString::fromStdString(person->friend_code));
        item->setData(SubtitleRole, PresenceLine(*person, game));
        item->setData(StatusRole, person->presence_status);
        item->setData(AvatarRole, avatar);
        item->setData(TickRole, QString::fromStdString(person->tick));
        item->setData(Qt::AccessibleTextRole, QString::fromStdString(person->name));
        item->setData(Qt::AccessibleDescriptionRole, item->data(SubtitleRole));
        item->setToolTip(person->bio.empty() ? QString::fromStdString(person->friend_code)
                                             : QString::fromStdString(person->bio));
    }
    ApplyFriendFilter();

    // Keep the friend that was picked; otherwise pick the first one shown.
    QListWidgetItem* keep = nullptr;
    QListWidgetItem* first = nullptr;
    for (int i = 0; i < friends_list->count(); ++i) {
        auto* item = friends_list->item(i);
        if (item->data(HeaderRole).toBool() || item->isHidden()) {
            continue;
        }
        if (!first) {
            first = item;
        }
        if (item->data(PidRole).toULongLong() == selected_friend) {
            keep = item;
        }
    }
    if (!keep) {
        keep = first;
    }
    selected_friend = keep ? keep->data(PidRole).toULongLong() : 0;
    if (keep) {
        const QSignalBlocker blocker(friends_list);
        friends_list->setCurrentItem(keep);
    }
    ShowFriendDetail();
    friends_list->verticalScrollBar()->setValue(scroll);
}

void OnlineAccountDialog::ApplyFriendFilter() {
    if (!friends_list || !friends_empty) {
        return;
    }
    const QString text = friend_search->text().trimmed();
    const bool only_online = show_online->isChecked();

    // Rows first, then each heading shows how many of its rows are visible.
    int visible = 0;
    QListWidgetItem* heading = nullptr;
    int heading_count = 0;
    const auto close_heading = [&] {
        if (!heading) {
            return;
        }
        const bool online = heading->data(StatusRole).toInt() != 0;
        heading->setText(QStringLiteral("%1   %2")
                             .arg(online ? tr("ONLINE") : tr("OFFLINE"))
                             .arg(heading_count));
        heading->setHidden(heading_count == 0);
    };
    for (int i = 0; i < friends_list->count(); ++i) {
        auto* item = friends_list->item(i);
        if (item->data(HeaderRole).toBool()) {
            close_heading();
            heading = item;
            heading_count = 0;
            continue;
        }
        const bool matches =
            (text.isEmpty() || item->data(NameRole).toString().contains(text, Qt::CaseInsensitive) ||
             item->data(CodeRole).toString().contains(text, Qt::CaseInsensitive)) &&
            (!only_online || item->data(StatusRole).toInt() != 0);
        item->setHidden(!matches);
        visible += matches ? 1 : 0;
        heading_count += matches ? 1 : 0;
    }
    close_heading();

    const auto& list = controller->Friends();
    QString empty;
    if (!list.ok && Common::OnlineAccount::IsLinked()) {
        empty = list.error.empty() ? tr("Loading your friends…")
                                   : QString::fromStdString(list.error);
    } else if (list.friends.empty()) {
        empty = tr("No friends yet.\nShare your friend code or find someone in Add a friend.");
    } else if (visible == 0) {
        empty = only_online && text.isEmpty() ? tr("None of your friends are online right now.")
                                              : tr("No friend matches “%1”.").arg(text);
    }
    friends_empty->setText(empty);
    friend_results->setCurrentIndex(visible > 0 ? 0 : 1);
}

QWidget* OnlineAccountDialog::MakeRequestRow(const Api::Friend& person, bool incoming) {
    auto* row = Card(nullptr, "OnlineRow");
    auto* avatar = new QLabel(row);
    avatar->setFixedSize(kRowAvatarSize, kRowAvatarSize);
    avatar->setPixmap(AvatarFor(person, kRowAvatarSize));
    auto* name = Text(QString::fromStdString(person.name), "strong", row);
    name->setWordWrap(false);
    auto* badge = BadgeLabel(14, row);
    SetBadge(badge, person.tick);
    auto* code = Text(QString::fromStdString(person.friend_code), "faint", row);
    auto* text = new QVBoxLayout;
    text->setSpacing(1);
    text->addLayout(NameWithBadge(name, badge));
    text->addWidget(code);

    auto* layout = new QHBoxLayout(row);
    layout->setContentsMargins(14, 12, 14, 12);
    layout->setSpacing(14);
    layout->addWidget(avatar);
    layout->addLayout(text, 1);

    const u64 pid = person.pid;
    const QString who = QString::fromStdString(person.name);
    if (incoming) {
        auto* decline = Button(tr("Decline"), "line", row);
        auto* accept = Button(tr("Accept"), "primary", row);
        connect(accept, &QPushButton::clicked, this, [this, pid, who, accept, decline] {
            accept->setEnabled(false);
            decline->setEnabled(false);
            RunAsync([pid] { return Api::AcceptFriend(pid); },
                     [this, who](const QString& error) {
                         ShowMessage(error.isEmpty() ? tr("You and %1 are now friends.").arg(who)
                                                     : error,
                                     !error.isEmpty());
                     });
        });
        connect(decline, &QPushButton::clicked, this, [this, pid, who, accept, decline] {
            accept->setEnabled(false);
            decline->setEnabled(false);
            RunAsync([pid] { return Api::DeclineFriend(pid); },
                     [this, who](const QString& error) {
                         ShowMessage(error.isEmpty() ? tr("Declined %1's request.").arg(who)
                                                     : error,
                                     !error.isEmpty());
                     });
        });
        layout->addWidget(decline);
        layout->addWidget(accept);
    } else {
        layout->addWidget(Text(tr("Waiting for an answer"), "faint", row));
    }
    return row;
}

void OnlineAccountDialog::UpdateRequests() {
    if (!incoming_rows) {
        return;
    }
    const auto& list = controller->Friends();

    ClearRows(incoming_rows);
    for (const auto& person : list.requests) {
        incoming_rows->addWidget(MakeRequestRow(person, true));
    }
    ClearRows(sent_rows);
    for (const auto& person : list.sent) {
        sent_rows->addWidget(MakeRequestRow(person, false));
    }
    incoming_empty->setVisible(list.requests.empty());
    sent_section->setVisible(!list.sent.empty());
}

void OnlineAccountDialog::ShowFriendMenu(const QPoint& pos) {
    auto* item = friends_list->itemAt(pos);
    if (!item || item->data(HeaderRole).toBool()) {
        return;
    }
    const u64 pid = item->data(PidRole).toULongLong();
    const QString name = item->data(NameRole).toString();
    const QString code = item->data(CodeRole).toString();

    QMenu menu(this);
    menu.addAction(tr("View profile on the website"), this,
                   [this, name] { OpenProfileOnWebsite(name); });
    menu.addAction(tr("Copy friend code"), this, [this, code] {
        QGuiApplication::clipboard()->setText(code);
        ShowMessage(tr("Friend code copied."));
    });
    const auto& friends = controller->Friends().friends;
    const auto person = std::find_if(friends.begin(), friends.end(),
        [pid](const Api::Friend& entry) { return entry.pid == pid; });
    if (person != friends.end()) {
        const bool favorite = person->favorite;
        auto* action = menu.addAction(favorite ? tr("Remove from favorites") : tr("Add to favorites"),
            this, [this, pid, favorite] { SetFavorite(pid, !favorite); });
        action->setEnabled(!favorite_updates.contains(pid));
    }
    menu.addSeparator();
    menu.addAction(tr("Remove friend…"), this, [this, pid, name] { RemoveFriend(pid, name); });
    menu.exec(friends_list->viewport()->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------------------------
// Add a friend

void OnlineAccountDialog::LookupPlayer() {
    const QString query = lookup_input->text().trimmed();
    if (query.isEmpty() || busy_lookup) {
        return;
    }
    busy_lookup = true;
    lookup_button->setEnabled(false);
    lookup_button->setText(tr("Searching…"));

    std::thread{[text = query.toStdString(), guard = QPointer<OnlineAccountDialog>(this)] {
        auto card = Api::LookupPlayer(text);
        std::vector<u8> picture;
        if (card.ok) {
            picture = Api::GetAvatar(card.pid, card.avatar_version);
        }
        if (!guard) {
            return;
        }
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, found = std::move(card), image = ToBytes(picture)] {
                if (!guard) {
                    return;
                }
                OnlineAccountDialog& d = *guard;
                d.busy_lookup = false;
                d.lookup_button->setEnabled(true);
                d.lookup_button->setText(tr("Search"));
                if (!found.ok) {
                    d.preview_card->hide();
                    d.ShowMessage(QString::fromStdString(found.error), true);
                    return;
                }
                const QString name = QString::fromStdString(found.username);
                d.preview_avatar->setPixmap(OnlineUi::Avatar(
                    image, name, kPreviewAvatarSize, d.palette(), d.devicePixelRatioF()));
                d.ShowPreview(found);
            },
            Qt::QueuedConnection);
    }}.detach();
}

void OnlineAccountDialog::ShowPreview(const Api::PlayerCard& card) {
    preview = card;
    preview_name->setText(QString::fromStdString(card.username));
    SetBadge(preview_badge, card.tick);
    preview_code->setText(QString::fromStdString(card.friend_code));
    preview_bio->setText(QString::fromStdString(card.bio));
    preview_bio->setVisible(!card.bio.empty());

    QString action;
    bool enabled = false;
    if (card.relation == "self") {
        action = tr("That's you");
    } else if (card.relation == "friend") {
        action = tr("Already friends");
    } else if (card.relation == "sent") {
        action = tr("Request sent");
    } else if (card.relation == "received") {
        action = tr("Accept request");
        enabled = true;
    } else if (card.relation == "blocked") {
        action = tr("Blocked");
    } else if (!card.accepts) {
        action = tr("Not accepting requests");
    } else {
        action = tr("Send request");
        enabled = true;
    }
    preview_action->setText(action);
    preview_action->setEnabled(enabled);
    preview_card->show();
}

void OnlineAccountDialog::SendRequestToPreview() {
    if (preview.pid == 0) {
        return;
    }
    const u64 pid = preview.pid;
    const bool accepting = preview.relation == "received";
    const QString name = QString::fromStdString(preview.username);
    preview_action->setEnabled(false);
    RunAsync([pid, accepting] { return accepting ? Api::AcceptFriend(pid) : Api::AddFriendByPid(pid); },
             [this, pid, accepting, name](const QString& error) {
                 if (!error.isEmpty()) {
                     ShowMessage(error, true);
                     if (preview.pid == pid) {
                         preview_action->setEnabled(true);
                     }
                     return;
                 }
                 if (preview.pid == pid) {
                     preview.relation = accepting ? "friend" : "sent";
                     ShowPreview(preview);
                 }
                 if (accepting) {
                     ShowMessage(tr("You and %1 are now friends.").arg(name));
                 } else {
                     ShowMessage(tr("Friend request sent to %1.").arg(name));
                     controller->NotifyFriendRequestSent(name);
                 }
             });
}

// ---------------------------------------------------------------------------------------------
// Profile

void OnlineAccountDialog::LoadProfileFields() {
    if (!profile_avatar) {
        return;
    }
    const auto& account = controller->Account();
    const QString name = QString::fromStdString(Common::OnlineAccount::GetUsername());
    profile_avatar->setPixmap(Ringed(OnlineUi::Avatar(controller->OwnAvatar(), name,
                                                      kProfileAvatarSize, palette(),
                                                      devicePixelRatioF()),
                                     kProfileAvatarSize, 5, devicePixelRatioF()));
    remove_picture_button->setEnabled(account.avatar_version != 0);

    // Never overwrite what the user is typing.
    if (!username_edit->hasFocus() && !username_save->isEnabled()) {
        username_edit->setText(name);
    }
    if (!bio_edit->hasFocus() && !bio_save->isEnabled()) {
        const QSignalBlocker blocker(bio_edit);
        bio_edit->setPlainText(QString::fromStdString(account.bio));
    }
    UpdateBioCounter();
}

void OnlineAccountDialog::UpdateBioCounter() {
    const QString text = bio_edit->toPlainText();
    const int chars = static_cast<int>(text.toUcs4().size());
    const int lines = static_cast<int>(text.count(QLatin1Char('\n'))) + 1;
    const bool ok = chars <= kBioMaxChars && lines <= kBioMaxLines;
    bio_counter->setText(lines > kBioMaxLines
                             ? tr("%1 / %2 · 3 lines at most").arg(chars).arg(kBioMaxChars)
                             : tr("%1 / %2").arg(chars).arg(kBioMaxChars));
    bio_counter->setProperty("role", ok ? QStringLiteral("faint") : QStringLiteral("error"));
    Restyle(bio_counter);
    bio_save->setEnabled(ok && text.trimmed() !=
                                   QString::fromStdString(controller->Account().bio).trimmed());
}

void OnlineAccountDialog::SaveUsername() {
    const QString name = username_edit->text().trimmed();
    static const QRegularExpression valid(QStringLiteral("^[A-Za-z0-9_-]{3,16}$"));
    if (!valid.match(name).hasMatch()) {
        ShowMessage(tr("A username has 3 to 16 characters: letters, digits, _ or -."), true);
        return;
    }
    username_save->setEnabled(false);
    RunAsync([value = name.toStdString()] { return Api::SetUsername(value); },
             [this, name](const QString& error) {
                 if (!error.isEmpty()) {
                     username_save->setEnabled(true);
                     ShowMessage(error, true);
                     return;
                 }
                 username_edit->clearFocus();
                 ShowMessage(tr("Your username is now %1.").arg(name));
                 controller->RefreshAccount();
             });
}

void OnlineAccountDialog::SaveBio() {
    const QString bio = bio_edit->toPlainText().trimmed();
    bio_save->setEnabled(false);
    RunAsync([value = bio.toStdString()] { return Api::SetBio(value); },
             [this](const QString& error) {
                 if (!error.isEmpty()) {
                     bio_save->setEnabled(true);
                     ShowMessage(error, true);
                     return;
                 }
                 bio_edit->clearFocus();
                 ShowMessage(tr("Bio saved."));
                 controller->RefreshAccount();
             });
}

void OnlineAccountDialog::ChoosePicture() {
    const QString path = QFileDialog::getOpenFileName(
        this, tr("Choose a profile picture"), QString{},
        tr("Images (*.png *.jpg *.jpeg *.webp *.gif)"));
    if (path.isEmpty()) {
        return;
    }
    using Picture = std::pair<QImage, QByteArray>;
    auto* task = new QFutureWatcher<Picture>(this);
    const auto generation = Common::OnlineAccount::GetGeneration();
    connect(task, &QFutureWatcher<Picture>::finished, this, [this, task, generation] {
        auto [image, jpeg] = task->result();
        task->deleteLater();
        if (generation != Common::OnlineAccount::GetGeneration()) {
            return;
        }
        if (jpeg.isEmpty()) {
            ShowMessage(tr("This file isn't a picture Eden can read."), true);
            return;
        }
        auto* confirm = new QMessageBox(this);
        confirm->setAttribute(Qt::WA_DeleteOnClose);
        confirm->setWindowTitle(tr("Profile picture"));
        confirm->setText(tr("Use this picture for your profile?"));
        confirm->setInformativeText(tr("It also shows on the website."));
        confirm->setIconPixmap(OnlineUi::Avatar(QPixmap::fromImage(image), QString{}, 112,
                                                palette(), devicePixelRatioF()));
        auto* use_picture = confirm->addButton(tr("Use picture"), QMessageBox::AcceptRole);
        use_picture->setProperty("kind", QStringLiteral("primary"));
        confirm->addButton(QMessageBox::Cancel)->setProperty("kind", QStringLiteral("line"));
        connect(use_picture, &QPushButton::clicked, this, [this, generation, jpeg] {
            if (generation != Common::OnlineAccount::GetGeneration()) {
                return;
            }
            ShowMessage(tr("Uploading your picture…"));
            RunAsync(
                [bytes = std::vector<u8>(jpeg.begin(), jpeg.end())] {
                    return Api::UploadProfilePicture(bytes);
                },
                [this](const QString& error) {
                    if (!error.isEmpty()) {
                        ShowMessage(error, true);
                        return;
                    }
                    ShowMessage(tr("Profile picture updated."));
                    controller->RefreshAccount();
                });
        });
        confirm->setWindowModality(Qt::WindowModal);
        confirm->show();
    });
    task->setFuture(QtConcurrent::run([path]() -> Picture {
        QImageReader reader(path);
        reader.setAutoTransform(true);
        const QImage original = reader.read();
        if (original.isNull()) {
            return {};
        }
        const int side = std::min(original.width(), original.height());
        auto image = original
                         .copy((original.width() - side) / 2, (original.height() - side) / 2, side,
                               side)
                         .scaled(512, 512, Qt::KeepAspectRatio, Qt::SmoothTransformation)
                         .convertToFormat(QImage::Format_RGB888);
        QByteArray jpeg;
        QBuffer buffer(&jpeg);
        if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "JPG", 90)) {
            return {};
        }
        buffer.close();
        return {std::move(image), std::move(jpeg)};
    }));
}

void OnlineAccountDialog::RemovePicture() {
    if (QMessageBox::question(this, tr("Remove picture"),
                              tr("Remove your profile picture? Your initials show instead."),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) != QMessageBox::Yes) {
        return;
    }
    remove_picture_button->setEnabled(false);
    RunAsync([] { return Api::RemoveProfilePicture(); },
             [this](const QString& error) {
                 if (!error.isEmpty()) {
                     remove_picture_button->setEnabled(true);
                     ShowMessage(error, true);
                     return;
                 }
                 ShowMessage(tr("Profile picture removed."));
                 controller->RefreshAccount();
             });
}

void OnlineAccountDialog::SignOut() {
    if (QMessageBox::question(this, tr("Sign out"),
                              tr("Sign out of Online? Your friends will see you offline."),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) == QMessageBox::Yes) {
        controller->SignOut();
    }
}

// ---------------------------------------------------------------------------------------------
// Helpers

void OnlineAccountDialog::RunAsync(std::function<std::string()> task,
                                     std::function<void(const QString& error)> done) {
    std::thread{[work = std::move(task), then = std::move(done),
                 guard = QPointer<OnlineAccountDialog>(this)] {
        const std::string error = work();
        if (!guard) {
            return;
        }
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, then, error] {
                if (!guard) {
                    return;
                }
                if (error.empty()) {
                    guard->controller->RefreshFriendCache();
                }
                if (then) {
                    then(QString::fromStdString(error));
                }
            },
            Qt::QueuedConnection);
    }}.detach();
}

void OnlineAccountDialog::OpenProfileOnWebsite(const QString& username) {
    if (!username.isEmpty()) {
        OpenWebsite(QStringLiteral("/u/") + QString::fromUtf8(QUrl::toPercentEncoding(username)));
    }
}

void OnlineAccountDialog::OpenWebsite(const QString& path) {
    QDesktopServices::openUrl(
        QUrl(QString::fromStdString(Api::WebsiteUrl(path.toStdString()))));
}
