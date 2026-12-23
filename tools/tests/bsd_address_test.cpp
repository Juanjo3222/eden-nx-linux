// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <iostream>

#include "core/hle/service/sockets/bsd_address.h"

using namespace Service::Sockets;

int main() {
    int failures = 0;
    auto check = [&](bool ok, const char* label) {
        if (!ok) {
            std::cerr << "FAIL: " << label << '\n';
            ++failures;
        }
    };
    const std::vector<u8> ipv4{16, 2, 0x12, 0x34, 192, 0, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0};
    const auto [address4, error4] = DecodeGuestAddress(ipv4, Network::Domain::INET);
    check(error4 == Errno::SUCCESS && address4.portno == 0x1234 &&
              address4.ip == Network::IPv4Address{192, 0, 2, 1},
          "IPv4 wire decode");
    check(EncodeGuestAddress(address4) == ipv4, "IPv4 wire encode");

    const std::vector<u8> ipv6{28, 28, 0xab, 0xcd, 0x00, 0x01, 0x23, 0x45,
                               0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
                               0, 0, 0, 0, 0, 0, 0, 1, 0x78, 0x56, 0x34, 0x12};
    const auto [address6, error6] = DecodeGuestAddress(ipv6, Network::Domain::INET6);
    check(error6 == Errno::SUCCESS && address6.portno == 0xabcd &&
              address6.flowinfo == 0x12345 && address6.scope_id == 0x12345678 &&
              address6.ipv6[0] == 0x20 && address6.ipv6[15] == 1,
          "IPv6 wire decode and byte order");
    check(EncodeGuestAddress(address6) == ipv6, "IPv6 wire encode");
    check(!Network::IPv4FromAddress(address6), "native IPv6 not IPv4");
    check(DecodeGuestAddress(ipv6, Network::Domain::INET).second == Errno::AFNOSUPPORT,
          "IPv6 rejected for IPv4 socket");
    check(DecodeGuestAddress(ipv4, Network::Domain::INET6).second == Errno::AFNOSUPPORT,
          "IPv4 rejected for IPv6 socket");
    check(DecodeGuestAddress(std::span{ipv6}.first(27), Network::Domain::INET6).second ==
              Errno::INVAL,
          "truncated IPv6 rejected");
    check(DecodeGuestAddress(std::span{ipv4}.first(15), Network::Domain::INET).second ==
              Errno::INVAL,
          "truncated IPv4 rejected");
    auto malformed = ipv6;
    malformed[0] = 16;
    check(DecodeGuestAddress(malformed, Network::Domain::INET6).second == Errno::INVAL,
          "invalid declared sockaddr length rejected");
    malformed[1] = 99;
    check(DecodeGuestAddress(malformed, Network::Domain::INET6).second == Errno::AFNOSUPPORT,
          "unknown family rejected");

    Network::SockAddrIn mapped{};
    mapped.family = Network::Domain::INET6;
    mapped.portno = 65535;
    mapped.ipv6[10] = mapped.ipv6[11] = 0xff;
    const Network::IPv4Address expected{203, 0, 113, 2};
    Network::SetAddressIPv4(mapped, expected);
    check(Network::IPv4FromAddress(mapped) == expected, "IPv4-mapped address roundtrip");
    check(DecodeGuestAddress(EncodeGuestAddress(mapped), Network::Domain::INET6).first.ipv6 ==
              mapped.ipv6,
          "IPv4-mapped wire roundtrip");
    const std::array<u8, 2> unspecified{2, 0};
    check(DecodeGuestAddress(unspecified, Network::Domain::INET6, true).second == Errno::SUCCESS &&
              DecodeGuestAddress(unspecified, Network::Domain::INET6).second == Errno::AFNOSUPPORT,
          "AF_UNSPEC only allowed for explicit datagram disconnect");
    if (failures == 0) {
        std::cout << "BSD address tests passed\n";
    }
    return failures != 0;
}
