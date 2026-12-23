// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <cstddef>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/error.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "common/assert.h"
#include "common/common_types.h"
#include "common/expected.h"
#include "common/logging.h"
#include "common/settings.h"
#include "core/internal_network/network.h"
#include "core/internal_network/network_interface.h"
#include "core/internal_network/ipv4_ttl.h"
#include "core/internal_network/sockets.h"
#include "network/network.h"

namespace Network {

namespace {

enum class CallType {
    Send,
    Connect,
    Other,
};

#ifdef _WIN32

using socklen_t = int;

SOCKET interrupt_socket = static_cast<SOCKET>(-1);

void InterruptSocketOperations() {
    closesocket(interrupt_socket);
}

void AcknowledgeInterrupt() {
    interrupt_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
}

void Initialize() {
    WSADATA wsa_data;
    (void)WSAStartup(MAKEWORD(2, 2), &wsa_data);

    AcknowledgeInterrupt();
}

void Finalize() {
    InterruptSocketOperations();
    WSACleanup();
}

SOCKET GetInterruptSocket() {
    return interrupt_socket;
}

LINGER MakeLinger(bool enable, u32 linger_value) {
    ASSERT(linger_value <= (std::numeric_limits<u_short>::max)());

    LINGER value;
    value.l_onoff = enable ? 1 : 0;
    value.l_linger = static_cast<u_short>(linger_value);
    return value;
}

bool EnableNonBlock(SOCKET fd, bool enable) {
    u_long value = enable ? 1 : 0;
    return ioctlsocket(fd, FIONBIO, &value) != SOCKET_ERROR;
}

Errno TranslateNativeError(int e, CallType call_type = CallType::Other) {
    switch (e) {
    case 0:
        return Errno::SUCCESS;
    case WSAEBADF:
        return Errno::BADF;
    case WSAENOTSOCK:
        return Errno::BADF;
    case WSAEAFNOSUPPORT:
        return Errno::AFNOSUPPORT;
    case WSAEPROTONOSUPPORT:
        return Errno::PROTONOSUPPORT;
    case WSAEPROTOTYPE:
        return Errno::PROTOTYPE;
    case WSAESOCKTNOSUPPORT:
        return Errno::SOCKTNOSUPPORT;
    case WSAEOPNOTSUPP:
        return Errno::OPNOTSUPP;
    case WSAEADDRNOTAVAIL:
        return Errno::ADDRNOTAVAIL;
    case WSAEACCES:
        return Errno::ACCESS;
    case WSAENOBUFS:
        return Errno::NOBUFS;
    case WSAEDESTADDRREQ:
        return Errno::DESTADDRREQ;
    case WSAENOPROTOOPT:
        return Errno::NOPROTOOPT;
    case WSAEADDRINUSE:
        return Errno::ADDRINUSE;
    case WSAEINVAL:
        return Errno::INVAL;
    case WSAEMFILE:
        return Errno::MFILE;
    case WSAENOTCONN:
        return Errno::NOTCONN;
    case WSAEWOULDBLOCK:
        // [Online] Windows overloads WSAEWOULDBLOCK for a non-blocking connect() that's
        // actually in progress -- POSIX has a distinct EINPROGRESS for that specific case, and
        // everywhere that's not a connect() call, WSAEWOULDBLOCK really does just mean "would
        // block, try again" (EAGAIN). Returning EAGAIN here for connect() told the guest its
        // connection attempt just plain failed, when the real answer (matching what Unix's
        // errno already unambiguously reports) was "still connecting, come back to it" --
        // confirmed directly: a real connect() to a live server was rejected outright at the
        // very first EAGAIN instead of proceeding through completion via poll(), and the game's
        // own retry loop kept starting the whole sequence over from scratch forever, unable to
        // ever get far enough to actually finish connecting.
        return call_type == CallType::Connect ? Errno::INPROGRESS : Errno::AGAIN;
    case WSAECONNREFUSED:
        return Errno::CONNREFUSED;
    case WSAECONNABORTED:
        if (call_type == CallType::Send) {
            // Winsock yields WSAECONNABORTED from `send` in situations where Unix
            // systems, and actual Switches, yield EPIPE.
            return Errno::PIPE;
        } else {
            return Errno::CONNABORTED;
        }
    case WSAECONNRESET:
        return Errno::CONNRESET;
    case WSAEHOSTUNREACH:
        return Errno::HOSTUNREACH;
    case WSAENETDOWN:
        return Errno::NETDOWN;
    case WSAENETUNREACH:
        return Errno::NETUNREACH;
    case WSAEMSGSIZE:
        return Errno::MSGSIZE;
    case WSAETIMEDOUT:
        return Errno::TIMEDOUT;
    case WSAEINPROGRESS:
        return Errno::INPROGRESS;
    case WSAEALREADY:
        return Errno::ALREADY;
    case WSAEISCONN:
        // [Online] Games that poll a non-blocking connect() by calling connect() again (e.g.
        // Playtest Program's game-server link) wait for EISCONN. Unmapped, this became EINVAL
        // and the guest never saw the connection complete, so it never sent its TLS ClientHello.
        return Errno::ISCONN;
    default:
        UNIMPLEMENTED_MSG("Unimplemented errno={}", e);
        return Errno::OTHER;
    }
}

#else // ^^^ Windows vvv POSIX

using SOCKET = int;
using WSAPOLLFD = pollfd;
using ULONG = u64;

constexpr SOCKET SOCKET_ERROR = -1;

constexpr int SD_RECEIVE = SHUT_RD;
constexpr int SD_SEND = SHUT_WR;
constexpr int SD_BOTH = SHUT_RDWR;

int interrupt_pipe_fd[2] = {-1, -1};

void Initialize() {
    if (pipe(interrupt_pipe_fd) != 0) {
        LOG_ERROR(Network, "Failed to create interrupt pipe!");
    }
    int flags = fcntl(interrupt_pipe_fd[0], F_GETFL);
    ASSERT_MSG(fcntl(interrupt_pipe_fd[0], F_SETFL, flags | O_NONBLOCK) == 0,
               "Failed to set nonblocking state for interrupt pipe");
}

void Finalize() {
    if (interrupt_pipe_fd[0] >= 0) {
        close(interrupt_pipe_fd[0]);
    }
    if (interrupt_pipe_fd[1] >= 0) {
        close(interrupt_pipe_fd[1]);
    }
}

void InterruptSocketOperations() {
    u8 value = 0;
    ASSERT(write(interrupt_pipe_fd[1], &value, sizeof(value)) == 1);
}

void AcknowledgeInterrupt() {
    u8 value = 0;
    ssize_t ret = read(interrupt_pipe_fd[0], &value, sizeof(value));
    if (ret != 1 && errno != EAGAIN && errno != EWOULDBLOCK) {
        LOG_ERROR(Network, "Failed to acknowledge interrupt on shutdown");
    }
}

SOCKET GetInterruptSocket() {
    return interrupt_pipe_fd[0];
}

int WSAPoll(WSAPOLLFD* fds, ULONG nfds, int timeout) {
    return poll(fds, static_cast<nfds_t>(nfds), timeout);
}

int closesocket(SOCKET fd) {
    return close(fd);
}

linger MakeLinger(bool enable, u32 linger_value) {
    linger value;
    value.l_onoff = enable ? 1 : 0;
    value.l_linger = linger_value;
    return value;
}

bool EnableNonBlock(int fd, bool enable) {
    int flags = fcntl(fd, F_GETFL);
    if (flags == -1) {
        return false;
    }
    if (enable) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }
    return fcntl(fd, F_SETFL, flags) == 0;
}

Errno TranslateNativeError(int e, CallType call_type = CallType::Other) {
    switch (e) {
    case 0:
        return Errno::SUCCESS;
    case EBADF:
        return Errno::BADF;
    case ENOTSOCK:
        return Errno::BADF;
    case EAFNOSUPPORT:
        return Errno::AFNOSUPPORT;
    case EPROTONOSUPPORT:
        return Errno::PROTONOSUPPORT;
    case EPROTOTYPE:
        return Errno::PROTOTYPE;
#ifdef ESOCKTNOSUPPORT
    case ESOCKTNOSUPPORT:
        return Errno::SOCKTNOSUPPORT;
#endif
    case EOPNOTSUPP:
        return Errno::OPNOTSUPP;
    case EADDRNOTAVAIL:
        return Errno::ADDRNOTAVAIL;
    case EACCES:
    case EPERM:
        return Errno::ACCESS;
    case ENOMEM:
        return Errno::NOMEM;
    case ENOBUFS:
        return Errno::NOBUFS;
    case EDESTADDRREQ:
        return Errno::DESTADDRREQ;
    case ENOPROTOOPT:
        return Errno::NOPROTOOPT;
    case EADDRINUSE:
        return Errno::ADDRINUSE;
    case EINVAL:
        return Errno::INVAL;
    case EMFILE:
        return Errno::MFILE;
    case EPIPE:
        return Errno::PIPE;
    case ECONNABORTED:
        return Errno::CONNABORTED;
    case ENOTCONN:
        return Errno::NOTCONN;
    case EAGAIN:
        return Errno::AGAIN;
    case ECONNREFUSED:
        return Errno::CONNREFUSED;
    case ECONNRESET:
        return Errno::CONNRESET;
    case EHOSTUNREACH:
        return Errno::HOSTUNREACH;
    case ENETDOWN:
        return Errno::NETDOWN;
    case ENETUNREACH:
        return Errno::NETUNREACH;
    case EMSGSIZE:
        return Errno::MSGSIZE;
    case ETIMEDOUT:
        return Errno::TIMEDOUT;
    case EINPROGRESS:
        return Errno::INPROGRESS;
    case EALREADY:
        return Errno::ALREADY;
    case EISCONN:
        return Errno::ISCONN;
    default:
        UNIMPLEMENTED_MSG("Unimplemented errno={} ({})", e, strerror(e));
        return Errno::OTHER;
    }
}

#endif

Errno GetAndLogLastError(CallType call_type = CallType::Other) {
#ifdef _WIN32
    int e = WSAGetLastError();
#else
    int e = errno;
#endif
    const Errno err = TranslateNativeError(e, call_type);
    if (err == Errno::AGAIN || err == Errno::TIMEDOUT || err == Errno::INPROGRESS ||
        err == Errno::ALREADY || err == Errno::ISCONN) {
        // These happen during normal operation, so only log them at debug level.
        LOG_DEBUG(Network, "Socket operation error: {}", Common::NativeErrorToString(e));
        return err;
    }
    LOG_ERROR(Network, "Socket operation error: {}", Common::NativeErrorToString(e));
    return err;
}

GetAddrInfoError TranslateGetAddrInfoErrorFromNative(int gai_err) {
    switch (gai_err) {
    case 0: return GetAddrInfoError::SUCCESS;
    case EAI_AGAIN: return GetAddrInfoError::AGAIN;
    case EAI_BADFLAGS: return GetAddrInfoError::BADFLAGS;
    case EAI_FAIL: return GetAddrInfoError::FAIL;
    case EAI_FAMILY: return GetAddrInfoError::FAMILY;
    case EAI_MEMORY: return GetAddrInfoError::MEMORY;
    case EAI_NONAME: return GetAddrInfoError::NONAME;
    case EAI_SERVICE: return GetAddrInfoError::SERVICE;
    case EAI_SOCKTYPE: return GetAddrInfoError::SOCKTYPE;
    // These codes may not be defined on all systems:
#ifdef EAI_ADDRFAMILY
    case EAI_ADDRFAMILY: return GetAddrInfoError::ADDRFAMILY;
#endif
#ifdef EAI_SYSTEM
    case EAI_SYSTEM: return GetAddrInfoError::SYSTEM;
#endif
#ifdef EAI_BADHINTS
    case EAI_BADHINTS: return GetAddrInfoError::BADHINTS;
#endif
#ifdef EAI_PROTOCOL
    case EAI_PROTOCOL: return GetAddrInfoError::PROTOCOL;
#endif
#ifdef EAI_OVERFLOW
    case EAI_OVERFLOW: return GetAddrInfoError::OVERFLOW_;
#endif
    default:
#ifdef EAI_NODATA
        // This can't be a case statement because it would create a duplicate
        // case on Windows where EAI_NODATA is an alias for EAI_NONAME.
        if (gai_err == EAI_NODATA)
            return GetAddrInfoError::NODATA;
#endif
        return GetAddrInfoError::OTHER;
    }
}

int TranslateDomainToNative(Domain domain) {
    switch (domain) {
    case Domain::Unspecified:
        return 0;
    case Domain::INET:
        return AF_INET;
    case Domain::INET6:
        return AF_INET6;
    default:
        return -1;
    }
}

Type TranslateTypeFromNative(int type) {
    switch (type) {
    case 0:
        return Type::Unspecified;
    case SOCK_STREAM: return Type::STREAM;
    case SOCK_DGRAM: return Type::DGRAM;
    case SOCK_RAW: return Type::RAW;
    case SOCK_SEQPACKET: return Type::SEQPACKET;
    default:
        UNIMPLEMENTED_MSG("Unimplemented type={}", type);
        return Type::STREAM;
    }
}

int TranslateTypeToNative(Type type) {
    switch (type) {
    case Type::Unspecified:
        return 0;
    case Type::STREAM: return SOCK_STREAM;
    case Type::DGRAM: return SOCK_DGRAM;
    case Type::RAW: return SOCK_RAW;
    case Type::SEQPACKET: return SOCK_SEQPACKET;
    default:
        return -1;
    }
}

// Some of those protocols may not be supported on some platforms
// It doesn't really matter, except that some homebrew may not work correctly
// Official software uses TCP & UDP mainly, SCTP is used by some homebrew as well
#ifdef __FreeBSD__
#define NETWORK_PROTOCOL_TRANSLATE_LIST \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ICMP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TCP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(UDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPV6) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(RAW) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IGMP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(GGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPV4) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ST) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(EGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PIGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(RCCMON) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(NVPII) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PUP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ARGUS) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(EMCON) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(XNET) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(CHAOS) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(MUX) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(MEAS) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(HMP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PRM) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TRUNK1) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TRUNK2) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(LEAF1) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(LEAF2) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(RDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IRTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(BLT) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(NSP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(INP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(DCCP) \
    /*NETWORK_PROTOCOL_TRANSLATE_ELEM(3PC)*/ \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IDPR) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(XTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(DDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(CMTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TPXX) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IL) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SDRP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ROUTING) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(FRAGMENT) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IDRP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(RSVP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(GRE) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(MHRP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(BHA) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ESP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(AH) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(INLSP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SWIPE) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(NHRP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(MOBILE) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TLSP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SKIP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ICMPV6) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(NONE) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(DSTOPTS) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(AHIP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(CFTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(HELLO) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SATEXPAK) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(KRYPTOLAN) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(RVD) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPPC) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ADFS) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SATMON) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(VISA) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPCV) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(CPNX) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(CPHB) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(WSN) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PVP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(BRSATMON) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ND) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(WBMON) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(WBEXPAK) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(EON) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(VMTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SVMTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(VINES) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(DGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TCF) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IGRP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(OSPFIGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SRPC) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(LARP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(MTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(AX25) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPEIP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(MICP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SCCSP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ETHERIP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ENCAP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(APES) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(GMTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPCOMP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SCTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(MH) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(UDPLITE) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(HIP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SHIM6) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PIM) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(CARP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PGM) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(MPLS) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PFSYNC)
#elif defined(__linux__)
// Other platforms get fucked
#define NETWORK_PROTOCOL_TRANSLATE_LIST \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IP) \
    /*NETWORK_PROTOCOL_TRANSLATE_ELEM(HOPOPTS)*/ \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ICMP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IGMP) \
    /*NETWORK_PROTOCOL_TRANSLATE_ELEM(IPIP)*/ \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TCP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(EGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PUP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(UDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(DCCP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPV6) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ROUTING) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(FRAGMENT) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(RSVP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(GRE) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ESP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(AH) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ICMPV6) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(NONE) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(DSTOPTS) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(MTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ENCAP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PIM) \
    /*NETWORK_PROTOCOL_TRANSLATE_ELEM(COMP)*/ \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SCTP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(UDPLITE)
#elif defined(_WIN32)
#define NETWORK_PROTOCOL_TRANSLATE_LIST \
    /*NETWORK_PROTOCOL_TRANSLATE_ELEM(HOPOPTS)*/ \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ICMP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IGMP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(GGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPV4) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ST) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TCP) \
    /*NETWORK_PROTOCOL_TRANSLATE_ELEM(CBT)*/ \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(EGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IGP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PUP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(UDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(RDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPV6) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ROUTING) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(FRAGMENT) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ESP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(AH) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ICMPV6) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(NONE) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(DSTOPTS) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ND) \
    /*NETWORK_PROTOCOL_TRANSLATE_ELEM(ICLFXBM)*/ \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PIM) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(PGM) \
    /*NETWORK_PROTOCOL_TRANSLATE_ELEM(L2TP)*/ \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SCTP)
#else
#define NETWORK_PROTOCOL_TRANSLATE_LIST \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ICMP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(TCP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(UDP) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(IPV6) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(ICMPV6) \
    NETWORK_PROTOCOL_TRANSLATE_ELEM(SCTP)
#endif
[[nodiscard]] Protocol TranslateProtocolFromNative(u32 protocol) {
    if (protocol == 0) {
        return Protocol::IP;
    }
    switch (protocol) {
#define NETWORK_PROTOCOL_TRANSLATE_ELEM(x) case IPPROTO_##x: return Protocol::x;
    NETWORK_PROTOCOL_TRANSLATE_LIST
#undef NETWORK_PROTOCOL_TRANSLATE_ELEM
    default:
        UNIMPLEMENTED_MSG("Unimplemented protocol={}", protocol);
        return Protocol::IP;
    }
}
[[nodiscard]] int TranslateProtocolToNative(Protocol protocol) {
    if (protocol == Protocol::IP || protocol == Protocol::Unspecified) {
        return 0;
    }
    switch (protocol) {
#define NETWORK_PROTOCOL_TRANSLATE_ELEM(x) case Protocol::x: return IPPROTO_##x;
    NETWORK_PROTOCOL_TRANSLATE_LIST
#undef NETWORK_PROTOCOL_TRANSLATE_ELEM
    default:
        return -1;
    }
}
#undef NETWORK_PROTOCOL_TRANSLATE_LIST

struct NativeAddress {
    sockaddr_storage storage{};
    socklen_t length{};

    const sockaddr* Data() const {
        return reinterpret_cast<const sockaddr*>(&storage);
    }
};

// Never truncate an IPv6 endpoint to sockaddr_in or substitute an IPv4 family for an
// unsupported address. Use the actual native size for every call on Windows and POSIX.
std::optional<NativeAddress> TranslateFromSockAddrIn(const SockAddrIn& input,
                                                    Domain disconnect_domain = Domain::Unspecified) {
    NativeAddress result{};
    if (input.family == Domain::INET) {
        sockaddr_in addr{};
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
        addr.sin_len = sizeof(addr);
#endif
        addr.sin_family = AF_INET;
        addr.sin_port = htons(input.portno);
        static_assert(sizeof(addr.sin_addr) == sizeof(input.ip));
        std::memcpy(&addr.sin_addr, input.ip.data(), input.ip.size());
        result.length = sizeof(addr);
        std::memcpy(&result.storage, &addr, sizeof(addr));
    } else if (input.family == Domain::INET6) {
        sockaddr_in6 addr{};
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
        addr.sin6_len = sizeof(addr);
#endif
        addr.sin6_family = AF_INET6;
        addr.sin6_port = htons(input.portno);
        addr.sin6_flowinfo = htonl(input.flowinfo);
        addr.sin6_scope_id = input.scope_id;
        static_assert(sizeof(addr.sin6_addr) == sizeof(input.ipv6));
        std::memcpy(&addr.sin6_addr, input.ipv6.data(), input.ipv6.size());
        result.length = sizeof(addr);
        std::memcpy(&result.storage, &addr, sizeof(addr));
    } else if (input.family == Domain::Unspecified &&
               disconnect_domain != Domain::Unspecified) {
        // AF_UNSPEC disconnects a datagram socket without closing it. Winsock expects
        // sufficient address storage for the original socket's family.
        if (disconnect_domain == Domain::INET6) {
            sockaddr_in6 addr{};
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
            addr.sin6_len = sizeof(addr);
#endif
            addr.sin6_family = AF_UNSPEC;
            result.length = sizeof(addr);
            std::memcpy(&result.storage, &addr, sizeof(addr));
        } else {
            sockaddr_in addr{};
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
            addr.sin_len = sizeof(addr);
#endif
            addr.sin_family = AF_UNSPEC;
            result.length = sizeof(addr);
            std::memcpy(&result.storage, &addr, sizeof(addr));
        }
    } else {
        return std::nullopt;
    }
    return result;
}

std::optional<SockAddrIn> TranslateToSockAddrIn(const sockaddr* input, size_t input_len) {
    if (!input || input_len < offsetof(sockaddr, sa_data)) {
        return std::nullopt;
    }
    SockAddrIn result{};
    if (input->sa_family == AF_INET && input_len >= sizeof(sockaddr_in)) {
        sockaddr_in addr{};
        std::memcpy(&addr, input, sizeof(addr));
        result.family = Domain::INET;
        result.portno = ntohs(addr.sin_port);
        std::memcpy(result.ip.data(), &addr.sin_addr, result.ip.size());
    } else if (input->sa_family == AF_INET6 && input_len >= sizeof(sockaddr_in6)) {
        sockaddr_in6 addr{};
        std::memcpy(&addr, input, sizeof(addr));
        result.family = Domain::INET6;
        result.portno = ntohs(addr.sin6_port);
        result.flowinfo = ntohl(addr.sin6_flowinfo);
        result.scope_id = addr.sin6_scope_id;
        std::memcpy(result.ipv6.data(), &addr.sin6_addr, result.ipv6.size());
    } else {
        return std::nullopt;
    }
    return result;
}

short TranslatePollEvents(PollEvents events) {
    short result = 0;

    const auto translate = [&result, &events](PollEvents guest, short host) {
        if (True(events & guest)) {
            events &= ~guest;
            result |= host;
        }
    };

    translate(PollEvents::In, POLLIN);
    translate(PollEvents::Pri, POLLPRI);
    translate(PollEvents::Out, POLLOUT);
    translate(PollEvents::Err, POLLERR);
    translate(PollEvents::Hup, POLLHUP);
    translate(PollEvents::Nval, POLLNVAL);
    translate(PollEvents::RdNorm, POLLRDNORM);
    translate(PollEvents::RdBand, POLLRDBAND);
    translate(PollEvents::WrBand, POLLWRBAND);

#ifdef _WIN32
    short allowed_events = POLLRDBAND | POLLRDNORM | POLLWRNORM;
    // Unlike poll on other OSes, WSAPoll will complain if any other flags are set on input.
    if (result & ~allowed_events) {
        LOG_DEBUG(Network,
                  "Removing WSAPoll input events 0x{:x} because Windows doesn't support them",
                  result & ~allowed_events);
    }
    result &= allowed_events;
#endif

    UNIMPLEMENTED_IF_MSG((u16)events != 0, "Unhandled guest events=0x{:x}", (u16)events);

    return result;
}

PollEvents TranslatePollRevents(short revents) {
    PollEvents result{};
    const auto translate = [&result, &revents](short host, PollEvents guest) {
        if ((revents & host) != 0) {
            revents &= static_cast<short>(~host);
            result |= guest;
        }
    };

    translate(POLLIN, PollEvents::In);
    translate(POLLPRI, PollEvents::Pri);
    translate(POLLOUT, PollEvents::Out);
    translate(POLLERR, PollEvents::Err);
    translate(POLLHUP, PollEvents::Hup);
    translate(POLLNVAL, PollEvents::Nval);
    translate(POLLRDNORM, PollEvents::RdNorm);
    translate(POLLRDBAND, PollEvents::RdBand);
    translate(POLLWRBAND, PollEvents::WrBand);

    UNIMPLEMENTED_IF_MSG(revents != 0, "Unhandled host revents=0x{:x}", revents);

    return result;
}

// [Online] WSAPoll never reports POLLHUP/POLLERR for a peer that closed or reset an
// already-established TCP connection -- per MSDN, the exceptfds-derived bits it sets only
// cover OOB data and a failed connect(), never a FIN/RST on a live socket. A socket whose peer
// hung up therefore polls as revents=0 forever: to the guest that reads as "nothing ready yet"
// indefinitely instead of "this connection is dead", starving whatever retry/give-up logic
// depends on ever actually seeing an error. Ryujinx-Online hit and fixed this same Windows
// gap (see ManagedSocketPollManager.cs's IsPeerHungUp -- measured 142 consecutive empty polls,
// 38.8s, stuck on a gRPC socket before that fix landed). Observe queued bytes and TCP state
// instead of trusting WSAPoll's revents alone. Never read here: the guest may have left the
// descriptor in blocking mode, and another reader can consume data between readiness and peek.
//
// WIN32-only: this whole gap is specific to WSAPoll's exceptfds behavior. Real POSIX poll()
// on Linux/macOS already reports POLLHUP/POLLERR correctly for a hung-up peer, and this
// function's SOCKET/SOCKET_ERROR/WSAGetLastError/WSAE* symbols are Winsock-only -- they don't
// exist on those platforms, so building this unconditionally broke non-Windows CI.
#ifdef _WIN32
bool PeekPeerHungUp(SOCKET native_fd, bool& has_pending_data) {
    has_pending_data = false;

    int sock_type = 0;
    int sock_type_len = sizeof(sock_type);
    if (getsockopt(native_fd, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&sock_type),
                   &sock_type_len) == SOCKET_ERROR ||
        sock_type != SOCK_STREAM) {
        // Only a connected stream socket has a meaningful "hung up" concept; a listening or
        // UDP socket reading back "nothing ready" is unrelated and shouldn't be peeked.
        return false;
    }

    // recv(MSG_PEEK) blocks on a blocking descriptor. A guest's Poll can
    // therefore strand the socket worker and CloseServices() indefinitely.
    // FIONREAD observes queued data without consuming it or changing I/O mode.
    u_long available = 0;
    if (ioctlsocket(native_fd, FIONREAD, &available) == SOCKET_ERROR) {
        const int error = WSAGetLastError();
        return error == WSAECONNRESET || error == WSAECONNABORTED ||
               error == WSAENETRESET || error == WSAESHUTDOWN;
    }
    if (available > 0) {
        has_pending_data = true;
        return false;
    }
    // SIO_TCP_INFO version 0 starts with a 32-bit TCPSTATE. Use a bounded
    // output buffer so SDKs targeting pre-RS2 still compile; an older provider
    // can reject this optional observation without falling back to recv().
    // https://learn.microsoft.com/windows/win32/winsock/sio-tcp-info
    constexpr DWORD tcp_info_control = _WSAIORW(IOC_VENDOR, 39);
    DWORD version = 0;
    DWORD returned = 0;
    std::array<unsigned char, 256> info{};
    if (WSAIoctl(native_fd, tcp_info_control, &version, sizeof(version), info.data(),
                 static_cast<DWORD>(info.size()), &returned, nullptr, nullptr) == SOCKET_ERROR ||
        returned < sizeof(DWORD)) {
        return false;
    }
    DWORD state = 0;
    std::memcpy(&state, info.data(), sizeof(state));
    // TCPSTATE_CLOSED, CLOSE_WAIT, CLOSING, LAST_ACK and TIME_WAIT respectively.
    // ESTABLISHED/SYN/LISTEN and unknown future states are not peer shutdowns.
    return state == 0 || state == 7 || state == 8 || state == 9 || state == 10;
}
#endif

} // Anonymous namespace

NetworkInstance::NetworkInstance() {
    Initialize();
}

NetworkInstance::~NetworkInstance() {
    Finalize();
}

void CancelPendingSocketOperations() {
    InterruptSocketOperations();
}

void RestartSocketOperations() {
    AcknowledgeInterrupt();
}

std::optional<IPv4Address> GetHostIPv4Address() {
    const auto network_interface = Network::GetSelectedNetworkInterface();
    if (!network_interface.has_value()) {
        // Only print the error once to avoid log spam
        static bool print_error = true;
        if (print_error) {
            LOG_ERROR(Network, "GetSelectedNetworkInterface returned no interface");
            print_error = false;
        }

        return {};
    }

    return TranslateIPv4(network_interface->ip_address);
}

std::string IPv4AddressToString(IPv4Address ip_addr) {
    std::array<char, INET_ADDRSTRLEN> buf = {};
    ASSERT(inet_ntop(AF_INET, &ip_addr, buf.data(), sizeof(buf)) == buf.data());
    return std::string(buf.data());
}

std::string IPv4AddressToRedactedString(IPv4Address ip_addr) {
    return fmt::format("{}.{}.x.x", ip_addr[0], ip_addr[1]);
}

std::string IPv6AddressToString(IPv6Address ip_addr) {
    std::array<char, INET6_ADDRSTRLEN> buf{};
    const auto* result = inet_ntop(AF_INET6, ip_addr.data(), buf.data(), buf.size());
    return result ? std::string(result) : std::string{};
}

bool TryParseIPv6Literal(const std::string& host, IPv6Address& out) {
    IPv6Address parsed{};
    if (inet_pton(AF_INET6, host.c_str(), parsed.data()) != 1) {
        return false;
    }
    out = parsed;
    return true;
}

// [Online] A game can receive a peer's address as a literal IP string (e.g. baked into a
// matchmaking ticket) and hand it straight to getaddrinfo -- there is nothing to actually
// resolve. Falling through to a real lookup on an already-numeric host is exactly the bug
// Ryujinx-Online's own DnsMitmResolver fix (2026-08-13) diagnosed for Splatoon 3's gRPC/NPLN
// connections: of the endpoints the game opens, only the one resolved by its real hostname
// worked -- the others completed TCP+TLS+HTTP/2 but never sent a HEADERS frame and closed
// after ~1s, because whatever canonical name a fallback lookup produced for an already-literal
// IP was some unrelated host (every redirected hostname shares the same IP, so any lookup that
// isn't a no-op returns whichever name happens to reverse-resolve for it), and the game builds
// its HTTP/2 :authority header from that corrupted name. Matches Ryujinx-Online's own fix:
// return the literal address as-is, with itself as both address and hostname, and do it BEFORE
// any redirect/blocklist logic -- a literal IP was never a hostname to redirect or block.
bool TryParseIPv4Literal(const std::string& host, IPv4Address& out) {
    return inet_pton(AF_INET, host.c_str(), out.data()) == 1;
}

u32 IPv4AddressToInteger(IPv4Address ip_addr) {
    return static_cast<u32>(ip_addr[0]) << 24 | static_cast<u32>(ip_addr[1]) << 16 |
           static_cast<u32>(ip_addr[2]) << 8 | static_cast<u32>(ip_addr[3]);
}

Common::Expected<std::vector<AddrInfo>, GetAddrInfoError> GetAddressInfo(
    const std::string& host, const std::optional<std::string>& service, Domain family,
    Type type, Protocol protocol, u32 flags) {
    addrinfo hints{};
    hints.ai_family = TranslateDomainToNative(family);
    hints.ai_socktype = TranslateTypeToNative(type);
    hints.ai_protocol = TranslateProtocolToNative(protocol);
    if (hints.ai_family < 0) {
        return Common::Unexpected(GetAddrInfoError::FAMILY);
    }
    if (hints.ai_socktype < 0) {
        return Common::Unexpected(GetAddrInfoError::SOCKTYPE);
    }
    if (hints.ai_protocol < 0) {
        return Common::Unexpected(GetAddrInfoError::PROTOCOL);
    }

    // Winsock rejects numeric IPv4 with AI_NUMERICHOST | AI_V4MAPPED even though it
    // resolves the same literal with AI_V4MAPPED alone. Normalize just that literal
    // before calling the system resolver. This does not perform any hostname lookup.
    std::string query_host = host;
    IPv4Address ipv4{};
    if (family == Domain::INET6 && (flags & ADDRINFO_V4MAPPED) != 0 &&
        TryParseIPv4Literal(host, ipv4)) {
        query_host = "::ffff:" + host;
    }
    const auto add_flag = [&flags, &hints](u32 portable, int native) {
        if ((flags & portable) != 0) {
            hints.ai_flags |= native;
            flags &= ~portable;
        }
    };
    add_flag(ADDRINFO_PASSIVE, AI_PASSIVE);
    add_flag(ADDRINFO_CANONNAME, AI_CANONNAME);
    add_flag(ADDRINFO_NUMERICHOST, AI_NUMERICHOST);
#ifdef AI_NUMERICSERV
    add_flag(ADDRINFO_NUMERICSERV, AI_NUMERICSERV);
#endif
#ifdef AI_V4MAPPED
    add_flag(ADDRINFO_V4MAPPED, AI_V4MAPPED);
#endif
#ifdef AI_ALL
    add_flag(ADDRINFO_ALL, AI_ALL);
#endif
#ifdef AI_ADDRCONFIG
    add_flag(ADDRINFO_ADDRCONFIG, AI_ADDRCONFIG);
#endif
    if (flags != 0) {
        return Common::Unexpected(GetAddrInfoError::BADFLAGS);
    }

    addrinfo* addresses = nullptr;
    const int gai_err = getaddrinfo(query_host.empty() ? nullptr : query_host.c_str(),
                                    service && !service->empty() ? service->c_str() : nullptr,
                                    &hints, &addresses);
    if (gai_err != 0) {
        return Common::Unexpected(TranslateGetAddrInfoErrorFromNative(gai_err));
    }
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> owned{addresses, freeaddrinfo};
    std::vector<AddrInfo> ret;
    for (const auto* current = addresses; current; current = current->ai_next) {
        auto endpoint = TranslateToSockAddrIn(current->ai_addr, current->ai_addrlen);
        if (!endpoint) {
            continue;
        }

        AddrInfo& out = ret.emplace_back();
        out.family = endpoint->family;
        out.socket_type = TranslateTypeFromNative(current->ai_socktype);
        out.protocol = TranslateProtocolFromNative(current->ai_protocol);
        out.addr = *endpoint;
        if (current->ai_canonname != nullptr) {
            out.canon_name = current->ai_canonname;
        }
    }
    return ret;
}

std::pair<s32, Errno> Poll(std::vector<PollFD>& pollfds, s32 timeout) {
    const size_t num = pollfds.size();

    std::vector<WSAPOLLFD> host_pollfds(pollfds.size());
    std::transform(pollfds.begin(), pollfds.end(), host_pollfds.begin(), [](PollFD fd) {
        WSAPOLLFD result;
        result.fd = fd.socket->GetFD();
        result.events = TranslatePollEvents(fd.events);
        result.revents = 0;
        return result;
    });

    host_pollfds.push_back(WSAPOLLFD{
        .fd = GetInterruptSocket(),
        .events = POLLIN,
        .revents = 0,
    });

    const int result =
        WSAPoll(host_pollfds.data(), static_cast<ULONG>(host_pollfds.size()), timeout);
    if (result == SOCKET_ERROR) {
        return {-1, GetAndLogLastError()};
    }

    // [Online] See PeekPeerHungUp's comment (WIN32-only -- WSAPoll's exceptfds gap doesn't
    // exist on POSIX poll()). Re-check every fd the caller asked to read from that WSAPoll
    // didn't already report ready -- regardless of whether WSAPoll returned 0 or reported some
    // other fd ready -- so a peer that hung up gets surfaced as ready-with-Hup instead of
    // silently polling as not-ready forever.
    s32 real_count = 0;
    for (size_t i = 0; i < num; ++i) {
        pollfds[i].revents = TranslatePollRevents(host_pollfds[i].revents);
#ifdef _WIN32
        if (True(pollfds[i].events & PollEvents::In) &&
            False(pollfds[i].revents & (PollEvents::In | PollEvents::Err | PollEvents::Hup))) {
            bool has_pending_data = false;
            if (PeekPeerHungUp(host_pollfds[i].fd, has_pending_data)) {
                pollfds[i].revents |= PollEvents::In | PollEvents::Hup;
            } else if (has_pending_data) {
                pollfds[i].revents |= PollEvents::In;
            }
        }
#endif
        if (pollfds[i].revents != PollEvents{}) {
            ++real_count;
        }
    }
    return {real_count, Errno::SUCCESS};
}

Socket::~Socket() {
    if (fd == INVALID_SOCKET) {
        return;
    }
    (void)closesocket(fd);
    fd = INVALID_SOCKET;
}

Socket::Socket(Socket&& rhs) noexcept {
    fd = std::exchange(rhs.fd, INVALID_SOCKET);
    socket_domain = rhs.socket_domain;
    is_non_blocking = rhs.is_non_blocking;
    no_delay_cache = rhs.no_delay_cache;
}

template <typename T>
std::pair<T, Errno> Socket::GetSockOpt(SOCKET fd_so, int option) {
    T value{};
    socklen_t len = sizeof(value);
    const int result = getsockopt(fd_so, SOL_SOCKET, option, reinterpret_cast<char*>(&value), &len);
    if (result != SOCKET_ERROR) {
        ASSERT(len == sizeof(value));
        return {value, Errno::SUCCESS};
    }
    return {value, GetAndLogLastError()};
}

template <typename T>
Errno Socket::SetSockOpt(SOCKET fd_so, int option, T value) {
    const int result =
        setsockopt(fd_so, SOL_SOCKET, option, reinterpret_cast<const char*>(&value), sizeof(value));
    if (result != SOCKET_ERROR) {
        return Errno::SUCCESS;
    }
    return GetAndLogLastError();
}

namespace {
void EnableAggressiveTcpKeepAlive(SOCKET fd) {
    constexpr u32 enable = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&enable),
               sizeof(enable));

#ifdef _WIN32
    tcp_keepalive vals{1, 5000, 5000};
    DWORD bytes_returned = 0;
    WSAIoctl(fd, SIO_KEEPALIVE_VALS, &vals, sizeof(vals), nullptr, 0, &bytes_returned, nullptr,
             nullptr);
#else
    [[maybe_unused]] constexpr u32 idle = 5;
    [[maybe_unused]] constexpr u32 interval = 5;
    [[maybe_unused]] constexpr u32 count = 3;
#if defined(__APPLE__) && defined(TCP_KEEPALIVE)
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#elif defined(TCP_KEEPIDLE)
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
#endif
#ifdef TCP_KEEPCNT
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
#endif
#endif
}
} // Anonymous namespace

Errno Socket::Initialize(Domain domain, Type type, Protocol protocol) {
    if (domain != Domain::INET && domain != Domain::INET6) {
        return Errno::AFNOSUPPORT;
    }
    const int native_type = TranslateTypeToNative(type);
    if (native_type <= 0) {
        return Errno::SOCKTNOSUPPORT;
    }
    const int native_protocol = TranslateProtocolToNative(protocol);
    if (native_protocol < 0) {
        return Errno::PROTONOSUPPORT;
    }
    if (fd != INVALID_SOCKET) {
        return Errno::INVAL;
    }
    fd = socket(TranslateDomainToNative(domain), native_type, native_protocol);
    if (fd == INVALID_SOCKET) {
        return GetAndLogLastError();
    }
    socket_domain = domain;
    if (domain == Domain::INET6) {
        // Windows and BSD default to v6-only, Linux commonly does not. Present the same
        // dual-stack behavior on every host; honor a guest's explicit IPV6_V6ONLY later.
        const auto error = SetIpv6Only(false);
        if (error != Errno::SUCCESS) {
            Close();
            return error;
        }
    }

    // [Online] Stay ahead of NAT/firewall idle-connection drops regardless of whether the
    // game asked.
    if (type == Type::STREAM) {
        EnableAggressiveTcpKeepAlive(fd);
    }

    return Errno::SUCCESS;
}

std::pair<SocketBase::AcceptResult, Errno> Socket::Accept() {
    sockaddr_storage addr{};
    socklen_t addrlen = sizeof(addr);

    const bool wait_for_accept = !is_non_blocking;
    if (wait_for_accept) {
        std::vector<WSAPOLLFD> host_pollfds{
            WSAPOLLFD{fd, POLLIN, 0},
            WSAPOLLFD{GetInterruptSocket(), POLLIN, 0},
        };

        while (true) {
            const int pollres =
                WSAPoll(host_pollfds.data(), static_cast<ULONG>(host_pollfds.size()), -1);
            if (host_pollfds[1].revents != 0) {
                // Interrupt signaled before a client could be accepted, break
                return {AcceptResult{}, Errno::AGAIN};
            }
            if (pollres == SOCKET_ERROR) {
                return {AcceptResult{}, GetAndLogLastError()};
            }
            if (pollres > 0) {
                break;
            }
        }
    }

    const SOCKET new_socket = accept(fd, reinterpret_cast<sockaddr*>(&addr), &addrlen);

    if (new_socket == INVALID_SOCKET) {
        return {AcceptResult{}, GetAndLogLastError()};
    }

    const auto endpoint = TranslateToSockAddrIn(reinterpret_cast<const sockaddr*>(&addr), addrlen);
    auto accepted = std::make_unique<Socket>(new_socket);
    if (!endpoint) {
        return {AcceptResult{}, Errno::AFNOSUPPORT};
    }
    accepted->socket_domain = endpoint->family;
    AcceptResult result{
        .socket = std::move(accepted),
        .sockaddr_in = *endpoint,
    };

    return {std::move(result), Errno::SUCCESS};
}

Errno Socket::Connect(SockAddrIn addr_in) {
    if (socket_domain != Domain::Unspecified && addr_in.family != Domain::Unspecified &&
        addr_in.family != socket_domain) {
        return Errno::AFNOSUPPORT;
    }
    const auto host_addr_in = TranslateFromSockAddrIn(addr_in, socket_domain);
    if (!host_addr_in) {
        return Errno::AFNOSUPPORT;
    }
    if (connect(fd, host_addr_in->Data(), host_addr_in->length) != SOCKET_ERROR) {
        return Errno::SUCCESS;
    }

    const Errno result = GetAndLogLastError(CallType::Connect);
    if (result != Errno::INPROGRESS) {
        return result;
    }

    // [Online] Splatoon 3's gRPC connection stack doesn't survive Citron's honest
    // non-blocking connect()+EINPROGRESS+poll() cycle reliably -- something in its own
    // retry bookkeeping gives up long before the connection actually finishes, even
    // though the TCP handshake itself always succeeds. Ryujinx-Online sidesteps this
    // entire class of timing issue by never handing the guest an "in progress" status
    // for this connect() at all: it blocks host-side until the handshake genuinely
    // completes and reports the definitive outcome directly (see Ryujinx's own log
    // line "grpc connect completed synchronously (blocked for host completion)").
    // Mirror that here with a bounded host-side wait instead of returning INPROGRESS.
    WSAPOLLFD wait_fd{};
    wait_fd.fd = fd;
    wait_fd.events = POLLOUT;
    wait_fd.revents = 0;
    constexpr int connect_wait_timeout_ms = 5000;
    const int poll_result = WSAPoll(&wait_fd, 1, connect_wait_timeout_ms);
    if (poll_result <= 0) {
        // Timed out (or the wait itself errored) -- fall back to the original
        // INPROGRESS status so the guest's own poll loop can still take over.
        return result;
    }

    const auto [pending_err, getsockopt_err] = GetPendingError();
    if (getsockopt_err != Errno::SUCCESS) {
        return result;
    }
    if (pending_err != Errno::SUCCESS) {
        LOG_ERROR(Network,
                  "[Online] Connect blocked-wait finished with error, errno={}",
                  static_cast<int>(pending_err));
        return pending_err;
    }

    LOG_INFO(Network, "[Online] grpc connect completed synchronously (blocked for host "
                      "completion) -> SUCCESS");
    return Errno::SUCCESS;
}

std::pair<SockAddrIn, Errno> Socket::GetPeerName() {
    sockaddr_storage addr{};
    socklen_t addrlen = sizeof(addr);
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&addr), &addrlen) == SOCKET_ERROR) {
        return {SockAddrIn{}, GetAndLogLastError()};
    }

    const auto endpoint = TranslateToSockAddrIn(reinterpret_cast<const sockaddr*>(&addr), addrlen);
    return endpoint ? std::pair{*endpoint, Errno::SUCCESS}
                    : std::pair{SockAddrIn{}, Errno::AFNOSUPPORT};
}

std::pair<SockAddrIn, Errno> Socket::GetSockName() {
    sockaddr_storage addr{};
    socklen_t addrlen = sizeof(addr);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &addrlen) == SOCKET_ERROR) {
        return {SockAddrIn{}, GetAndLogLastError()};
    }

    const auto endpoint = TranslateToSockAddrIn(reinterpret_cast<const sockaddr*>(&addr), addrlen);
    return endpoint ? std::pair{*endpoint, Errno::SUCCESS}
                    : std::pair{SockAddrIn{}, Errno::AFNOSUPPORT};
}

Errno Socket::Bind(SockAddrIn addr) {
    if (socket_domain != Domain::Unspecified && addr.family != socket_domain) {
        return Errno::AFNOSUPPORT;
    }
    const auto addr_in = TranslateFromSockAddrIn(addr);
    if (!addr_in) {
        return Errno::AFNOSUPPORT;
    }
    if (bind(fd, addr_in->Data(), addr_in->length) != SOCKET_ERROR) {
        return Errno::SUCCESS;
    }

    return GetAndLogLastError();
}

Errno Socket::Listen(s32 backlog) {
    if (listen(fd, backlog) != SOCKET_ERROR) {
        return Errno::SUCCESS;
    }

    return GetAndLogLastError();
}

Errno Socket::Shutdown(ShutdownHow how) {
    int host_how = 0;
    switch (how) {
    case ShutdownHow::RD:
        host_how = SD_RECEIVE;
        break;
    case ShutdownHow::WR:
        host_how = SD_SEND;
        break;
    case ShutdownHow::RDWR:
        host_how = SD_BOTH;
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented flag how={}", how);
        return Errno::SUCCESS;
    }
    const int shutdown_result = shutdown(fd, host_how);
#ifdef _WIN32
    // POSIX wakes a thread that is blocked in recv()/recvfrom() on this socket when shutdown(SHUT_RD or SHUT_RDWR) is called on it.
    // Winsock does not do that for datagram sockets: the blocked call simply stays blocked. A guest that stops a receiver thread
    // with shutdown() and then joins it waits forever (Just Dance 2022's local UDP listener). Cancelling the pending I/O gives
    // the POSIX behaviour; Recv() and RecvFrom() report the cancellation as end of input.
    const int shutdown_error = shutdown_result != SOCKET_ERROR ? 0 : WSAGetLastError();
    if (host_how != SD_SEND) {
        CancelIoEx(reinterpret_cast<HANDLE>(fd), nullptr);
    }
    if (shutdown_result == SOCKET_ERROR) {
        WSASetLastError(shutdown_error);
    }
#endif
    if (shutdown_result != SOCKET_ERROR) {
        return Errno::SUCCESS;
    }

    return GetAndLogLastError();
}

std::pair<s32, Errno> Socket::Recv(int flags, std::span<u8> message) {
    if ((static_cast<u32>(flags) & ~FLAG_MSG_PEEK) != 0) {
        return {-1, Errno::INVAL};
    }
    const int native_flags = (flags & FLAG_MSG_PEEK) != 0 ? MSG_PEEK : 0;
    ASSERT(message.size() < static_cast<size_t>((std::numeric_limits<int>::max)()));

    const auto result =
        recv(fd, reinterpret_cast<char*>(message.data()), static_cast<int>(message.size()), native_flags);
    if (result != SOCKET_ERROR) {
        return {static_cast<s32>(result), Errno::SUCCESS};
    }

#ifdef _WIN32
    if (WSAGetLastError() == WSAEINTR) {
        // Woken by Shutdown() on this socket (see there): POSIX reports end of input.
        return {0, Errno::SUCCESS};
    }
#endif
    return {-1, GetAndLogLastError()};
}

std::pair<s32, Errno> Socket::RecvFrom(int flags, std::span<u8> message, SockAddrIn* addr) {
    if ((static_cast<u32>(flags) & ~FLAG_MSG_PEEK) != 0) {
        return {-1, Errno::INVAL};
    }
    const int native_flags = (flags & FLAG_MSG_PEEK) != 0 ? MSG_PEEK : 0;
    ASSERT(message.size() < static_cast<size_t>((std::numeric_limits<int>::max)()));

    sockaddr_storage addr_in{};
    socklen_t addrlen = sizeof(addr_in);
    socklen_t* const p_addrlen = addr ? &addrlen : nullptr;
    sockaddr* const p_addr_in = addr ? reinterpret_cast<sockaddr*>(&addr_in) : nullptr;

    const auto result = recvfrom(fd, reinterpret_cast<char*>(message.data()),
                                 static_cast<int>(message.size()), native_flags, p_addr_in, p_addrlen);
    if (result != SOCKET_ERROR) {
        if (addr) {
            // Some hosts return no sender when a blocked UDP receive is shut down.
            if (addrlen == 0 && result == 0) {
                *addr = {};
            } else if (const auto endpoint = TranslateToSockAddrIn(p_addr_in, addrlen)) {
                *addr = *endpoint;
            } else {
                return {-1, Errno::AFNOSUPPORT};
            }
        }
        return {static_cast<s32>(result), Errno::SUCCESS};
    }

#ifdef _WIN32
    if (WSAGetLastError() == WSAEINTR) {
        // Woken by Shutdown() on this socket (see there): POSIX reports end of input.
        return {0, Errno::SUCCESS};
    }
#endif
    return {-1, GetAndLogLastError()};
}

std::pair<s32, Errno> Socket::Send(std::span<const u8> message, int flags) {
    ASSERT(message.size() < static_cast<size_t>((std::numeric_limits<int>::max)()));
    ASSERT(flags == 0);

    int native_flags = 0;
#ifdef __unix__
    native_flags |= MSG_NOSIGNAL; // do not send us SIGPIPE
#endif
    const auto result = send(fd, reinterpret_cast<const char*>(message.data()),
                             static_cast<int>(message.size()), native_flags);
    if (result != SOCKET_ERROR) {
        return {static_cast<s32>(result), Errno::SUCCESS};
    }

    return {-1, GetAndLogLastError(CallType::Send)};
}

std::pair<s32, Errno> Socket::SendTo(u32 flags, std::span<const u8> message,
                                     const SockAddrIn* addr) {
    ASSERT(flags == 0);

    const sockaddr* to = nullptr;
    socklen_t to_len = 0;
    std::optional<NativeAddress> host_addr_in;

    if (addr) {
        if (socket_domain != Domain::Unspecified && addr->family != socket_domain) {
            return {-1, Errno::AFNOSUPPORT};
        }
        host_addr_in = TranslateFromSockAddrIn(*addr);
        if (!host_addr_in) {
            return {-1, Errno::AFNOSUPPORT};
        }
        to = host_addr_in->Data();
        to_len = host_addr_in->length;
    }

    const auto result = sendto(fd, reinterpret_cast<const char*>(message.data()),
                               static_cast<int>(message.size()), 0, to, to_len);
    if (result != SOCKET_ERROR) {
        return {static_cast<s32>(result), Errno::SUCCESS};
    }

    return {-1, GetAndLogLastError(CallType::Send)};
}

Errno Socket::Close() {
    [[maybe_unused]] const int result = closesocket(fd);
    if (result != 0) {
        LOG_WARNING(Network, "closesocket failed, socket may already be closed");
    }
    fd = INVALID_SOCKET;

    return Errno::SUCCESS;
}

std::pair<Errno, Errno> Socket::GetPendingError() {
    auto [pending_err, getsockopt_err] = GetSockOpt<int>(fd, SO_ERROR);
    return {TranslateNativeError(pending_err), getsockopt_err};
}

Errno Socket::SetLinger(bool enable, u32 linger) {
    return SetSockOpt(fd, SO_LINGER, MakeLinger(enable, linger));
}

std::tuple<bool, u32, Errno> Socket::GetLinger() {
    auto [value, err] = GetSockOpt<decltype(MakeLinger(false, 0))>(fd, SO_LINGER);
    if (err != Errno::SUCCESS) {
        return {false, 0, err};
    }
    return {value.l_onoff != 0, static_cast<u32>(value.l_linger), Errno::SUCCESS};
}

Errno Socket::SetReuseAddr(bool enable) {
    return SetSockOpt<u32>(fd, SO_REUSEADDR, enable ? 1 : 0);
}

Errno Socket::SetKeepAlive(bool enable) {
    return SetSockOpt<u32>(fd, SO_KEEPALIVE, enable ? 1 : 0);
}

Errno Socket::SetBroadcast(bool enable) {
    return SetSockOpt<u32>(fd, SO_BROADCAST, enable ? 1 : 0);
}

// [Online] See the declaration comment in sockets.h.
std::pair<bool, Errno> Socket::GetReuseAddr() {
    auto [value, err] = GetSockOpt<u32>(fd, SO_REUSEADDR);
    return {value != 0, err};
}

std::pair<bool, Errno> Socket::GetKeepAlive() {
    auto [value, err] = GetSockOpt<u32>(fd, SO_KEEPALIVE);
    return {value != 0, err};
}

std::pair<bool, Errno> Socket::GetBroadcast() {
    auto [value, err] = GetSockOpt<u32>(fd, SO_BROADCAST);
    return {value != 0, err};
}

Errno Socket::SetSndBuf(u32 value) {
    return SetSockOpt(fd, SO_SNDBUF, value);
}

Errno Socket::SetRcvBuf(u32 value) {
    return SetSockOpt(fd, SO_RCVBUF, value);
}

std::pair<u32, Errno> Socket::GetSndBuf() {
    return GetSockOpt<u32>(fd, SO_SNDBUF);
}

std::pair<u32, Errno> Socket::GetRcvBuf() {
    return GetSockOpt<u32>(fd, SO_RCVBUF);
}

// [Online] SO_SNDTIMEO/SO_RCVTIMEO take a raw DWORD (milliseconds) on Winsock, but POSIX
// requires a struct timeval{tv_sec, tv_usec} instead -- passing the generic SetSockOpt<u32>'s
// 4-byte int there fails setsockopt with EINVAL (confirmed live: a parked UDP socket's drain
// thread call site never checked this Errno, so on Linux the timeout silently never applied and
// its background RecvFrom blocked forever, hanging StopDrain()'s join() the first time a parked
// socket needed to be reclaimed or expired -- P2P titles wedge shortly after their first NAT
// hole-punch).
#ifdef _WIN32
Errno Socket::SetSndTimeo(u32 value) {
    return SetSockOpt(fd, SO_SNDTIMEO, value);
}

Errno Socket::SetRcvTimeo(u32 value) {
    return SetSockOpt(fd, SO_RCVTIMEO, value);
}
#else
namespace {
Errno SetTimevalSockOpt(SOCKET fd_so, int option, u32 milliseconds) {
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(milliseconds / 1000);
    tv.tv_usec = static_cast<suseconds_t>((milliseconds % 1000) * 1000);
    const int result = setsockopt(fd_so, SOL_SOCKET, option, &tv, sizeof(tv));
    if (result != SOCKET_ERROR) {
        return Errno::SUCCESS;
    }
    return GetAndLogLastError();
}
} // namespace

Errno Socket::SetSndTimeo(u32 value) {
    return SetTimevalSockOpt(fd, SO_SNDTIMEO, value);
}

Errno Socket::SetRcvTimeo(u32 value) {
    return SetTimevalSockOpt(fd, SO_RCVTIMEO, value);
}
#endif

Errno Socket::SetNonBlock(bool enable) {
    if (EnableNonBlock(fd, enable)) {
        is_non_blocking = enable;
        return Errno::SUCCESS;
    }
    return GetAndLogLastError();
}

// [Online] IPPROTO_TCP-level, so these can't go through the generic SetSockOpt/GetSockOpt
// helpers above (they hardcode SOL_SOCKET). See the declaration comment in sockets.h.
Errno Socket::SetIpTtl(u32 ttl) {
    switch (Detail::SetNativeIpv4Ttl(fd, ttl)) {
    case Detail::TtlResult::Success:
        return Errno::SUCCESS;
    case Detail::TtlResult::Invalid:
        return Errno::INVAL;
    case Detail::TtlResult::SocketError:
        return GetAndLogLastError();
    }
    return Errno::INVAL;
}

std::pair<u32, Errno> Socket::GetIpTtl() {
    u32 ttl = 0;
    switch (Detail::GetNativeIpv4Ttl(fd, ttl)) {
    case Detail::TtlResult::Success:
        return {ttl, Errno::SUCCESS};
    case Detail::TtlResult::Invalid:
        return {0, Errno::INVAL};
    case Detail::TtlResult::SocketError:
        return {0, GetAndLogLastError()};
    }
    return {0, Errno::INVAL};
}

namespace {
Errno SetIpv6Option(SOCKET fd, int option, int value) {
    if (setsockopt(fd, IPPROTO_IPV6, option, reinterpret_cast<const char*>(&value),
                   sizeof(value)) == SOCKET_ERROR) {
        return GetAndLogLastError();
    }
    return Errno::SUCCESS;
}

std::pair<int, Errno> GetIpv6Option(SOCKET fd, int option) {
    int value = 0;
    socklen_t length = sizeof(value);
    if (getsockopt(fd, IPPROTO_IPV6, option, reinterpret_cast<char*>(&value), &length) ==
        SOCKET_ERROR) {
        return {0, GetAndLogLastError()};
    }
    // Winsock's IPV6_V6ONLY getter writes a one-byte boolean, even when the caller
    // provided an int-sized buffer. The remaining bytes were zero initialized above.
    if (length == 1 && option == IPV6_V6ONLY) {
        return {*reinterpret_cast<const unsigned char*>(&value), Errno::SUCCESS};
    }
    if (length != sizeof(value)) {
        return {0, Errno::INVAL};
    }
    return {value, Errno::SUCCESS};
}
} // namespace

Errno Socket::SetIpv6Only(bool enable) {
    return SetIpv6Option(fd, IPV6_V6ONLY, enable ? 1 : 0);
}

std::pair<bool, Errno> Socket::GetIpv6Only() {
    const auto [value, error] = GetIpv6Option(fd, IPV6_V6ONLY);
    return {value != 0, error};
}

Errno Socket::SetIpv6UnicastHops(s32 hops) {
    if (hops < -1 || hops > 255) {
        return Errno::INVAL;
    }
    return SetIpv6Option(fd, IPV6_UNICAST_HOPS, hops);
}

std::pair<s32, Errno> Socket::GetIpv6UnicastHops() {
    return GetIpv6Option(fd, IPV6_UNICAST_HOPS);
}

Errno Socket::SetNoDelay(bool enable) {
    const int value = enable ? 1 : 0;
    const int result = setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&value),
                                   sizeof(value));
    if (result != SOCKET_ERROR) {
        no_delay_cache = enable;
        return Errno::SUCCESS;
    }
    return GetAndLogLastError();
}

// [Online] getsockopt(IPPROTO_TCP, TCP_NODELAY) on a socket that hasn't finished connect()
// yet can come back with a short/zero-length value on Windows (confirmed live: the length
// check below fails on every connect cycle for this exact call). Since `value` is
// zero-initialized, a short write there silently reports nodelay=false even right after the
// guest set it true. Prefer the last value the guest itself set -- SetNoDelay already proved
// it took by checking setsockopt's own return -- over a getsockopt call whose length we can't
// trust; only fall back to the raw read if the guest never called SetNoDelay on this socket.
std::pair<bool, Errno> Socket::GetNoDelay() {
    int value = 0;
    socklen_t len = sizeof(value);
    const int result =
        getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&value), &len);
    if (result != SOCKET_ERROR) {
        if (len != sizeof(value)) {
            if (no_delay_cache) {
                return {*no_delay_cache, Errno::SUCCESS};
            }
            LOG_WARNING(Network, "getsockopt(TCP_NODELAY) returned len={} (expected {}), and no "
                                  "prior SetNoDelay to fall back on -- reporting false",
                        len, sizeof(value));
            return {false, Errno::SUCCESS};
        }
        return {value != 0, Errno::SUCCESS};
    }
    return {false, GetAndLogLastError()};
}

bool Socket::IsOpened() const {
    return fd != INVALID_SOCKET;
}

void Socket::HandleProxyPacket(const ProxyPacket& packet) {
    LOG_WARNING(Network, "ProxyPacket received, but not in Proxy mode!");
}

} // namespace Network
