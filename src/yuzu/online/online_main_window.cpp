// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Online Network hooks of MainWindow, kept out of main_window.cpp so that file only carries
// one-line calls into here. Ported from Citron Online's GMainWindow (src/citron/main.cpp).

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPainter>
#include <QProgressDialog>
#include <QPushButton>
#include <QSettings>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QStatusBar>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrent>

#include <fmt/format.h>

#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/online_account.h"
#include "common/online_friends.h"
#include "common/online_compatible_titles.h"
#include "common/online_tuning.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/patch_manager.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/olsc/online_island.h"
#include "core/loader/loader.h"
#include "frontend_common/play_time_manager.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "ui_main.h"
#include "yuzu/game/game_list.h"
#include "yuzu/game/game_list_p.h"
#include "yuzu/main_window.h"
#include "yuzu/online/online_account_dialog.h"
#include "yuzu/online/online_bcat_titles.h"
#include "yuzu/online/online_controller.h"
#include "yuzu/online/online_game_invites.h"
#include "yuzu/online/online_package_bcat.h"
#include "yuzu/online/online_save_sync.h"
#include "yuzu/online/online_splatoon3_bcat.h"
#include "yuzu/online/online_firewall.h"
#include "yuzu/online/online_nat_test.h"
#include "yuzu/online/online_ssbu_mods.h"
#include "yuzu/online/online_updater.h"
#include "yuzu/online/online_toast.h"
#include "yuzu/online/online_ui.h"
#include "yuzu/online/online_zip.h"

#ifdef ENABLE_WEB_SERVICE
#include "web_service/online_api.h"
#include "web_service/npln_patch_catalog.h"
#endif

namespace {

using namespace Online::BcatTitles;
constexpr u64 kSplatoon2Eu = Splatoon2Eu;
constexpr u64 kSplatoon2Us = Splatoon2Us;
constexpr u64 kSplatoon2Jp = Splatoon2Jp;
constexpr u64 kSplatoon3 = Splatoon3;
static_assert(kSplatoon3 == Online::Splatoon3Bcat::TitleId);
constexpr u64 kPokemonViolet = PokemonViolet;
constexpr u64 kPokemonScarlet = PokemonScarlet;

// The Online server serves no schedule seeds or delivery packages yet: skip every download and
// prompt quietly.
constexpr bool BcatSeedsAvailable() {
#ifdef ENABLE_WEB_SERVICE
    return WebService::OnlineApi::Features::BcatSeeds;
#else
    return false;
#endif
}

bool IsOnlinePackageBcatTitle(u64 title_id) {
    return IsPackage(title_id);
}

std::filesystem::path BcatDir(const std::string& title_id_hex) {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
           fmt::format("system/save/bcat/{}", title_id_hex);
}

std::filesystem::path ByamlSkipPath() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "online_byaml_skip.txt";
}

[[maybe_unused]] std::filesystem::path OnlineByamlHashPath(const std::string& title_id_hex) {
    return BcatDir(title_id_hex) / ".online_bcat_hash";
}

[[maybe_unused]] std::string OnlineByamlReadHash(const std::string& title_id_hex) {
    std::ifstream file{OnlineByamlHashPath(title_id_hex)};
    std::string value;
    std::getline(file, value);
    return value;
}

[[maybe_unused]] void OnlineByamlWriteHash(const std::string& title_id_hex, const std::string& value) {
    if (value.empty()) {
        return;
    }
    std::ofstream file{OnlineByamlHashPath(title_id_hex)};
    if (file) {
        file << value;
    }
}

// Visits every game of the game list, whether it is shown as a tree (games under folders) or
// flat (grid mode).
template <typename Fn>
void ForEachGame(QStandardItemModel* model, const Fn& fn) {
    const auto visit = [&fn](QStandardItem* item) {
        if (item && item->data(GameListItem::TypeRole).value<GameListItemType>() ==
                        GameListItemType::Game) {
            fn(item);
        }
    };
    for (int i = 0; i < model->rowCount(); ++i) {
        QStandardItem* top = model->item(i, 0);
        if (!top) {
            continue;
        }
        visit(top);
        for (int j = 0; j < top->rowCount(); ++j) {
            visit(top->child(j, 0));
        }
    }
}

} // Anonymous namespace

// ---------------------------------------------------------------------------------------------
// Setup

void MainWindow::OnlineInitialize() {
    // Builds before the move to the Online server saved the old network's addresses. Move a
    // saved old default to the current one, once, so a deliberate custom value later is kept.
    if (!Settings::values.online_ip_migrated.GetValue()) {
        if (Settings::values.online_server_ip.GetValue() == "51.178.29.194") {
            Settings::values.online_server_ip.SetValue(
                Settings::values.online_server_ip.GetDefault());
        }
        if (Settings::values.online_nat_ip.GetValue() == "164.132.111.120") {
            Settings::values.online_nat_ip.SetValue(Settings::values.online_nat_ip.GetDefault());
        }
        Settings::values.online_ip_migrated.SetValue(true);
    }
    // A NAT check server on the main server's own address breaks Pia's NAT test, which needs
    // two addresses; that value came from a default, so return it to the current default.
    if (!Settings::values.online_nat_ip.GetValue().empty() &&
        Settings::values.online_nat_ip.GetValue() == Settings::values.online_server_ip.GetValue()) {
        Settings::values.online_nat_ip.SetValue(Settings::values.online_nat_ip.GetDefault());
    }
#ifdef ENABLE_WEB_SERVICE
    // No cloud saves on the Online server yet: never sync, whatever an older build saved.
    if (!WebService::OnlineApi::Features::CloudSaves) {
        Settings::values.online_cloud_sync_enabled.SetValue(false);
    }
#endif

    online_controller = new OnlineController(*QtCommon::system, this);
    // [Online] Island uploads left pending (emulator closed during or before the upload).
    Service::OLSC::OnlineIsland::RunPendingInBackground();
    online_toast = new OnlineToast(this);
    online_updater = new OnlineUpdater(this);
    connect(online_updater, &OnlineUpdater::QuitForUpdate, this, [this] { close(); });
    online_updater->CheckInBackground();

    // Splatoon 2's schedule: the content provider isn't populated yet at this point of boot, so
    // just attempt the 3 known title IDs; a decline ("Don't ask again") makes this a no-op.
    // The download itself compares hashes, so an up-to-date copy costs one cheap request.
    for (const u64 title_id : {kSplatoon2Eu, kSplatoon2Us, kSplatoon2Jp}) {
        if (BcatSeedsAvailable() && !OnlineByamlSkipped(title_id)) {
            SilentlyDownloadOnlineByaml(title_id);
        }
    }

    OnlineCheckFirewall();

    // A game going online with an account that can't play (no Discord linked, suspended…)
    // would only get a bare error from the game: say why, once per game session.
    Common::OnlineAccount::SetGoingOnlineHandler([this](u64) {
        QMetaObject::invokeMethod(this, [this] { OnlineExplainGate(); }, Qt::QueuedConnection);
    });
}

void MainWindow::OnlineExplainGate() {
#ifdef ENABLE_WEB_SERVICE
    if (online_gate_explained) {
        return;
    }
    online_gate_explained = true;
    auto* watcher = new QFutureWatcher<WebService::OnlineApi::OnlineStatus>(this);
    connect(watcher, &QFutureWatcher<WebService::OnlineApi::OnlineStatus>::finished, this,
            [this, watcher] {
                const auto status = watcher->result();
                watcher->deleteLater();
                if (!status.queried || status.allow || status.message.empty()) {
                    return;
                }
                const bool discord = status.reason.rfind("discord", 0) == 0;
                QMessageBox box(QMessageBox::Information,
                                discord ? tr("Link Discord to play online")
                                        : tr("You can't play online right now"),
                                QString::fromStdString(status.message), QMessageBox::NoButton,
                                this);
                QPushButton* open = nullptr;
                if (status.reason != "banned") {
                    open = box.addButton(tr("Open Settings"), QMessageBox::AcceptRole);
                }
                box.addButton(tr("Close"), QMessageBox::RejectRole);
                if (open) {
                    box.setDefaultButton(open);
                }
                box.exec();
                if (open && box.clickedButton() == open) {
                    QDesktopServices::openUrl(QUrl(QString::fromStdString(
                        WebService::OnlineApi::WebsiteUrl("/account"))));
                }
            });
    watcher->setFuture(QtConcurrent::run([] { return WebService::OnlineApi::GetOnlineStatus(); }));
#endif
}

// Windows asks about the firewall the first time a game listens, in the middle of a match
// where a controller button can dismiss it, and a dismissed dialog leaves Block rules that
// make every P2P join fail (2618-0513). Ask here instead, before any game runs, and fix a
// block left by an earlier answer.
void MainWindow::OnlineCheckFirewall() {
#ifdef _WIN32
    auto* watcher = new QFutureWatcher<OnlineFirewall::State>(this);
    connect(watcher, &QFutureWatcher<OnlineFirewall::State>::finished, this, [this, watcher] {
        const auto state = watcher->result();
        watcher->deleteLater();
        if (state != OnlineFirewall::State::Blocked && state != OnlineFirewall::State::NoRule) {
            return;
        }
        QSettings prefs;
        const QString key = QStringLiteral("Online/firewall_declined");
        const QString exe = QCoreApplication::applicationFilePath();
        // Windows itself will still ask when there is no rule, so a "no" is remembered for
        // that case only; a block always makes online play fail and is raised every time.
        if (state == OnlineFirewall::State::NoRule && prefs.value(key).toString() == exe) {
            return;
        }
        const QString text =
            state == OnlineFirewall::State::Blocked
                ? tr("Windows Firewall is blocking incoming connections to Eden, so other "
                     "players cannot join your games or matches (error 2618-0513).\n\n"
                     "Allow Eden through the firewall? Windows will ask for administrator "
                     "permission.")
                : tr("Online matches need other players to reach Eden. Windows will ask for "
                     "this the first time a game connects, and closing that window by accident "
                     "blocks online play.\n\nAllow Eden through the firewall now? Windows will "
                     "ask for administrator permission.");
        QMessageBox box(QMessageBox::Warning, tr("Windows Firewall"), text, QMessageBox::NoButton,
                        this);
        auto* allow = box.addButton(tr("Allow"), QMessageBox::AcceptRole);
        box.addButton(tr("Not now"), QMessageBox::RejectRole);
        box.setDefaultButton(allow);
        box.exec();
        if (box.clickedButton() != allow) {
            prefs.setValue(key, exe);
            return;
        }
        prefs.remove(key);
        auto* fix = new QFutureWatcher<bool>(this);
        connect(fix, &QFutureWatcher<bool>::finished, this, [this, fix] {
            const bool ok = fix->result();
            fix->deleteLater();
            if (online_toast) {
                online_toast->Show(tr("Windows Firewall"),
                                   ok ? tr("Eden is now allowed through the firewall")
                                      : tr("The firewall was not changed"),
                                   OnlineToast::Kind::Info);
            }
        });
        fix->setFuture(QtConcurrent::run([] { return OnlineFirewall::Allow(); }));
    });
    watcher->setFuture(QtConcurrent::run([] { return OnlineFirewall::Query(); }));
#endif
}

void MainWindow::OnlineConnectMenu() {
    // Menu built in code (not main.ui) to keep the online area self-contained.
    online_menu = new QMenu(tr("O&nline"), this);
    ui->menubar->insertMenu(ui->menu_Help->menuAction(), online_menu);

    online_action_open_account = online_menu->addAction(tr("&Open Online..."));
    online_action_sign_in = online_menu->addAction(tr("&Sign In..."));
    online_action_sign_out = online_menu->addAction(tr("Sign &Out"));
    online_menu->addSeparator();
    online_action_redirection = online_menu->addAction(tr("&Enable Online Play"));
    online_action_redirection->setCheckable(true);
    online_action_redirection->setToolTip(
        tr("Redirects the games' online services to the Online servers."));
    online_action_cloud_sync = online_menu->addAction(tr("Automatic &Cloud Save Sync"));
    online_action_cloud_sync->setCheckable(true);
#ifdef ENABLE_WEB_SERVICE
    online_action_cloud_sync->setVisible(WebService::OnlineApi::Features::CloudSaves);
#else
    online_action_cloud_sync->setVisible(false);
#endif
    online_action_notifications = online_menu->addAction(tr("Show Friend &Notifications"));
    online_action_notifications->setCheckable(true);
    online_menu->addSeparator();
    connect(online_menu->addAction(tr("Test &NAT Type...")), &QAction::triggered, this,
            [this] { OnlineRunNatTest(); });
    connect(online_menu->addAction(tr("Check for &Updates...")), &QAction::triggered, this,
            [this] { online_updater->CheckInteractive(); });

    // Account entry in the status bar: picture, name and pending requests.
    online_account_button = new QToolButton(this);
    online_account_button->setObjectName(QStringLiteral("OnlineAccountButton"));
    online_account_button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    online_account_button->setAutoRaise(true);
    online_account_button->setIconSize(QSize(22, 22));
    online_account_button->setCursor(Qt::PointingHandCursor);
    online_account_button->setStyleSheet(
        QStringLiteral("#OnlineAccountButton { padding: 1px 8px 1px 4px; border-radius: 6px; }"));
    statusBar()->addPermanentWidget(online_account_button);
    connect(online_account_button, &QToolButton::clicked, this, [this] {
        OnlineOpenAccountPage(Common::OnlineAccount::IsLinked() &&
                                        online_controller->PendingRequests() > 0
                                    ? OnlineAccountDialog::kRequestsPage
                                    : OnlineAccountDialog::kHomePage);
    });

    const auto refresh_link_state = [this] {
        const bool linked = Common::OnlineAccount::IsLinked();
        online_action_sign_in->setEnabled(!linked);
        online_action_sign_out->setEnabled(linked);
        OnlineUpdateAccountButton();
    };
    refresh_link_state();
    // Refreshed every time the menu opens: values may have changed elsewhere (Online window).
    connect(online_menu, &QMenu::aboutToShow, this, [this, refresh_link_state] {
        refresh_link_state();
        online_action_redirection->setChecked(Settings::values.enable_online.GetValue());
        online_action_cloud_sync->setChecked(
            Settings::values.online_cloud_sync_enabled.GetValue());
        online_action_notifications->setChecked(
            UISettings::values.online_notifications_enabled.GetValue());
    });
    online_action_redirection->setChecked(Settings::values.enable_online.GetValue());
    online_action_cloud_sync->setChecked(Settings::values.online_cloud_sync_enabled.GetValue());
    online_action_notifications->setChecked(
        UISettings::values.online_notifications_enabled.GetValue());

    connect(online_action_open_account, &QAction::triggered, this,
            [this] { OnlineOpenAccountPage(OnlineAccountDialog::kHomePage); });
    connect(online_action_sign_in, &QAction::triggered, this,
            [this] { OnlineOpenAccountPage(OnlineAccountDialog::kHomePage); });
    connect(online_action_sign_out, &QAction::triggered, this, [this] {
        if (QMessageBox::question(this, tr("Online"),
                                  tr("Sign out of your Online account?")) == QMessageBox::Yes) {
            online_controller->SignOut();
        }
    });
    // enable_online is read by the core when a game starts: saved right away so a crash
    // doesn't lose it.
    connect(online_action_redirection, &QAction::toggled, this, [this](bool checked) {
        Settings::values.enable_online.SetValue(checked);
        OnSaveConfig();
        if (emulation_running) {
            statusBar()->showMessage(tr("Restart the game for this change to apply."), 8000);
        }
    });
    connect(online_action_cloud_sync, &QAction::toggled, this, [this](bool checked) {
        Settings::values.online_cloud_sync_enabled.SetValue(checked);
        OnSaveConfig();
    });
    connect(online_action_notifications, &QAction::toggled, this, [this](bool checked) {
        UISettings::values.online_notifications_enabled.SetValue(checked);
        OnSaveConfig();
    });

    connect(online_controller, &OnlineController::AccountLinked, this, [this,
                                                                            refresh_link_state] {
        refresh_link_state();
        online_last_presence_key.clear(); // publish presence right away
        online_presence_timer.start();
    });
    connect(online_controller, &OnlineController::AccountUnlinked, this, refresh_link_state);
    connect(online_controller, &OnlineController::AccountUpdated, this,
            [this] { OnlineUpdateAccountButton(); });
    connect(online_controller, &OnlineController::FriendsUpdated, this,
            [this] { OnlineUpdateAccountButton(); });

    // The OS may report success without a browser ever appearing: give a manual fallback. The
    // Online window shows the same link itself when it is open.
    connect(online_controller, &OnlineController::SignInUrlReady, this, [this](QString url) {
        if (online_account_dialog_instance) {
            return;
        }
        if (!online_signin_dialog) {
            online_signin_dialog = new QDialog(this);
            online_signin_dialog->setWindowTitle(tr("Sign in with your Online account"));
            auto* layout = new QVBoxLayout(online_signin_dialog);
            auto* label = new QLabel(tr("Finish signing in in your browser, then come back here.\n"
                                        "If nothing opened, copy this link into any browser:"));
            label->setWordWrap(true);
            auto* url_field = new QLineEdit;
            url_field->setReadOnly(true);
            url_field->setObjectName(QStringLiteral("online_signin_url"));
            auto* button_row = new QHBoxLayout;
            auto* copy_button = new QPushButton(tr("Copy Link"));
            auto* open_button = new QPushButton(tr("Open in Browser"));
            auto* close_button = new QPushButton(tr("Close"));
            button_row->addWidget(copy_button);
            button_row->addWidget(open_button);
            button_row->addStretch(1);
            button_row->addWidget(close_button);
            layout->addWidget(label);
            layout->addWidget(url_field);
            layout->addLayout(button_row);
            connect(copy_button, &QPushButton::clicked, online_signin_dialog, [url_field] {
                QGuiApplication::clipboard()->setText(url_field->text());
            });
            connect(open_button, &QPushButton::clicked, online_signin_dialog, [url_field] {
                QDesktopServices::openUrl(QUrl(url_field->text()));
            });
            connect(close_button, &QPushButton::clicked, online_signin_dialog, &QDialog::close);
            online_signin_dialog->setAttribute(Qt::WA_DeleteOnClose);
            connect(online_signin_dialog, &QObject::destroyed, this,
                    [this] { online_signin_dialog = nullptr; });
        }
        if (auto* url_field = online_signin_dialog->findChild<QLineEdit*>(
                QStringLiteral("online_signin_url"))) {
            url_field->setText(url);
            url_field->selectAll();
        }
        online_signin_dialog->show();
        online_signin_dialog->raise();
        online_signin_dialog->activateWindow();
    });
    connect(online_controller, &OnlineController::SignInFinished, this, [this] {
        if (online_signin_dialog) {
            online_signin_dialog->close();
        }
    });
    connect(online_controller, &OnlineController::StatusChanged, this,
            [this](const QString& message) {
                if (message.isEmpty()) {
                    return;
                }
                statusBar()->showMessage(message, 8000);
                // The status bar is often hidden in Eden: also surface it as a notification,
                // unless the Online window is open (it shows the message itself).
                if (!online_account_dialog_instance) {
                    online_toast->Show(tr("Online"), message, OnlineToast::Kind::Info);
                }
            });

    // Notifications.
    const auto toast_avatar = [this](const QString& name, const QString& avatar_base64,
                                     int status) {
        QPixmap avatar = OnlineUi::Avatar(QByteArray::fromBase64(avatar_base64.toLatin1()), name,
                                          40, palette(), devicePixelRatioF());
        if (status >= 0) {
            OnlineUi::AddStatusDot(avatar, status, palette());
        }
        return avatar;
    };
    connect(online_controller, &OnlineController::FriendCameOnline, this,
            [this, toast_avatar](u64, const QString& name, const QString& game_name,
                                 const QString& avatar) {
                online_toast->Show(name,
                                     game_name.isEmpty() ? tr("is now online")
                                                         : tr("is now playing %1").arg(game_name),
                                     OnlineToast::Kind::Online,
                                     toast_avatar(name, avatar, game_name.isEmpty() ? 1 : 2));
            });
    connect(online_controller, &OnlineController::FriendWentOffline, this,
            [this, toast_avatar](u64, const QString& name, const QString& avatar) {
                online_toast->Show(name, tr("is now offline"), OnlineToast::Kind::Offline,
                                     toast_avatar(name, avatar, 0));
            });
    connect(online_controller, &OnlineController::FriendRequestReceived, this,
            [this, toast_avatar](u64, const QString& name, const QString& avatar) {
                online_toast->Show(name, tr("sent you a friend request"),
                                     OnlineToast::Kind::Request, toast_avatar(name, avatar, -1));
                statusBar()->showMessage(tr("%1 sent you a friend request").arg(name), 8000);
            });
    connect(online_controller, &OnlineController::FriendRequestSent, this,
            [this](const QString& who) {
                online_toast->Show(tr("Friend request sent"), who,
                                     OnlineToast::Kind::RequestSent);
            });
    connect(online_toast, &OnlineToast::clicked, this, [this](OnlineToast::Kind kind) {
        if (kind == OnlineToast::Kind::Request) {
            OnlineOpenAccountPage(OnlineAccountDialog::kRequestsPage);
        } else if (kind == OnlineToast::Kind::Online || kind == OnlineToast::Kind::Offline) {
            OnlineOpenAccountPage(OnlineAccountDialog::kFriendsPage);
        }
    });

    // Game invitations: only those for the game running right now pop up. The Online server has
    // none yet (Features::GameInvitations), so these never fire for now.
    auto* game_invites = online_controller->GameInvites();
    connect(game_invites, &OnlineGameInvites::Received, this,
            [this](const QString& id, const QString& name, u64) {
                const QString game =
                    online_controller->ResolveGameName(online_controller->GetLocalAppId());
                online_toast->ShowInvite(name, tr("invited you to play %1").arg(game), id);
                statusBar()->showMessage(tr("%1 invited you to play %2").arg(name, game), 10000);
            });
    connect(online_toast, &OnlineToast::inviteAnswered, this,
            [this, game_invites](const QString& id, bool accepted) {
                if (!accepted) {
                    game_invites->Decline(id);
                } else if (const QString error = game_invites->Accept(id); !error.isEmpty()) {
                    statusBar()->showMessage(error, 8000);
                    online_toast->Show(tr("Online"), error, OnlineToast::Kind::Info);
                }
            });

    // Quick Start.
    connect(online_controller, &OnlineController::QuickStartRequested, this,
            [this](u64 title_id) {
                const QString path = OnlineGamePath(title_id);
                if (path.isEmpty()) {
                    QMessageBox::information(this, tr("Quick Start"),
                                             tr("This game isn't in your game list."));
                    return;
                }
                if (emulation_running) {
                    QMessageBox::information(this, tr("Quick Start"),
                                             tr("Stop the running game first."));
                    return;
                }
                BootGameFromList(path, StartGameType::Normal);
            });

    // Presence: 1 while signed in with no game, 2 with the title while one runs. Sent when it
    // changes (checked every 5 s) and every 60 s to keep the server's 2-minute report alive.
    online_presence_timer.setInterval(5000);
    connect(&online_presence_timer, &QTimer::timeout, this, [this] {
#ifdef ENABLE_WEB_SERVICE
        if (!Common::OnlineAccount::IsLinked()) {
            online_last_presence_key.clear();
            return;
        }
        const bool playing = emulation_running && online_playtime_program_id != 0;
        const s32 status = playing ? 2 : 1;
        const std::string title_id =
            playing ? fmt::format("{:016X}", online_playtime_program_id) : std::string{};
        const std::string game = playing ? online_game_name : std::string{};
        // The game's own presence fields (joinable session and the like), as consoles send them.
        const std::string app_field =
            playing ? Common::OnlineFriends::GetLocalAppField() : std::string{};
        const std::string key = fmt::format("{}:{}:{}:{}", status, title_id, game,
                                            std::hash<std::string>{}(app_field));
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (key == online_last_presence_key && now - online_last_presence_ms < 60000) {
            return;
        }
        online_last_presence_key = key;
        online_last_presence_ms = now;
        std::thread{[status, app_field, title_id, game] {
            WebService::OnlineApi::PushPresence(status, app_field, title_id, game);
        }}.detach();
#endif
    });
    online_presence_timer.start();

    // BCAT: once the game list knows what is installed, fetch missing schedules/packages.
    connect(game_list, &GameList::PopulatingCompleted, this, [this] {
        if (online_bcat_autodownload_done || !BcatSeedsAvailable()) {
            return;
        }
        online_bcat_autodownload_done = true;
        ForEachGame(game_list->GetModel(), [this](QStandardItem* game) {
            const u64 title_id = game->data(GameListItemPath::ProgramIdRole).toULongLong();
            if (title_id != 0 && OnlineByamlRequired(title_id) &&
                !OnlineByamlInstalled(title_id) && !OnlineByamlSkipped(title_id)) {
                LOG_INFO(Frontend, "Online BCAT: auto-downloading for {:016X}", title_id);
                SilentlyDownloadOnlineByaml(title_id);
            }
        });
    });
    connect(game_list, &GameList::DownloadOnlineScheduleRequested, this,
            &MainWindow::OnlineByamlDownloadFromMenu);
    connect(game_list, &GameList::InstallSsbuModsRequested, this,
            &MainWindow::OnlineInstallSsbuMods);
}

void MainWindow::OnlineUpdateAccountButton() {
    if (!online_account_button) {
        return;
    }
    const bool linked = Common::OnlineAccount::IsLinked();
    const auto& account = online_controller->Account();
    const QString name = QString::fromStdString(
        account.username.empty() ? Common::OnlineAccount::GetUsername() : account.username);
    const int requests = linked ? online_controller->PendingRequests() : 0;

    const qreal dpr = devicePixelRatioF();
    QPixmap icon = OnlineUi::Avatar(online_controller->OwnAvatar(), linked ? name : QString{},
                                    22, palette(), dpr);
    if (linked) {
        OnlineUi::AddStatusDot(icon, emulation_running ? 2 : 1, palette());
    }
    if (requests > 0) {
        // A small count badge in the highlight color, top-right of the picture.
        QPainter painter(&icon);
        painter.setRenderHint(QPainter::Antialiasing);
        const qreal width = icon.deviceIndependentSize().width();
        const qreal side = width * 0.5;
        const QRectF badge(width - side, 0, side, side);
        painter.setPen(Qt::NoPen);
        painter.setBrush(palette().color(QPalette::Highlight));
        painter.drawEllipse(badge);
        QFont font = painter.font();
        font.setBold(true);
        font.setPixelSize(qMax(6, static_cast<int>(side * 0.7)));
        painter.setFont(font);
        painter.setPen(palette().color(QPalette::HighlightedText));
        painter.drawText(badge, Qt::AlignCenter,
                         requests > 9 ? QStringLiteral("9+") : QString::number(requests));
    }
    online_account_button->setIcon(QIcon(icon));
    online_account_button->setText(linked ? name : tr("Sign in"));
    online_account_button->setToolTip(
        !linked        ? tr("Sign in with your Online account")
        : requests > 0 ? tr("%n friend request(s) waiting", nullptr, requests)
                       : tr("Open Online"));
}

void MainWindow::OnlineOpenAccountPage(int page) {
    if (online_account_dialog_instance) {
        online_account_dialog_instance->ShowPage(page);
        online_account_dialog_instance->show();
        online_account_dialog_instance->raise();
        online_account_dialog_instance->activateWindow();
        return;
    }
    auto* dialog = new OnlineAccountDialog(online_controller, *QtCommon::system, this, page);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    online_account_dialog_instance = dialog;
    connect(dialog, &QObject::destroyed, this, [this] {
        online_account_dialog_instance = nullptr;
        OnSaveConfig(); // the notification toggle lives in the window too
    });
    dialog->show();
}

QString MainWindow::OnlineGamePath(u64 title_id) const {
    QString path;
    ForEachGame(game_list->GetModel(), [&path, title_id](QStandardItem* game) {
        if (path.isEmpty() &&
            game->data(GameListItemPath::ProgramIdRole).toULongLong() == title_id) {
            path = game->data(GameListItemPath::FullPathRole).toString();
        }
    });
    return path;
}

// ---------------------------------------------------------------------------------------------
// Boot / stop hooks

void MainWindow::OnlinePrepareOnlinePatches(const QString& filename,
                                              const Service::AM::FrontendAppletParameters& params) {
#ifdef ENABLE_WEB_SERVICE
    // Prepare after the previous session has stopped and before any new NSO is loaded. The worker
    // finishes before loading the ROM, so every module sees the same snapshot.
    WebService::NplnPatchCatalog::EndGame();

    QProgressDialog progress(tr("Checking online patches..."), QString{}, 0, 0, this);
    progress.setWindowModality(Qt::ApplicationModal);
    progress.setCancelButton(nullptr);
    progress.setWindowFlags(Qt::Dialog | Qt::CustomizeWindowHint | Qt::WindowTitleHint);

    QFutureWatcher<void> watcher;
    connect(&watcher, &QFutureWatcher<void>::finished, &progress, &QDialog::accept);
    const auto file = Core::GetGameFileFromPath(QtCommon::vfs, filename.toUtf8().constData());
    auto loader = Loader::GetLoader(*QtCommon::system, file, params.program_id,
                                    static_cast<std::size_t>(params.program_index));
    auto future = QtConcurrent::run([&loader, title_id = online_title_id] {
        WebService::NplnPatchCatalog::WaitForTitleIndex();
        if (!WebService::NplnPatchCatalog::IsCompatibleTitle(title_id)) {
            return;
        }
        std::array<u8, 0x20> build_id{};
        if (!loader || loader->ReadMainBuildId(*QtCommon::system, build_id) !=
                           Loader::ResultStatus::Success) {
            LOG_WARNING(Frontend, "[Online] Could not identify main build for online patch");
            return;
        }
        WebService::NplnPatchCatalog::PrepareForGame(title_id, Common::HexToString(build_id));
    });
    watcher.setFuture(future);
    if (!future.isFinished()) {
        progress.exec();
    }
    future.waitForFinished();
#else
    (void)filename;
    (void)params;
#endif
}

void MainWindow::OnlineLoadFailed() {
#ifdef ENABLE_WEB_SERVICE
    WebService::NplnPatchCatalog::EndGame();
#endif
}

bool MainWindow::OnlineBeforeBoot(u64 title_id) {
    online_title_id = title_id;

    // [Online] Splatoon 3 refuses to boot with any mod OR cheat active on the production
    // server (same rule as Ryujinx-Online): online play is against real people and the server
    // can't contradict a modified client. Updates/DLC are unaffected.
    const bool production_active =
        Settings::values.enable_online.GetValue() &&
        Settings::values.online_server_ip.GetValue() ==
            Settings::values.online_server_ip.GetDefault();
    if (title_id == kSplatoon3 && production_active) {
        const FileSys::PatchManager pm{title_id, QtCommon::system->GetFileSystemController(),
                                       QtCommon::system->GetContentProvider()};
        QStringList active_mods;
        for (const auto& patch : pm.GetPatches()) {
            if (patch.enabled && patch.type == FileSys::PatchType::Mod) {
                active_mods.push_back(QString::fromStdString(patch.name));
            }
        }
        // Eden lists cheats as Mod patches (there is no separate GetCheats() like Citron's),
        // so the loop above already covers enabled cheat folders.
        if (!active_mods.isEmpty()) {
            LOG_CRITICAL(Frontend,
                         "[Online] Refusing to boot Splatoon 3: {} mod(s)/cheat(s) enabled",
                         active_mods.size());
            QMessageBox::critical(
                this, tr("Splatoon 3: mods must be disabled"),
                tr("Splatoon 3 cannot be launched while any mod or cheat is enabled:\n\n%1\n\n"
                   "Disable them in the game's properties and try again. "
                   "Updates and DLC are not affected.")
                    .arg(active_mods.join(QStringLiteral("\n"))));
            return false;
        }
    }

    OfferOnlineByamlDownload(title_id);
#ifdef ENABLE_WEB_SERVICE
    if (WebService::OnlineApi::Features::CloudSaves &&
        Settings::values.online_cloud_sync_enabled.GetValue()) {
        // The save directory lookup goes through the system's filesystem.
        QtCommon::system->SetFilesystem(QtCommon::vfs);
        Online::SaveSync::Pull(*QtCommon::system, title_id);
    }
#endif
    return true;
}

void MainWindow::OnlineApplyPerGameWorkarounds(u64 title_id) {
    // An online match drops a player whose game freezes for a few seconds, and compiling shaders
    // synchronously freezes the game for every new shader. For titles that play on Online, force
    // asynchronous shaders and the disk shader cache (per-game override, dropped again when the
    // game closes) and let the renderer keep its shader workers off the emulated CPU's cores.
    const bool online_title = Settings::values.enable_online.GetValue() &&
                              Online::CompatibleTitles::Table().contains(title_id);
    Online::OnlineTuning::SetActive(online_title);
    if (online_title) {
        LOG_INFO(Frontend, "[Online] Online title: forcing asynchronous shaders and the disk "
                           "shader cache, shader workers yield to the emulated CPU");
        Settings::values.use_asynchronous_shaders.SetGlobal(false);
        Settings::values.use_asynchronous_shaders.SetValue(true);
        Settings::values.use_disk_shader_cache.SetGlobal(false);
        Settings::values.use_disk_shader_cache.SetValue(true);
    }
    // TEMPORARY (same as Citron Online): resolution scale above 1x doubles Online online
    // points in Splatoon 2 and 3. Clamp to 1x until the scaling bug is fixed.
    if (IsSplatoon2(title_id) || title_id == kSplatoon3) {
        LOG_INFO(Frontend, "[Online] Clamping resolution to 1x for Splatoon (online points)");
        // Per-game override: SetValue on a setting still using the global value would rewrite
        // the global resolution (saved on exit) for every other game.
        Settings::values.resolution_setup.SetGlobal(false);
        Settings::values.resolution_setup.SetValue(Settings::ResolutionSetup::Res1X);
    }
    // Skyline/ozone patches SSBU at fixed offsets and breaks under Eden's randomized load
    // address (ARCropolis then reports a wrong game version or the game crashes at boot). A
    // fixed RNG seed pins the address; this is the documented Eden workaround (seed 0). Set as
    // a per-game override so it is dropped again when the game closes.
    if (title_id == Online::SsbuMods::TitleId && Online::SsbuMods::IsLoaderInstalled()) {
        LOG_INFO(Frontend, "[Online] SSBU mod loader present: pinning RNG seed to 0");
        Settings::values.rng_seed_enabled.SetGlobal(false);
        Settings::values.rng_seed_enabled.SetValue(true);
        Settings::values.rng_seed.SetGlobal(false);
        Settings::values.rng_seed.SetValue(0);
    }
    // Splatoon 2 picks its stage rotation from the BCAT schedule and the console clock in UTC,
    // and the server only matches players who computed the SAME rotation. A PC clock that is off
    // in UTC (manual time with a wrong time zone, no sync) or a custom RTC left the player alone
    // in their own lobby. Run the game on real UTC time: the server's clock, applied through the
    // custom RTC as a per-game override (dropped again when the game closes), and any custom RTC
    // the user set is ignored for this game.
    if (IsSplatoon2(title_id)) {
        std::optional<s64> skew;
#ifdef ENABLE_WEB_SERVICE
        skew = WebService::OnlineApi::FetchServerTimeSkewSeconds();
#endif
        constexpr s64 kMinSkewSeconds = 5;
        const bool correct = skew && (*skew >= kMinSkewSeconds || *skew <= -kMinSkewSeconds);
        Settings::values.custom_rtc_enabled.SetGlobal(false);
        Settings::values.custom_rtc_offset.SetGlobal(false);
        Settings::values.custom_rtc_enabled.SetValue(correct);
        Settings::values.custom_rtc_offset.SetValue(correct ? *skew : 0);
        if (!skew) {
            LOG_WARNING(Frontend, "[Online] Splatoon 2: server time unavailable, using the PC "
                                  "clock (custom RTC ignored)");
        } else if (correct) {
            LOG_INFO(Frontend, "[Online] Splatoon 2: PC clock is {} s off real UTC, correcting "
                               "so the stage rotation matches other players", *skew);
        } else {
            LOG_INFO(Frontend, "[Online] Splatoon 2: PC clock matches real UTC ({} s)", *skew);
        }
    }
}

void MainWindow::OnlineOnGameBooted(const std::string& title_name) {
    online_game_name = title_name;
    online_game_icon_base64.clear();
    std::vector<u8> icon_bytes;
    if (QtCommon::system->GetAppLoader().ReadIcon(icon_bytes) == Loader::ResultStatus::Success &&
        !icon_bytes.empty()) {
        online_game_icon_base64 = QByteArray(reinterpret_cast<const char*>(icon_bytes.data()),
                                               static_cast<int>(icon_bytes.size()))
                                        .toBase64()
                                        .toStdString();
    }
    // [Online] The island upload of Animal Crossing: New Horizons never runs while it plays.
    Service::OLSC::OnlineIsland::SetRunningTitle(online_title_id);
}

void MainWindow::OnlineOnStartGame() {
    online_gate_explained = false;
    online_playtime_program_id = QtCommon::system->GetApplicationProcessProgramID();
    Common::OnlineFriends::SetLocalStatus(Common::OnlineFriends::PresenceOnlinePlay);
    OnlineUpdateAccountButton();
}

void MainWindow::OnlineOnEmulationStopped() {
    // Every shutdown path lands in OnEmulationStopped; flush the play time first.
    play_time_manager->Stop();
    Online::OnlineTuning::SetActive(false);
    SyncOnlineHistory();
    // A later game must not publish the room announcement of a stopped title.
    Common::OnlineFriends::SetLocalPresence(Common::OnlineFriends::PresenceOnline, {});

#ifdef ENABLE_WEB_SERVICE
    WebService::NplnPatchCatalog::EndGame();

    // emu_thread has fully exited here: no more concurrent guest access to the save data.
    if (WebService::OnlineApi::Features::CloudSaves &&
        Settings::values.online_cloud_sync_enabled.GetValue() && online_title_id != 0) {
        auto save_zip = Online::SaveSync::CaptureForPush(*QtCommon::system, online_title_id);
        if (!save_zip.empty()) {
            std::thread{[title_id = online_title_id, zip = std::move(save_zip)]() mutable {
                Online::SaveSync::UploadCaptured(title_id, std::move(zip));
            }}.detach();
        }
    }
#endif

    // [Online] Island of Animal Crossing: New Horizons: the backup enabled in the game is sent
    // after the game, without any window. When the window is closing it is only marked pending
    // and the next launch sends it.
    Service::OLSC::OnlineIsland::SetRunningTitle(0);
    Service::OLSC::OnlineIsland::AfterGame(online_title_id, !online_main_window_closing);

    online_playtime_program_id = 0;
    online_game_name.clear();
    online_game_icon_base64.clear();
    OnlineUpdateAccountButton();
}

void MainWindow::OnlineOnClose() {
    online_main_window_closing = true;
    Common::OnlineAccount::SetGoingOnlineHandler({});
#ifdef ENABLE_WEB_SERVICE
    // Tell friends at once that this player left, waiting 2 seconds at most for the server.
    online_presence_timer.stop();
    if (Common::OnlineAccount::IsLinked()) {
        auto done = std::make_shared<std::promise<void>>();
        auto finished = done->get_future();
        std::thread{[done] {
            WebService::OnlineApi::PushPresence(0, {}, {}, {});
            done->set_value();
        }}.detach();
        finished.wait_for(std::chrono::seconds(2));
    }
#endif
}

void MainWindow::OnlineAfterShutdownOnClose() {
    // [Online] An island upload already running ends first (60 s at most), like Ryujinx.
    Service::OLSC::OnlineIsland::WaitIdle(60000);
}

void MainWindow::SyncOnlineHistory() {
#ifdef ENABLE_WEB_SERVICE
    if (!WebService::OnlineApi::Features::PlayHistory) {
        return;
    }
    const bool linked = Common::OnlineAccount::IsLinked();
    const u64 program_id = online_playtime_program_id;
    if (!linked || program_id == 0) {
        return;
    }
    const u64 seconds = play_time_manager->GetPlayTime(program_id);
    LOG_INFO(Frontend, "Online history: title={:016X} seconds={}", program_id, seconds);
    if (seconds == 0) {
        return;
    }

    WebService::OnlineApi::HistoryEntry entry;
    entry.title_id = fmt::format("{:016X}", program_id);
    entry.name = online_game_name;
    entry.seconds = seconds;
    entry.last_played = QDateTime::currentDateTimeUtc()
                            .toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"))
                            .toStdString();
    entry.icon_base64 = online_game_icon_base64;

    // Detached: shutdown must not block on the network.
    std::thread{[entry] { WebService::OnlineApi::SyncHistory({entry}); }}.detach();
#endif
}

// ---------------------------------------------------------------------------------------------
// BCAT (online schedules / delivery packages)

bool MainWindow::OnlineByamlRequired(u64 title_id) const {
    return IsBcatTitle(title_id);
}

bool MainWindow::OnlineByamlInstalled(u64 title_id) const {
    const auto bcat_dir = BcatDir(fmt::format("{:016X}", title_id));
    if (title_id == kSplatoon3) {
        return Online::Splatoon3Bcat::IsInstalled(bcat_dir);
    }
    if (IsOnlinePackageBcatTitle(title_id)) {
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(bcat_dir, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file(ec) && it->path().filename() != ".online_bcat_hash") {
                return true;
            }
        }
        return false;
    }
    return std::filesystem::exists(bcat_dir / "vsdata/VSSetting_0.byaml");
}

bool MainWindow::OnlineByamlSkipped(u64 title_id) const {
    std::ifstream file{ByamlSkipPath()};
    if (!file) {
        return false;
    }
    const auto needle = fmt::format("{:016X}", title_id);
    std::string line;
    while (std::getline(file, line)) {
        if (line == needle) {
            return true;
        }
    }
    return false;
}

void MainWindow::OnlineByamlMarkSkipped(u64 title_id) const {
    std::ofstream file{ByamlSkipPath(), std::ios::app};
    if (file) {
        file << fmt::format("{:016X}", title_id) << "\n";
    }
}

// Runs on worker threads: touches only the filesystem and the network, never the UI.
bool MainWindow::OnlineByamlDownload(u64 title_id) {
#ifdef ENABLE_WEB_SERVICE
    const auto title_id_hex = fmt::format("{:016X}", title_id);

    // Only this title ID's server-side Splatoon 2 content is kept current; fetch it for all.
    constexpr u64 kCanonicalByamlTitleId = kSplatoon2Eu;
    const bool package = IsOnlinePackageBcatTitle(title_id);
    const auto fetch_title_id_hex = fmt::format(
        "{:016X}", (package || title_id == kSplatoon3) ? title_id : kCanonicalByamlTitleId);
    const auto dest_path = BcatDir(title_id_hex);
    if (package) {
        // Put back a cache left aside by an interrupted swap, even if the server is unreachable.
        Online::PackageBcat::RecoverInterrupted(dest_path);
    }

    // Always fetch the full seed and compare its hash locally (the server's 304 handling isn't
    // reliable enough to be the only freshness signal).
    auto zip_bytes = WebService::OnlineApi::DownloadBcatSeed(fetch_title_id_hex);
    if (zip_bytes.empty() && title_id == kPokemonScarlet) {
        // The current event is shared by both games but served under Violet's title ID.
        zip_bytes =
            WebService::OnlineApi::DownloadBcatSeed(fmt::format("{:016X}", kPokemonViolet));
    }
    if (zip_bytes.empty()) {
        return false;
    }

    if (title_id == kSplatoon3) {
        try {
            const bool changed = Online::Splatoon3Bcat::Install(zip_bytes, dest_path);
            LOG_INFO(Frontend, "Online BCAT: Splatoon 3 package {}",
                     changed ? "installed" : "already current");
            return true;
        } catch (const std::exception& ex) {
            LOG_ERROR(Frontend, "Online BCAT: Splatoon 3 update failed; keeping cache: {}",
                      ex.what());
            return false;
        }
    }

    const auto server_hash = WebService::OnlineApi::HashBcatSeedHex(zip_bytes);
    if (server_hash == OnlineByamlReadHash(title_id_hex) && OnlineByamlInstalled(title_id)) {
        return true; // already current
    }

    if (package) {
        // The package is the title's whole delivery cache, validated in memory then swapped in
        // place of the previous folder; a failure keeps the previous cache.
        try {
            Online::PackageBcat::Install(zip_bytes, dest_path, server_hash);
            LOG_INFO(Frontend, "Online BCAT: package for {} installed ({})", title_id_hex,
                     server_hash);
            return true;
        } catch (const std::exception& ex) {
            LOG_ERROR(Frontend, "Online BCAT: package for {} rejected; keeping cache: {}",
                      title_id_hex, ex.what());
            return false;
        }
    }

    // Splatoon 2 schedule seed (vsdata/coopdata/fesdata): replace the folder wholesale so files
    // the server no longer serves don't linger. ExtractToDirectory rejects unsafe paths.
    std::error_code ec;
    std::filesystem::remove_all(dest_path, ec);
    const bool ok = Online::Zip::ExtractToDirectory(zip_bytes, dest_path);
    if (ok) {
        OnlineByamlWriteHash(title_id_hex, server_hash);
    } else {
        LOG_ERROR(Frontend, "Online BCAT: could not extract the schedule for {}", title_id_hex);
    }
    return ok;
#else
    (void)title_id;
    return false;
#endif
}

void MainWindow::RunOnlineByamlDownloadWithProgress(u64 title_id) {
#ifdef ENABLE_WEB_SERVICE
    QProgressDialog progress(tr("Downloading online schedule..."), QString{}, 0, 0, this);
    progress.setWindowModality(Qt::WindowModal);
    progress.setCancelButton(nullptr);
    progress.show();

    auto future = QtConcurrent::run([this, title_id] { return OnlineByamlDownload(title_id); });
    while (!future.isFinished()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    progress.close();

    if (future.result()) {
        QMessageBox::information(this, tr("Online"), tr("Online data installed."));
    } else {
        QMessageBox::warning(this, tr("Online"),
                             tr("Failed to download the online data. You can try again later "
                                "via right-click on the game."));
    }
#else
    (void)title_id;
#endif
}

void MainWindow::OnlineByamlDownloadFromMenu(u64 title_id) {
    if (title_id == kSplatoon3 && QtCommon::system->IsPoweredOn()) {
        QMessageBox::information(this, tr("Online Data"),
                                 tr("Close the running game before updating Splatoon 3 BCAT."));
        return;
    }
    RunOnlineByamlDownloadWithProgress(title_id);
}

void MainWindow::OnlineRunNatTest() {
    QProgressDialog progress(tr("Testing your NAT type..."), QString{}, 0, 0, this);
    progress.setWindowModality(Qt::WindowModal);
    progress.setCancelButton(nullptr);
    progress.show();
    auto future = QtConcurrent::run([] { return Online::NatTest::Run(); });
    while (!future.isFinished()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    progress.close();
    const auto result = future.result();

    using Online::NatTest::NatType;
    QString name;
    QString explanation;
    switch (result.type) {
    case NatType::OpenInternet:
        name = tr("Open (no NAT)");
        explanation = tr("Your PC has a public IP address. Online play works with everyone.");
        break;
    case NatType::FullCone:
        name = tr("Full cone");
        explanation = tr("The best NAT type. You can connect with every NAT type.");
        break;
    case NatType::RestrictedCone:
        name = tr("Restricted cone");
        explanation = tr("Good. You can connect with almost everyone.");
        break;
    case NatType::PortRestrictedCone:
        name = tr("Port-restricted cone");
        explanation = tr("Normal for home routers. You may fail to connect to players with a "
                         "symmetric NAT. Opening UDP ports or enabling UPnP improves it.");
        break;
    case NatType::ConeUnknownFiltering:
        name = tr("Cone (filtering not measured)");
        explanation = tr("Your public port stays the same, which is what online play needs. The "
                         "test server for the rest of the check did not answer.");
        break;
    case NatType::Symmetric:
        name = tr("Symmetric");
        explanation = tr("Strict. Your router changes the port for each player, so matches with "
                         "other strict players fail. Enable UPnP or open UDP ports on the router, "
                         "or avoid VPNs and double NAT (e.g. two routers).");
        break;
    case NatType::Blocked:
        name = tr("UDP blocked");
        explanation = tr("No test server answered over UDP. A firewall, VPN or network is "
                         "blocking online play.");
        break;
    }

    QString online_line;
    if (result.online == Online::NatTest::OnlineReach::Reachable) {
        online_line = result.online_consistent_port
                            ? tr("Online NAT servers: reachable, consistent port.")
                            : tr("Online NAT servers: reachable.");
    } else {
        online_line = tr("Online NAT servers: not reachable over UDP. Check the network "
                           "interface in Configure > Network (not a VPN adapter).");
    }

    QMessageBox::information(
        this, tr("NAT Type"),
        tr("NAT type: %1 (similar to Switch NAT type %2)\n\n%3\n\n%4")
            .arg(name, QString::fromLatin1(Online::NatTest::SwitchLetter(result.type)),
                 explanation, online_line));
}

void MainWindow::OnlineInstallSsbuMods(u64 title_id) {
#ifdef ENABLE_WEB_SERVICE
    if (title_id != Online::SsbuMods::TitleId) {
        return;
    }
    if (QtCommon::system->IsPoweredOn()) {
        QMessageBox::information(this, tr("SSBU Online Mods"),
                                 tr("Close the running game before installing the mods."));
        return;
    }

    // The plugins hook fixed offsets of one game version; refuse anything older.
    const FileSys::PatchManager pm{title_id, QtCommon::system->GetFileSystemController(),
                                   QtCommon::system->GetContentProvider()};
    const auto nacp = pm.GetControlMetadata().first;
    const std::string version = nacp ? nacp->GetVersionString() : std::string{};
    if (!Online::SsbuMods::IsSupportedVersion(version)) {
        QMessageBox::warning(
            this, tr("SSBU Online Mods"),
            tr("These mods need Super Smash Bros. Ultimate %1 or newer, but the installed "
               "version is %2.\n\nInstall the %1 update (File > Install Files to NAND, or add "
               "its folder to the game list) and try again.")
                .arg(QString::fromLatin1(Online::SsbuMods::RequiredVersion),
                     version.empty() ? tr("unknown (no update installed)")
                                     : QString::fromStdString(version)));
        return;
    }

    if (QMessageBox::question(
            this, tr("SSBU Online Mods"),
            tr("This downloads the latest SSBU Online Deluxe mod set (ozone, ARCropolis, "
               "Smashline, nro-hook, imgui-smash, PIA manager, ssbusync and Online Deluxe) and "
               "installs it on the emulated SD card.\n\nThe current loader and plugins are "
               "backed up first, and nothing is changed if any download fails. Continue?"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
        return;
    }

    QProgressDialog progress(tr("Downloading and installing SSBU mods..."), QString{}, 0, 0,
                             this);
    progress.setWindowModality(Qt::WindowModal);
    progress.setCancelButton(nullptr);
    progress.show();
    auto future = QtConcurrent::run([] { return Online::SsbuMods::Install(); });
    while (!future.isFinished()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    progress.close();
    const auto report = future.result();

    const auto list = [](const std::vector<std::string>& items) {
        QString html;
        for (const auto& item : items) {
            html += QStringLiteral("<br>&bull; %1").arg(QString::fromStdString(item).toHtmlEscaped());
        }
        return html;
    };
    QString text;
    if (report.success) {
        text = tr("Mods installed:") + list(report.installed);
        if (!report.removed_conflicts.empty()) {
            text += QStringLiteral("<br><br>") + tr("Removed conflicting plugins:") +
                    list(report.removed_conflicts);
        }
        if (!report.warnings.empty()) {
            text += QStringLiteral("<br><br>") + tr("Warnings:") + list(report.warnings);
        }
        text += QStringLiteral("<br><br>") +
                tr("They are installed on the emulated SD card, so the game's Add-Ons tab lists "
                   "them as a single \"SDMC\" entry. The RNG seed workaround these mods need on "
                   "Eden is applied automatically when the game starts.");
    } else {
        text = tr("The mods were not installed and nothing was changed:") + list(report.errors);
    }
    if (!report.backup_dir.empty()) {
        text += QStringLiteral("<br><br>") + tr("Previous files backed up to:") +
                QStringLiteral("<br>%1").arg(
                    QString::fromStdString(report.backup_dir.string()).toHtmlEscaped());
    }
    QMessageBox box(report.success ? QMessageBox::Information : QMessageBox::Warning,
                    tr("SSBU Online Mods"), text, QMessageBox::Ok, this);
    box.setTextFormat(Qt::RichText);
    box.exec();
#else
    (void)title_id;
#endif
}

void MainWindow::SilentlyDownloadOnlineByaml(u64 title_id) {
#ifdef ENABLE_WEB_SERVICE
    if (!BcatSeedsAvailable()) {
        return;
    }
    // Splatoon 3 is refreshed synchronously before boot; a detached install could otherwise
    // replace its cache after the game has already opened it.
    if (title_id == kSplatoon3) {
        return;
    }
    std::thread{[this, title_id] {
        if (OnlineByamlDownload(title_id)) {
            LOG_INFO(Frontend, "Online BCAT: auto-download succeeded for {:016X}", title_id);
        } else {
            LOG_ERROR(Frontend, "Online BCAT: auto-download failed for {:016X}", title_id);
        }
    }}.detach();
#else
    (void)title_id;
#endif
}

void MainWindow::OfferOnlineByamlDownload(u64 title_id) {
#ifdef ENABLE_WEB_SERVICE
    if (!BcatSeedsAvailable()) {
        return;
    }
    if (title_id == kSplatoon3 && QtCommon::system->IsPoweredOn()) {
        LOG_WARNING(Frontend,
                    "Online BCAT: close the running game to refresh Splatoon 3 safely");
        return;
    }
    // Packages and Splatoon 3 are refreshed every boot, before the game can open the files.
    if (IsOnlinePackageBcatTitle(title_id) || title_id == kSplatoon3) {
        auto future =
            QtConcurrent::run([this, title_id] { return OnlineByamlDownload(title_id); });
        while (!future.isFinished()) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return;
    }
    if (!OnlineByamlRequired(title_id) || OnlineByamlInstalled(title_id) ||
        OnlineByamlSkipped(title_id)) {
        return;
    }

    QMessageBox ask(this);
    ask.setWindowTitle(tr("Online"));
    ask.setText(tr("This game needs its online schedule."));
    ask.setInformativeText(
        tr("This file (stage/mode/festival schedules) is required to play online and is NOT "
           "included with the emulator. It can be downloaded from the Online servers and "
           "installed automatically.\n\nWithout it, the game stays stuck \"offline\". "
           "(Re-downloadable later via right-click on the game.)"));
    QPushButton* yes_button = ask.addButton(tr("Yes, download"), QMessageBox::AcceptRole);
    ask.addButton(tr("No"), QMessageBox::RejectRole);
    QPushButton* skip_button = ask.addButton(tr("Don't ask again"), QMessageBox::DestructiveRole);
    ask.setDefaultButton(yes_button);
    ask.exec();

    if (ask.clickedButton() == skip_button) {
        OnlineByamlMarkSkipped(title_id);
        return;
    }
    if (ask.clickedButton() != yes_button) {
        return;
    }
    RunOnlineByamlDownloadWithProgress(title_id);
#else
    (void)title_id;
#endif
}
