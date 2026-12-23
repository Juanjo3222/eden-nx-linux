// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <span>
#include <utility>
#include <vector>

#include "common/socket_types.h"
#include "core/hle/service/sockets/sockets.h"

namespace Service::Sockets {

// nn::socket uses BSD sockaddr layouts with a length byte and family byte,
// independent of the host's sockaddr ABI. Port and flow info are network order;
// scope_id is a native guest u32 (little endian).
constexpr size_t GuestIPv4AddressSize = 16;
constexpr size_t GuestIPv6AddressSize = 28;

inline u32 ReadAddressU32(std::span<const u8> bytes, bool big_endian) {
    u32 value = 0;
    for (size_t i = 0; i < 4; ++i) {
        value |= u32{bytes[i]} << (8 * (big_endian ? 3 - i : i));
    }
    return value;
}

inline void WriteAddressU32(std::span<u8> bytes, u32 value, bool big_endian) {
    for (size_t i = 0; i < 4; ++i) {
        bytes[i] = static_cast<u8>(value >> (8 * (big_endian ? 3 - i : i)));
    }
}

inline std::pair<Network::SockAddrIn, Errno> DecodeGuestAddress(
    std::span<const u8> bytes, Network::Domain socket_family, bool allow_unspecified = false) {
    Network::SockAddrIn address{};
    if (bytes.size() < 2) {
        return {address, Errno::INVAL};
    }
    const auto family = static_cast<Domain>(bytes[1]);
    if (family == Domain::Unspecified && allow_unspecified) {
        address.family = Network::Domain::Unspecified;
        return {address, Errno::SUCCESS};
    }
    const bool ipv6 = family == Domain::INET6;
    if (family != Domain::INET && !ipv6) {
        return {address, Errno::AFNOSUPPORT};
    }
    address.family = ipv6 ? Network::Domain::INET6 : Network::Domain::INET;
    if (socket_family != address.family) {
        return {address, Errno::AFNOSUPPORT};
    }
    const auto required = ipv6 ? GuestIPv6AddressSize : GuestIPv4AddressSize;
    // Zero sa_len is used by some SDK callers; the IPC span still controls all
    // reads. Nonzero lengths must not advertise truncated sockaddr data.
    if (bytes.size() < required ||
        (bytes[0] != 0 && (bytes[0] < required || bytes[0] > bytes.size()))) {
        return {address, Errno::INVAL};
    }
    address.portno = static_cast<u16>((u16{bytes[2]} << 8) | bytes[3]);
    if (ipv6) {
        address.flowinfo = ReadAddressU32(bytes.subspan(4, 4), true);
        std::copy_n(bytes.begin() + 8, address.ipv6.size(), address.ipv6.begin());
        address.scope_id = ReadAddressU32(bytes.subspan(24, 4), false);
    } else {
        std::copy_n(bytes.begin() + 4, address.ip.size(), address.ip.begin());
    }
    return {address, Errno::SUCCESS};
}

inline std::vector<u8> EncodeGuestAddress(const Network::SockAddrIn& address) {
    const bool ipv6 = address.family == Network::Domain::INET6;
    if (!ipv6 && address.family != Network::Domain::INET) {
        return {};
    }
    std::vector<u8> bytes(ipv6 ? GuestIPv6AddressSize : GuestIPv4AddressSize);
    bytes[0] = static_cast<u8>(bytes.size());
    bytes[1] = static_cast<u8>(ipv6 ? Domain::INET6 : Domain::INET);
    bytes[2] = static_cast<u8>(address.portno >> 8);
    bytes[3] = static_cast<u8>(address.portno);
    if (ipv6) {
        WriteAddressU32(std::span{bytes}.subspan(4, 4), address.flowinfo, true);
        std::copy(address.ipv6.begin(), address.ipv6.end(), bytes.begin() + 8);
        WriteAddressU32(std::span{bytes}.subspan(24, 4), address.scope_id, false);
    } else {
        std::copy(address.ip.begin(), address.ip.end(), bytes.begin() + 4);
    }
    return bytes;
}

} // namespace Service::Sockets
