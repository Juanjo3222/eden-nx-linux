// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QBuffer>
#include <QButtonGroup>
#include <QDateTime>
#include <QFutureWatcher>
#include <QFrame>
#include <QHBoxLayout>
#include <QImageReader>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollBar>
#include <QShowEvent>
#include <QStyledItemDelegate>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrentRun>
#include "yuzu/online/online_games_widget.h"
#include "yuzu/online/online_ui.h"

namespace Api = WebService::OnlineApi;

namespace {

class GameDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override {
        return QSize(option.rect.width(), 76);
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setRenderHint(QPainter::SmoothPixmapTransform);
        const auto row = option.rect.adjusted(6, 2, -6, -2);
        if (option.state.testFlag(QStyle::State_MouseOver)) {
            auto hover = option.palette.color(QPalette::WindowText);
            hover.setAlpha(10);
            painter->setPen(Qt::NoPen);
            painter->setBrush(hover);
            painter->drawRoundedRect(row, 10, 10);
        }
        const QRect artwork(row.left() + 12, row.center().y() - 24, 48, 48);
        const auto image = index.data(Qt::DecorationRole).value<QPixmap>();
        if (!image.isNull()) {
            QPainterPath clip;
            clip.addRoundedRect(artwork, 8, 8);
            painter->save();
            painter->setClipPath(clip);
            painter->drawPixmap(artwork, image);
            painter->restore();
        } else {
            painter->setPen(QPen(OnlineUi::MutedText(option.palette), 1.5));
            painter->setBrush(Qt::NoBrush);
            painter->drawRoundedRect(artwork.adjusted(7, 13, -7, -13), 7, 7);
            const auto center = artwork.center();
            painter->drawLine(center + QPoint(-11, 0), center + QPoint(-3, 0));
            painter->drawLine(center + QPoint(-7, -4), center + QPoint(-7, 4));
            painter->drawEllipse(center + QPoint(7, -2), 1, 1);
            painter->drawEllipse(center + QPoint(11, 2), 1, 1);
        }
        const int left = artwork.right() + 16;
        const int width = qMax(0, row.right() - left - 12);
        QFont name_font = option.font;
        name_font.setPixelSize(14);
        name_font.setWeight(QFont::DemiBold);
        painter->setFont(name_font);
        painter->setPen(option.palette.color(QPalette::WindowText));
        painter->drawText(QRect(left, row.center().y() - 21, width, 22), Qt::AlignVCenter,
                          QFontMetrics(name_font).elidedText(index.data().toString(), Qt::ElideRight, width));
        QFont count_font = option.font;
        count_font.setPixelSize(13);
        painter->setFont(count_font);
        painter->setPen(OnlineUi::MutedText(option.palette));
        painter->drawText(QRect(left, row.center().y() + 3, width, 20), Qt::AlignVCenter,
                          OnlineGamesWidget::tr("%1 playing").arg(index.data(Qt::UserRole + 1).toInt()));
        painter->restore();
    }
};

} // namespace

OnlineGamesWidget::OnlineGamesWidget(QWidget* parent) : QWidget(parent) {
    search = new QLineEdit(this);
    search->setProperty("shape", QStringLiteral("pill"));
    search->setPlaceholderText(tr("Search games"));
    search->setAccessibleName(tr("Search online games"));
    search->setClearButtonEnabled(true);
    auto* filters = new QFrame(this);
    filters->setObjectName(QStringLiteral("OnlineSegment"));
    active_only = new QPushButton(tr("With players"), filters);
    auto* all = new QPushButton(tr("All games"), filters);
    auto* group = new QButtonGroup(filters);
    for (auto* button : {active_only, all}) {
        button->setProperty("kind", QStringLiteral("segment"));
        button->setCheckable(true);
        button->setAutoDefault(false);
        button->setCursor(Qt::PointingHandCursor);
        group->addButton(button);
    }
    active_only->setChecked(true);
    auto* segments = new QHBoxLayout(filters);
    segments->setContentsMargins(4, 4, 4, 4);
    segments->setSpacing(2);
    segments->addWidget(active_only);
    segments->addWidget(all);
    auto* toolbar = new QHBoxLayout;
    toolbar->setSpacing(10);
    toolbar->addWidget(search, 1);
    toolbar->addWidget(filters);
    summary = new QLabel(tr("Loading online games…"), this);
    summary->setProperty("role", QStringLiteral("faint"));
    summary->setWordWrap(true);
    list = new QListWidget(this);
    list->setObjectName(QStringLiteral("OnlineListCard"));
    list->setItemDelegate(new GameDelegate(list));
    list->setSelectionMode(QAbstractItemView::NoSelection);
    list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list->setMouseTracking(true);
    empty = new QLabel(this);
    empty->setObjectName(QStringLiteral("OnlineEmpty"));
    empty->setAlignment(Qt::AlignCenter);
    empty->setWordWrap(true);
    empty->hide();
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(14);
    layout->addLayout(toolbar);
    layout->addWidget(summary);
    layout->addWidget(empty);
    layout->addWidget(list, 1);
    connect(search, &QLineEdit::textChanged, this, &OnlineGamesWidget::ApplyFilter);
    connect(active_only, &QPushButton::toggled, this, &OnlineGamesWidget::ApplyFilter);
    connect(list->verticalScrollBar(), &QScrollBar::valueChanged,
            this, &OnlineGamesWidget::LoadVisibleIcons);
}

void OnlineGamesWidget::SetGames(Api::OnlineGameList games) {
    catalog = std::move(games);
    std::sort(catalog.games.begin(), catalog.games.end(), [](const auto& first, const auto& second) {
        if (first.players != second.players) {
            return first.players > second.players;
        }
        const int names = QString::fromStdString(first.name).compare(
            QString::fromStdString(second.name), Qt::CaseInsensitive);
        return names != 0 ? names < 0 : first.title_id < second.title_id;
    });
    qint64 total = 0;
    for (const auto& game : catalog.games) {
        total += game.players;
    }
    summary->setText(catalog.ok ? tr("%1 games · %2 playing online").arg(catalog.games.size()).arg(total)
                                : tr("Game information is unavailable. Retrying shortly."));
    ApplyFilter();
}

void OnlineGamesWidget::ApplyFilter() {
    const int scroll = list->verticalScrollBar()->value();
    list->clear();
    const auto query = search->text().trimmed();
    for (const auto& game : catalog.games) {
        if ((active_only->isChecked() && game.players == 0) ||
            !QString::fromStdString(game.name).contains(query, Qt::CaseInsensitive)) {
            continue;
        }
        const auto name = game.name.empty() ? tr("Game details pending") : QString::fromStdString(game.name);
        auto* item = new QListWidgetItem(name, list);
        const auto path = QString::fromStdString(game.icon_path);
        item->setData(Qt::UserRole, path);
        item->setData(Qt::UserRole + 1, game.players);
        item->setToolTip(game.icon_path.empty() ? tr("%1 · Artwork is not available yet.").arg(name) : name);
        if (const auto* image = icons.object(path)) {
            item->setData(Qt::DecorationRole, *image);
        }
    }
    empty->setVisible(list->count() == 0);
    list->setVisible(list->count() != 0);
    empty->setText(!catalog.ok ? tr("Could not load online games.")
        : !query.isEmpty() ? tr("No games match your search.")
        : active_only->isChecked() ? tr("No players in games right now. Select All games to see the catalog.")
                                  : tr("No online games are available right now."));
    list->verticalScrollBar()->setValue(scroll);
    QTimer::singleShot(0, this, &OnlineGamesWidget::LoadVisibleIcons);
}

void OnlineGamesWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    QTimer::singleShot(0, this, &OnlineGamesWidget::LoadVisibleIcons);
}

void OnlineGamesWidget::LoadVisibleIcons() {
    if (!isVisible() || loading_icons.size() >= 2) {
        return;
    }
    for (int row = 0; row < list->count() && loading_icons.size() < 2; ++row) {
        auto* item = list->item(row);
        const auto path = item->data(Qt::UserRole).toString();
        if (!list->visualItemRect(item).intersects(list->viewport()->rect()) || path.isEmpty() ||
            icons.contains(path) || loading_icons.contains(path) ||
            retry_after.value(path) > QDateTime::currentMSecsSinceEpoch()) {
            continue;
        }
        loading_icons.insert(path);
        auto* task = new QFutureWatcher<QImage>(this);
        connect(task, &QFutureWatcher<QImage>::finished, this, [this, task, path] {
            const auto image = task->result();
            task->deleteLater();
            loading_icons.remove(path);
            if (image.isNull()) {
                retry_after.insert(path, QDateTime::currentMSecsSinceEpoch() + 30000);
            } else {
                icons.insert(path, new QPixmap(QPixmap::fromImage(image)));
                retry_after.remove(path);
                for (int index = 0; index < list->count(); ++index) {
                    auto* entry = list->item(index);
                    if (entry->data(Qt::UserRole).toString() == path) {
                        entry->setData(Qt::DecorationRole, *icons.object(path));
                    }
                }
            }
            LoadVisibleIcons();
        });
        task->setFuture(QtConcurrent::run([path] {
            const auto bytes = Api::DownloadOnlineGameIcon(path.toStdString());
            QByteArray data(reinterpret_cast<const char*>(bytes.data()), static_cast<qsizetype>(bytes.size()));
            QBuffer buffer(&data);
            buffer.open(QIODevice::ReadOnly);
            QImageReader reader(&buffer, "JPEG");
            const auto size = reader.size();
            if (!size.isValid() || size.width() > 4096 || size.height() > 4096) {
                return QImage{};
            }
            reader.setScaledSize(QSize(96, 96));
            return reader.read();
        }));
    }
}
