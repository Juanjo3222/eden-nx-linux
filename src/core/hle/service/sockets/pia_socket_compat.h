// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace Service::Sockets::PiaSocket {

// Separate buckets prevent a busy sender, receiver, or STUN burst from consuming
// every diagnostic slot. The caller resets the budget on its fixed time window.
enum class DiagnosticKind { Control, Stun, Batch, UdpSend, UdpReceive, UdpError };

struct DiagnosticBudget {
    std::array<unsigned, 6> counts{};
    constexpr bool Take(DiagnosticKind kind) {
        constexpr std::array<unsigned, 6> limits{64, 256, 64, 32, 32, 16};
        const auto index = static_cast<std::size_t>(kind);
        if (counts[index] >= limits[index]) {
            return false;
        }
        ++counts[index];
        return true;
    }
};

inline constexpr std::uint32_t GuestIpLevel = 0;
inline constexpr std::uint32_t GuestIpTtlOption = 4; // BSD IP_TTL, not the host's option value.

// sendmmsg/recvmmsg return the completed count, not a subsequent error, once any message
// has been received. Otherwise the guest discards the successful messages.
template <typename Error>
constexpr std::pair<std::int32_t, Error> MessageBatchResult(std::int32_t processed,
                                                            Error last_error, Error success) {
    return processed > 0 || last_error == success
               ? std::pair{processed, success}
               : std::pair{std::int32_t{-1}, last_error};
}

struct StunHeader {
    std::uint16_t method;
    std::uint8_t message_class;
};

// Only public protocol metadata. Never read transaction IDs or attributes.
inline std::optional<StunHeader> ReadStunHeader(std::span<const std::uint8_t> data) {
    if (data.size() < 20 || (data[0] & 0xc0) != 0 || data[4] != 0x21 || data[5] != 0x12 ||
        data[6] != 0xa4 || data[7] != 0x42) {
        return std::nullopt;
    }
    const auto type = static_cast<std::uint16_t>((data[0] << 8) | data[1]);
    const auto length = static_cast<std::uint16_t>((data[2] << 8) | data[3]);
    if ((length & 3) != 0 || length > data.size() - 20) {
        return std::nullopt;
    }
    return StunHeader{static_cast<std::uint16_t>((type & 0xf) | ((type & 0xe0) >> 1) |
                                                ((type & 0x3e00) >> 2)),
                      static_cast<std::uint8_t>(((type & 0x10) >> 4) | ((type & 0x100) >> 7))};
}

} // namespace Service::Sockets::PiaSocket
