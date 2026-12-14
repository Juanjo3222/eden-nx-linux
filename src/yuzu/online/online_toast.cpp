// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QVBoxLayout>

#include "qt_common/config/uisettings.h"
#include "yuzu/online/online_toast.h"

namespace {
constexpr int ToastWidth = 320;
constexpr int Margin = 12;
constexpr int NormalTimeoutMs = 6000;
constexpr int InviteTimeoutMs = 30000;
} // Anonymous namespace

NextendoToast::NextendoToast(QWidget* parent) : QFrame(parent) {
    setObjectName(QStringLiteral("NextendoToast"));
    setFrameShape(QFrame::StyledPanel);
    setAttribute(Qt::WA_StyledBackground);
    // The same dark card and pill buttons as the Online window and the website.
    setStyleSheet(QStringLiteral(
        "#NextendoToast { background: #17171f; border: 1px solid #33334a; border-radius: 14px; }"
        " #NextendoToast QLabel { color: #f3f3f7; background: transparent; border: none; }"
        " #NextendoToast QLabel#ToastDetail { color: #a9a9b8; }"
        " #NextendoToast QPushButton { min-height: 30px; padding: 0 14px; border-radius: 15px;"
        " font-weight: 600; background: transparent; color: #f3f3f7;"
        " border: 1px solid #33334a; }"
        " #NextendoToast QPushButton:hover { background: #14141c; border-color: #74748a; }"
        " #NextendoToast QPushButton#ToastAccept { background: #f3f3f7; color: #0b0b10;"
        " border: none; }"
        " #NextendoToast QPushButton#ToastAccept:hover { background: #d9d9e3; }"));
    setFixedWidth(ToastWidth);
    setCursor(Qt::PointingHandCursor);

    avatar_label = new QLabel(this);
    avatar_label->setFixedSize(40, 40);
    avatar_label->hide();

    title_label = new QLabel(this);
    title_label->setTextFormat(Qt::PlainText);
    QFont bold = title_label->font();
    bold.setBold(true);
    title_label->setFont(bold);
    title_label->setWordWrap(true);
    detail_label = new QLabel(this);
    detail_label->setObjectName(QStringLiteral("ToastDetail"));
    detail_label->setTextFormat(Qt::PlainText);
    detail_label->setWordWrap(true);

    accept_button = new QPushButton(tr("Accept"), this);
    accept_button->setObjectName(QStringLiteral("ToastAccept"));
    decline_button = new QPushButton(tr("Decline"), this);
    auto* buttons = new QHBoxLayout;
    buttons->addStretch(1);
    buttons->addWidget(decline_button);
    buttons->addWidget(accept_button);

    auto* text = new QVBoxLayout;
    text->setSpacing(2);
    text->addWidget(title_label);
    text->addWidget(detail_label);
    text->addLayout(buttons);

    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(14, 12, 14, 12);
    layout->setSpacing(12);
    layout->addWidget(avatar_label, 0, Qt::AlignTop);
    layout->addLayout(text, 1);

    connect(accept_button, &QPushButton::clicked, this, [this] {
        const QString id = current.invite_id;
        Finish();
        emit inviteAnswered(id, true);
    });
    connect(decline_button, &QPushButton::clicked, this, [this] {
        const QString id = current.invite_id;
        Finish();
        emit inviteAnswered(id, false);
    });

    hide_timer.setSingleShot(true);
    connect(&hide_timer, &QTimer::timeout, this, &NextendoToast::Finish);

    parent->installEventFilter(this);
    hide();
}

NextendoToast::~NextendoToast() = default;

void NextendoToast::Show(const QString& title, const QString& detail, Kind kind,
                         const QPixmap& avatar) {
    // Status messages (sign-in result, cloud save...) are always shown.
    if (kind != Kind::Info && !UISettings::values.nextendo_notifications_enabled.GetValue()) {
        return;
    }
    Enqueue({title, detail, kind, {}, avatar});
}

void NextendoToast::ShowInvite(const QString& sender, const QString& detail,
                               const QString& invite_id) {
    // Invites are actionable, so they are shown even with notifications turned off.
    Enqueue({sender, detail, Kind::GameInvite, invite_id, {}});
}

void NextendoToast::Enqueue(Entry entry) {
    queue.push_back(std::move(entry));
    if (!showing) {
        ShowNext();
    }
}

void NextendoToast::ShowNext() {
    if (queue.empty()) {
        showing = false;
        hide();
        return;
    }
    current = std::move(queue.front());
    queue.pop_front();
    showing = true;

    avatar_label->setPixmap(current.avatar);
    avatar_label->setVisible(!current.avatar.isNull());
    title_label->setText(current.title);
    detail_label->setText(current.detail);
    detail_label->setVisible(!current.detail.isEmpty());
    const bool is_invite = current.kind == Kind::GameInvite;
    accept_button->setVisible(is_invite);
    decline_button->setVisible(is_invite);

    adjustSize();
    Reposition();
    show();
    raise();
    hide_timer.start(is_invite ? InviteTimeoutMs : NormalTimeoutMs);
}

void NextendoToast::Finish() {
    hide_timer.stop();
    ShowNext();
}

void NextendoToast::Reposition() {
    if (auto* p = parentWidget()) {
        move(p->width() - width() - Margin, Margin + 24);
    }
}

void NextendoToast::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && current.kind != Kind::GameInvite) {
        const Kind kind = current.kind;
        Finish();
        emit clicked(kind);
        return;
    }
    QFrame::mousePressEvent(event);
}

bool NextendoToast::eventFilter(QObject* watched, QEvent* event) {
    if (watched == parentWidget() && event->type() == QEvent::Resize && isVisible()) {
        Reposition();
    }
    return QFrame::eventFilter(watched, event);
}
