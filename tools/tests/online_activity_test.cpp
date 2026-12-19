// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <iostream>
#include <stdexcept>
#include "web_service/online_activity.h"
#include "web_service/online_badge.h"

namespace Api = WebService::OnlineApi;
using nlohmann::json;

void Require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void TestProfileBadges() {
    using Api::Detail::ParseBadge;

    Require(ParseBadge(json{{"verified", true}}) == "blue",
            "A manually verified player should have a blue badge");
    Require(ParseBadge(json{{"email_verified", true}}).empty(),
            "Email confirmation should not grant a profile badge");
    Require(ParseBadge(json{{"verified", "true"}, {"tags", json::array({7, "player"})}}).empty(),
            "Malformed badge data should not grant a profile badge");
    Require(ParseBadge(json{{"tags", {"staff"}}, {"verified", true}}) == "accent",
            "Staff should retain the accent badge");
    Require(ParseBadge(json{{"tags", {"staff", "admin"}}, {"verified", true}}) == "silver",
            "Admins should retain the silver badge");
    Require(ParseBadge(json{{"tags", {"admin", "owner"}}}) == "gold",
            "The owner badge should outrank the admin badge");
    Require(ParseBadge(json{{"tags", {"founder"}}}) == "gold",
            "Founders should retain the gold badge");
}

void TestPresenceAppField();
void TestPresenceEventParser();

int main() {
    try {
        TestPresenceEventParser();
        TestPresenceAppField();
        TestProfileBadges();

        auto response = json::parse(R"({"games":[{
            "titles":["01006A800016E000"],"roomsAvailable":true,
            "lobbies":[
                {"mode":"arena","private":false,"code":"OTHER","players":[{"pid":9,"name":"Other"}]},
                {"mode":"arena","private":false,"code":"JXK0U","players":[
                    {"pid":1,"name":"Self"},{"pid":2,"name":"Friend","app":"Nintendo Switch"}
                ]}
            ]
        }]})");
        auto room = Api::Detail::ParseCurrentRoom(response, 1, "01006a800016e000");
        Require(room.queried && room.reported, "Room snapshot should be available");
        Require(room.players.size() == 2 && room.join_code == "JXK0U",
                "Only the caller's actual room should be returned");
        Require(room.players[1].device == "Nintendo Switch", "Preserve player device");

        response["games"][0]["lobbies"][1]["private"] = true;
        room = Api::Detail::ParseCurrentRoom(response, 1, "01006a800016e000");
        Require(room.private_room && room.join_code.empty(), "Never expose a private join code");
        Require(Api::Detail::ParseCurrentRoom(response, 5, "01006a800016e000").players.empty(),
                "Do not infer a room for a missing player");
        Require(Api::Detail::ParseCurrentRoom(response, 1, "0100152000022000").players.empty(),
                "Do not use a different game's room");
        Require(Api::Detail::ParseCurrentRoom(response, 0, "01006a800016e000").players.empty(),
                "An unlinked account cannot have a current room");

        const auto counts = Api::Detail::ParseOnlineCounts(
            json::parse(R"({"counts":{"ABCD":2,"abcd":1,"ef01":0}})"));
        Require(counts.at("abcd") == 3 && counts.at("ef01") == 0,
                "Normalize title IDs without losing counts or valid zeroes");
        for (const auto& invalid : {R"({"counts":{"abcd":-1}})",
                                   R"({"counts":{"abcd":"3"}})",
                                   R"({"counts":{"abcd":2147483648}})",
                                   R"({"counts":{"ABCD":2147483647,"abcd":1}})",
                                   R"({"counts":[]})"}) {
            bool rejected = false;
            try {
                Api::Detail::ParseOnlineCounts(json::parse(invalid));
            } catch (const std::exception&) {
                rejected = true;
            }
            Require(rejected, "Invalid counts must not become a successful empty result");
        }
        Require(Api::Detail::ParseOnlineCounts(json::parse(R"({"counts":{}})")).empty(),
                "An empty successful response differs from a network failure");

        json catalog = {{"games", json::array()}};
        for (int index = 0; index < 50; ++index) {
            const auto title = "01000000000000" + std::string(index < 10 ? "0" : "") + std::to_string(index);
            catalog["games"].push_back({{"title_id", title}, {"name", "Server game " + std::to_string(index)},
                {"icon_path", "/api/game-icon/" + title + ".jpg?v=123"}, {"players", index}});
        }
        const auto online_games = Api::Detail::ParseOnlineGames(catalog);
        Require(online_games.ok && online_games.games.size() == 50,
                "Accept a server catalog without a local game list");
        Require(online_games.games[49].name == "Server game 49" && online_games.games[49].players == 49,
                "Keep each server name and count attached to its title");
        catalog["games"][0]["icon_path"] = catalog["games"][1]["icon_path"];
        bool mismatched_artwork = false;
        try {
            Api::Detail::ParseOnlineGames(catalog);
        } catch (const std::exception&) {
            mismatched_artwork = true;
        }
        Require(mismatched_artwork, "Never attach a different game's artwork");
        std::cout << "Online activity tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
