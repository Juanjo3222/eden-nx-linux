// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

// Per-boot admission decision from a verified signed Pando title index.
// Kept in common so the account service never performs a network request.
namespace Online::NplnVersionPolicy {

inline constexpr std::uint64_t Splatoon3TitleId = 0x0100c2500fc20000ULL;

struct Decision {
    std::uint64_t title_id{};
    std::int64_t expires{};
    std::vector<std::string> approved_versions;
    std::string build_id;
    bool patch_applied{};
};

inline std::mutex& Mutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::optional<Decision>& ActiveDecision() {
    static std::optional<Decision> decision;
    return decision;
}

inline void Publish(Decision decision) {
    std::scoped_lock lock{Mutex()};
    ActiveDecision() = std::move(decision);
}

// Called only after the loader applies a verified main-module catalog patch.
inline void MarkPatchApplied(std::uint64_t title_id, std::string_view build_id) {
    std::scoped_lock lock{Mutex()};
    auto& decision = ActiveDecision();
    if (decision && decision->title_id == title_id && decision->build_id == build_id) {
        decision->patch_applied = true;
    }
}

inline void Clear() {
    std::scoped_lock lock{Mutex()};
    ActiveDecision().reset();
}

inline bool IsManaged(std::uint64_t title_id) {
    std::scoped_lock lock{Mutex()};
    const auto& decision = ActiveDecision();
    return title_id == Splatoon3TitleId || (decision && decision->title_id == title_id);
}

// nullopt means leave this title's existing (non-NPLN) compatibility gate alone.
inline std::optional<bool> Evaluate(std::uint64_t title_id, std::string_view version,
                                    std::int64_t now) {
    std::scoped_lock lock{Mutex()};
    const auto& decision = ActiveDecision();
    if (!decision || decision->title_id != title_id) {
        return title_id == Splatoon3TitleId ? std::optional<bool>{false} : std::nullopt;
    }
    return decision->patch_applied && now < decision->expires && !version.empty() &&
           std::find(decision->approved_versions.begin(), decision->approved_versions.end(),
                     version) != decision->approved_versions.end();
}

inline std::optional<bool> Evaluate(std::uint64_t title_id, std::string_view version) {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return Evaluate(title_id, version, now);
}

} // namespace Online::NplnVersionPolicy
