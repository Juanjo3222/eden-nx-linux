// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <thread>
#include <vector>

#include <QApplication>
#include <QBuffer>
#include <QCheckBox>
#include <QClipboard>
#include <QDesktopServices>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFontMetrics>
#include <QFrame>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QImage>
#include <QImageReader>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include "common/nextendo_account.h"
#include "core/core.h"
#include "hid_core/hid_core.h"
#include "qt_common/config/uisettings.h"
#include "yuzu/nextendo/nextendo_account_dialog.h"
#include "yuzu/nextendo/nextendo_controller.h"
#include "yuzu/nextendo/nextendo_ui.h"

namespace Api = WebService::NextendoApi;

namespace {

constexpr int kBioMaxChars = 160;
constexpr int kBioMaxLines = 3;
constexpr int kFriendAvatarSize = 40;
constexpr int kRowAvatarSize = 36;

constexpr int PidRole = Qt::UserRole + 1;
constexpr int NameRole = Qt::UserRole + 2;
constexpr int CodeRole = Qt::UserRole + 3;
constexpr int SubtitleRole = Qt::UserRole + 4;
constexpr int StatusRole = Qt::UserRole + 5;
constexpr int AvatarRole = Qt::UserRole + 6;

// Draws one friend: round picture with a presence dot, name, and a muted status line.
class FriendDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override {
        return QSize(option.rect.width(), 56);
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);

        const QPalette& palette = option.palette;
        const bool selected = option.state.testFlag(QStyle::State_Selected);
        const bool hovered = option.state.testFlag(QStyle::State_MouseOver);
        const QRect row = option.rect.adjusted(4, 2, -4, -2);
        if (selected || hovered) {
            QColor fill = palette.color(QPalette::Highlight);
            fill.setAlphaF(selected ? 0.22f : 0.10f);
            painter->setPen(Qt::NoPen);
            painter->setBrush(fill);
            painter->drawRoundedRect(row, 8, 8);
        }

        const QPixmap avatar = index.data(AvatarRole).value<QPixmap>();
        const int avatar_size = kFriendAvatarSize;
        const QRect avatar_rect(row.left() + 10, row.center().y() - avatar_size / 2, avatar_size,
                                avatar_size);
        painter->drawPixmap(avatar_rect, avatar);

        const int text_left = avatar_rect.right() + 12;
        const QRect text_rect(text_left, row.top(), row.right() - text_left - 10, row.height());

        QFont name_font = option.font;
        name_font.setBold(true);
        const QFontMetrics name_metrics(name_font);
        const QFontMetrics sub_metrics(option.font);
        const int total = name_metrics.height() + 2 + sub_metrics.height();
        const int top = text_rect.center().y() - total / 2;

        painter->setFont(name_font);
        painter->setPen(palette.color(QPalette::Text));
        painter->drawText(QRect(text_rect.left(), top, text_rect.width(), name_metrics.height()),
                          Qt::AlignLeft | Qt::AlignVCenter,
                          name_metrics.elidedText(index.data(NameRole).toString(), Qt::ElideRight,
                                                  text_rect.width()));

        const int status = index.data(StatusRole).toInt();
        painter->setFont(option.font);
        painter->setPen(status == 2 ? palette.color(QPalette::Highlight)
                                    : OnlineUi::MutedText(palette));
        painter->drawText(QRect(text_rect.left(), top + name_metrics.height() + 2,
                                text_rect.width(), sub_metrics.height()),
                          Qt::AlignLeft | Qt::AlignVCenter,
                          sub_metrics.elidedText(index.data(SubtitleRole).toString(),
                                                 Qt::ElideRight, text_rect.width()));
        painter->restore();
    }
};

QLabel* MakeMuted(const QString& text, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    QPalette palette = label->palette();
    palette.setColor(QPalette::WindowText, OnlineUi::MutedText(palette));
    label->setPalette(palette);
    return label;
}

QLabel* MakeSectionTitle(const QString& text, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    QFont font = label->font();
    font.setBold(true);
    font.setPointSizeF(font.pointSizeF() * 1.15);
    label->setFont(font);
    return label;
}

QLabel* MakeEmptyState(const QString& text, QWidget* parent) {
    auto* label = MakeMuted(text, parent);
    label->setAlignment(Qt::AlignCenter);
    label->setMinimumHeight(80);
    return label;
}

QListWidget* MakePlainList(QWidget* parent) {
    auto* list = new QListWidget(parent);
    list->setObjectName(QStringLiteral("OnlineList"));
    list->setFrameShape(QFrame::NoFrame);
    list->setSelectionMode(QAbstractItemView::NoSelection);
    list->setFocusPolicy(Qt::NoFocus);
    list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    return list;
}

// "Playing Mario Kart 8 Deluxe" / "Online" / "Last seen 3 h ago".
QString PresenceLine(const Api::Friend& person, const QString& game_name) {
    switch (person.presence_status) {
    case 2:
        return NextendoAccountDialog::tr("Playing %1").arg(game_name);
    case 1:
        return person.where == "web" ? NextendoAccountDialog::tr("Online on the website")
                                     : NextendoAccountDialog::tr("Online");
    default: {
        const QString when = OnlineUi::RelativeTime(QString::fromStdString(person.last_seen));
        return when.isEmpty() ? NextendoAccountDialog::tr("Offline")
                              : NextendoAccountDialog::tr("Last seen %1").arg(when);
    }
    }
}

QByteArray ToBytes(const std::vector<u8>& data) {
    return QByteArray(reinterpret_cast<const char*>(data.data()),
                      static_cast<qsizetype>(data.size()));
}

} // Anonymous namespace

NextendoAccountDialog::NextendoAccountDialog(NextendoController* controller_,
                                             Core::System& system_, QWidget* parent,
                                             int initial_page)
    : QDialog(parent), controller(controller_), system(system_) {
    setWindowTitle(tr("Online"));
    setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
    resize(880, 620);
    setMinimumSize(720, 520);

    root = new QStackedWidget(this);
    root->addWidget(BuildWelcome());
    root->addWidget(BuildSignedIn());

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(root);

    ApplyStyle();

    message_timer.setSingleShot(true);
    connect(&message_timer, &QTimer::timeout, this, [this] { message_label->clear(); });

    connect(controller, &NextendoController::AccountLinked, this,
            &NextendoAccountDialog::OnLinkStateChanged);
    connect(controller, &NextendoController::AccountUnlinked, this,
            &NextendoAccountDialog::OnLinkStateChanged);
    connect(controller, &NextendoController::AccountUpdated, this, [this] {
        UpdateHeader();
        LoadProfileFields();
    });
    connect(controller, &NextendoController::FriendsUpdated, this, [this] {
        UpdateFriends();
        UpdateRequests();
        UpdateSidebar();
    });
    connect(controller, &NextendoController::StatusChanged, this,
            [this](const QString& message) { ShowMessage(message); });
    connect(controller, &NextendoController::SignInUrlReady, this, [this](const QString& url) {
        welcome_link->setText(url);
        welcome_link->setVisible(true);
        welcome_hint->setText(tr("Finish signing in in your browser. If nothing opened, copy "
                                 "this link into any browser:"));
    });
    connect(controller, &NextendoController::SignInFinished, this, [this] {
        sign_in_button->setEnabled(true);
        sign_in_button->setText(tr("Sign in with your Online account"));
        welcome_link->setVisible(false);
        welcome_hint->clear();
    });

    // Friends refresh a little faster while the window is open.
    refresh_timer.setInterval(15000);
    connect(&refresh_timer, &QTimer::timeout, controller, &NextendoController::RefreshFriendCache);
    refresh_timer.start();

    OnLinkStateChanged();
    ShowPage(initial_page);
    controller->RefreshAccount();
    controller->RefreshFriendCache();
}

NextendoAccountDialog::~NextendoAccountDialog() {
    system.HIDCore().SetGuestInputSuspended(false);
}

void NextendoAccountDialog::changeEvent(QEvent* event) {
    // Otherwise the same physical controller drives this window and a running game at once.
    // The window is modeless, so only while it has the focus.
    if (event->type() == QEvent::ActivationChange) {
        system.HIDCore().SetGuestInputSuspended(isActiveWindow());
    } else if (event->type() == QEvent::PaletteChange) {
        UpdateHeader();
        UpdateFriends();
        UpdateRequests();
    }
    QDialog::changeEvent(event);
}

void NextendoAccountDialog::ShowPage(int page) {
    if (sidebar && page >= 0 && page < sidebar->count()) {
        sidebar->setCurrentRow(page);
    }
}

void NextendoAccountDialog::ApplyStyle() {
    // Palette references only: the window follows the app's light or dark theme.
    setStyleSheet(QStringLiteral(
        "#OnlineHeader { background: palette(base); border-bottom: 1px solid palette(mid); }"
        "#OnlineNav { background: transparent; border: none; outline: 0; }"
        "#OnlineNav::item { padding: 9px 12px; margin: 1px 0; border-radius: 7px; }"
        "#OnlineNav::item:hover { background: palette(alternate-base); }"
        "#OnlineNav::item:selected { background: palette(highlight);"
        " color: palette(highlighted-text); }"
        "#OnlineList { background: transparent; }"
        "#OnlineCard { background: palette(base); border: 1px solid palette(mid);"
        " border-radius: 12px; }"
        "#OnlineCard QLabel { background: transparent; }"
        "#OnlineWelcome { background: palette(base); border: 1px solid palette(mid);"
        " border-radius: 16px; }"
        "#OnlineWelcome QLabel { background: transparent; }"
        "#OnlineRow { border-bottom: 1px solid palette(midlight); }"
        "#OnlinePrimary { padding: 7px 18px; font-weight: bold; }"));
}

// ---------------------------------------------------------------------------------------------
// Construction

QWidget* NextendoAccountDialog::BuildWelcome() {
    auto* page = new QWidget;

    auto* card = new QFrame(page);
    card->setObjectName(QStringLiteral("OnlineWelcome"));
    card->setMaximumWidth(460);

    auto* logo = new QLabel(card);
    logo->setAlignment(Qt::AlignCenter);
    {
        // A soft disc in the highlight color, as a quiet emblem of the online area.
        const qreal dpr = devicePixelRatioF();
        QPixmap emblem(qRound(64 * dpr), qRound(64 * dpr));
        emblem.fill(Qt::transparent);
        QPainter painter(&emblem);
        painter.setRenderHint(QPainter::Antialiasing);
        QColor ring = palette().color(QPalette::Highlight);
        painter.setPen(QPen(ring, 5 * dpr));
        ring.setAlphaF(0.15f);
        painter.setBrush(ring);
        painter.drawEllipse(QRectF(4 * dpr, 4 * dpr, 56 * dpr, 56 * dpr));
        painter.end();
        emblem.setDevicePixelRatio(dpr);
        logo->setPixmap(emblem);
    }

    auto* title = new QLabel(tr("Online"), card);
    title->setAlignment(Qt::AlignCenter);
    QFont title_font = title->font();
    title_font.setPointSizeF(title_font.pointSizeF() * 1.9);
    title_font.setBold(true);
    title->setFont(title_font);

    auto* subtitle = MakeMuted(tr("See when your friends are online and what they play, add new "
                                  "friends and keep the same profile picture in Eden and on "
                                  "the website."),
                               card);
    subtitle->setAlignment(Qt::AlignCenter);

    sign_in_button = new QPushButton(tr("Sign in with your Online account"), card);
    sign_in_button->setObjectName(QStringLiteral("OnlinePrimary"));
    sign_in_button->setDefault(true);
    sign_in_button->setCursor(Qt::PointingHandCursor);
    connect(sign_in_button, &QPushButton::clicked, this, [this] {
        sign_in_button->setEnabled(false);
        sign_in_button->setText(tr("Waiting for your browser..."));
        welcome_hint->setText(tr("Finish signing in in your browser, then come back here."));
        controller->SignIn();
    });

    auto* create_button = new QPushButton(tr("Create an account"), card);
    create_button->setFlat(true);
    create_button->setCursor(Qt::PointingHandCursor);
    connect(create_button, &QPushButton::clicked, this,
            [this] { OpenWebsite(QStringLiteral("/register")); });

    welcome_hint = MakeMuted(QString{}, card);
    welcome_hint->setAlignment(Qt::AlignCenter);
    welcome_link = new QLineEdit(card);
    welcome_link->setReadOnly(true);
    welcome_link->setVisible(false);

    auto* privacy = MakeMuted(tr("Signing in happens on the website: Eden never sees your "
                                 "password."),
                              card);
    privacy->setAlignment(Qt::AlignCenter);
    QFont small = privacy->font();
    small.setPointSizeF(small.pointSizeF() * 0.9);
    privacy->setFont(small);

    auto* card_layout = new QVBoxLayout(card);
    card_layout->setContentsMargins(36, 32, 36, 28);
    card_layout->setSpacing(12);
    card_layout->addWidget(logo);
    card_layout->addWidget(title);
    card_layout->addWidget(subtitle);
    card_layout->addSpacing(8);
    card_layout->addWidget(sign_in_button);
    card_layout->addWidget(create_button);
    card_layout->addWidget(welcome_hint);
    card_layout->addWidget(welcome_link);
    card_layout->addSpacing(4);
    card_layout->addWidget(privacy);

    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(24, 24, 24, 24);
    layout->addStretch(1);
    layout->addWidget(card, 0, Qt::AlignHCenter);
    layout->addStretch(1);
    return page;
}

QWidget* NextendoAccountDialog::BuildHeader() {
    auto* header = new QFrame;
    header->setObjectName(QStringLiteral("OnlineHeader"));

    header_avatar = new QLabel(header);
    header_avatar->setFixedSize(72, 72);

    header_name = new QLabel(header);
    QFont name_font = header_name->font();
    name_font.setPointSizeF(name_font.pointSizeF() * 1.6);
    name_font.setBold(true);
    header_name->setFont(name_font);

    header_code = MakeMuted(QString{}, header);
    header_code->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto* copy_code = new QToolButton(header);
    copy_code->setText(tr("Copy"));
    copy_code->setAutoRaise(true);
    copy_code->setCursor(Qt::PointingHandCursor);
    copy_code->setToolTip(tr("Copy your friend code"));
    connect(copy_code, &QToolButton::clicked, this, [this] {
        QGuiApplication::clipboard()->setText(
            QString::fromStdString(Common::NextendoAccount::GetFriendCode()));
        ShowMessage(tr("Friend code copied."));
    });

    header_status = new QLabel(header);

    auto* code_row = new QHBoxLayout;
    code_row->setSpacing(4);
    code_row->addWidget(header_code);
    code_row->addWidget(copy_code);
    code_row->addStretch(1);

    auto* info = new QVBoxLayout;
    info->setSpacing(2);
    info->addStretch(1);
    info->addWidget(header_name);
    info->addLayout(code_row);
    info->addWidget(header_status);
    info->addStretch(1);

    auto* edit_profile = new QPushButton(tr("Edit profile"), header);
    connect(edit_profile, &QPushButton::clicked, this, [this] { ShowPage(kProfilePage); });
    auto* sign_out = new QPushButton(tr("Sign out"), header);
    connect(sign_out, &QPushButton::clicked, this, [this] {
        if (QMessageBox::question(this, tr("Sign out"), tr("Sign out of your Online account?"),
                                  QMessageBox::Yes | QMessageBox::No,
                                  QMessageBox::No) == QMessageBox::Yes) {
            controller->SignOut();
        }
    });

    auto* buttons = new QVBoxLayout;
    buttons->addStretch(1);
    auto* button_row = new QHBoxLayout;
    button_row->addWidget(edit_profile);
    button_row->addWidget(sign_out);
    buttons->addLayout(button_row);
    buttons->addStretch(1);

    auto* layout = new QHBoxLayout(header);
    layout->setContentsMargins(24, 18, 24, 18);
    layout->setSpacing(16);
    layout->addWidget(header_avatar);
    layout->addLayout(info, 1);
    layout->addLayout(buttons);
    return header;
}

QWidget* NextendoAccountDialog::BuildSignedIn() {
    auto* page = new QWidget;

    sidebar = new QListWidget(page);
    sidebar->setObjectName(QStringLiteral("OnlineNav"));
    sidebar->setFixedWidth(190);
    sidebar->addItem(tr("Friends"));
    sidebar->addItem(tr("Requests"));
    sidebar->addItem(tr("Add friend"));
    sidebar->addItem(tr("Profile"));

    pages = new QStackedWidget(page);
    pages->addWidget(BuildFriendsPage());
    pages->addWidget(BuildRequestsPage());
    pages->addWidget(BuildAddFriendPage());
    pages->addWidget(BuildProfilePage());
    connect(sidebar, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row < 0) {
            return;
        }
        pages->setCurrentIndex(row);
        if (row == kAddFriendPage) {
            lookup_input->setFocus();
        } else if (row == kProfilePage) {
            LoadProfileFields();
        }
    });

    message_label = MakeMuted(QString{}, page);

    auto* body = new QHBoxLayout;
    body->setContentsMargins(16, 16, 20, 8);
    body->setSpacing(16);
    body->addWidget(sidebar);
    body->addWidget(pages, 1);

    auto* footer = new QHBoxLayout;
    footer->setContentsMargins(24, 4, 20, 12);
    footer->addWidget(message_label, 1);
    auto* close_button = new QPushButton(tr("Close"), page);
    connect(close_button, &QPushButton::clicked, this, &QDialog::close);
    footer->addWidget(close_button);

    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(BuildHeader());
    layout->addLayout(body, 1);
    layout->addLayout(footer);
    return page;
}

QWidget* NextendoAccountDialog::BuildFriendsPage() {
    auto* page = new QWidget;

    friend_search = new QLineEdit(page);
    friend_search->setPlaceholderText(tr("Search by name or friend code"));
    friend_search->setClearButtonEnabled(true);
    connect(friend_search, &QLineEdit::textChanged, this,
            &NextendoAccountDialog::ApplyFriendFilter);

    online_only = new QToolButton(page);
    online_only->setText(tr("Online only"));
    online_only->setCheckable(true);
    connect(online_only, &QToolButton::toggled, this, &NextendoAccountDialog::ApplyFriendFilter);

    friends_list = new QListWidget(page);
    friends_list->setObjectName(QStringLiteral("OnlineList"));
    friends_list->setFrameShape(QFrame::NoFrame);
    friends_list->setItemDelegate(new FriendDelegate(friends_list));
    friends_list->setMouseTracking(true);
    friends_list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    friends_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(friends_list, &QListWidget::customContextMenuRequested, this,
            &NextendoAccountDialog::ShowFriendMenu);
    connect(friends_list, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        OpenProfileOnWebsite(item->data(NameRole).toString());
    });

    friends_empty = MakeEmptyState(QString{}, page);

    auto* search_row = new QHBoxLayout;
    search_row->addWidget(friend_search, 1);
    search_row->addWidget(online_only);

    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(MakeSectionTitle(tr("Friends"), page));
    layout->addLayout(search_row);
    layout->addWidget(friends_list, 1);
    layout->addWidget(friends_empty);
    return page;
}

QWidget* NextendoAccountDialog::BuildRequestsPage() {
    auto* page = new QWidget;

    incoming_list = MakePlainList(page);
    incoming_empty = MakeEmptyState(tr("No friend requests right now."), page);
    sent_title = MakeSectionTitle(tr("Sent"), page);
    sent_list = MakePlainList(page);

    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(MakeSectionTitle(tr("Friend requests"), page));
    layout->addWidget(incoming_list, 3);
    layout->addWidget(incoming_empty);
    layout->addSpacing(8);
    layout->addWidget(sent_title);
    layout->addWidget(sent_list, 2);
    return page;
}

QWidget* NextendoAccountDialog::BuildAddFriendPage() {
    auto* page = new QWidget;

    lookup_input = new QLineEdit(page);
    lookup_input->setPlaceholderText(tr("Friend code (SW-1234-5678-9012) or @username"));
    lookup_input->setAccessibleName(tr("Friend code or username"));
    lookup_input->setClearButtonEnabled(true);
    lookup_button = new QPushButton(tr("Search"), page);
    lookup_button->setDefault(false);
    connect(lookup_button, &QPushButton::clicked, this, &NextendoAccountDialog::LookupPlayer);
    connect(lookup_input, &QLineEdit::returnPressed, this, &NextendoAccountDialog::LookupPlayer);

    auto* input_row = new QHBoxLayout;
    input_row->addWidget(lookup_input, 1);
    input_row->addWidget(lookup_button);

    preview_card = new QFrame(page);
    preview_card->setObjectName(QStringLiteral("OnlineCard"));
    preview_avatar = new QLabel(preview_card);
    preview_avatar->setFixedSize(64, 64);
    preview_name = new QLabel(preview_card);
    QFont name_font = preview_name->font();
    name_font.setPointSizeF(name_font.pointSizeF() * 1.3);
    name_font.setBold(true);
    preview_name->setFont(name_font);
    preview_code = MakeMuted(QString{}, preview_card);
    preview_bio = new QLabel(preview_card);
    preview_bio->setTextFormat(Qt::PlainText);
    preview_bio->setWordWrap(true);
    preview_action = new QPushButton(preview_card);
    preview_action->setObjectName(QStringLiteral("OnlinePrimary"));
    connect(preview_action, &QPushButton::clicked, this,
            &NextendoAccountDialog::SendRequestToPreview);

    auto* preview_text = new QVBoxLayout;
    preview_text->setSpacing(2);
    preview_text->addWidget(preview_name);
    preview_text->addWidget(preview_code);
    preview_text->addWidget(preview_bio);

    auto* preview_layout = new QHBoxLayout(preview_card);
    preview_layout->setContentsMargins(16, 14, 16, 14);
    preview_layout->setSpacing(14);
    preview_layout->addWidget(preview_avatar, 0, Qt::AlignTop);
    preview_layout->addLayout(preview_text, 1);
    preview_layout->addWidget(preview_action, 0, Qt::AlignVCenter);
    preview_card->setVisible(false);

    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(MakeSectionTitle(tr("Add a friend"), page));
    layout->addWidget(MakeMuted(tr("Ask your friend for their friend code or username. You'll "
                                   "see who it is before sending the request."),
                                page));
    layout->addSpacing(6);
    layout->addLayout(input_row);
    layout->addSpacing(10);
    layout->addWidget(preview_card);
    layout->addStretch(1);
    return page;
}

QWidget* NextendoAccountDialog::BuildProfilePage() {
    auto* page = new QWidget;

    // Picture
    profile_avatar = new QLabel(page);
    profile_avatar->setFixedSize(112, 112);
    auto* change_picture = new QPushButton(tr("Change picture..."), page);
    connect(change_picture, &QPushButton::clicked, this, &NextendoAccountDialog::ChoosePicture);
    remove_picture_button = new QPushButton(tr("Remove picture"), page);
    connect(remove_picture_button, &QPushButton::clicked, this,
            &NextendoAccountDialog::RemovePicture);
    auto* picture_buttons = new QVBoxLayout;
    picture_buttons->addStretch(1);
    picture_buttons->addWidget(change_picture);
    picture_buttons->addWidget(remove_picture_button);
    picture_buttons->addWidget(MakeMuted(tr("JPEG, PNG, WebP or GIF. The website shows the "
                                            "same picture."),
                                         page));
    picture_buttons->addStretch(1);
    auto* picture_row = new QHBoxLayout;
    picture_row->setSpacing(18);
    picture_row->addWidget(profile_avatar);
    picture_row->addLayout(picture_buttons, 1);

    // Username
    username_edit = new QLineEdit(page);
    username_edit->setMaxLength(16);
    username_edit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[A-Za-z0-9_-]{0,16}")), username_edit));
    username_save = new QPushButton(tr("Save"), page);
    username_save->setEnabled(false);
    connect(username_edit, &QLineEdit::textEdited, this, [this](const QString& text) {
        username_save->setEnabled(text.size() >= 3 &&
                                  text != QString::fromStdString(
                                              Common::NextendoAccount::GetUsername()));
    });
    connect(username_save, &QPushButton::clicked, this, &NextendoAccountDialog::SaveUsername);
    connect(username_edit, &QLineEdit::returnPressed, this, [this] {
        if (username_save->isEnabled()) {
            SaveUsername();
        }
    });
    auto* username_row = new QHBoxLayout;
    username_row->addWidget(username_edit, 1);
    username_row->addWidget(username_save);

    // Bio
    bio_edit = new QPlainTextEdit(page);
    bio_edit->setPlaceholderText(tr("A few words about you"));
    bio_edit->setTabChangesFocus(true);
    bio_edit->setFixedHeight(bio_edit->fontMetrics().lineSpacing() * 4 + 16);
    bio_counter = MakeMuted(QString{}, page);
    bio_save = new QPushButton(tr("Save"), page);
    bio_save->setEnabled(false);
    connect(bio_edit, &QPlainTextEdit::textChanged, this,
            &NextendoAccountDialog::UpdateBioCounter);
    connect(bio_save, &QPushButton::clicked, this, &NextendoAccountDialog::SaveBio);
    auto* bio_row = new QHBoxLayout;
    bio_row->addWidget(bio_counter, 1);
    bio_row->addWidget(bio_save);

    notifications_checkbox = new QCheckBox(tr("Show a notification when a friend comes online or "
                                              "sends a request"),
                                           page);
    notifications_checkbox->setChecked(
        UISettings::values.nextendo_notifications_enabled.GetValue());
    connect(notifications_checkbox, &QCheckBox::toggled, this, [](bool checked) {
        UISettings::values.nextendo_notifications_enabled.SetValue(checked);
    });

    auto* website = new QPushButton(tr("Privacy, password and more on the website"), page);
    website->setFlat(true);
    website->setCursor(Qt::PointingHandCursor);
    connect(website, &QPushButton::clicked, this,
            [this] { OpenWebsite(QStringLiteral("/account")); });

    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);
    layout->addWidget(MakeSectionTitle(tr("Profile"), page));
    layout->addLayout(picture_row);
    layout->addSpacing(8);
    auto* username_label = new QLabel(tr("&Username"), page);
    username_label->setBuddy(username_edit);
    layout->addWidget(username_label);
    layout->addLayout(username_row);
    layout->addWidget(MakeMuted(tr("3 to 16 characters: letters, digits, _ or -"), page));
    layout->addSpacing(8);
    auto* bio_label = new QLabel(tr("&Bio"), page);
    bio_label->setBuddy(bio_edit);
    layout->addWidget(bio_label);
    layout->addWidget(bio_edit);
    layout->addLayout(bio_row);
    layout->addSpacing(8);
    layout->addWidget(notifications_checkbox);
    layout->addStretch(1);
    layout->addWidget(website, 0, Qt::AlignLeft);
    return page;
}

// ---------------------------------------------------------------------------------------------
// State

void NextendoAccountDialog::OnLinkStateChanged() {
    const bool linked = Common::NextendoAccount::IsLinked();
    root->setCurrentIndex(linked ? 1 : 0);
    if (!linked) {
        avatars.clear();
        preview = {};
        preview_card->setVisible(false);
        lookup_input->clear();
        username_edit->clear();
        username_save->setEnabled(false);
        bio_edit->clear();
        const bool waiting = controller->SignInInProgress();
        sign_in_button->setEnabled(!waiting);
        sign_in_button->setText(waiting ? tr("Waiting for your browser...")
                                        : tr("Sign in with your Online account"));
        sign_in_button->setFocus();
    }
    UpdateHeader();
    UpdateFriends();
    UpdateRequests();
    UpdateSidebar();
    LoadProfileFields();
}

void NextendoAccountDialog::ShowMessage(const QString& text, bool error) {
    if (!message_label) {
        return;
    }
    QPalette palette = message_label->palette();
    palette.setColor(QPalette::WindowText,
                     error ? QColor(196, 72, 62) : OnlineUi::MutedText(this->palette()));
    message_label->setPalette(palette);
    message_label->setText(text);
    message_timer.start(error ? 10000 : 6000);
}

QPixmap NextendoAccountDialog::AvatarFor(const Api::Friend& person, int size) {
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

void NextendoAccountDialog::UpdateHeader() {
    if (!header_name) {
        return;
    }
    const auto& account = controller->Account();
    const QString name = QString::fromStdString(
        account.username.empty() ? Common::NextendoAccount::GetUsername() : account.username);
    header_name->setText(name);
    header_code->setText(QString::fromStdString(Common::NextendoAccount::GetFriendCode()));

    const bool playing = system.IsPoweredOn();
    const int status = playing ? 2 : 1;
    QPixmap avatar =
        OnlineUi::Avatar(controller->OwnAvatar(), name, 72, palette(), devicePixelRatioF());
    OnlineUi::AddStatusDot(avatar, status, palette());
    header_avatar->setPixmap(avatar);

    const QString text =
        playing ? tr("Playing %1").arg(controller->ResolveGameName(controller->GetLocalAppId()))
        : account.appear_offline ? tr("Appearing offline")
                                 : tr("Online");
    const QColor dot = OnlineUi::StatusColor(account.appear_offline && !playing ? 0 : status,
                                             palette());
    header_status->setText(QStringLiteral("<span style='color:%1'>&#9679;</span>&nbsp;%2")
                               .arg(dot.name(), text.toHtmlEscaped()));
}

void NextendoAccountDialog::UpdateSidebar() {
    if (!sidebar) {
        return;
    }
    const int requests = controller->PendingRequests();
    sidebar->item(kRequestsPage)
        ->setText(requests > 0 ? tr("Requests (%1)").arg(requests) : tr("Requests"));
    const auto& friends = controller->Friends();
    if (friends.ok) {
        const auto online = std::count_if(friends.friends.begin(), friends.friends.end(),
                                          [](const Api::Friend& f) { return f.presence_status != 0; });
        sidebar->item(kFriendsPage)
            ->setText(online > 0 ? tr("Friends (%1 online)").arg(online) : tr("Friends"));
    }
}

void NextendoAccountDialog::UpdateFriends() {
    if (!friends_list) {
        return;
    }
    const auto& list = controller->Friends();
    std::vector<const Api::Friend*> sorted;
    for (const auto& person : list.friends) {
        sorted.push_back(&person);
    }
    std::sort(sorted.begin(), sorted.end(), [](const Api::Friend* a, const Api::Friend* b) {
        if (a->presence_status != b->presence_status) {
            return a->presence_status > b->presence_status;
        }
        if (a->favorite != b->favorite) {
            return a->favorite;
        }
        return QString::fromStdString(a->name).compare(QString::fromStdString(b->name),
                                                       Qt::CaseInsensitive) < 0;
    });

    const u64 selected = friends_list->currentItem()
                             ? friends_list->currentItem()->data(PidRole).toULongLong()
                             : 0;
    friends_list->clear();
    for (const Api::Friend* person : sorted) {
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
        item->setToolTip(person->bio.empty() ? QString::fromStdString(person->friend_code)
                                             : QString::fromStdString(person->bio));
        if (person->pid == selected) {
            friends_list->setCurrentItem(item);
        }
    }
    ApplyFriendFilter();
}

void NextendoAccountDialog::ApplyFriendFilter() {
    if (!friends_list || !friends_empty) {
        return;
    }
    const QString text = friend_search->text().trimmed();
    const bool only_online = online_only->isChecked();
    int visible = 0;
    for (int i = 0; i < friends_list->count(); ++i) {
        auto* item = friends_list->item(i);
        const bool matches =
            (text.isEmpty() || item->data(NameRole).toString().contains(text, Qt::CaseInsensitive) ||
             item->data(CodeRole).toString().contains(text, Qt::CaseInsensitive)) &&
            (!only_online || item->data(StatusRole).toInt() != 0);
        item->setHidden(!matches);
        visible += matches ? 1 : 0;
    }

    const auto& list = controller->Friends();
    QString empty;
    if (!list.ok && Common::NextendoAccount::IsLinked()) {
        empty = list.error.empty() ? tr("Loading your friends...")
                                   : QString::fromStdString(list.error);
    } else if (friends_list->count() == 0) {
        empty = tr("No friends yet. Share your friend code or find someone in Add friend.");
    } else if (visible == 0) {
        empty = only_online && text.isEmpty() ? tr("None of your friends are online right now.")
                                              : tr("No friend matches \"%1\".").arg(text);
    }
    friends_empty->setText(empty);
    friends_empty->setVisible(!empty.isEmpty());
    friends_list->setVisible(visible > 0);
}

void NextendoAccountDialog::UpdateRequests() {
    if (!incoming_list) {
        return;
    }
    const auto& list = controller->Friends();

    const auto add_row = [this](QListWidget* view, const Api::Friend& person, bool incoming) {
        auto* row = new QWidget;
        row->setObjectName(QStringLiteral("OnlineRow"));
        row->setAttribute(Qt::WA_StyledBackground);
        auto* avatar = new QLabel(row);
        avatar->setFixedSize(kRowAvatarSize, kRowAvatarSize);
        avatar->setPixmap(AvatarFor(person, kRowAvatarSize));
        auto* name = new QLabel(QString::fromStdString(person.name), row);
        QFont bold = name->font();
        bold.setBold(true);
        name->setFont(bold);
        auto* code = MakeMuted(QString::fromStdString(person.friend_code), row);
        auto* text = new QVBoxLayout;
        text->setSpacing(0);
        text->addWidget(name);
        text->addWidget(code);

        auto* layout = new QHBoxLayout(row);
        layout->setContentsMargins(8, 6, 8, 6);
        layout->setSpacing(12);
        layout->addWidget(avatar);
        layout->addLayout(text, 1);

        const u64 pid = person.pid;
        const QString who = QString::fromStdString(person.name);
        if (incoming) {
            auto* accept = new QPushButton(tr("Accept"), row);
            accept->setObjectName(QStringLiteral("OnlinePrimary"));
            auto* decline = new QPushButton(tr("Decline"), row);
            connect(accept, &QPushButton::clicked, this, [this, pid, who, accept, decline] {
                accept->setEnabled(false);
                decline->setEnabled(false);
                RunAsync([pid] { return Api::AcceptFriend(pid); },
                         [this, who](const QString& error) {
                             ShowMessage(error.isEmpty()
                                             ? tr("You and %1 are now friends.").arg(who)
                                             : error,
                                         !error.isEmpty());
                         });
            });
            connect(decline, &QPushButton::clicked, this, [this, pid, who, accept, decline] {
                accept->setEnabled(false);
                decline->setEnabled(false);
                RunAsync([pid] { return Api::DeclineFriend(pid); },
                         [this, who](const QString& error) {
                             ShowMessage(error.isEmpty()
                                             ? tr("Declined %1's request.").arg(who)
                                             : error,
                                         !error.isEmpty());
                         });
            });
            layout->addWidget(decline);
            layout->addWidget(accept);
        } else {
            layout->addWidget(MakeMuted(tr("Waiting for an answer"), row));
        }

        auto* item = new QListWidgetItem(view);
        item->setSizeHint(QSize(0, kRowAvatarSize + 14));
        view->setItemWidget(item, row);
    };

    incoming_list->clear();
    for (const auto& person : list.requests) {
        add_row(incoming_list, person, true);
    }
    sent_list->clear();
    for (const auto& person : list.sent) {
        add_row(sent_list, person, false);
    }
    incoming_list->setVisible(!list.requests.empty());
    incoming_empty->setVisible(list.requests.empty());
    sent_title->setVisible(!list.sent.empty());
    sent_list->setVisible(!list.sent.empty());
}

void NextendoAccountDialog::ShowFriendMenu(const QPoint& pos) {
    auto* item = friends_list->itemAt(pos);
    if (!item) {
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
    menu.addSeparator();
    menu.addAction(tr("Remove friend..."), this, [this, pid, name] {
        if (QMessageBox::question(this, tr("Remove friend"),
                                  tr("Remove %1 from your friends?").arg(name),
                                  QMessageBox::Yes | QMessageBox::No,
                                  QMessageBox::No) != QMessageBox::Yes) {
            return;
        }
        RunAsync([pid] { return Api::RemoveFriend(pid); },
                 [this, name](const QString& error) {
                     ShowMessage(error.isEmpty() ? tr("%1 was removed from your friends.").arg(name)
                                                 : error,
                                 !error.isEmpty());
                 });
    });
    menu.exec(friends_list->viewport()->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------------------------
// Add friend

void NextendoAccountDialog::LookupPlayer() {
    const QString query = lookup_input->text().trimmed();
    if (query.isEmpty() || busy_lookup) {
        return;
    }
    busy_lookup = true;
    lookup_button->setEnabled(false);
    lookup_button->setText(tr("Searching..."));

    std::thread{[text = query.toStdString(), guard = QPointer<NextendoAccountDialog>(this)] {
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
                NextendoAccountDialog& d = *guard;
                d.busy_lookup = false;
                d.lookup_button->setEnabled(true);
                d.lookup_button->setText(tr("Search"));
                if (!found.ok) {
                    d.preview_card->setVisible(false);
                    d.ShowMessage(QString::fromStdString(found.error), true);
                    return;
                }
                const QString name = QString::fromStdString(found.username);
                d.preview_avatar->setPixmap(
                    OnlineUi::Avatar(image, name, 64, d.palette(), d.devicePixelRatioF()));
                d.ShowPreview(found);
            },
            Qt::QueuedConnection);
    }}.detach();
}

void NextendoAccountDialog::ShowPreview(const Api::PlayerCard& card) {
    preview = card;
    preview_name->setText(QString::fromStdString(card.username) +
                          (card.verified ? QStringLiteral(" ✓") : QString{}));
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
        action = tr("Send friend request");
        enabled = true;
    }
    preview_action->setText(action);
    preview_action->setEnabled(enabled);
    preview_card->setVisible(true);
}

void NextendoAccountDialog::SendRequestToPreview() {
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

void NextendoAccountDialog::LoadProfileFields() {
    if (!profile_avatar) {
        return;
    }
    const auto& account = controller->Account();
    const QString name = QString::fromStdString(Common::NextendoAccount::GetUsername());
    profile_avatar->setPixmap(
        OnlineUi::Avatar(controller->OwnAvatar(), name, 112, palette(), devicePixelRatioF()));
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
    bio_save->setEnabled(bio_edit->toPlainText().trimmed() !=
                             QString::fromStdString(account.bio).trimmed() &&
                         bio_counter->property("ok").toBool());
}

void NextendoAccountDialog::UpdateBioCounter() {
    const QString text = bio_edit->toPlainText();
    const int chars = static_cast<int>(text.toUcs4().size());
    const int lines = static_cast<int>(text.count(QLatin1Char('\n'))) + 1;
    const bool ok = chars <= kBioMaxChars && lines <= kBioMaxLines;
    bio_counter->setProperty("ok", ok);
    bio_counter->setText(lines > kBioMaxLines ? tr("%1 / %2 - 3 lines at most")
                                                    .arg(chars)
                                                    .arg(kBioMaxChars)
                                              : tr("%1 / %2").arg(chars).arg(kBioMaxChars));
    QPalette p = bio_counter->palette();
    p.setColor(QPalette::WindowText, ok ? OnlineUi::MutedText(palette()) : QColor(196, 72, 62));
    bio_counter->setPalette(p);
    bio_save->setEnabled(ok && text.trimmed() !=
                                   QString::fromStdString(controller->Account().bio).trimmed());
}

void NextendoAccountDialog::SaveUsername() {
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

void NextendoAccountDialog::SaveBio() {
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

void NextendoAccountDialog::ChoosePicture() {
    const QString path = QFileDialog::getOpenFileName(
        this, tr("Choose a profile picture"), QString{},
        tr("Images (*.png *.jpg *.jpeg *.webp *.gif)"));
    if (path.isEmpty()) {
        return;
    }
    using Picture = std::pair<QImage, QByteArray>;
    auto* task = new QFutureWatcher<Picture>(this);
    const auto generation = Common::NextendoAccount::GetGeneration();
    connect(task, &QFutureWatcher<Picture>::finished, this, [this, task, generation] {
        auto [image, jpeg] = task->result();
        task->deleteLater();
        if (generation != Common::NextendoAccount::GetGeneration()) {
            return;
        }
        if (jpeg.isEmpty()) {
            ShowMessage(tr("This file isn't a picture Eden can read."), true);
            return;
        }
        auto* preview_window = new QMessageBox(this);
        preview_window->setAttribute(Qt::WA_DeleteOnClose);
        preview_window->setWindowTitle(tr("Profile picture"));
        preview_window->setText(tr("Use this picture for your Online profile?"));
        preview_window->setIconPixmap(OnlineUi::Avatar(QPixmap::fromImage(image), QString{}, 112,
                                                        palette(), devicePixelRatioF()));
        auto* use_picture = preview_window->addButton(tr("Use picture"), QMessageBox::AcceptRole);
        preview_window->addButton(QMessageBox::Cancel);
        connect(use_picture, &QPushButton::clicked, this, [this, generation, jpeg] {
            if (generation != Common::NextendoAccount::GetGeneration()) {
                return;
            }
            ShowMessage(tr("Uploading your picture..."));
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
        preview_window->setWindowModality(Qt::WindowModal);
        preview_window->show();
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

void NextendoAccountDialog::RemovePicture() {
    if (QMessageBox::question(this, tr("Remove picture"),
                              tr("Remove your profile picture? Your initials are shown instead."),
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

// ---------------------------------------------------------------------------------------------
// Helpers

void NextendoAccountDialog::RunAsync(std::function<std::string()> task,
                                     std::function<void(const QString& error)> done) {
    std::thread{[work = std::move(task), then = std::move(done),
                 guard = QPointer<NextendoAccountDialog>(this)] {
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

void NextendoAccountDialog::OpenProfileOnWebsite(const QString& username) {
    if (!username.isEmpty()) {
        OpenWebsite(QStringLiteral("/u/") + QString::fromUtf8(QUrl::toPercentEncoding(username)));
    }
}

void NextendoAccountDialog::OpenWebsite(const QString& path) {
    QDesktopServices::openUrl(
        QUrl(QString::fromStdString(Api::WebsiteUrl(path.toStdString()))));
}
