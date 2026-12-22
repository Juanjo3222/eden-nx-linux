// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <fstream>
#include <mutex>
#include <span>
#include <string_view>
#include <system_error>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "core/hle/service/am/pseudo_device_id.h"

namespace Service::AM {
namespace {

namespace fs = std::filesystem;

struct StoredSeed {
    PseudoDeviceSeed bytes;
    bool created;
};

constexpr std::array<std::uint8_t, 4> SeedRecordVersion{'E', 'P', 'D', 1};
constexpr std::size_t SeedRecordBodySize = SeedRecordVersion.size() + PseudoDeviceSeed{}.size();
using SeedRecord = std::array<std::uint8_t, SeedRecordBodySize + 32>;

bool IsValidSeed(const PseudoDeviceSeed& seed) {
    return std::any_of(seed.begin(), seed.end(), [](std::uint8_t value) { return value != 0; });
}

std::optional<SeedRecord> EncodeSeedRecord(const PseudoDeviceSeed& seed) {
    SeedRecord record{};
    std::copy(SeedRecordVersion.begin(), SeedRecordVersion.end(), record.begin());
    std::copy(seed.begin(), seed.end(), record.begin() + SeedRecordVersion.size());
    unsigned int digest_size = 0;
    if (EVP_Digest(record.data(), SeedRecordBodySize, record.data() + SeedRecordBodySize,
                   &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != 32) {
        return std::nullopt;
    }
    return record;
}

std::optional<PseudoDeviceSeed> ReadSeed(const fs::path& path) {
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(path, error)) || error) {
        return std::nullopt;
    }

    SeedRecord record{};
    std::ifstream stream(path, std::ios::binary);
    if (!stream.read(reinterpret_cast<char*>(record.data()), static_cast<std::streamsize>(record.size())) ||
        stream.peek() != std::char_traits<char>::eof() || stream.bad()) {
        return std::nullopt;
    }

    PseudoDeviceSeed seed{};
    std::copy_n(record.begin() + SeedRecordVersion.size(), seed.size(), seed.begin());
    if (!IsValidSeed(seed) || EncodeSeedRecord(seed) != record) {
        return std::nullopt;
    }

    return seed;
}

std::string Hex(std::span<const std::uint8_t> bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string hex;
    hex.reserve(bytes.size() * 2);
    for (std::uint8_t byte : bytes) {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 0x0f]);
    }
    return hex;
}

// Publish a complete seed atomically and never replace a seed another emulator
// process has already created. Windows portable installs may use exFAT/FAT.
bool PublishSeed(const fs::path& temporary, const fs::path& path) {
#ifdef _WIN32
    return MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code error;
    fs::create_hard_link(temporary, path, error);
    return !error;
#endif
}

struct TemporarySeedDirectory {
    fs::path directory;

    ~TemporarySeedDirectory() {
        std::error_code error;
        fs::remove(directory / "seed", error);
        fs::remove(directory, error);
    }
};

std::optional<StoredSeed> LoadOrCreateSeed(const fs::path& path) {
    static std::mutex mutex;
    std::lock_guard lock(mutex);

    if (const auto existing = ReadSeed(path)) {
        return StoredSeed{*existing, false};
    }

    // A malformed, unreadable or non-regular entry must not be regenerated.
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    if (!error && fs::is_regular_file(status)) {
        // Another process may have published the file after our first read.
        if (const auto existing = ReadSeed(path)) {
            return StoredSeed{*existing, false};
        }
        return std::nullopt;
    }
    if (status.type() != fs::file_type::not_found ||
        (error && error != std::errc::no_such_file_or_directory)) {
        return std::nullopt;
    }

    PseudoDeviceSeed seed{};
    std::array<std::uint8_t, 16> nonce{};
    if (RAND_bytes(seed.data(), static_cast<int>(seed.size())) != 1 || !IsValidSeed(seed) ||
        RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) {
        return std::nullopt;
    }
    const auto record = EncodeSeedRecord(seed);
    if (!record) {
        return std::nullopt;
    }

    error.clear();
    fs::create_directories(path.parent_path(), error);
    if (error) {
        return std::nullopt;
    }

    auto temporary_directory = path;
    temporary_directory += ".tmp-" + Hex(nonce);
    if (!fs::create_directory(temporary_directory, error) || error) {
        return std::nullopt;
    }
    const TemporarySeedDirectory cleanup{temporary_directory};

#ifndef _WIN32
    fs::permissions(temporary_directory, fs::perms::owner_all, fs::perm_options::replace, error);
    if (error) {
        return std::nullopt;
    }
#endif

    const auto temporary_seed = temporary_directory / "seed";
    {
        std::ofstream stream(temporary_seed, std::ios::binary);
        if (!stream) {
            return std::nullopt;
        }
#ifndef _WIN32
        fs::permissions(temporary_seed, fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace, error);
        if (error) {
            return std::nullopt;
        }
#endif
        stream.write(reinterpret_cast<const char*>(record->data()),
                     static_cast<std::streamsize>(record->size()));
        stream.close();
        if (!stream) {
            return std::nullopt;
        }
    }

    const bool created = PublishSeed(temporary_seed, path);
    // Return only a validated persisted value, including in a concurrent race.
    if (const auto persisted = ReadSeed(path)) {
        return StoredSeed{*persisted, created};
    }
    return std::nullopt;
}

} // namespace

std::optional<std::array<std::uint8_t, 16>> DerivePseudoDeviceId(const PseudoDeviceSeed& seed,
                                                                std::uint64_t program_id,
                                                                std::uint64_t nacp_seed) {
    if (!IsValidSeed(seed)) {
        return std::nullopt;
    }

    constexpr std::string_view domain = "eden.pia-pseudo-device.v1";
    std::array<std::uint8_t, domain.size() + 16> input{};
    std::copy(domain.begin(), domain.end(), input.begin());
    for (std::size_t i = 0; i < 8; ++i) {
        input[domain.size() + i] = static_cast<std::uint8_t>(program_id >> (8 * i));
        input[domain.size() + 8 + i] = static_cast<std::uint8_t>(nacp_seed >> (8 * i));
    }

    std::array<std::uint8_t, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (HMAC(EVP_sha256(), seed.data(), static_cast<int>(seed.size()), input.data(), input.size(),
             digest.data(), &digest_size) == nullptr || digest_size != 32) {
        return std::nullopt;
    }

    std::array<std::uint8_t, 16> uuid{};
    std::copy_n(digest.begin(), uuid.size(), uuid.begin());
    // RFC 9562 version 8: application-defined, deterministic SHA-256 UUID.
    uuid[6] = (uuid[6] & 0x0f) | 0x80;
    uuid[8] = (uuid[8] & 0x3f) | 0x80;
    return uuid;
}

std::optional<PseudoDeviceIdentity> GetPseudoDeviceIdentity(const fs::path& seed_path,
                                                           std::uint64_t program_id,
                                                           std::uint64_t nacp_seed) {
    const auto seed = LoadOrCreateSeed(seed_path);
    if (!seed) {
        return std::nullopt;
    }

    const auto uuid = DerivePseudoDeviceId(seed->bytes, program_id, nacp_seed);
    if (!uuid) {
        return std::nullopt;
    }

    std::array<std::uint8_t, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (EVP_Digest(uuid->data(), uuid->size(), digest.data(), &digest_size, EVP_sha256(), nullptr) !=
            1 ||
        digest_size != 32) {
        return std::nullopt;
    }

    return PseudoDeviceIdentity{*uuid, Hex(std::span{digest}.first<6>()), seed->created};
}

} // namespace Service::AM
