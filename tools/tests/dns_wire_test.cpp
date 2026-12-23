// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <iostream>
#include <vector>

#include "core/hle/service/sockets/dns_wire.h"

namespace {
using namespace Service::Sockets::DnsWire;

bool IPv4Fixture() {
    const Network::SockAddrIn addr{Network::Domain::INET, {192, 0, 2, 7}, 443};
    std::vector<u8> bytes;
    const std::vector<u8> expected{
        0xbe,0xef,0xca,0xfe, 0,0,0,0, 0,0,0,2, 0,0,0,1,
        0,0,0,6, 0,0,0,16, 16,2,0xbb,0x01, 7,2,0,192,
        0,0,0,0,0,0,0,0, 'x',0};
    return AppendAddressInfo(bytes, 1, 6, addr, "x") && bytes == expected;
}

bool IPv6Fixture() {
    Network::SockAddrIn addr{};
    addr.family = Network::Domain::INET6;
    addr.portno = 443;
    addr.ipv6 = {0x20,0x01,0x0d,0xb8,0,0,0,0,0,0,0,0,0,0,0,1};
    addr.flowinfo = 0x12345;
    addr.scope_id = 7;
    std::vector<u8> bytes;
    const std::vector<u8> expected{
        0xbe,0xef,0xca,0xfe, 0,0,0,0, 0,0,0,28, 0,0,0,2,
        0,0,0,17, 0,0,0,28, 28,28,0xbb,0x01, 0x45,0x23,0x01,0,
        0x20,0x01,0x0d,0xb8,0,0,0,0,0,0,0,0,0,0,0,1,
        0,0,0,7, 'x',0};
    return AppendAddressInfo(bytes, 2, 17, addr, "x") && bytes == expected;
}

bool HintsFixture() {
    std::vector<u8> input{
        0xbe,0xef,0xca,0xfe, 0,0,0x08,0x04, 0,0,0,28, 0,0,0,1,
        0,0,0,6, 0,0,0,0, 0,0,0,0, 0,0,0,0,0};
    Hints hints{};
    if (ReadHints(input, hints) != HintsError::Success ||
        hints.flags != (V4Mapped | NumericHost) || hints.family != IPv6Family ||
        hints.type != 1 || hints.protocol != 6) {
        return false;
    }
    input[6] = 0x06;
    input[7] = 0x00;
    if (ReadHints(input, hints) != HintsError::Success ||
        hints.flags != (V4Mapped | AddrConfig)) {
        return false;
    }
    input[11] = 0; // AF_UNSPEC with AI_DEFAULT should not request mapped-only IPv6.
    if (ReadHints(input, hints) != HintsError::Success || hints.flags != AddrConfig) {
        return false;
    }
    input[7] = 0x80;
    if (ReadHints(input, hints) != HintsError::BadFlags ||
        ReadHints(std::span<const u8>{input}.first(12), hints) != HintsError::Invalid) {
        return false;
    }
    const std::vector<u8> sentinel{0,0,0,0};
    const std::vector<u8> zero_header{
        0xbe,0xef,0xca,0xfe, 0,0,0,0, 0,0,0,0, 0,0,0,0,
        0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,0};
    const auto is_empty = [&] {
        return hints.family == 0 && hints.type == 0 && hints.protocol == 0 && hints.flags == 0;
    };
    return ReadHints(zero_header, hints) == HintsError::Success && is_empty() &&
           ReadHints(sentinel, hints) == HintsError::Success && is_empty() &&
           ReadHints({}, hints) == HintsError::Success && is_empty();
}

bool MappedFixture() {
    Network::AddrInfo entry{};
    entry.family = Network::Domain::INET;
    entry.addr = {Network::Domain::INET, {192,0,2,7}, 443};
    MapIPv4Address(entry);
    return entry.family == Network::Domain::INET6 &&
           entry.addr.family == Network::Domain::INET6 && entry.addr.portno == 443 &&
           entry.addr.ipv6 == std::array<u8,16>{0,0,0,0,0,0,0,0,0,0,0xff,0xff,192,0,2,7} &&
           entry.addr.ip == std::array<u8,4>{};
}
} // namespace

int main() {
    if (!IPv4Fixture() || !IPv6Fixture() || !HintsFixture() || !MappedFixture()) {
        std::cerr << "DNS wire compatibility failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "DNS wire compatibility passed\n";
    return EXIT_SUCCESS;
}
