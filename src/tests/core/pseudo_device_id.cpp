// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

#include <openssl/evp.h>

#include "core/hle/service/am/pseudo_device_id.h"

namespace {

namespace fs = std::filesystem;
using Service::AM::DerivePseudoDeviceId;
using Service::AM::GetPseudoDeviceIdentity;
using Service::AM::PseudoDeviceSeed;

constexpr std::uint64_t Title = 0x0100c2500fc20000;
constexpr std::uint64_t NacpSeed = 0x123456789abcdef0;
constexpr PseudoDeviceSeed Seed{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
constexpr PseudoDeviceSeed Expected{0x7e, 0xc5, 0x9e, 0x19, 0x17, 0x57, 0x83, 0xae,
                                    0xb7, 0xbd, 0x3c, 0x08, 0x53, 0x19, 0x2b, 0x20};
constexpr std::size_t SeedRecordSize = 52;

bool Check(bool condition, const char* description) {
    if (!condition) {
        std::cerr << description << '\n';
    }
    return condition;
}

void WriteSeed(const fs::path& path, const PseudoDeviceSeed& seed) {
    std::array<std::uint8_t, SeedRecordSize> record{'E', 'P', 'D', 1};
    std::copy(seed.begin(), seed.end(), record.begin() + 4);
    unsigned int digest_size = 0;
    EVP_Digest(record.data(), 20, record.data() + 20, &digest_size, EVP_sha256(), nullptr);
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(record.data()), static_cast<std::streamsize>(record.size()));
}

struct Fixture {
    fs::path directory;

    ~Fixture() {
        std::error_code error;
        for (const char* file : {"known", "first", "second", "race", "zero", "short", "tampered", "blocked"}) {
            fs::remove(directory / file, error);
        }
        fs::remove(directory, error);
    }
};

bool TestDerivation() {
    auto other = Seed;
    other[0] = 42;
    return Check(DerivePseudoDeviceId(Seed, Title, NacpSeed) == Expected,
                 "HMAC test vector or UUID version/variant mismatch") &&
           Check(DerivePseudoDeviceId(other, Title, NacpSeed) != Expected,
                 "Different installations must derive different UUIDs") &&
           Check(DerivePseudoDeviceId(Seed, Title + 1, NacpSeed) != Expected,
                 "Different titles must derive different UUIDs") &&
           Check(DerivePseudoDeviceId(Seed, Title, NacpSeed + 1) != Expected,
                 "Different NACP seeds must derive different UUIDs") &&
           Check(!DerivePseudoDeviceId({}, Title, NacpSeed), "Reject a shared zero seed");
}

bool TestPersistence(const fs::path& directory) {
    WriteSeed(directory / "known", Seed);
    const auto known = GetPseudoDeviceIdentity(directory / "known", Title, NacpSeed);
    if (!Check(known && !known->seed_created && known->uuid == Expected &&
                   known->fingerprint == "843b60238d43",
               "Known persisted seed or privacy-safe fingerprint mismatch")) {
        return false;
    }

    const auto first = GetPseudoDeviceIdentity(directory / "first", Title, NacpSeed);
    const auto repeated = GetPseudoDeviceIdentity(directory / "first", Title, NacpSeed);
    const auto second = GetPseudoDeviceIdentity(directory / "second", Title, NacpSeed);
    if (!Check(first && repeated && second, "Must generate/read both private seed files")) {
        return false;
    }

    if (!Check(first->seed_created && !repeated->seed_created && second->seed_created &&
                   first->uuid == repeated->uuid && first->fingerprint == repeated->fingerprint &&
                   first->uuid != second->uuid && first->fingerprint != second->fingerprint &&
                   fs::file_size(directory / "first") == SeedRecordSize,
               "Installation identity must persist across reads and differ between installations")) {
        return false;
    }

    const auto updated_title = GetPseudoDeviceIdentity(directory / "first", Title + 1, NacpSeed);
    if (!Check(updated_title && !updated_title->seed_created && updated_title->uuid != first->uuid,
               "Changing title must derive a different UUID without replacing the installation seed")) {
        return false;
    }

    std::optional<Service::AM::PseudoDeviceIdentity> concurrent_first;
    std::optional<Service::AM::PseudoDeviceIdentity> concurrent_second;
    std::thread a([&] { concurrent_first = GetPseudoDeviceIdentity(directory / "race", Title, NacpSeed); });
    std::thread b([&] { concurrent_second = GetPseudoDeviceIdentity(directory / "race", Title, NacpSeed); });
    a.join();
    b.join();
    return Check(concurrent_first && concurrent_second &&
                     concurrent_first->uuid == concurrent_second->uuid &&
                     concurrent_first->seed_created != concurrent_second->seed_created,
                 "Concurrent callers must share the same persisted seed without overwriting it");
}

bool TestInvalidStorage(const fs::path& directory) {
    WriteSeed(directory / "zero", {});
    WriteSeed(directory / "tampered", Seed);
    {
        std::fstream tampered(directory / "tampered", std::ios::binary | std::ios::in | std::ios::out);
        tampered.seekp(4);
        tampered.put('x');
    }
    {
        std::ofstream short_seed(directory / "short", std::ios::binary);
        short_seed << "invalid";
    }
    {
        std::ofstream blocked(directory / "blocked", std::ios::binary);
        blocked << "not-a-directory";
    }

    return Check(!GetPseudoDeviceIdentity(directory / "zero", Title, NacpSeed) &&
                     fs::file_size(directory / "zero") == SeedRecordSize,
                 "Do not use or overwrite a corrupt zero seed") &&
           Check(!GetPseudoDeviceIdentity(directory / "short", Title, NacpSeed) &&
                     fs::file_size(directory / "short") == 7,
                 "Do not use or overwrite an invalid length seed") &&
           Check(!GetPseudoDeviceIdentity(directory / "tampered", Title, NacpSeed) &&
                     fs::file_size(directory / "tampered") == SeedRecordSize,
                 "Reject a same-length seed corrupted after creation") &&
           Check(!GetPseudoDeviceIdentity(directory / "blocked" / "seed", Title, NacpSeed),
                 "Do not return a UUID if a new private seed cannot be persisted");
}

} // namespace

int main() {
    const auto directory = fs::temp_directory_path() /
                           ("eden-pseudo-id-test-" + std::to_string(std::random_device{}()));
    std::error_code error;
    if (!fs::create_directory(directory, error) || error) {
        std::cerr << "Could not create an isolated pseudo-device test directory\n";
        return 1;
    }
    const Fixture cleanup{directory};

    if (!TestDerivation() || !TestPersistence(directory) || !TestInvalidStorage(directory)) {
        return 1;
    }
    std::cout << "Pseudo-device identity tests passed\n";
    return 0;
}
