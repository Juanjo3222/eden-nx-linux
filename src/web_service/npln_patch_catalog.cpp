// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <stdexcept>

#include <fmt/format.h>
#include <httplib.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/npln_version_policy.h"
#include "web_service/online_api.h"
#include "web_service/npln_catalog_transport.h"
#include "web_service/npln_patch_catalog.h"
#include "web_service/npln_patch_manifest.h"
#include "web_service/npln_patch_state.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace WebService::NplnPatchCatalog {
namespace {

constexpr std::size_t MaxDocument = 1024 * 1024;
constexpr auto RefreshInterval = std::chrono::minutes(15);

struct State {
    std::mutex mutex;
    std::once_flag initialized;
    std::mutex index_download_mutex;
    std::chrono::steady_clock::time_point last_index_attempt{};
    PatchState patches;
    TitleIndexState index;
    ConditionalCatalogResponse title_index_response;
    std::map<std::string, ConditionalCatalogResponse> manifest_responses;
    std::once_flag index_started;
    std::shared_future<void> index_check;
    std::chrono::steady_clock::time_point index_deadline;
    std::map<std::string, std::chrono::steady_clock::time_point> next_refresh;
    bool game_active{};
};

State& Cache() {
    static State state;
    return state;
}

std::int64_t Now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::filesystem::path CachePath() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) / "pando-npln-v1" /
           "catalog-v1.json";
}

std::string TargetName(std::uint64_t title_id, const std::string& build_id) {
    return fmt::format("{:016x}-{}", title_id, build_id);
}

void LoadVerifiedFile(const std::filesystem::path& path) {
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            return;
        }

        std::string envelope(MaxDocument + 1, '\0');
        input.read(envelope.data(), static_cast<std::streamsize>(envelope.size()));
        envelope.resize(static_cast<std::size_t>(input.gcount()));
        const auto manifest = VerifyManifest(envelope, std::string(PandoPublicKey), Now(), true);
        auto& state = Cache();
        std::scoped_lock lock(state.mutex);
        state.patches.Remember(manifest);
        LOG_INFO(WebService, "[Online] NPLN patch cache verified, revision {}{}",
                 manifest.revision, manifest.expires <= Now() ? " (refresh due)" : "");
    } catch (const std::exception& error) {
        LOG_WARNING(WebService, "[Online] NPLN patch cache rejected: {}", error.what());
    }
}

void LoadCache() {
    // Retain earlier builds even when a newer catalog no longer lists them.
    // Every archived envelope is verified again; unsigned extracted patches are never trusted.
    try {
        const auto directory = CachePath().parent_path() / "verified";
        if (std::filesystem::exists(directory)) {
            for (const auto& file : std::filesystem::directory_iterator(directory)) {
                if (file.is_regular_file() && file.path().extension() == ".json") {
                    LoadVerifiedFile(file.path());
                }
            }
        }
    } catch (const std::exception& error) {
        LOG_WARNING(WebService, "[Online] NPLN patch archive unavailable: {}", error.what());
    }

    // Restore the most recent verified Pando snapshot, including an empty catalog.
    try {
        std::vector<TitleIndex> indexes;
        const auto directory = CachePath().parent_path() / "title-index";
        if (std::filesystem::exists(directory)) {
            for (const auto& file : std::filesystem::directory_iterator(directory)) {
                if (!file.is_regular_file() || file.path().extension() != ".json") {
                    continue;
                }
                try {
                    std::ifstream input(file.path(), std::ios::binary);
                    std::string body(MaxDocument + 1, '\0');
                    input.read(body.data(), static_cast<std::streamsize>(body.size()));
                    body.resize(static_cast<std::size_t>(input.gcount()));
                    indexes.push_back(VerifyTitleIndex(body, std::string(PandoPublicKey), Now(), true));
                } catch (const std::exception& error) {
                    LOG_WARNING(WebService, "[Online] NPLN title index cache rejected: {}",
                                error.what());
                }
            }
        }
        std::sort(indexes.begin(), indexes.end(),
                  [](const auto& a, const auto& b) { return a.revision < b.revision; });
        for (const auto& index : indexes) {
            Cache().index.Remember(index);
        }
    } catch (const std::exception& error) {
        LOG_WARNING(WebService, "[Online] NPLN title index archive unavailable: {}",
                    error.what());
    }

    // The aggregate cache belongs to the same Pando authority and cache namespace.
    LoadVerifiedFile(CachePath());
}

void SaveVerifiedFile(const std::filesystem::path& path, const std::string& envelope) {
    auto temporary = path;
    temporary += ".tmp";
    std::filesystem::create_directories(path.parent_path());
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output.write(envelope.data(), static_cast<std::streamsize>(envelope.size()));
        output.flush();
        if (!output) {
            throw std::runtime_error("Cannot persist verified patch catalog");
        }
    }

#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        throw std::runtime_error("Cannot replace verified patch catalog cache");
    }
#else
    std::filesystem::rename(temporary, path);
#endif
}

void SaveCache(const std::string& envelope, std::uint64_t revision, const std::string& target) {
    const auto archive = CachePath().parent_path() / "verified" /
                         (target + "-revision-" + std::to_string(revision) + ".json");
    SaveVerifiedFile(archive, envelope);
    SaveVerifiedFile(CachePath().parent_path() / "patches" / (target + ".json"), envelope);
}

void DownloadTitleIndex() {
    try {
        auto& state = Cache();
        // Startup and a frontend launch can overlap. Never run two index downloads.
        std::unique_lock download_lock(state.index_download_mutex, std::try_to_lock);
        if (!download_lock.owns_lock()) {
            return;
        }
        {
            std::scoped_lock lock(state.mutex);
            state.last_index_attempt = std::chrono::steady_clock::now();
        }
        std::call_once(state.initialized, LoadCache);
        httplib::Client client(OnlineApi::BaseUrl());
        client.set_connection_timeout(5);
        client.set_read_timeout(5);
        client.set_write_timeout(5);
        client.set_follow_location(false);
        client.enable_server_certificate_verification(true);
#ifdef __linux__
        for (const char* path : {"/etc/ssl/certs/ca-certificates.crt",
                                 "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"}) {
            if (std::filesystem::exists(path)) {
                client.set_ca_cert_path(path);
                break;
            }
        }
#endif
        ConditionalCatalogResponse cached_response;
        {
            std::scoped_lock lock(state.mutex);
            cached_response = state.title_index_response;
        }

        const auto request_etag = cached_response.RequestETag(Now());
        httplib::Headers headers{{"User-Agent", "Eden/Pando"},
                                 {"Accept", "application/json"},
                                 {"Cache-Control", "no-cache"}};
        if (!request_etag.empty()) {
            headers.emplace("If-None-Match", request_etag);
        }

        std::string body;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        const auto response = client.Get(
            std::string(TitleIndexEndpoint), headers,
            [&](const char* data, std::size_t length) {
                if (std::chrono::steady_clock::now() >= deadline ||
                    length > MaxDocument - body.size()) {
                    return false;
                }

                body.append(data, length);
                return true;
            });

        if (response && response->status == 304 &&
            cached_response.AcceptNotModified(request_etag, response->get_header_value("ETag"),
                                              body, Now())) {
            LOG_INFO(WebService,
                     "[Online] NPLN title index unchanged; using verified local index");
            return;
        }

        if (!response || response->status != 200) {
            throw std::runtime_error("Title index download unavailable");
        }

        const auto index = VerifyTitleIndex(body, std::string(PandoPublicKey), Now());
        std::scoped_lock lock(state.mutex);
        auto updated_index = state.index;
        updated_index.Remember(index);
        state.index = std::move(updated_index);
        state.title_index_response.Remember(response->get_header_value("ETag"), index.expires);

        try {
            SaveVerifiedFile(CachePath().parent_path() / "title-index" /
                                 ("revision-" + std::to_string(index.revision) + ".json"),
                             body);
        } catch (const std::exception& error) {
            LOG_WARNING(WebService, "[Online] NPLN title index cache write failed: {}", error.what());
        }

        LOG_INFO(WebService, "[Online] NPLN title index verified, revision {}, {} titles",
                 index.revision, index.titles.size());
    } catch (const std::exception& error) {
        LOG_WARNING(WebService,
                    "[Online] NPLN title index check failed; retaining verified index: {}",
                    error.what());
    }
}

void Download(std::uint64_t title_id, const std::string& build_id) {
    try {
        httplib::Client client(OnlineApi::BaseUrl());
        client.set_connection_timeout(5);
        client.set_read_timeout(5);
        client.set_write_timeout(5);
        client.set_follow_location(false);
        client.enable_server_certificate_verification(true);
#ifdef __linux__
        for (const char* path : {"/etc/ssl/certs/ca-certificates.crt",
                                 "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"}) {
            if (std::filesystem::exists(path)) {
                client.set_ca_cert_path(path);
                break;
            }
        }
#endif

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        std::string body;
        auto& state = Cache();
        const auto target = TargetName(title_id, build_id);
        ConditionalCatalogResponse cached_response;
        {
            std::scoped_lock lock(state.mutex);
            cached_response = state.manifest_responses[target];
        }

        const auto request_etag = cached_response.RequestETag(Now());
        httplib::Headers headers{{"User-Agent", "Eden/Pando"}, {"Accept", "application/json"}};
        if (!request_etag.empty()) {
            headers.emplace("If-None-Match", request_etag);
        }
        const auto endpoint = fmt::format("/api/npln/v1/patches/{:016x}/{}", title_id, build_id);
        const auto response =
            client.Get(endpoint, headers,
                       [&](const char* data, std::size_t length) {
                           if (std::chrono::steady_clock::now() >= deadline ||
                               length > MaxDocument - body.size()) {
                               return false;
                           }
                           body.append(data, length);
                           return true;
                       });

        if (response && response->status == 304 &&
            cached_response.AcceptNotModified(request_etag, response->get_header_value("ETag"),
                                              body, Now())) {
            LOG_INFO(WebService, "[Online] NPLN patch unchanged; using verified local copy ({})",
                     TargetName(title_id, build_id));
            return;
        }

        if (response && response->status == 404) {
            LOG_INFO(WebService, "[Online] No Pando manifest published for {}", target);
            return;
        }

        if (!response || response->status != 200) {
            throw std::runtime_error("Patch catalog download unavailable");
        }

        const auto manifest = VerifyManifest(body, std::string(PandoPublicKey), Now());
        if (manifest.patches.size() != 1 || manifest.patches[0].title_id != title_id ||
            manifest.patches[0].build_id != build_id || manifest.patches[0].module != "main" ||
            manifest.etag.empty()) {
            throw std::runtime_error("Individual patch response does not match requested build");
        }
        std::scoped_lock lock(state.mutex);
        if (manifest.revision < state.patches.Revision(title_id, build_id)) {
            throw std::runtime_error("Patch catalog revision rollback rejected");
        }

        try {
            SaveCache(body, manifest.revision, TargetName(title_id, build_id));
        } catch (const std::exception& error) {
            LOG_WARNING(WebService, "[Online] NPLN patch cache write failed: {}", error.what());
        }
        state.patches.Remember(manifest);
        state.manifest_responses[target].Remember(response->get_header_value("ETag"), manifest.expires);

        LOG_INFO(WebService,
                 "[Online] NPLN patch {} v{} downloaded and verified for build {}",
                 manifest.patches[0].id, manifest.patches[0].version, build_id);
    } catch (const std::exception& error) {
        LOG_WARNING(WebService,
                    "[Online] NPLN patch catalog refresh failed; retaining verified patches: {}",
                    error.what());
    }
}

const Patch* Select(const State& state, std::uint64_t title_id, std::string_view build_id,
                    std::string_view module) {
    return state.patches.Find(title_id, build_id, module);
}

} // namespace

void StartTitleIndexCheck() {
    auto& state = Cache();
    std::call_once(state.index_started, [&state] {
        state.index_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
        state.index_check = std::async(std::launch::async, DownloadTitleIndex).share();
    });
}

void WaitForTitleIndex() {
    StartTitleIndexCheck();
    auto& state = Cache();
    state.index_check.wait_until(state.index_deadline);
}

void RefreshTitleIndexForGame() {
    WaitForTitleIndex();
    auto& state = Cache();
    std::call_once(state.initialized, LoadCache);
    {
        std::scoped_lock lock(state.mutex);
        const auto minimum_interval = state.index.Expires() > Now()
                                          ? RefreshInterval
                                          : std::chrono::seconds(15);
        if (std::chrono::steady_clock::now() - state.last_index_attempt < minimum_interval) {
            return;
        }
    }
    DownloadTitleIndex();
}

bool RequiresVersionPolicy(std::uint64_t title_id) {
    if (title_id == Online::NplnVersionPolicy::Splatoon3TitleId) {
        return true;
    }
    auto& state = Cache();
    std::call_once(state.initialized, LoadCache);
    std::scoped_lock lock(state.mutex);
    return state.index.HasVersionPolicy(title_id);
}

bool IsCompatibleTitle(std::uint64_t title_id) {
    auto& state = Cache();
    std::call_once(state.initialized, LoadCache);
    std::scoped_lock lock(state.mutex);

    return state.index.HasTitle(title_id);
}

void PrepareForGame(std::uint64_t title_id, const std::string& build_id) {
    WaitForTitleIndex();
    // Admission policy has a different lifetime than archived executable patches.
    // Publish a denial even if a managed title was disabled, removed or unreadable.
    if (RequiresVersionPolicy(title_id)) {
        auto& state = Cache();
        std::scoped_lock lock(state.mutex);
        Online::NplnVersionPolicy::Publish({
            title_id, state.index.Expires(), state.index.ApprovedVersions(title_id, build_id, Now()),
            build_id});
    }
    if (!IsCompatibleTitle(title_id)) {
        return;
    }
    if (build_id.size() != 64 || build_id.find_first_not_of("0123456789ABCDEF") != std::string::npos) {
        LOG_WARNING(WebService, "[Online] Cannot check patch: invalid main build ID");
        return;
    }
    auto& state = Cache();
    std::call_once(state.initialized, LoadCache);

    bool refresh = false;
    const auto target = TargetName(title_id, build_id);
    {
        std::scoped_lock lock(state.mutex);
        if (state.game_active) {
            return;
        }

        const auto cached = state.patches.Cached(title_id, build_id);
        if (cached && cached->final) {
            state.patches.BeginGame(title_id);
            state.game_active = true;
            LOG_INFO(WebService, "[Online] NPLN patch {} is final; using verified local copy",
                     cached->id);
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        if (!state.next_refresh.contains(target)) {
            std::ifstream last_check(CachePath().parent_path() / "checks" / (target + ".txt"));
            std::int64_t checked_at{};
            const auto wall_now = Now();
            const auto interval =
                std::chrono::duration_cast<std::chrono::seconds>(RefreshInterval).count();
            if (last_check >> checked_at && checked_at > 0 && checked_at <= wall_now &&
                wall_now - checked_at < interval) {
                state.next_refresh[target] =
                    now + std::chrono::seconds(interval - (wall_now - checked_at));
            }
        }
        if (now >= state.next_refresh[target]) {
            state.next_refresh[target] = now + RefreshInterval;
            refresh = true;
        }
    }

    if (refresh) {
        try {
            const auto directory = CachePath().parent_path() / "checks";
            std::filesystem::create_directories(directory);
            std::ofstream last_check(directory / (target + ".txt"), std::ios::trunc);
            last_check << Now() << '\n';
            last_check.flush();
            if (!last_check) {
                throw std::runtime_error("Cannot persist catalog check time");
            }
        } catch (const std::exception& error) {
            LOG_WARNING(WebService, "[Online] NPLN catalog check time not saved: {}",
                        error.what());
        }
        Download(title_id, build_id);
    }

    std::scoped_lock lock(state.mutex);
    state.patches.BeginGame(title_id);
    state.game_active = true;
    LOG_INFO(WebService, "[Online] NPLN patches fixed for this game launch, catalog revision {}",
             state.patches.LatestRevision());
}

void EndGame() {
    Online::NplnVersionPolicy::Clear();
    auto& state = Cache();
    std::scoped_lock lock(state.mutex);
    state.patches.EndGame();
    state.game_active = false;
}

bool HasEntry(std::uint64_t title_id, std::string_view build_id, std::string_view module) {
    auto& state = Cache();
    std::scoped_lock lock(state.mutex);
    return Select(state, title_id, build_id, module) != nullptr;
}

Lookup Find(std::uint64_t title_id, std::string_view build_id, std::string_view module,
            std::span<const std::uint8_t> image) {
    auto& state = Cache();
    std::scoped_lock lock(state.mutex);
    const auto patch = Select(state, title_id, build_id, module);
    if (!patch) {
        return {};
    }

    Lookup result{true, patch->id, patch->version, {}};
    if (!patch->enabled) {
        LOG_WARNING(WebService, "[Online] NPLN patch {} withdrawn by signed catalog", patch->id);
        return result;
    }
    if (!CheckGuards(*patch, image)) {
        LOG_ERROR(WebService,
                  "[Online] NPLN patch {} rejected: original instructions do not match",
                  patch->id);
        return result;
    }

    result.ips = patch->ips;
    result.changes_required = !CheckPatchedGuards(*patch, image);
    return result;
}

bool VerifyApplied(std::uint64_t title_id, std::string_view build_id, std::string_view module,
                   std::span<const std::uint8_t> image) {
    auto& state = Cache();
    std::scoped_lock lock(state.mutex);
    const auto patch = Select(state, title_id, build_id, module);
    return patch && patch->enabled && CheckPatchedGuards(*patch, image);
}

} // namespace WebService::NplnPatchCatalog
