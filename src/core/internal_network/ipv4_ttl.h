// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace Network::Detail {

constexpr bool ValidIpv4Ttl(std::uint32_t ttl) {
    return ttl >= 1 && ttl <= 255;
}

#ifdef _WIN32
using NativeIpv4Socket = SOCKET;
using NativeOptionLength = int;
#else
using NativeIpv4Socket = int;
using NativeOptionLength = socklen_t;
#endif

enum class TtlResult { Success, Invalid, SocketError };

inline TtlResult SetNativeIpv4Ttl(NativeIpv4Socket socket, std::uint32_t ttl) {
    if (!ValidIpv4Ttl(ttl)) {
        return TtlResult::Invalid;
    }
    const int value = static_cast<int>(ttl);
    // The guest's BSD option number is not portable: use the host IP_TTL constant.
    return setsockopt(socket, IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&value),
                      sizeof(value)) == 0 ? TtlResult::Success : TtlResult::SocketError;
}

inline TtlResult GetNativeIpv4Ttl(NativeIpv4Socket socket, std::uint32_t& ttl) {
    int value = 0;
    NativeOptionLength size = sizeof(value);
    if (getsockopt(socket, IPPROTO_IP, IP_TTL, reinterpret_cast<char*>(&value), &size) != 0) {
        return TtlResult::SocketError;
    }
    if (size != sizeof(value) || !ValidIpv4Ttl(static_cast<std::uint32_t>(value))) {
        return TtlResult::Invalid;
    }
    ttl = static_cast<std::uint32_t>(value);
    return TtlResult::Success;
}

} // namespace Network::Detail
