// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>

#include <QByteArray>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QPointer>
#include <QProcess>
#include <QUrl>

#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/nextendo_account.h"
#include "common/nextendo_compatible_titles.h"
#include "common/nextendo_friends.h"
#include "common/uuid.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/friend/friend.h"
#include "core/hle/service/olsc/nextendo_island.h"
#include "yuzu/nextendo/nextendo_controller.h"
#include "yuzu/nextendo/nextendo_game_invites.h"
#include "yuzu/nextendo/nextendo_save_sync.h"

#ifdef ENABLE_WEB_SERVICE
#include "web_service/game_catalog.h"
#include "web_service/nextendo_api.h"
#include "web_service/npln_patch_catalog.h"
#endif

NextendoController::NextendoController(Core::System& system_, QObject* parent)
    : QObject(parent), system(system_), game_invites(new NextendoGameInvites(system_, this)) {
#ifdef ENABLE_WEB_SERVICE
    WebService::NplnPatchCatalog::StartTitleIndexCheck();
    WebService::GameCatalog::Start();
    Common::NextendoFriends::SetNameResolver(
        [](u64 pid) { return WebService::NextendoApi::GetNameByPid(pid); });
#endif
    friend_poll_timer.setInterval(30000);
    connect(&friend_poll_timer, &QTimer::timeout, this, &NextendoController::PollFriends);
    friend_poll_timer.start();

    // The account is re-read every minute so a name or picture changed on the website shows up
    // here (and in the profile the games read) without signing in again.
    account_timer.setInterval(60000);
    connect(&account_timer, &QTimer::timeout, this, &NextendoController::RefreshAccount);
    account_timer.start();

    was_linked = Common::NextendoAccount::IsLinked();
    if (was_linked) {
        // Covers the "already linked, emulator just relaunched" case. A token the server no
        // longer accepts (including one from the old network) signs the user out on the first
        // answer, through HandleSessionLost.
        account.pid = Common::NextendoAccount::GetPid();
        account.username = Common::NextendoAccount::GetUsername();
        account.friend_code = Common::NextendoAccount::GetFriendCode();
        ApplyProfileName(account.username);
    }
    RefreshAccount();
    PollFriends();
}

NextendoController::~NextendoController() = default;

bool NextendoController::IsLinked() const {
    return Common::NextendoAccount::IsLinked();
}

QString NextendoController::ResolveGameName(const std::string& app_id_hex,
                                            const std::string& hint_name) const {
    if (app_id_hex.empty()) {
        return {};
    }

    u64 program_id = 0;
    try {
        program_id = std::stoull(app_id_hex, nullptr, 16);
    } catch (const std::exception&) {
        return {};
    }
    if (program_id == 0) {
        return {};
    }

    const FileSys::PatchManager pm{program_id, system.GetFileSystemController(),
                                   system.GetContentProvider()};
    const auto nacp = pm.GetControlMetadata().first;
    if (nacp) {
        const auto name = nacp->GetApplicationName();
        if (!name.empty()) {
            return QString::fromStdString(name);
        }
    }
    if (!hint_name.empty()) {
        return QString::fromStdString(hint_name);
    }
    return tr("a game");
}

QString NextendoController::ResolveGameIcon(const std::string& app_id_hex) const {
    if (app_id_hex.empty()) {
        return {};
    }

    u64 program_id = 0;
    try {
        program_id = std::stoull(app_id_hex, nullptr, 16);
    } catch (const std::exception&) {
        return {};
    }
    if (program_id == 0) {
        return {};
    }

    const FileSys::PatchManager pm{program_id, system.GetFileSystemController(),
                                   system.GetContentProvider()};
    const auto icon_file = pm.GetControlMetadata().second;
    if (!icon_file) {
        return {};
    }
    const std::vector<u8> icon_bytes = icon_file->ReadAllBytes();
    if (icon_bytes.empty()) {
        return {};
    }
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(icon_bytes.data()),
                                          static_cast<int>(icon_bytes.size()))
                                   .toBase64());
}

std::string NextendoController::GetLocalAppId() const {
    if (!system.IsPoweredOn()) {
        return {};
    }
    return fmt::format("{:016X}", system.GetApplicationProcessProgramID());
}

int NextendoController::PendingRequests() const {
    return friends.ok ? static_cast<int>(friends.requests.size()) : account.pending_requests;
}

void NextendoController::SignIn() {
#ifdef ENABLE_WEB_SERVICE
    if (signing_in) {
        emit StatusChanged(tr("Finish signing in in your browser, then come back here."));
        return;
    }
    signing_in = true;
    emit StatusChanged(tr("Finish signing in in your browser, then come back here."));

    QPointer<NextendoController> self(this);
    std::thread{[self] {
        const auto open_url = [self](const std::string& url) {
            if (!self) {
                return;
            }
            QMetaObject::invokeMethod(
                self.data(),
                [self, url] {
                    if (!self) {
                        return;
                    }
#ifdef __linux__
                    // xdg-desktop-portal can report success without a browser ever appearing.
                    qint64 pid = -1;
                    const bool ok = QProcess::startDetached(
                        QStringLiteral("xdg-open"), {QString::fromStdString(url)}, QString(), &pid);
#else
                    const bool ok = QDesktopServices::openUrl(QUrl(QString::fromStdString(url)));
#endif
                    LOG_INFO(Frontend, "[Online] Opened the connect page in the browser: {}", ok);
                    emit self->SignInUrlReady(QString::fromStdString(url));
                },
                Qt::QueuedConnection);
        };

        auto login_result = WebService::NextendoApi::SignInWithBrowser(open_url);

        if (!self) {
            return;
        }
        QMetaObject::invokeMethod(
            self.data(),
            [self, result = std::move(login_result)] {
                if (!self) {
                    return;
                }
                NextendoController& c = *self;
                c.signing_in = false;
                if (!result.ok) {
                    emit c.SignInFinished();
                    emit c.StatusChanged(result.cancelled ? tr("Sign-in cancelled.")
                                                          : QString::fromStdString(result.error));
                    return;
                }

                Common::NextendoAccount::Save(result.pid, result.username, result.friend_code,
                                              result.token);
                c.was_linked = true;
                c.ResetState();
                c.account.ok = true;
                c.account.pid = result.pid;
                c.account.username = result.username;
                c.account.friend_code = result.friend_code;
                c.account.country = result.country;
                c.account.bio = result.bio;
                c.account.avatar_version = result.avatar_version;
                c.ApplyProfileName(result.username);
                c.LoadOwnAvatar(result.pid, result.avatar_version);
                Common::NextendoFriends::SetLocalStatus(Common::NextendoFriends::PresenceOnline);
                emit c.AccountLinked();
                emit c.AccountUpdated();
                emit c.SignInFinished();
                emit c.StatusChanged(
                    tr("Signed in as %1.").arg(QString::fromStdString(result.username)));
                c.RefreshAccount();
                c.PollFriends();
            },
            Qt::QueuedConnection);
    }}.detach();
#else
    emit StatusChanged(tr("This build has no web services support."));
#endif
}

void NextendoController::ResetState() {
    Common::NextendoFriends::Set({});
    last_known_status.clear();
    offline_streak.clear();
    last_known_requests.clear();
    first_poll = true;
    account = {};
    friends = {};
    own_avatar = {};
    own_avatar_version = -1;
    own_avatar_loading_version = -1;
}

void NextendoController::SignOut() {
#ifdef ENABLE_WEB_SERVICE
    // Tell the server (offline + end this app session) without making the user wait for it.
    const std::string token = Common::NextendoAccount::GetToken();
    std::thread{[token] { WebService::NextendoApi::RevokeSession(token); }}.detach();
#endif
    Common::NextendoAccount::Clear();
    was_linked = false;
    ResetState();
    emit AccountUnlinked();
    emit AccountUpdated();
    emit FriendsUpdated();
    emit StatusChanged(tr("Signed out of your Online account."));
}

void NextendoController::HandleSessionLost() {
    if (!was_linked || Common::NextendoAccount::IsLinked()) {
        return;
    }
    was_linked = false;
    ResetState();
    emit AccountUnlinked();
    emit AccountUpdated();
    emit FriendsUpdated();
    emit StatusChanged(tr("Your Online session ended. Sign in again to see your friends."));
}

void NextendoController::ManualSaveDownload(u64 title_id) {
#ifdef ENABLE_WEB_SERVICE
    // Writing into the save directory while a live session has it mounted crashes it.
    if (system.IsPoweredOn()) {
        emit StatusChanged(tr("Stop the running game before downloading a cloud save."));
        return;
    }
    if (Service::OLSC::NextendoIsland::IsStrict(title_id)) {
        emit StatusChanged(tr("Your island is restored from the game: press - on the title "
                              "screen and open the island backup settings."));
        return;
    }
    if (!WebService::NextendoApi::Features::CloudSaves ||
        !Nextendo::CompatibleTitles::Table().count(title_id)) {
        emit StatusChanged(tr("This game doesn't support cloud saves."));
        return;
    }

    emit StatusChanged(tr("Downloading save from the cloud..."));
    QPointer<NextendoController> self(this);
    std::thread{[this, self, title_id] {
        Nextendo::SaveSync::Pull(system, title_id, /*force=*/true);
        if (!self) {
            return;
        }
        QMetaObject::invokeMethod(
            this,
            [this, self] {
                if (!self) {
                    return;
                }
                emit StatusChanged(tr("Cloud save applied."));
            },
            Qt::QueuedConnection);
    }}.detach();
#else
    emit StatusChanged(tr("This build has no web services support."));
#endif
}

void NextendoController::QuickStart(u64 title_id) {
    emit QuickStartRequested(title_id);
}

void NextendoController::ApplyProfileName(const std::string& name) {
    if (name.empty()) {
        return;
    }

    // Must be the live ProfileManager every game reads from, not a throwaway copy.
    auto& profile_manager = system.GetProfileManager();
    const auto uuid = profile_manager.GetLastOpenedUser();
    if (uuid.IsInvalid()) {
        return;
    }

    Service::Account::ProfileBase profile{};
    if (!profile_manager.GetProfileBase(uuid, profile)) {
        return;
    }

    const std::string trimmed = name.substr(0, profile.username.size() - 1);
    const std::string current(reinterpret_cast<const char*>(profile.username.data()),
                              strnlen(reinterpret_cast<const char*>(profile.username.data()),
                                      profile.username.size()));
    if (current == trimmed) {
        return; // already up to date: no save file rewrite every 5 minutes
    }
    std::fill(profile.username.begin(), profile.username.end(), '\0');
    std::copy(trimmed.begin(), trimmed.end(), profile.username.begin());

    profile_manager.SetProfileBase(uuid, profile);
    profile_manager.WriteUserSaveFile();
    LOG_INFO(Frontend, "[Nextendo] Renamed the active profile to the account nickname");
}

void NextendoController::RefreshAccount() {
#ifdef ENABLE_WEB_SERVICE
    if (!Common::NextendoAccount::IsLinked()) {
        return;
    }
    const u64 generation = Common::NextendoAccount::GetGeneration();
    std::thread{[generation, guard = QPointer<NextendoController>(this)] {
        auto fetched = WebService::NextendoApi::GetMe();
        if (!guard) {
            return;
        }
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, generation, me = std::move(fetched)] {
                if (!guard) {
                    return;
                }
                NextendoController& c = *guard;
                if (me.signed_out) {
                    c.HandleSessionLost();
                    return;
                }
                if (!me.ok || generation != Common::NextendoAccount::GetGeneration() ||
                    me.pid != Common::NextendoAccount::GetPid()) {
                    return; // out of reach, or signed out/switched while in flight
                }
                if (me.username != Common::NextendoAccount::GetUsername() ||
                    me.friend_code != Common::NextendoAccount::GetFriendCode()) {
                    Common::NextendoAccount::Save(me.pid, me.username, me.friend_code,
                                                  Common::NextendoAccount::GetToken());
                }
                c.ApplyProfileName(me.username);
                c.account = me;
                if (me.avatar_version != c.own_avatar_version) {
                    c.LoadOwnAvatar(me.pid, me.avatar_version);
                }
                emit c.AccountUpdated();
            },
            Qt::QueuedConnection);
    }}.detach();
#endif
}

void NextendoController::LoadOwnAvatar(u64 pid, s64 avatar_version) {
#ifdef ENABLE_WEB_SERVICE
    if (avatar_version == 0) {
        own_avatar_version = 0;
        own_avatar_loading_version = -1;
        own_avatar = {};
        emit AccountUpdated();
        return;
    }
    if (own_avatar_loading_version == avatar_version) {
        return;
    }
    own_avatar_loading_version = avatar_version;
    std::thread{[pid, avatar_version, guard = QPointer<NextendoController>(this)] {
        const auto bytes = WebService::NextendoApi::GetAvatar(pid, avatar_version);
        if (!guard) {
            return;
        }
        const QByteArray image = bytes.empty()
                                     ? QByteArray{}
                                     : QByteArray(reinterpret_cast<const char*>(bytes.data()),
                                                  static_cast<qsizetype>(bytes.size()));
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, pid, avatar_version, image] {
                if (!guard || Common::NextendoAccount::GetPid() != pid ||
                    guard->own_avatar_loading_version != avatar_version) {
                    return;
                }
                guard->own_avatar_loading_version = -1;
                QPixmap pixmap;
                if (image.isEmpty() || !pixmap.loadFromData(image)) {
                    return;
                }
                guard->own_avatar_version = avatar_version;
                guard->own_avatar = pixmap;
                // The games show the Switch profile picture: keep it the same as the account's.
                const auto uuid = guard->system.GetProfileManager().GetLastOpenedUser();
                if (!uuid.IsInvalid()) {
                    guard->WriteProfileAvatar(uuid, image);
                }
                emit guard->AccountUpdated();
            },
            Qt::QueuedConnection);
    }}.detach();
#else
    (void)pid;
    (void)avatar_version;
#endif
}

void NextendoController::WriteProfileAvatar(const Common::UUID& uuid, const QByteArray& bytes) {
    QImage image;
    if (!image.loadFromData(bytes)) {
        return;
    }
    if (image.width() != 256 || image.height() != 256) {
        image = image.scaled(256, 256, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    }

    const auto image_path = QString::fromStdString(Common::FS::PathToUTF8String(
        Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
        fmt::format("system/save/8000000000000010/su/avators/{}.jpg", uuid.FormattedString())));

    QDir{}.mkpath(QFileInfo(image_path).absolutePath());
    if (image.save(image_path, "JPEG")) {
        LOG_INFO(Frontend, "[Online] Synced the active profile's picture from the account");
    }
}

void NextendoController::RefreshFriendCache() {
    PollFriends();
}

void NextendoController::NotifyFriendRequestSent(const QString& friend_code) {
    emit FriendRequestSent(friend_code);
}

void NextendoController::PollFriends() {
#ifdef ENABLE_WEB_SERVICE
    if (!Common::NextendoAccount::IsLinked()) {
        return;
    }

    const u64 generation = Common::NextendoAccount::GetGeneration();
    std::thread{[generation, self = QPointer<NextendoController>(this)] {
        auto fetched = WebService::NextendoApi::GetFriends();
        if (!self) {
            return;
        }

        QMetaObject::invokeMethod(
            self.data(),
            [self, generation, list = std::move(fetched)] {
                if (!self) {
                    return;
                }
                NextendoController& c = *self;
                if (!list.ok) {
                    c.HandleSessionLost(); // no-op unless the server rejected the session
                    return;
                }
                if (generation != Common::NextendoAccount::GetGeneration()) {
                    return;
                }
                std::vector<Common::NextendoFriends::Entry> cache;
                cache.reserve(list.friends.size());
                for (const auto& entry : list.friends) {
                    const auto decoded_image =
                        QByteArray::fromBase64(QByteArray::fromStdString(entry.image_base64));
                    cache.push_back({entry.pid, entry.name, entry.presence_status,
                                     entry.app_field,
                                     std::vector<u8>(decoded_image.begin(), decoded_image.end()),
                                     0, false, std::strtoull(entry.app_id.c_str(), nullptr, 16)});
                }
                Common::NextendoFriends::Set(std::move(cache));
                // The guest's INotificationService only signals once at construction; tell any
                // Friends viewer already on screen that real data showed up.
                Service::Friend::NotifyFriendsListUpdated();

                const bool suppress = c.first_poll;
                c.first_poll = false;

                std::map<u64, s32> current_status;
                for (const auto& entry : list.friends) {
                    const auto it = c.last_known_status.find(entry.pid);
                    const bool was_online = it != c.last_known_status.end() && it->second != 0;

                    // A single 0 can be a mid-transition blip: require it twice in a row before
                    // treating the friend as offline.
                    if (entry.presence_status == 0 && was_online) {
                        if (++c.offline_streak[entry.pid] < 2) {
                            current_status[entry.pid] = it->second;
                            continue;
                        }
                        if (!suppress) {
                            emit c.FriendWentOffline(entry.pid, QString::fromStdString(entry.name),
                                                     QString::fromStdString(entry.image_base64));
                        }
                    } else {
                        c.offline_streak.erase(entry.pid);
                        const bool was_offline =
                            it == c.last_known_status.end() || it->second == 0;
                        if (!suppress && was_offline && entry.presence_status != 0) {
                            emit c.FriendCameOnline(
                                entry.pid, QString::fromStdString(entry.name),
                                entry.presence_status == 2
                                    ? c.ResolveGameName(entry.app_id, entry.app_name)
                                    : QString{},
                                QString::fromStdString(entry.image_base64));
                        }
                    }
                    current_status[entry.pid] = entry.presence_status;
                }
                c.last_known_status = std::move(current_status);

                std::set<u64> current_requests;
                for (const auto& entry : list.requests) {
                    current_requests.insert(entry.pid);
                    if (!suppress && !c.last_known_requests.contains(entry.pid)) {
                        emit c.FriendRequestReceived(entry.pid, QString::fromStdString(entry.name),
                                                     QString::fromStdString(entry.image_base64));
                    }
                }
                c.last_known_requests = std::move(current_requests);
                c.friends = list;
                emit c.FriendsUpdated();
            },
            Qt::QueuedConnection);
    }}.detach();
#endif
}
