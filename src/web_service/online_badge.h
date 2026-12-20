// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <string>
#include <nlohmann/json.hpp>

namespace WebService::OnlineApi::Detail {

inline std::string ParseBadge(const nlohmann::json& user) {
    const auto tags = user.find("tags");
    const auto has_role = [&user, tags](const char* role) {
        if (tags == user.end() || !tags->is_array()) {
            return false;
        }

        return std::any_of(tags->begin(), tags->end(), [role](const auto& tag) {
            return tag.is_string() && tag == role;
        });
    };

    if (has_role("owner") || has_role("founder")) {
        return "gold";
    }
    if (has_role("admin")) {
        return "silver";
    }
    if (has_role("staff")) {
        return "accent";
    }

    const auto verified = user.find("verified");
    if (verified != user.end() && verified->is_boolean() && verified->get<bool>()) {
        return "blue";
    }
    return {};
}

} // namespace WebService::OnlineApi::Detail
