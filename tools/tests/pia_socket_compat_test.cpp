// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/select.h>
#include <cerrno>
#include <unistd.h>
#endif

#include "core/hle/service/sockets/pia_socket_compat.h"
#include "core/internal_network/ipv4_ttl.h"

namespace {
using namespace Service::Sockets::PiaSocket;
using namespace Network::Detail;

enum class TestErrno { Success, Again, Invalid };

bool TestPartialReceive() {
    return MessageBatchResult(1, TestErrno::Again, TestErrno::Success) ==
               std::pair{1, TestErrno::Success} &&
           MessageBatchResult(2, TestErrno::Invalid, TestErrno::Success) ==
               std::pair{2, TestErrno::Success} &&
           MessageBatchResult(0, TestErrno::Again, TestErrno::Success) ==
               std::pair{-1, TestErrno::Again} &&
           MessageBatchResult(0, TestErrno::Success, TestErrno::Success) ==
               std::pair{0, TestErrno::Success};
}

bool TestStunMetadata() {
    std::array<std::uint8_t, 20> packet{0x00, 0x03, 0, 0, 0x21, 0x12, 0xa4, 0x42};
    auto parsed = ReadStunHeader(packet);
    if (!parsed || parsed->method != 3 || parsed->message_class != 0) {
        return false;
    }
    packet[0] = 0x01;
    packet[1] = 0x13;
    parsed = ReadStunHeader(packet);
    if (!parsed || parsed->method != 3 || parsed->message_class != 3) {
        return false;
    }
    packet[3] = 4; // truncated attributes
    if (ReadStunHeader(packet)) {
        return false;
    }
    packet[3] = 0;
    packet[5] = 0;
    return !ReadStunHeader(packet);
}

bool TestDiagnosticBudget() {
    DiagnosticBudget budget;
    for (unsigned i = 0; i < 32; ++i) {
        if (!budget.Take(DiagnosticKind::UdpSend) || !budget.Take(DiagnosticKind::UdpReceive)) {
            return false;
        }
    }
    if (budget.Take(DiagnosticKind::UdpSend) || budget.Take(DiagnosticKind::UdpReceive)) {
        return false;
    }
    for (unsigned i = 0; i < 16; ++i) {
        if (!budget.Take(DiagnosticKind::UdpError)) {
            return false;
        }
    }
    if (budget.Take(DiagnosticKind::UdpError) || !budget.Take(DiagnosticKind::Stun)) {
        return false;
    }
    budget = {};
    return budget.Take(DiagnosticKind::UdpSend) && budget.Take(DiagnosticKind::UdpReceive) &&
           budget.Take(DiagnosticKind::UdpError);
}

bool TestNativeUdpPeekAndPartialReceive() {
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
    constexpr auto invalid = INVALID_SOCKET;
#else
    constexpr int invalid = -1;
#endif
    auto sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    auto receiver = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    NativeOptionLength size = sizeof(address);
    constexpr char payload[] = {1, 2, 3, 4};
    char buffer[sizeof(payload)]{};
    bool ok = sender != invalid && receiver != invalid &&
              bind(receiver, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
              getsockname(receiver, reinterpret_cast<sockaddr*>(&address), &size) == 0;
#ifdef _WIN32
    u_long nonblocking = 1;
    ok = ok && ioctlsocket(receiver, FIONBIO, &nonblocking) == 0;
#else
    ok = ok && fcntl(receiver, F_SETFL, O_NONBLOCK) == 0;
#endif
    ok = ok && sendto(sender, payload, sizeof(payload), 0, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == sizeof(payload);
    fd_set readable;
    FD_ZERO(&readable);
    if (ok) FD_SET(receiver, &readable);
    timeval timeout{1, 0};
    ok = ok && select(static_cast<int>(receiver + 1), &readable, nullptr, nullptr, &timeout) == 1;
    ok = ok && recvfrom(receiver, buffer, sizeof(buffer), MSG_PEEK, nullptr, nullptr) == sizeof(payload) &&
         std::equal(std::begin(payload), std::end(payload), std::begin(buffer)) &&
         recvfrom(receiver, buffer, sizeof(buffer), 0, nullptr, nullptr) == sizeof(payload);
    const int next = ok ? recvfrom(receiver, buffer, sizeof(buffer), 0, nullptr, nullptr) : 0;
#ifdef _WIN32
    const bool would_block = next == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK;
    if (sender != invalid) closesocket(sender);
    if (receiver != invalid) closesocket(receiver);
    WSACleanup();
#else
    const bool would_block = next == -1 && (errno == EAGAIN || errno == EWOULDBLOCK);
    if (sender != invalid) close(sender);
    if (receiver != invalid) close(receiver);
#endif
    return ok && would_block && MessageBatchResult(1, TestErrno::Again, TestErrno::Success) ==
                                std::pair{1, TestErrno::Success};
}

bool TestNativeTtl() {
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        return false;
    }
#endif
    const auto fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#ifdef _WIN32
    const bool valid = fd != INVALID_SOCKET;
#else
    const bool valid = fd >= 0;
#endif
    std::uint32_t ttl = 0;
    bool ok = valid && !ValidIpv4Ttl(0) && !ValidIpv4Ttl(256) && ValidIpv4Ttl(1) &&
              ValidIpv4Ttl(255) && SetNativeIpv4Ttl(fd, 0) == TtlResult::Invalid &&
              SetNativeIpv4Ttl(fd, 256) == TtlResult::Invalid;
    for (auto expected : {1u, 47u, 255u}) {
        ok = ok && SetNativeIpv4Ttl(fd, expected) == TtlResult::Success &&
             GetNativeIpv4Ttl(fd, ttl) == TtlResult::Success && ttl == expected;
    }
#ifdef _WIN32
    if (valid) closesocket(fd);
    WSACleanup();
#else
    if (valid) close(fd);
#endif
    return ok;
}
} // namespace

int main() {
    if (!TestPartialReceive() || !TestStunMetadata() || !TestDiagnosticBudget() || !TestNativeTtl() || !TestNativeUdpPeekAndPartialReceive()) {
        std::cerr << "PIA socket compatibility regression failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "PIA socket compatibility tests passed\n";
    return EXIT_SUCCESS;
}
