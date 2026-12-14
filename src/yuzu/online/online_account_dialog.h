// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <map>
#include <string>
#include <QDialog>
#include <QPixmap>
#include <QTimer>

#include "common/common_types.h"
#include "web_service/online_api.h"

class QCheckBox;
class QFrame;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPlainTextEdit;
class QPushButton;
class QStackedWidget;
class QToolButton;
class NextendoController;

namespace Core {
class System;
}

// The "Online" window: a welcome panel while signed out, else the account header (picture, name,
// friend code, status) above four pages: Friends, Requests, Add friend and Profile. Modeless; all
// network calls run on worker threads and land back here through queued calls.
class NextendoAccountDialog : public QDialog {
    Q_OBJECT

public:
    static constexpr int kHomePage = 0; // Friends
    static constexpr int kFriendsPage = 0;
    static constexpr int kRequestsPage = 1;
    static constexpr int kAddFriendPage = 2;
    static constexpr int kProfilePage = 3;

    explicit NextendoAccountDialog(NextendoController* controller, Core::System& system,
                                   QWidget* parent = nullptr, int initial_page = kHomePage);
    ~NextendoAccountDialog() override;

    void ShowPage(int page);

protected:
    void changeEvent(QEvent* event) override;

private:
    QWidget* BuildWelcome();
    QWidget* BuildSignedIn();
    QWidget* BuildHeader();
    QWidget* BuildFriendsPage();
    QWidget* BuildRequestsPage();
    QWidget* BuildAddFriendPage();
    QWidget* BuildProfilePage();
    void ApplyStyle();

    void OnLinkStateChanged();
    void UpdateHeader();
    void UpdateFriends();
    void UpdateRequests();
    void UpdateSidebar();
    void ApplyFriendFilter();
    void ShowFriendMenu(const QPoint& pos);
    void ShowMessage(const QString& text, bool error = false);

    void LookupPlayer();
    void ShowPreview(const WebService::NextendoApi::PlayerCard& card);
    void SendRequestToPreview();

    void ChoosePicture();
    void RemovePicture();
    void SaveUsername();
    void SaveBio();
    void UpdateBioCounter();
    void LoadProfileFields();

    // Runs task on a worker thread; done(error) runs on the UI thread if the window still exists.
    void RunAsync(std::function<std::string()> task,
                  std::function<void(const QString& error)> done);
    QPixmap AvatarFor(const WebService::NextendoApi::Friend& person, int size);
    void OpenProfileOnWebsite(const QString& username);
    void OpenWebsite(const QString& path);

    NextendoController* controller;
    Core::System& system;

    QStackedWidget* root = nullptr;

    // Welcome (signed out)
    QPushButton* sign_in_button = nullptr;
    QLabel* welcome_hint = nullptr;
    QLabel* welcome_notice = nullptr;
    QWidget* welcome_browser_options = nullptr;
    QString sign_in_url;

    // Header
    QLabel* header_avatar = nullptr;
    QLabel* header_name = nullptr;
    QLabel* header_code = nullptr;
    QLabel* header_status = nullptr;

    // Navigation
    QListWidget* sidebar = nullptr;
    QStackedWidget* pages = nullptr;
    QLabel* message_label = nullptr;
    QTimer message_timer;

    // Friends
    QLineEdit* friend_search = nullptr;
    QToolButton* online_only = nullptr;
    QStackedWidget* friend_results = nullptr;
    QListWidget* friends_list = nullptr;
    QLabel* friends_empty = nullptr;

    // Requests
    QListWidget* incoming_list = nullptr;
    QListWidget* sent_list = nullptr;
    QLabel* incoming_empty = nullptr;
    QLabel* sent_title = nullptr;

    // Add friend
    QLineEdit* lookup_input = nullptr;
    QPushButton* lookup_button = nullptr;
    QFrame* preview_card = nullptr;
    QLabel* preview_avatar = nullptr;
    QLabel* preview_name = nullptr;
    QLabel* preview_code = nullptr;
    QLabel* preview_bio = nullptr;
    QPushButton* preview_action = nullptr;
    WebService::NextendoApi::PlayerCard preview;

    // Profile
    QLabel* profile_avatar = nullptr;
    QPushButton* remove_picture_button = nullptr;
    QLineEdit* username_edit = nullptr;
    QPushButton* username_save = nullptr;
    QPlainTextEdit* bio_edit = nullptr;
    QLabel* bio_counter = nullptr;
    QPushButton* bio_save = nullptr;
    QCheckBox* notifications_checkbox = nullptr;

    // Decoded pictures of friends and requests (the controller's poll fetches the bytes off the
    // UI thread, per avatar version), keyed by pid.
    struct DecodedAvatar {
        s64 version = -1;
        QPixmap picture;
    };
    std::map<u64, DecodedAvatar> avatars;

    QTimer refresh_timer;
    bool busy_lookup = false;
};
