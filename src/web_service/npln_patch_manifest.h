// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace WebService::NplnPatchCatalog {

struct Guard {
    std::uint32_t offset;
    std::vector<std::uint8_t> original;
    std::vector<std::uint8_t> patched;
};

struct Patch {
    std::string id;
    std::uint64_t title_id;
    std::string build_id;
    std::string module;
    std::uint64_t version;
    bool enabled;
    std::vector<std::uint8_t> ips;
    std::vector<Guard> guards;
    bool final{};
};

struct Manifest {
    std::uint64_t revision;
    std::int64_t expires;
    std::vector<Patch> patches;
    std::string etag{};
};

struct AcceptedBuild {
    std::string game_version;
    std::string build_id;
};

struct TitleIndex {
    std::uint64_t revision;
    std::int64_t expires;
    std::string etag;
    std::map<std::uint64_t, bool> titles;
    // Absent means legacy discovery only. An explicit empty list denies all builds.
    std::map<std::uint64_t, std::vector<AcceptedBuild>> accepted_builds;
};

// Each signed Pando index replaces the complete discovery snapshot.
class TitleIndexState {
public:
    void Remember(const TitleIndex& index);
    bool HasTitle(std::uint64_t title_id) const;
    bool HasVersionPolicy(std::uint64_t title_id) const;
    std::vector<std::string> ApprovedVersions(std::uint64_t title_id, std::string_view build_id,
                                              std::int64_t now) const;
    std::int64_t Expires() const {
        return expires;
    }
    std::uint64_t Revision() const {
        return revision;
    }
    const std::string& Tag() const {
        return etag;
    }

private:
    std::uint64_t revision{};
    std::int64_t expires{};
    std::string etag;
    std::map<std::uint64_t, bool> titles;
    std::map<std::uint64_t, std::vector<AcceptedBuild>> accepted_builds;
    // Retain policy-managed titles even if a later signed snapshot removes them.
    std::set<std::uint64_t> managed_titles;
};

TitleIndex VerifyTitleIndex(const std::string& envelope, const std::string& public_key,
                            std::int64_t now, bool allow_expired = false);
Manifest VerifyManifest(const std::string& envelope, const std::string& public_key,
                        std::int64_t now, bool allow_expired = false);
bool CheckGuards(const Patch& patch, std::span<const std::uint8_t> image);
bool CheckPatchedGuards(const Patch& patch, std::span<const std::uint8_t> image);

} // namespace WebService::NplnPatchCatalog
