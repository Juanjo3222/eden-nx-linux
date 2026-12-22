// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace Service::AM {

using PseudoDeviceSeed = std::array<std::uint8_t, 16>;

struct PseudoDeviceIdentity {
    std::array<std::uint8_t, 16> uuid;
    std::string fingerprint;
    bool seed_created;
};

// The private installation seed is distinct from linked account/profile IDs.
// Returning no value must be treated as an IPC error, not a shared fallback ID.
std::optional<PseudoDeviceIdentity> GetPseudoDeviceIdentity(const std::filesystem::path& seed_path,
                                                           std::uint64_t program_id,
                                                           std::uint64_t nacp_seed);

std::optional<std::array<std::uint8_t, 16>> DerivePseudoDeviceId(const PseudoDeviceSeed& seed,
                                                                std::uint64_t program_id,
                                                                std::uint64_t nacp_seed);

} // namespace Service::AM
