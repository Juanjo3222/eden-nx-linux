// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QCache>
#include <QHash>
#include <QPixmap>
#include <QSet>
#include <QWidget>
#include "web_service/online_api.h"

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QShowEvent;

class OnlineGamesWidget : public QWidget {
    Q_OBJECT

public:
    explicit OnlineGamesWidget(QWidget* parent = nullptr);
    void SetGames(WebService::OnlineApi::OnlineGameList games);

protected:
    void showEvent(QShowEvent* event) override;

private:
    void ApplyFilter();
    void LoadVisibleIcons();

    WebService::OnlineApi::OnlineGameList catalog;
    QLineEdit* search;
    QPushButton* active_only;
    QListWidget* list;
    QLabel* summary;
    QLabel* empty;
    QCache<QString, QPixmap> icons{256};
    QSet<QString> loading_icons;
    QHash<QString, qint64> retry_after;
};
