// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <span>
#include <string_view>
#include <vector>

#include "common/socket_types.h"

namespace Service::Sockets::DnsWire {

constexpr u32 AddrInfoMagic = 0xBEEFCAFE;
constexpr std::size_t AddrInfoHeaderSize = 24;
constexpr u8 IPv4Family = 2;
constexpr u8 IPv6Family = 28;
constexpr std::size_t IPv4AddressSize = 16;
constexpr std::size_t IPv6AddressSize = 28;

// Guest flag values use the BSD ABI, not the host's values.
// https://github.com/switchbrew/libnx/blob/master/nx/external/bsd/include/netdb.h
constexpr u32 Passive = 0x0001;
constexpr u32 CanonName = 0x0002;
constexpr u32 NumericHost = 0x0004;
constexpr u32 NumericService = 0x0008;
constexpr u32 All = 0x0100;
constexpr u32 V4MappedConfigured = 0x0200;
constexpr u32 AddrConfig = 0x0400;
constexpr u32 V4Mapped = 0x0800;
constexpr u32 KnownFlags = Passive | CanonName | NumericHost | NumericService | All |
                           V4MappedConfigured | AddrConfig | V4Mapped;

struct Hints {
    u32 flags{};
    u32 family{};
    u32 type{};
    u32 protocol{};
};

enum class HintsError { Success, Invalid, BadFlags };

constexpr u32 ReadBigEndian(std::span<const u8, 4> bytes) {
    return (u32{bytes[0]} << 24) | (u32{bytes[1]} << 16) |
           (u32{bytes[2]} << 8) | u32{bytes[3]};
}

inline HintsError ReadHints(std::span<const u8> input, Hints& hints) {
    hints = {};
    if (input.empty() || (input.size() >= 4 && ReadBigEndian(input.first<4>()) == 0)) {
        return HintsError::Success;
    }
    if (input.size() < AddrInfoHeaderSize || ReadBigEndian(input.first<4>()) != AddrInfoMagic) {
        return HintsError::Invalid;
    }
    hints.flags = ReadBigEndian(input.subspan<4, 4>());
    hints.family = ReadBigEndian(input.subspan<8, 4>());
    hints.type = ReadBigEndian(input.subspan<12, 4>());
    hints.protocol = ReadBigEndian(input.subspan<16, 4>());
    if ((hints.flags & ~KnownFlags) != 0) {
        return HintsError::BadFlags;
    }
    // AI_DEFAULT includes the BSD AI_V4MAPPED_CFG bit. It is normally reserved for
    // getipnodebyname, but accepting it avoids rejecting older clients that used this
    // combination while Eden ignored all hints. Only an INET6 query needs mapped results.
    if (hints.flags & V4MappedConfigured) {
        hints.flags &= ~V4MappedConfigured;
        if (hints.family == IPv6Family) {
            hints.flags |= V4Mapped;
        }
    }
    return HintsError::Success;
}

inline void AppendBigEndian(std::vector<u8>& data, u32 value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        data.push_back(static_cast<u8>(value >> shift));
    }
}

inline void AppendLittleEndian(std::vector<u8>& data, u32 value) {
    for (int shift = 0; shift <= 24; shift += 8) {
        data.push_back(static_cast<u8>(value >> shift));
    }
}

// libnx's resolver serializer recursively swaps scalar sockaddr fields. The IPv6
// address itself is copied as 16 bytes; its scope ID is host-order in sockaddr_in6,
// unlike port and flowinfo, so the DNS encoding stores the scope ID big-endian.
inline bool AppendAddressInfo(std::vector<u8>& data, u32 guest_type, u32 guest_protocol,
                              const Network::SockAddrIn& address, std::string_view canonical) {
    const bool ipv6 = address.family == Network::Domain::INET6;
    if (!ipv6 && address.family != Network::Domain::INET) {
        return false;
    }
    const u8 guest_family = ipv6 ? IPv6Family : IPv4Family;
    const u8 size = static_cast<u8>(ipv6 ? IPv6AddressSize : IPv4AddressSize);
    AppendBigEndian(data, AddrInfoMagic);
    AppendBigEndian(data, 0);
    AppendBigEndian(data, guest_family);
    AppendBigEndian(data, guest_type);
    AppendBigEndian(data, guest_protocol);
    AppendBigEndian(data, size);
    data.push_back(size);
    data.push_back(guest_family);
    data.push_back(static_cast<u8>(address.portno));
    data.push_back(static_cast<u8>(address.portno >> 8));
    if (ipv6) {
        AppendLittleEndian(data, address.flowinfo);
        data.insert(data.end(), address.ipv6.begin(), address.ipv6.end());
        AppendBigEndian(data, address.scope_id);
    } else {
        data.insert(data.end(), address.ip.rbegin(), address.ip.rend());
        data.resize(data.size() + 8, 0);
    }
    data.insert(data.end(), canonical.begin(), canonical.end());
    data.push_back(0);
    return true;
}

inline void MapIPv4Address(Network::AddrInfo& entry) {
    entry.family = Network::Domain::INET6;
    entry.addr.family = Network::Domain::INET6;
    entry.addr.ipv6.fill(0);
    entry.addr.ipv6[10] = 0xff;
    entry.addr.ipv6[11] = 0xff;
    std::copy(entry.addr.ip.begin(), entry.addr.ip.end(), entry.addr.ipv6.begin() + 12);
    entry.addr.ip = {};
}

} // namespace Service::Sockets::DnsWire
