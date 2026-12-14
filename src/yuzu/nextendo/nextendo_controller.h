// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <set>
#include <string>
#include <QObject>
#include <QPixmap>
#include <QString>
#include <QTimer>

#include "common/common_types.h"
#include "web_service/nextendo_api.h"

namespace Core {
class System;
}

namespace Common {
struct UUID;
}

class NextendoGameInvites;

// Online account state: sign-in/out, the signed-in account (name, avatar, request count), the
// friend poll that feeds the guest friend service and the notifications. One instance, owned by
// MainWindow. Network calls run on worker threads; signals arrive on the UI thread.
class NextendoController : public QObject {
    Q_OBJECT

public:
    explicit NextendoController(Core::System& system, QObject* parent = nullptr);
    ~NextendoController() override;

    bool IsLinked() const;

    // Title id -> display name via the locally installed game's NACP. Falls back to hint_name,
    // then to a generic "a game".
    QString ResolveGameName(const std::string& app_id_hex, const std::string& hint_name = {}) const;

    // Title id -> base64 icon via the locally installed game's NACP; empty if not installed.
    QString ResolveGameIcon(const std::string& app_id_hex) const;

    // 16 hex digits of the locally running title, matching Friend::app_id; empty if not running.
    std::string GetLocalAppId() const;

    void SignIn();
    bool SignInInProgress() const {
        return signing_in;
    }
    void SignOut();
    void RefreshFriendCache();
    // Re-reads the signed-in account (name, bio, picture version, request count).
    void RefreshAccount();
    void NotifyFriendRequestSent(const QString& friend_code);

    void ManualSaveDownload(u64 title_id);
    void QuickStart(u64 title_id);

    // Last known state, for windows that open later. Empty when signed out.
    const WebService::NextendoApi::Me& Account() const {
        return account;
    }
    const WebService::NextendoApi::FriendList& Friends() const {
        return friends;
    }
    // The signed-in player's picture; null when none or not loaded yet.
    const QPixmap& OwnAvatar() const {
        return own_avatar;
    }
    int PendingRequests() const;

    NextendoGameInvites* GameInvites() const {
        return game_invites;
    }

signals:
    void AccountLinked();
    void AccountUnlinked();
    // Name, bio, picture or request count of the signed-in account changed.
    void AccountUpdated();
    void FriendsUpdated();
    void FriendCameOnline(u64 pid, QString name, QString game_name, QString avatar_base64);
    void FriendWentOffline(u64 pid, QString name, QString avatar_base64);
    void FriendRequestReceived(u64 pid, QString name, QString avatar_base64);
    void FriendRequestSent(QString friend_code);
    void StatusChanged(QString message);
    void QuickStartRequested(u64 title_id);
    // Fired once the connect URL is known, whether or not the OS actually opened a browser.
    void SignInUrlReady(QString url);
    void SignInFinished();

private:
    void ApplyProfileName(const std::string& name);
    void LoadOwnAvatar(u64 pid, s64 avatar_version);
    void WriteProfileAvatar(const Common::UUID& uuid, const QByteArray& image);
    void PollFriends();
    // The server rejected the stored session (401): the API already forgot the token.
    void HandleSessionLost();
    void ResetState();

    Core::System& system;
    QTimer friend_poll_timer;
    QTimer account_timer;
    std::map<u64, s32> last_known_status;
    std::map<u64, int> offline_streak; // consecutive polls seen offline, not yet confirmed
    std::set<u64> last_known_requests;
    bool first_poll = true; // suppresses a notification burst for every friend online at boot
    bool signing_in = false;
    bool was_linked = false;

    WebService::NextendoApi::Me account;
    WebService::NextendoApi::FriendList friends;
    QPixmap own_avatar;
    s64 own_avatar_version = -1;
    s64 own_avatar_loading_version = -1;

    NextendoGameInvites* game_invites = nullptr;
};
