// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>

#include "common/common_types.h"

namespace Network {

/// Address families
enum class Domain : u8 {
    Unspecified, ///< Represents 0, used in getaddrinfo hints
    INET,        ///< Address family for IPv4
    INET6,       ///< Address family for IPv6
};

/// Socket types
enum class Type {
    Unspecified, ///< Represents 0, used in getaddrinfo hints
    STREAM,
    DGRAM,
    RAW,
    SEQPACKET,
};

/// Protocol values for sockets
enum class Protocol : u8 {
    Unspecified, ///< Represents 0, usable in various places
    IP,
    ICMP,
    TCP,
    UDP,
    IPV6,
    RAW,
    IGMP,
    GGP,
    IPV4,
    ST,
    EGP,
    PIGP,
    RCCMON,
    NVPII,
    PUP,
    ARGUS,
    EMCON,
    XNET,
    CHAOS,
    MUX,
    MEAS,
    HMP,
    PRM,
    IDP,
    TRUNK1,
    TRUNK2,
    LEAF1,
    LEAF2,
    RDP,
    IRTP,
    TP,
    BLT,
    NSP,
    INP,
    DCCP,
    //TODO: 3PC,
    IDPR,
    XTP,
    DDP,
    CMTP,
    TPXX,
    IL,
    SDRP,
    ROUTING,
    FRAGMENT,
    IDRP,
    RSVP,
    GRE,
    MHRP,
    BHA,
    ESP,
    AH,
    INLSP,
    SWIPE,
    NHRP,
    MOBILE,
    TLSP,
    SKIP,
    ICMPV6,
    NONE,
    DSTOPTS,
    AHIP,
    CFTP,
    HELLO,
    SATEXPAK,
    KRYPTOLAN,
    RVD,
    IPPC,
    ADFS,
    SATMON,
    VISA,
    IPCV,
    CPNX,
    CPHB,
    WSN,
    PVP,
    BRSATMON,
    ND,
    WBMON,
    WBEXPAK,
    EON,
    VMTP,
    SVMTP,
    VINES,
    TTP,
    IGP,
    DGP,
    TCF,
    IGRP,
    OSPFIGP,
    SRPC,
    LARP,
    MTP,
    AX25,
    IPEIP,
    MICP,
    SCCSP,
    ETHERIP,
    ENCAP,
    APES,
    GMTP,
    IPCOMP,
    SCTP,
    MH,
    UDPLITE,
    HIP,
    SHIM6,
    PIM,
    CARP,
    PGM,
    MPLS,
    PFSYNC
};

/// Shutdown mode
enum class ShutdownHow {
    RD,
    WR,
    RDWR,
};

/// Array of IPv4 address
using IPv4Address = std::array<u8, 4>;
using IPv6Address = std::array<u8, 16>;

/// Cross-platform Internet endpoint. Only the address matching family is meaningful.
/// Port, flowinfo and scope_id are host-order; the address arrays are network-order bytes.
/// Keep the original IPv4 aggregate fields first for existing callers and LDN serialization.
struct SockAddrIn {
    Domain family;
    IPv4Address ip;
    u16 portno;
    IPv6Address ipv6{};
    u32 flowinfo{};
    u32 scope_id{};
};

/// Return an IPv4 endpoint without inventing one for a native IPv6 address.
constexpr std::optional<IPv4Address> IPv4FromAddress(const SockAddrIn& addr) {
    if (addr.family == Domain::INET) {
        return addr.ip;
    }
    if (addr.family == Domain::INET6 && addr.ipv6[10] == 0xff && addr.ipv6[11] == 0xff) {
        for (size_t i = 0; i < 10; ++i) {
            if (addr.ipv6[i] != 0) {
                return std::nullopt;
            }
        }
        return IPv4Address{addr.ipv6[12], addr.ipv6[13], addr.ipv6[14], addr.ipv6[15]};
    }
    return std::nullopt;
}

/// Replace an IPv4 or IPv4-mapped endpoint while preserving its address family.
constexpr bool SetAddressIPv4(SockAddrIn& addr, const IPv4Address& ip) {
    if (addr.family == Domain::INET) {
        addr.ip = ip;
        return true;
    }
    if (addr.family == Domain::INET6 && IPv4FromAddress(addr)) {
        for (size_t i = 0; i < ip.size(); ++i) {
            addr.ipv6[12 + i] = ip[i];
        }
        return true;
    }
    return false;
}

constexpr u32 FLAG_MSG_PEEK = 0x2;
constexpr u32 FLAG_MSG_DONTWAIT = 0x80;
constexpr u32 FLAG_O_NONBLOCK = 0x800;

/// Cross-platform addrinfo structure
struct AddrInfo {
    Domain family;
    Type socket_type;
    Protocol protocol;
    SockAddrIn addr;
    std::optional<std::string> canon_name;
};

} // namespace Network
