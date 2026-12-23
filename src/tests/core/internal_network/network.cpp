// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "core/internal_network/network.h"
#include "core/internal_network/sockets.h"

TEST_CASE("Network::Errors", "[core]") {
    Network::NetworkInstance network_instance; // initialize network

    Network::Socket socks[2];
    for (Network::Socket& sock : socks) {
        REQUIRE(sock.Initialize(Network::Domain::INET, Network::Type::STREAM,
                                Network::Protocol::TCP) == Network::Errno::SUCCESS);
    }

    Network::SockAddrIn addr{
        Network::Domain::INET,
        {127, 0, 0, 1},
        1, // hopefully nobody running this test has something listening on port 1
    };
    REQUIRE(socks[0].Connect(addr) == Network::Errno::CONNREFUSED);

    std::vector<u8> message{1, 2, 3, 4};
    REQUIRE(socks[1].Recv(0, message).second == Network::Errno::NOTCONN);
}

TEST_CASE("Network::UdpTtlAndPeek", "[core]") {
    Network::NetworkInstance network_instance;
    Network::Socket sender, receiver;
    for (auto* socket : {&sender, &receiver}) {
        REQUIRE(socket->Initialize(Network::Domain::INET, Network::Type::DGRAM,
                                   Network::Protocol::UDP) == Network::Errno::SUCCESS);
    }
    REQUIRE(sender.SetIpTtl(0) == Network::Errno::INVAL);
    REQUIRE(sender.SetIpTtl(256) == Network::Errno::INVAL);
    REQUIRE(sender.SetIpTtl(47) == Network::Errno::SUCCESS);
    REQUIRE((sender.GetIpTtl() == std::pair{u32{47}, Network::Errno::SUCCESS}));
    REQUIRE(receiver.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) == Network::Errno::SUCCESS);
    const auto [address, address_error] = receiver.GetSockName();
    REQUIRE(address_error == Network::Errno::SUCCESS);
    REQUIRE(receiver.SetRcvTimeo(1000) == Network::Errno::SUCCESS);
    const std::vector<u8> payload{1, 2, 3, 4};
    REQUIRE((sender.SendTo(0, payload, &address) == std::pair{s32{4}, Network::Errno::SUCCESS}));
    std::vector<u8> received(4);
    Network::SockAddrIn from{};
    REQUIRE((receiver.RecvFrom(Network::FLAG_MSG_PEEK, received, &from) ==
             std::pair{s32{4}, Network::Errno::SUCCESS}));
    REQUIRE(received == payload);
    REQUIRE((receiver.RecvFrom(0, received, &from) == std::pair{s32{4}, Network::Errno::SUCCESS}));
    REQUIRE(received == payload);
    REQUIRE(receiver.SetNonBlock(true) == Network::Errno::SUCCESS);
    REQUIRE(receiver.RecvFrom(0, received, &from).second == Network::Errno::AGAIN);
}
