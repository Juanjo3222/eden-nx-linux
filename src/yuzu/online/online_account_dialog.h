// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>

#include <QDialog>
#include <QPixmap>
#include <QTimer>

#include "common/common_types.h"
#include "web_service/online_api.h"

class QAbstractButton;
class QButtonGroup;
class QFrame;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QStackedWidget;
class QVBoxLayout;
class OnlineController;
class OnlineLinkDots;
class OnlineGamesWidget;

namespace Core {
class System;
}

// The Online window: sign in, friends, requests, adding friends and the player's profile.
// It follows the website's look (dark, quiet surfaces, white pill buttons, violet accent) so the
// emulator and the site feel like one product.
class OnlineAccountDialog : public QDialog {
    Q_OBJECT

public:
    static constexpr int kHomePage = 0; // Friends
    static constexpr int kFriendsPage = 0;
    static constexpr int kRequestsPage = 1;
    static constexpr int kAddFriendPage = 2;
    static constexpr int kProfilePage = 3;
    static constexpr int kCurrentRoomPage = 4;
    static constexpr int kGamesPage = 5;

    explicit OnlineAccountDialog(OnlineController* controller, Core::System& system,
                                   QWidget* parent = nullptr, int initial_page = kHomePage);
    ~OnlineAccountDialog() override;

    void ShowPage(int page);

protected:
    void changeEvent(QEvent* event) override;

private:
    // Construction
    QWidget* BuildWelcome();
    QWidget* BuildSignedIn();
    QWidget* BuildRail();
    QWidget* BuildFriendsPage();
    QWidget* BuildFriendDetail(QWidget* parent);
    QWidget* BuildRequestsPage();
    QWidget* BuildAddFriendPage();
    QWidget* BuildProfilePage();
    QWidget* BuildCurrentRoomPage();
    QWidget* BuildGamesPage();
    void ApplyStyle();

    // State
    void OnLinkStateChanged();
    void SetWaitingForBrowser(bool waiting);
    void CopySignInLink();
    void UpdateAccount();
    void UpdateFriends();
    void UpdateRequests();
    void UpdateCounts();
    void RefreshActivity();
    void UpdateCurrentRoom();
    void ShowGameCounts();
    void SetFavorite(u64 pid, bool favorite);
    void ApplyFriendFilter();
    void ShowFriendMenu(const QPoint& pos);
    void ShowFriendDetail();
    const WebService::OnlineApi::Friend* SelectedFriend() const;
    void RemoveFriend(u64 pid, const QString& name);
    void ShowMessage(const QString& text, bool error = false);

    // Add friend
    void LookupPlayer();
    void ShowPreview(const WebService::OnlineApi::PlayerCard& card);
    void SendRequestToPreview();

    // Profile
    void ChoosePicture();
    void RemovePicture();
    void SaveUsername();
    void SaveBio();
    void UpdateBioCounter();
    void LoadProfileFields();

    // Helpers
    void RunAsync(std::function<std::string()> task,
                  std::function<void(const QString& error)> done);
    QPixmap AvatarFor(const WebService::OnlineApi::Friend& person, int size);
    QWidget* MakeRequestRow(const WebService::OnlineApi::Friend& person, bool incoming);
    void OpenProfileOnWebsite(const QString& username);
    void OpenWebsite(const QString& path);
    void SignOut();

    OnlineController* controller;
    Core::System& system;

    QStackedWidget* root = nullptr;

    // Welcome
    QLabel* welcome_title = nullptr;
    QLabel* welcome_lede = nullptr;
    OnlineLinkDots* welcome_dots = nullptr;
    QPushButton* sign_in_button = nullptr;
    QWidget* welcome_browser_options = nullptr;
    QLabel* welcome_notice = nullptr;
    QString sign_in_url;
    QPushButton* copy_sign_in_link = nullptr;
    QPushButton* reopen_sign_in_link = nullptr;
    bool copy_sign_in_when_ready = false;
    QTimer dots_timer;
    int dots_phase = 0;

    // Rail
    QButtonGroup* nav = nullptr;
    QLabel* requests_badge = nullptr;
    QLabel* me_avatar = nullptr;
    QLabel* me_name = nullptr;
    QLabel* me_badge = nullptr;
    QLabel* me_status = nullptr;
    QLabel* connection_status = nullptr;
    QPushButton* game_count_button = nullptr;
    OnlineGamesWidget* games_widget = nullptr;
    bool activity_loading = false;
    u64 activity_account = 0;
    std::string activity_title;
    WebService::OnlineApi::CurrentRoom current_room;
    QLabel* room_lede = nullptr;
    QLabel* room_empty = nullptr;
    QVBoxLayout* room_rows = nullptr;
    std::set<u64> favorite_updates;

    // Content
    QStackedWidget* pages = nullptr;
    QLabel* message_label = nullptr;
    QTimer message_timer;

    // Friends
    QLabel* friends_lede = nullptr;
    QLineEdit* friend_search = nullptr;
    QPushButton* show_all = nullptr;
    QPushButton* show_online = nullptr;
    QStackedWidget* friend_results = nullptr;
    QListWidget* friends_list = nullptr;
    QLabel* friends_empty = nullptr;
    QFrame* friend_detail = nullptr;
    QStackedWidget* detail_stack = nullptr;
    QLabel* detail_avatar = nullptr;
    QLabel* detail_name = nullptr;
    QLabel* detail_badge = nullptr;
    QLabel* detail_code = nullptr;
    QLabel* detail_status = nullptr;
    QLabel* detail_about = nullptr;
    QLabel* detail_bio = nullptr;
    QPushButton* detail_remove = nullptr;
    QPushButton* detail_favorite = nullptr;
    u64 selected_friend = 0;

    // Requests
    QLabel* requests_lede = nullptr;
    QVBoxLayout* incoming_rows = nullptr;
    QVBoxLayout* sent_rows = nullptr;
    QLabel* incoming_empty = nullptr;
    QWidget* sent_section = nullptr;

    // Add friend
    QLineEdit* lookup_input = nullptr;
    QPushButton* lookup_button = nullptr;
    QFrame* preview_card = nullptr;
    QLabel* preview_avatar = nullptr;
    QLabel* preview_name = nullptr;
    QLabel* preview_badge = nullptr;
    QLabel* preview_code = nullptr;
    QLabel* preview_bio = nullptr;
    QPushButton* preview_action = nullptr;
    WebService::OnlineApi::PlayerCard preview;
    QLabel* own_code = nullptr;

    // Profile
    QLabel* profile_avatar = nullptr;
    QLabel* profile_name = nullptr;
    QLabel* profile_badge = nullptr;
    QLabel* profile_code = nullptr;
    QPushButton* remove_picture_button = nullptr;
    QLineEdit* username_edit = nullptr;
    QPushButton* username_save = nullptr;
    QPlainTextEdit* bio_edit = nullptr;
    QLabel* bio_counter = nullptr;
    QPushButton* bio_save = nullptr;
    QAbstractButton* notifications_switch = nullptr;

    struct DecodedAvatar {
        s64 version = -1;
        QPixmap picture;
    };
    std::map<u64, DecodedAvatar> avatars;

    QTimer refresh_timer;
    bool busy_lookup = false;
};
