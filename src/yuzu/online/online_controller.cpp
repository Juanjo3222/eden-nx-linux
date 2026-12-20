// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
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
#include "common/online_account.h"
#include "common/online_compatible_titles.h"
#include "common/online_friends.h"
#include "common/uuid.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/friend/friend.h"
#include "core/hle/service/olsc/online_island.h"
#include "yuzu/online/online_controller.h"
#include "yuzu/online/online_game_invites.h"
#include "yuzu/online/online_save_sync.h"

#ifdef ENABLE_WEB_SERVICE
#include "web_service/game_catalog.h"
#include "web_service/online_api.h"
#include "web_service/npln_patch_catalog.h"
#endif

#ifdef ENABLE_WEB_SERVICE
struct OnlineController::PresenceWatch {
    explicit PresenceWatch(u64 session) : generation(session) {}

    const u64 generation;
    std::atomic_bool cancelled = false;
    std::atomic_bool refresh = false;
    std::atomic_bool finished = false;
    WebService::OnlineApi::PresenceWatchResult result{};
};
#endif

OnlineController::OnlineController(Core::System& system_, QObject* parent)
    : QObject(parent), system(system_), game_invites(new OnlineGameInvites(system_, this)) {
#ifdef ENABLE_WEB_SERVICE
    WebService::NplnPatchCatalog::StartTitleIndexCheck();
    WebService::GameCatalog::Start();
    Common::OnlineFriends::SetNameResolver(
        [](u64 pid) { return WebService::OnlineApi::GetNameByPid(pid); });
#endif
    friend_poll_timer.setInterval(30000);
    connect(&friend_poll_timer, &QTimer::timeout, this, &OnlineController::PollFriends);
    friend_poll_timer.start();
#ifdef ENABLE_WEB_SERVICE
    // The stream only invalidates the cache. The Qt thread serializes snapshot
    // requests and notifies the guest; the 30-second poll remains the fallback.
    friend_stream_timer.setInterval(250);
    connect(&friend_stream_timer, &QTimer::timeout, this, &OnlineController::TickFriends);
    friend_stream_timer.start();
#endif

    // The account is re-read every minute so a name or picture changed on the website shows up
    // here (and in the profile the games read) without signing in again.
    account_timer.setInterval(60000);
    connect(&account_timer, &QTimer::timeout, this, &OnlineController::RefreshAccount);
    account_timer.start();

    was_linked = Common::OnlineAccount::IsLinked();
    if (was_linked) {
        // Covers the "already linked, emulator just relaunched" case. A token the server no
        // longer accepts (including one from the old network) signs the user out on the first
        // answer, through HandleSessionLost.
        account.pid = Common::OnlineAccount::GetPid();
        account.username = Common::OnlineAccount::GetUsername();
        account.friend_code = Common::OnlineAccount::GetFriendCode();
        ApplyProfileName(account.username, /*make_active=*/false);
    }
    RefreshAccount();
    PollFriends();
}

OnlineController::~OnlineController() {
    if (presence_watch) {
        presence_watch->cancelled.store(true);
    }
}

bool OnlineController::IsLinked() const {
    return Common::OnlineAccount::IsLinked();
}

QString OnlineController::ResolveGameName(const std::string& app_id_hex,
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

QString OnlineController::ResolveGameIcon(const std::string& app_id_hex) const {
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

std::string OnlineController::GetLocalAppId() const {
    if (!system.IsPoweredOn()) {
        return {};
    }
    return fmt::format("{:016X}", system.GetApplicationProcessProgramID());
}

int OnlineController::PendingRequests() const {
    return friends.ok ? static_cast<int>(friends.requests.size()) : account.pending_requests;
}

void OnlineController::SignIn(bool create_account, bool open_browser) {
#ifdef ENABLE_WEB_SERVICE
    if (signing_in) {
        emit StatusChanged(tr("Finish signing in in your browser, then come back here."));
        return;
    }
    signing_in = true;
    emit StatusChanged(tr("Finish signing in in your browser, then come back here."));

    QPointer<OnlineController> self(this);
    std::thread{[self, create_account, open_browser] {
        const auto open_url = [self, open_browser](const std::string& url) {
            if (!self) {
                return;
            }
            QMetaObject::invokeMethod(
                self.data(),
                [self, url, open_browser] {
                    if (!self) {
                        return;
                    }
                    self->pending_sign_in_url = QString::fromStdString(url);
                    emit self->SignInUrlReady(self->pending_sign_in_url);
                    if (!open_browser) {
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
                },
                Qt::QueuedConnection);
        };

        auto login_result = WebService::OnlineApi::SignInWithBrowser(open_url, create_account);

        if (!self) {
            return;
        }
        QMetaObject::invokeMethod(
            self.data(),
            [self, result = std::move(login_result)] {
                if (!self) {
                    return;
                }
                OnlineController& c = *self;
                c.signing_in = false;
                c.pending_sign_in_url.clear();
                if (!result.ok) {
                    emit c.SignInFinished();
                    emit c.StatusChanged(result.cancelled ? tr("Sign-in cancelled.")
                                                          : QString::fromStdString(result.error));
                    return;
                }

                Common::OnlineAccount::Save(result.pid, result.username, result.friend_code,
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
                c.ApplyProfileName(result.username, /*make_active=*/true);
                c.LoadOwnAvatar(result.pid, result.avatar_version);
                Common::OnlineFriends::SetLocalStatus(Common::OnlineFriends::PresenceOnline);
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

void OnlineController::ResetState() {
    if (presence_watch) {
        presence_watch->cancelled.store(true);
    }
    next_presence_watch = {};
    next_friend_poll = {};
    last_friend_snapshot = {};
    friend_poll_requested = false;
    Common::OnlineFriends::Set({});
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

void OnlineController::SignOut() {
#ifdef ENABLE_WEB_SERVICE
    // Tell the server (offline + end this app session) without making the user wait for it.
    const std::string token = Common::OnlineAccount::GetToken();
    std::thread{[token] { WebService::OnlineApi::RevokeSession(token); }}.detach();
#endif
    Common::OnlineAccount::Clear();
    was_linked = false;
    ResetState();
    emit AccountUnlinked();
    emit AccountUpdated();
    emit FriendsUpdated();
    emit StatusChanged(tr("Signed out of your Online account."));
}

void OnlineController::HandleSessionLost() {
    if (!was_linked || Common::OnlineAccount::IsLinked()) {
        return;
    }
    was_linked = false;
    ResetState();
    emit AccountUnlinked();
    emit AccountUpdated();
    emit FriendsUpdated();
    emit StatusChanged(tr("Your Online session ended. Sign in again to see your friends."));
}

void OnlineController::ManualSaveDownload(u64 title_id) {
#ifdef ENABLE_WEB_SERVICE
    // Writing into the save directory while a live session has it mounted crashes it.
    if (system.IsPoweredOn()) {
        emit StatusChanged(tr("Stop the running game before downloading a cloud save."));
        return;
    }
    if (Service::OLSC::OnlineIsland::IsStrict(title_id)) {
        emit StatusChanged(tr("Your island is restored from the game: press - on the title "
                              "screen and open the island backup settings."));
        return;
    }
    if (!WebService::OnlineApi::Features::CloudSaves ||
        !Online::CompatibleTitles::Table().count(title_id)) {
        emit StatusChanged(tr("This game doesn't support cloud saves."));
        return;
    }

    emit StatusChanged(tr("Downloading save from the cloud..."));
    QPointer<OnlineController> self(this);
    std::thread{[this, self, title_id] {
        Online::SaveSync::Pull(system, title_id, /*force=*/true);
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

void OnlineController::QuickStart(u64 title_id) {
    emit QuickStartRequested(title_id);
}

void OnlineController::ApplyProfileName(const std::string& name, bool make_active) {
    if (name.empty()) {
        return;
    }
    // The account plays as its own console profile (created on first sign-in, named after the
    // account). Local profiles are never renamed. Must be the live ProfileManager games read.
    // Only a sign-in makes it the active user; the periodic refresh just keeps its name current.
    auto& profile_manager = system.GetProfileManager();
    bool changed = false;
    if (profile_manager.EnsureOnlineProfile(make_active, &changed).IsInvalid()) {
        return;
    }
    if (changed) {
        profile_manager.WriteUserSaveFile();
    }
}

void OnlineController::RefreshAccount() {
#ifdef ENABLE_WEB_SERVICE
    if (!Common::OnlineAccount::IsLinked()) {
        return;
    }
    const u64 generation = Common::OnlineAccount::GetGeneration();
    std::thread{[generation, guard = QPointer<OnlineController>(this)] {
        auto fetched = WebService::OnlineApi::GetMe();
        if (!guard) {
            return;
        }
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, generation, me = std::move(fetched)] {
                if (!guard) {
                    return;
                }
                OnlineController& c = *guard;
                if (me.signed_out) {
                    c.HandleSessionLost();
                    return;
                }
                if (!me.ok || generation != Common::OnlineAccount::GetGeneration() ||
                    me.pid != Common::OnlineAccount::GetPid()) {
                    return; // out of reach, or signed out/switched while in flight
                }
                if (me.username != Common::OnlineAccount::GetUsername() ||
                    me.friend_code != Common::OnlineAccount::GetFriendCode()) {
                    Common::OnlineAccount::Save(me.pid, me.username, me.friend_code,
                                                  Common::OnlineAccount::GetToken());
                }
                c.ApplyProfileName(me.username, /*make_active=*/false);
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

void OnlineController::LoadOwnAvatar(u64 pid, s64 avatar_version) {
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
    std::thread{[pid, avatar_version, guard = QPointer<OnlineController>(this)] {
        const auto bytes = WebService::OnlineApi::GetAvatar(pid, avatar_version);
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
                if (!guard || Common::OnlineAccount::GetPid() != pid ||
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
                // The games show the Switch profile picture: the account's own profile gets the
                // account's picture. Local profiles keep theirs.
                const auto uuid = Service::Account::ProfileManager::OnlineProfileId(pid);
                if (guard->system.GetProfileManager().UserExists(uuid)) {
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

void OnlineController::WriteProfileAvatar(const Common::UUID& uuid, const QByteArray& bytes) {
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
        LOG_INFO(Frontend, "[Online] Synced the Online profile's picture from the account");
    }
}

void OnlineController::RefreshFriendCache() {
    PollFriends();
}

void OnlineController::NotifyFriendRequestSent(const QString& friend_code) {
    emit FriendRequestSent(friend_code);
}

void OnlineController::TickFriends() {
#ifdef ENABLE_WEB_SERVICE
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto generation = Common::OnlineAccount::GetGeneration();
    const bool linked = Common::OnlineAccount::IsLinked();
    if (!linked) {
        HandleSessionLost();
    }
    if (presence_watch) {
        const bool current = linked && presence_watch->generation == generation &&
                             !presence_watch->cancelled.load();
        if (!current) {
            presence_watch->cancelled.store(true);
        } else if (presence_watch->refresh.exchange(false)) {
            friend_poll_requested = true;
        }
        if (presence_watch->finished.load()) {
            if (current) {
                const auto& result = presence_watch->result;
                presence_watch_failures =
                    result.healthy ? 0 : std::min(presence_watch_failures + 1, 6);
                const auto backoff = std::chrono::seconds{1 << presence_watch_failures};
                const auto jitter = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now.time_since_epoch()) % std::chrono::milliseconds{751};
                next_presence_watch = now + std::max(result.minimum_retry, backoff) + jitter;
            } else {
                presence_watch_failures = 0;
                next_presence_watch = {};
            }
            presence_watch.reset();
        }
    }

    if (linked && !presence_watch && now >= next_presence_watch) {
        presence_watch = std::make_shared<PresenceWatch>(generation);
        std::thread{[watch = presence_watch] {
            watch->result = WebService::OnlineApi::WatchPresenceEvents(
                watch->generation, watch->cancelled, watch->refresh);
            watch->finished.store(true);
        }}.detach();
    }
    if (linked && friend_poll_requested && !friend_poll_in_flight && now >= next_friend_poll) {
        PollFriends();
    }

    // Failed transport does not erase the friends list, but do not expose an
    // expired room announcement to the guest or UI as if it were current.
    if (last_friend_snapshot != Clock::time_point{} &&
        now - last_friend_snapshot >= std::chrono::seconds{90}) {
        last_friend_snapshot = {};
        auto cache = Common::OnlineFriends::Get();
        bool had_room = false;
        for (auto& entry : cache) {
            had_room |= !entry.app_field.empty();
            entry.app_field.clear();
        }
        for (auto& entry : friends.friends) {
            entry.app_field.clear();
        }
        if (had_room) {
            Common::OnlineFriends::Set(std::move(cache));
            Service::Friend::NotifyFriendsListUpdated();
            emit FriendsUpdated();
        }
    }
#endif
}

void OnlineController::PollFriends() {
#ifdef ENABLE_WEB_SERVICE
    if (!Common::OnlineAccount::IsLinked()) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (friend_poll_in_flight || now < next_friend_poll) {
        friend_poll_requested = true;
        return;
    }
    friend_poll_requested = false;
    friend_poll_in_flight = true;
    next_friend_poll = now + std::chrono::seconds{1};
    const u64 generation = Common::OnlineAccount::GetGeneration();
    std::thread{[generation, now, self = QPointer<OnlineController>(this)] {
        auto fetched = WebService::OnlineApi::GetFriends();
        if (!self) {
            return;
        }

        QMetaObject::invokeMethod(
            self.data(),
            [self, generation, now, list = std::move(fetched)] {
                if (!self) {
                    return;
                }
                OnlineController& c = *self;
                c.friend_poll_in_flight = false;
                if (generation != Common::OnlineAccount::GetGeneration() || !list.ok) {
                    return; // TickFriends handles expiration only for the current account.
                }
                std::vector<Common::OnlineFriends::Entry> cache;
                cache.reserve(list.friends.size());
                for (const auto& entry : list.friends) {
                    const auto decoded_image =
                        QByteArray::fromBase64(QByteArray::fromStdString(entry.image_base64));
                    cache.push_back({entry.pid, entry.name, entry.presence_status,
                                     entry.app_field,
                                     std::vector<u8>(decoded_image.begin(), decoded_image.end()),
                                     0, false, std::strtoull(entry.app_id.c_str(), nullptr, 16)});
                }
                c.last_friend_snapshot = now;
                Common::OnlineFriends::Set(std::move(cache));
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
