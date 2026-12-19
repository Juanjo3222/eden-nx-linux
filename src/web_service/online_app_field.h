// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <string>

#include <nlohmann/json.hpp>

namespace WebService::OnlineApi::Detail {

// Reverse the JSON-string representation published by AppFieldJson. The guest
// Friend service expects NUL-delimited key/value strings followed by an empty key.
inline std::string ParsePresenceAppField(const nlohmann::json& presence) {
    constexpr std::size_t GuestCapacity = 0xC0;
    constexpr std::size_t MaxJsonBytes = 4096;

    const auto field = presence.find("app_field");
    if (field == presence.end() || !field->is_string()) {
        return {};
    }
    const auto& text = field->get_ref<const std::string&>();
    if (text.empty() || text.size() > MaxJsonBytes) {
        return {};
    }

    const auto fields = nlohmann::json::parse(text, nullptr, false);
    if (!fields.is_object() || fields.empty()) {
        return {};
    }

    std::string blob;
    blob.reserve(GuestCapacity);
    for (auto entry = fields.begin(); entry != fields.end(); ++entry) {
        const auto& key = entry.key();
        if (key.empty() || key.find('\0') != std::string::npos || !entry->is_string()) {
            return {};
        }
        const auto& value = entry->get_ref<const std::string&>();
        if (value.find('\0') != std::string::npos ||
            blob.size() + key.size() + value.size() + 3 > GuestCapacity) {
            return {};
        }
        blob.append(key);
        blob.push_back('\0');
        blob.append(value);
        blob.push_back('\0');
    }
    blob.push_back('\0');
    return blob;
}

} // namespace WebService::OnlineApi::Detail
