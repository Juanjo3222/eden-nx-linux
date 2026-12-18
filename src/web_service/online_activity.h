// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cctype>
#include <limits>
#include <stdexcept>
#include <nlohmann/json.hpp>
#include "web_service/online_api.h"

namespace WebService::OnlineApi::Detail {

inline std::string LowerTitle(std::string title) {
    std::transform(title.begin(), title.end(), title.begin(),
                   [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
    return title;
}

template <typename T>
T ActivityValue(const nlohmann::json& object, const char* key, T fallback) {
    const auto value = object.find(key);
    return value == object.end() || value->is_null() ? fallback : value->get<T>();
}

inline CurrentRoom ParseCurrentRoom(const nlohmann::json& response, u64 own_pid,
                                    const std::string& title_id) {
    CurrentRoom room;
    if (own_pid == 0 || title_id.empty()) {
        room.queried = true;
        return room;
    }
    for (const auto& game : response.at("games")) {
        const auto& titles = game.at("titles");
        const bool matches_title = std::any_of(titles.begin(), titles.end(),
            [&title_id](const auto& title) {
                return title.is_string() &&
                       LowerTitle(title.template get<std::string>()) ==
                           LowerTitle(title_id);
            });
        if (!matches_title) {
            continue;
        }
        room.reported = ActivityValue<bool>(game, "roomsAvailable", false);
        for (const auto& lobby : game.at("lobbies")) {
            const auto& players = lobby.at("players");
            const bool includes_me = std::any_of(players.begin(), players.end(),
                [own_pid](const auto& player) {
                    return ActivityValue<u64>(player, "pid", 0) == own_pid;
                });
            if (!includes_me) {
                continue;
            }
            room.title_id = title_id;
            room.mode = ActivityValue<std::string>(lobby, "mode", "");
            room.private_room = ActivityValue<bool>(lobby, "private", true);
            if (!room.private_room) {
                room.join_code = ActivityValue<std::string>(lobby, "code", "");
            }
            for (const auto& player : players) {
                Friend person;
                person.pid = ActivityValue<u64>(player, "pid", 0);
                person.name = ActivityValue<std::string>(player, "name", "");
                person.avatar_version = ActivityValue<s64>(player, "avatar_version", 0);
                person.device = ActivityValue<std::string>(player, "app", "");
                person.app_id = title_id;
                person.presence_status = 2;
                if (person.pid != 0 && !person.name.empty()) {
                    room.players.push_back(std::move(person));
                }
            }
            room.queried = true;
            return room;
        }
    }
    room.queried = true;
    return room;
}

inline OnlineGameList ParseOnlineGames(const nlohmann::json& response) {
    OnlineGameList result;
    const auto& games = response.at("games");
    if (!games.is_array()) {
        throw std::invalid_argument("Online games must be an array");
    }
    std::map<std::string, bool> known;
    for (const auto& entry : games) {
        OnlineGame game;
        game.title_id = LowerTitle(entry.at("title_id").get<std::string>());
        game.name = entry.at("name").get<std::string>();
        game.icon_path = entry.at("icon_path").get<std::string>();
        const auto& count = entry.at("players");
        if (game.title_id.size() != 16 ||
            !std::all_of(game.title_id.begin(), game.title_id.end(),
                         [](unsigned char character) { return std::isxdigit(character); }) ||
            !known.emplace(game.title_id, true).second || !count.is_number_integer() ||
            count.get<s64>() < 0 || count.get<s64>() > std::numeric_limits<int>::max()) {
            throw std::invalid_argument("Invalid online game entry");
        }
        game.players = count.get<int>();
        const std::string icon_prefix = "/api/game-icon/" + game.title_id + ".jpg?v=";
        if (!game.icon_path.empty() &&
            (!game.icon_path.starts_with(icon_prefix) ||
             game.icon_path.size() == icon_prefix.size() ||
             !std::all_of(game.icon_path.begin() + icon_prefix.size(), game.icon_path.end(),
                          [](unsigned char character) { return std::isdigit(character); }))) {
            throw std::invalid_argument("Game artwork must match its server title ID");
        }
        result.games.push_back(std::move(game));
    }
    result.ok = true;
    return result;
}

inline std::map<std::string, int> ParseOnlineCounts(const nlohmann::json& response) {
    std::map<std::string, int> result;
    const auto& counts = response.at("counts");
    if (!counts.is_object()) {
        throw std::invalid_argument("Online counts must be an object");
    }
    for (const auto& [title, value] : counts.items()) {
        if (!value.is_number_integer()) {
            throw std::invalid_argument("Player counts must be integers");
        }
        const auto count = value.get<s64>();
        auto& total = result[LowerTitle(title)];
        if (count < 0 || count > std::numeric_limits<int>::max() - total) {
            throw std::invalid_argument("Player count is out of range");
        }
        total += static_cast<int>(count);
    }
    return result;
}

} // namespace WebService::OnlineApi::Detail
