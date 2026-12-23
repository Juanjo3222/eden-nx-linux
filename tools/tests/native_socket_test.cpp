// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <string_view>
#include <utility>
#include <vector>

#include "common/expected.h"
#include "core/internal_network/network.h"
#include "core/internal_network/sockets.h"

namespace {
using namespace Network;

void Check(bool condition, std::string_view step) {
    if (!condition) {
        std::cerr << "FAIL: " << step << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void CheckSuccess(Errno error, std::string_view step) {
    if (error != Errno::SUCCESS) {
        std::cerr << "FAIL: " << step << " (network errno " << static_cast<int>(error) << ")\n";
        std::exit(EXIT_FAILURE);
    }
}

SockAddrIn Loopback(Domain family) {
    SockAddrIn result{};
    result.family = family;
    if (family == Domain::INET) {
        result.ip = {127, 0, 0, 1};
    } else {
        result.ipv6[15] = 1;
    }
    return result;
}

bool SameAddress(const SockAddrIn& left, const SockAddrIn& right) {
    return left.family == right.family &&
           (left.family == Domain::INET ? left.ip == right.ip : left.ipv6 == right.ipv6) &&
           left.portno == right.portno && left.scope_id == right.scope_id;
}

SockAddrIn BoundAddress(SocketBase& socket) {
    const auto [address, error] = socket.GetSockName();
    CheckSuccess(error, "getsockname");
    Check(address.portno != 0, "assigned ephemeral port");
    return address;
}

void TestUdp(Domain family) {
    Socket sender, receiver;
    CheckSuccess(sender.Initialize(family, Type::DGRAM, Protocol::Unspecified), "UDP sender");
    CheckSuccess(receiver.Initialize(family, Type::DGRAM, Protocol::UDP), "UDP receiver");
    if (family == Domain::INET6) {
        // Linux sets IPV6_V6ONLY on a specific native IPv6 bind; Windows does not.
        // Check the configured default before bind, and test actual dual-stack traffic
        // separately with a wildcard bind in TestMapped.
        Check(receiver.GetIpv6Only() == std::pair{false, Errno::SUCCESS}, "dual stack default");
    }
    CheckSuccess(sender.Bind(Loopback(family)), "bind UDP sender");
    CheckSuccess(receiver.Bind(Loopback(family)), "bind UDP receiver");
    const auto sender_address = BoundAddress(sender);
    const auto receiver_address = BoundAddress(receiver);
    if (family == Domain::INET) {
        Check(sender.SetIpTtl(0) == Errno::INVAL, "invalid TTL");
        CheckSuccess(sender.SetIpTtl(47), "set IPv4 TTL");
        Check(sender.GetIpTtl() == std::pair{u32{47}, Errno::SUCCESS}, "get IPv4 TTL");
    } else {
        CheckSuccess(sender.SetIpv6UnicastHops(47), "set IPv6 hop limit");
        Check(sender.GetIpv6UnicastHops() == std::pair{s32{47}, Errno::SUCCESS}, "get IPv6 hops");
        Check(sender.SetIpv6UnicastHops(256) == Errno::INVAL, "invalid IPv6 hops");
    }
    CheckSuccess(receiver.SetRcvTimeo(1000), "receive timeout");
    const std::array<u8, 4> payload{1, 2, 3, 4};
    Check(sender.SendTo(0, payload, &receiver_address) == std::pair{s32{4}, Errno::SUCCESS},
          "sendto");
    std::vector<PollFD> pollfds{{&receiver, PollEvents::In, {}}};
    const auto [ready, poll_error] = Poll(pollfds, 1000);
    CheckSuccess(poll_error, "poll UDP");
    Check(ready == 1 && True(pollfds[0].revents & PollEvents::In), "UDP readable");
    std::array<u8, 4> received{};
    SockAddrIn from{};
    Check(receiver.RecvFrom(FLAG_MSG_PEEK, received, &from) == std::pair{s32{4}, Errno::SUCCESS},
          "recvfrom peek");
    Check(received == payload && SameAddress(from, sender_address), "peek endpoint and payload");
    Check(receiver.RecvFrom(0, received, &from) == std::pair{s32{4}, Errno::SUCCESS}, "recvfrom");
    Check(received == payload && SameAddress(from, sender_address), "source endpoint and payload");
    CheckSuccess(receiver.SetNonBlock(true), "UDP nonblocking");
    Check(receiver.RecvFrom(0, received, &from).second == Errno::AGAIN, "empty nonblocking UDP");
    CheckSuccess(receiver.SetNonBlock(false), "restore blocking UDP");
    const auto wrong_family = Loopback(family == Domain::INET ? Domain::INET6 : Domain::INET);
    Check(sender.Connect(wrong_family) == Errno::AFNOSUPPORT, "connect rejects wrong family");
    Check(sender.SendTo(0, payload, &wrong_family).second == Errno::AFNOSUPPORT,
          "sendto rejects wrong family");
    Check(sender.Bind(wrong_family) == Errno::AFNOSUPPORT, "bind rejects wrong family");
    CheckSuccess(sender.Connect(receiver_address), "UDP connect");
    const auto [peer, peer_error] = sender.GetPeerName();
    CheckSuccess(peer_error, "UDP getpeername");
    Check(SameAddress(peer, receiver_address), "UDP peer endpoint");
    Check(sender.Send(payload, 0) == std::pair{s32{4}, Errno::SUCCESS}, "connected UDP send");
    Check(receiver.RecvFrom(0, received, &from) == std::pair{s32{4}, Errno::SUCCESS},
          "connected UDP receive");
    CheckSuccess(sender.Connect({Domain::Unspecified, {}, 0}), "UDP disconnect AF_UNSPEC");
    Check(sender.GetPeerName().second == Errno::NOTCONN, "UDP disconnected peer");
}

void TestTcp(Domain family) {
    Socket listener, client;
    CheckSuccess(listener.Initialize(family, Type::STREAM, Protocol::TCP), "TCP listener");
    if (family == Domain::INET6) {
        CheckSuccess(listener.SetIpv6Only(true), "set IPv6 only");
        Check(listener.GetIpv6Only() == std::pair{true, Errno::SUCCESS}, "get IPv6 only");
    }
    CheckSuccess(listener.Bind(Loopback(family)), "TCP bind");
    CheckSuccess(listener.Listen(4), "TCP listen");
    const auto listener_address = BoundAddress(listener);
    CheckSuccess(client.Initialize(family, Type::STREAM, Protocol::Unspecified), "TCP client");
    CheckSuccess(client.Connect(listener_address), "TCP connect");
    auto [accepted, error] = listener.Accept();
    CheckSuccess(error, "TCP accept");
    Check(accepted.socket != nullptr, "accepted descriptor");
    const auto client_address = BoundAddress(client);
    Check(SameAddress(accepted.sockaddr_in, client_address), "accept source family and bytes");
    const auto [peer, peer_error] = accepted.socket->GetPeerName();
    CheckSuccess(peer_error, "TCP peer name");
    Check(SameAddress(peer, client_address), "TCP peer endpoint");
    Check(SameAddress(BoundAddress(*accepted.socket), listener_address), "accepted local endpoint");
    CheckSuccess(accepted.socket->SetRcvTimeo(1000), "TCP receive timeout");
    const std::array<u8, 4> payload{5, 6, 7, 8};
    Check(client.Send(payload, 0) == std::pair{s32{4}, Errno::SUCCESS}, "TCP send");
    std::array<u8, 4> received{};
    size_t offset = 0;
    while (offset < received.size()) {
        const auto [count, read_error] = accepted.socket->Recv(0, std::span{received}.subspan(offset));
        CheckSuccess(read_error, "TCP receive");
        Check(count > 0, "TCP receive data");
        offset += static_cast<size_t>(count);
    }
    Check(payload == received, "TCP payload");
}

void TestMapped() {
    Socket ipv4, dual;
    CheckSuccess(ipv4.Initialize(Domain::INET, Type::DGRAM, Protocol::UDP), "mapped IPv4 socket");
    CheckSuccess(dual.Initialize(Domain::INET6, Type::DGRAM, Protocol::UDP), "mapped IPv6 socket");
    CheckSuccess(dual.Bind({Domain::INET6, {}, 0}), "dual stack wildcard bind");
    CheckSuccess(ipv4.Bind(Loopback(Domain::INET)), "IPv4 loopback bind");
    auto ipv4_destination = Loopback(Domain::INET);
    ipv4_destination.portno = BoundAddress(dual).portno;
    CheckSuccess(dual.SetRcvTimeo(1000), "mapped receiver timeout");
    const std::array<u8, 3> payload{8, 9, 10};
    Check(ipv4.SendTo(0, payload, &ipv4_destination) == std::pair{s32{3}, Errno::SUCCESS},
          "send IPv4 to dual stack");
    SockAddrIn source{};
    std::array<u8, 3> received{};
    Check(dual.RecvFrom(0, received, &source) == std::pair{s32{3}, Errno::SUCCESS},
          "receive IPv4 as mapped IPv6");
    Check(source.family == Domain::INET6 && IPv4FromAddress(source) == IPv4Address{127,0,0,1},
          "mapped source bytes");
    Check(received == payload, "mapped payload");
    CheckSuccess(ipv4.SetRcvTimeo(1000), "IPv4 receiver timeout");
    Check(dual.SendTo(0, payload, &source) == std::pair{s32{3}, Errno::SUCCESS},
          "send mapped IPv6 reply");
    Check(ipv4.RecvFrom(0, received, &source) == std::pair{s32{3}, Errno::SUCCESS},
          "receive mapped reply on IPv4 socket");
    Check(source.family == Domain::INET && source.ip == IPv4Address{127,0,0,1},
          "reply IPv4 bytes");
}

void TestDns() {
    for (auto family : {Domain::INET, Domain::INET6}) {
        auto results = GetAddressInfo(family == Domain::INET ? "127.0.0.1" : "::1",
                                      std::string{"3478"}, family, Type::DGRAM, Protocol::UDP,
                                      ADDRINFO_NUMERICHOST | ADDRINFO_NUMERICSERV);
        Check(results.has_value() && !results.value().empty(), "numeric DNS");
        const auto expected = Loopback(family);
        for (const auto& result : results.value()) {
            Check(result.family == family && result.addr.family == family && result.addr.portno == 3478 &&
                  (family == Domain::INET ? result.addr.ip == expected.ip : result.addr.ipv6 == expected.ipv6),
                  "DNS endpoint family, port and bytes");
        }
    }
    auto results = GetAddressInfo("localhost", std::string{"http"}, Domain::Unspecified,
                                  Type::STREAM, Protocol::TCP);
    Check(results.has_value() && !results.value().empty(), "localhost dual-family DNS");
    Check(std::ranges::all_of(results.value(), [](const auto& entry) {
        return entry.addr.portno == 80 && (entry.family == Domain::INET || entry.family == Domain::INET6);
    }), "DNS named service and valid families");
    auto mapped = GetAddressInfo("127.0.0.1", std::nullopt, Domain::INET6,
                                 Type::DGRAM, Protocol::UDP, ADDRINFO_V4MAPPED | ADDRINFO_NUMERICHOST);
    Check(mapped.has_value() && !mapped.value().empty(), "mapped DNS");
    Check(mapped.value().front().family == Domain::INET6 &&
          IPv4FromAddress(mapped.value().front().addr) == IPv4Address{127,0,0,1}, "mapped DNS bytes");
    auto wildcard = GetAddressInfo("", std::string{"8080"}, Domain::INET6,
                                   Type::STREAM, Protocol::TCP, ADDRINFO_PASSIVE);
    Check(wildcard.has_value() && !wildcard.value().empty() &&
          wildcard.value().front().addr.ipv6 == IPv6Address{}, "passive IPv6 wildcard");
    IPv6Address literal{};
    Check(TryParseIPv6Literal("::1", literal) && literal[15] == 1 &&
          IPv6AddressToString(literal) == "::1", "IPv6 literal parsing and formatting");
    Check(!TryParseIPv6Literal("localhost", literal), "IPv6 parse rejects names");
}
} // namespace

int main() {
    NetworkInstance network;
    Socket unsupported;
    Check(unsupported.Initialize(static_cast<Domain>(99), Type::DGRAM, Protocol::UDP) ==
          Errno::AFNOSUPPORT && !unsupported.IsOpened(), "invalid family fails without descriptor");
    Check(unsupported.Initialize(Domain::INET, static_cast<Type>(99), Protocol::UDP) ==
          Errno::SOCKTNOSUPPORT && !unsupported.IsOpened(), "invalid type fails without descriptor");
    Check(unsupported.Initialize(Domain::INET, Type::DGRAM, static_cast<Protocol>(254)) ==
          Errno::PROTONOSUPPORT && !unsupported.IsOpened(), "invalid protocol fails without descriptor");
    TestUdp(Domain::INET);
    TestTcp(Domain::INET);
    TestUdp(Domain::INET6);
    TestTcp(Domain::INET6);
    TestMapped();
    TestDns();
    std::cout << "Native IPv4, IPv6, mapped sockets, resolver, poll and errors passed\n";
}
