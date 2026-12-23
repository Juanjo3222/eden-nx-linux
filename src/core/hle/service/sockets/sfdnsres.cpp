// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <charconv>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/settings.h"
#include "common/string_util.h"
#include "common/swap.h"
#include "core/core.h"
#include "core/hle/kernel/svc/online_deadline_watch.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/sockets/dns_wire.h"
#include "core/hle/service/sockets/online_uch.h"
#include "core/hle/service/sockets/sfdnsres.h"
#include "core/hle/service/sockets/sockets.h"
#include "core/hle/service/sockets/sockets_translate.h"
#include "core/internal_network/network.h"
#include "core/memory.h"

namespace Service::Sockets {

SFDNSRES::SFDNSRES(Core::System& system_) : ServiceFramework{system_, "sfdnsres"} {
    static const FunctionInfo functions[] = {
        {0, nullptr, "SetDnsAddressesPrivateRequest"},
        {1, nullptr, "GetDnsAddressPrivateRequest"},
        {2, &SFDNSRES::GetHostByNameRequest, "GetHostByNameRequest"},
        {3, nullptr, "GetHostByAddrRequest"},
        {4, nullptr, "GetHostStringErrorRequest"},
        {5, &SFDNSRES::GetGaiStringErrorRequest, "GetGaiStringErrorRequest"},
        {6, &SFDNSRES::GetAddrInfoRequest, "GetAddrInfoRequest"},
        {7, &SFDNSRES::GetNameInfoRequest, "GetNameInfoRequest"},
        {8, &SFDNSRES::GetCancelHandleRequest, "RequestCancelHandleRequest"},
        {9, &SFDNSRES::CancelRequest, "CancelRequest"},
        {10, &SFDNSRES::GetHostByNameRequestWithOptions, "GetHostByNameRequestWithOptions"},
        {11, nullptr, "GetHostByAddrRequestWithOptions"},
        {12, &SFDNSRES::GetAddrInfoRequestWithOptions, "GetAddrInfoRequestWithOptions"},
        {13, &SFDNSRES::GetNameInfoRequestWithOptions, "GetNameInfoRequestWithOptions"},
        {14, &SFDNSRES::ResolverSetOptionRequest, "ResolverSetOptionRequest"},
        {15, nullptr, "ResolverGetOptionRequest"},
    };
    RegisterHandlers(functions);
}

SFDNSRES::~SFDNSRES() = default;

static std::mutex g_last_host_mutex;
static std::unordered_map<std::string, std::string> g_last_host_for_ip;

void SetLastHostForIp(const std::string& ip, const std::string& host) {
    std::lock_guard lock(g_last_host_mutex);
    g_last_host_for_ip[ip] = host;
}

std::string GetLastHostForIp(const std::string& ip) {
    std::lock_guard lock(g_last_host_mutex);
    auto it = g_last_host_for_ip.find(ip);
    if (it != g_last_host_for_ip.end()) {
        return it->second;
    }
    return "";
}

// [Online] See sfdnsres.h's declaration comment. Real bug this exists for (Splatoon 3,
// confirmed via Ryujinx-Online hitting the identical failure on the same guest binary):
// its gRPC channel resolves a redirected Online hostname correctly here, then later loses
// that address in its own connection-establishment plumbing and calls connect() with a
// zeroed IP -- but the SAME port it originally resolved for. Recording "port -> resolved IP"
// at resolution time lets BSD::ConnectImpl recover the real address for that exact port.
static std::mutex g_last_ip_for_port_mutex;
static std::unordered_map<u16, Network::IPv4Address> g_last_ip_for_port;

void SetLastIpForPort(u16 port, Network::IPv4Address ip) {
    if (port == 0) {
        return;
    }
    std::lock_guard lock(g_last_ip_for_port_mutex);
    g_last_ip_for_port[port] = ip;
}

std::optional<Network::IPv4Address> GetLastIpForPort(u16 port) {
    if (port == 0) {
        return std::nullopt;
    }
    std::lock_guard lock(g_last_ip_for_port_mutex);
    auto it = g_last_ip_for_port.find(port);
    if (it != g_last_ip_for_port.end()) {
        return it->second;
    }
    return std::nullopt;
}

// No server address is baked in: unconfigured builds fall back to loopback and redirect nowhere.
static std::string GetConfiguredIp(const std::string& setting, const char* env_var) {
    if (!setting.empty()) {
        return setting;
    }
    if (const char* env = std::getenv(env_var); env && *env) {
        return env;
    }
    return "127.0.0.1";
}

// [Online] La redirection est-elle active ?
//
// Le reglage « enable_online » n'existe QUE dans la facade Qt (src/citron/main.cpp) : la facade
// SDL (citron_cmd) ne le cable nulle part et le reecrit a sa valeur par defaut, false, au
// demarrage. Mesure du 2026-08-25 : lance par citron-cmd, Splatoon 3 a resolu
// « t-dce9377b-lp1.lp1.t.npln.srv.nintendo.net » vers 34.49.112.177 — le VRAI serveur de Nintendo —
// alors que le fichier de configuration portait bien enable_online=true.
//
// On accepte donc aussi une activation par l'environnement, exactement comme GetConfiguredIp le
// fait deja pour les deux adresses. Une valeur vide, « 0 », « false » ou « no » ne l'active pas.
static bool RedirectionOnlineActive() {
    if (Settings::values.enable_online.GetValue()) {
        return true;
    }
    const char* env = std::getenv("ONLINE_ENABLE");
    if (env == nullptr || *env == '\0') {
        return false;
    }
    const std::string v = Common::ToLower(env);
    return v != "0" && v != "false" && v != "no" && v != "off";
}

std::optional<Network::IPv4Address> GetOnlineServerAddress() {
    if (!RedirectionOnlineActive()) {
        return std::nullopt;
    }
    Network::IPv4Address ip{};
    if (!Network::TryParseIPv4Literal(
            GetConfiguredIp(Settings::values.online_server_ip.GetValue(), "ONLINE_SERVER_IP"),
            ip)) {
        return std::nullopt;
    }
    return ip;
}

static std::optional<std::string> GetOnlineRedirectIp(const std::string& host, u64 program_id) {
    if (!RedirectionOnlineActive()) {
        return std::nullopt;
    }

    const std::string server_ip =
        GetConfiguredIp(Settings::values.online_server_ip.GetValue(), "ONLINE_SERVER_IP");
    const std::string nat_ip =
        GetConfiguredIp(Settings::values.online_nat_ip.GetValue(), "ONLINE_NAT_IP");

    // Only PvZ BfN's Blaze hosts; other EA traffic and titles keep their normal DNS.
    constexpr u64 PvZBattleForNeighborville = 0x0100C56010FD8000ULL;
    if (program_id == PvZBattleForNeighborville &&
        (host == "spring18.gosredirector.ea.com" ||
         (host.starts_with("pvzgw3prodapp-") && host.ends_with(".ea.com")))) {
        LOG_INFO(Service, "[Online] Redirecting PVZ BFN Blaze host '{}' -> '{}'", host,
                 server_ip);
        return server_ip;
    }

    // Dragon Ball FighterZ signs in to Bandai Namco's own API before any NEX traffic.
    constexpr u64 DragonBallFighterZ = 0x0100A250097F0000ULL;
    if (program_id == DragonBallFighterZ && host == "dbf.channel.or.jp") {
        LOG_INFO(Service, "[Online] Redirecting DBFZ API host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // Friday the 13th logs in to IllFonic's own REST backend right after NEX Register.
    constexpr u64 FridayThe13th = 0x010092A00C4B6000ULL;
    if (program_id == FridayThe13th && host == "nswitch.f13.illfonic.com") {
        LOG_INFO(Service, "[Online] Redirecting Friday the 13th backend '{}' -> '{}'", host,
                 server_ip);
        return server_ip;
    }

    // Sonic Racing CrossWorlds signs in to Epic Online Services, then to SEGA's own backend
    // (prod-api/prod-cdn.sora-online.net); our stand-in serves both. EOS P2P relays through
    // Epic's TURN host with credentials our server issues, so that host goes to our coturn.
    constexpr u64 SonicRacingCrossWorlds = 0x01006E001823C000ULL;
    if (program_id == SonicRacingCrossWorlds &&
        (host == "api.epicgames.dev" || host == "prod-api.sora-online.net" ||
         host == "prod-cdn.sora-online.net" || host == "turn.rtcp.on.epicgames.com")) {
        LOG_INFO(Service, "Redirecting CrossWorlds host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // Among Us signs in to Epic Online Services, then to Innersloth's account service, and finds
    // rooms through three regional matchmakers. api.epicgames.dev is shared with other Epic titles,
    // so it is redirected only while Among Us runs; the Online server forwards anything that is
    // not Among Us to the real Epic.
    constexpr u64 AmongUs = 0x0100B0C013912000ULL;
    if (program_id == AmongUs &&
        (host == "api.epicgames.dev" || host == "backend.innersloth.com" ||
         host == "matchmaker.among.us" || host == "matchmaker-eu.among.us" ||
         host == "matchmaker-as.among.us")) {
        LOG_INFO(Service, "[Online] Redirecting Among Us host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // Guilty Gear -Strive- signs in to Epic Online Services at boot, then calls Arc System Works'
    // API and its two match servers when the player goes online. api.epicgames.dev is shared with
    // other Epic titles, so it is redirected only while Strive runs. ONLINE_GGST_IP points the
    // four hosts at a local test server without moving the rest of Online.
    // 0100AB401F136000 is the analysed release (JP cartridge, update 1.08). The US, EU and Asian
    // IDs come from their DLC/listing IDs and are not checked against a binary yet.
    const bool is_guilty_gear_strive =
        program_id == 0x0100AB401F136000ULL || program_id == 0x01002F4020718000ULL ||
        program_id == 0x01002F402071A000ULL || program_id == 0x010034A020A5C000ULL;
    if (is_guilty_gear_strive &&
        (host == "api.epicgames.dev" || host == "switch-ggst-game.guiltygear.com" ||
         host == "prod-switch-match-ggst-game.guiltygear.com" ||
         host == "prod-to3match-ggst-game.guiltygear.com")) {
        const char* ggst_ip = std::getenv("ONLINE_GGST_IP");
        const std::string target = (ggst_ip && *ggst_ip) ? std::string{ggst_ip} : server_ip;
        LOG_INFO(Service, "[Online] Redirecting Guilty Gear Strive host '{}' -> '{}'", host,
                 target);
        return target;
    }

    // Just Dance 2022: exact service hosts on the lab or deployed Online server.
    constexpr u64 JustDance2022 = 0x0100EA6014BB8000ULL;
    if (program_id == JustDance2022 &&
        (server_ip == "127.0.0.5" || server_ip == "38.7.24.63") &&
        (host == "public-ubiservices.ubi.com" ||
         host == "public-ws-ubiservices.ubi.com" || host == "jd.ubisoft.com" ||
         host == "phonescoring.jd.ubisoft.com" ||
         host == "v2.phonescoring.jd.ubisoft.com")) {
        LOG_INFO(Service, "[Online] Redirecting Just Dance host '{}' -> '{}'",
                 host, server_ip);
        return server_ip;
    }

    // UNO signs in through Ubisoft's public services endpoint before any matchmaking. The
    // redirect is limited to that exact host while UNO runs; other Ubisoft titles are untouched.
    constexpr u64 Uno = 0x0100B6E012EBE000ULL;
    if (program_id == Uno && host == "public-ubiservices.ubi.com") {
        LOG_INFO(Service, "[Online] Redirecting UNO host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // Ultimate Chicken Horse: brainCloud RPC and its three regional allocation hosts, the same names
    // Prelude writes into the hosts file. Limited to the title so no other game is redirected.
    if (OnlineUch::IsTitle(program_id) && OnlineUch::IsServiceHost(host)) {
        LOG_INFO(Service, "[Online] Redirecting UCH host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // SpeedRunners 2 signs in to brainCloud before it uses Photon for rooms. The brainCloud host is shared
    // with Ultimate Chicken Horse, so redirects apply only while SpeedRunners 2 runs and only for these
    // exact hosts. Photon matchmaking and gameplay are served independently by Online.
    constexpr u64 SpeedRunners2 = 0x01004CC023582000ULL;
    if (program_id == SpeedRunners2 &&
        (host == "api.braincloudservers.com" || host == "ns.photonengine.io" ||
         host == "api.gameanalytics.com")) {
        LOG_INFO(Service, "[Online] Redirecting SpeedRunners 2 host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // Crypt of the NecroDancer signs in to brainCloud for its online services.
    // The host is shared with other brainCloud titles, so it is redirected only while NecroDancer
    // runs. vortexbuffer.com, which the game also contacts, keeps resolving normally.
    constexpr u64 CryptOfTheNecroDancer = 0x0100CEA007D08000ULL;
    if (program_id == CryptOfTheNecroDancer && host == "api.braincloudservers.com") {
        LOG_INFO(Service, "[Online] Redirecting NecroDancer host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // World War Z: Saber's Hydra API (wwz*.wwzapi.com) and RedLynx dispatcher (rlx*.hydrapi.net).
    constexpr u64 WorldWarZ = 0x010099F013898000ULL;
    if (program_id == WorldWarZ &&
        (host.ends_with(".wwzapi.com") || host.ends_with(".hydrapi.net"))) {
        LOG_INFO(Service, "Redirecting World War Z host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // NAT check (nncs1/nncs2). Pia classifies the NAT by comparing answers from two servers on
    // different addresses; one address for both fails the test (2618-0201). Without a custom
    // second server, nncs1 goes to the Online server and nncs2 stays Nintendo's own: the two
    // addresses still differ, and the Online server sees the UDP port this console's router
    // really opens, so game servers can hand peers a port they can reach. The probes carry no
    // account data.
    const bool nncs1 = host.starts_with("nncs1-");
    if ((nncs1 || host.starts_with("nncs2-")) && host.ends_with(".n.n.srv.nintendo.net")) {
        const char* env_nat = std::getenv("ONLINE_NAT_IP");
        if (Settings::values.online_nat_ip.GetValue().empty() && !(env_nat && *env_nat)) {
            if (nncs1) {
                LOG_INFO(Service, "[Online] Redirecting NAT check host '{}' -> '{}'", host,
                         server_ip);
                return server_ip;
            }

            // Resolved by real DNS; returning a value also keeps it off the srv.nintendo.net
            // blocklist, which would otherwise fail the lookup.
            LOG_INFO(Service, "[Online] NAT check host '{}' uses Nintendo's own server", host);
            return host;
        }
        const std::string& target = nncs1 ? server_ip : nat_ip;
        LOG_INFO(Service, "[Online] Redirecting NAT check host '{}' -> '{}'", host, target);
        return target;
    }

    if (host == "nintendo.net" || host.ends_with(".nintendo.net") ||
        host == "nintendo.com" || host.ends_with(".nintendo.com") ||
        host == "nintendowifi.net" || host.ends_with(".nintendowifi.net") ||
        host == "nintendo.co.jp" || host.ends_with(".nintendo.co.jp")) {
        LOG_INFO(Service, "[Online] Redirecting Nintendo host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // Minecraft Dungeons II uses this PlayFab title for its online bootstrap.
    // Keep the redirect title-specific; other PlayFab games use different services.
    if (host == "83156.playfabapi.com" || host == "vex.minecraftservices.com" ||
        host == "s2s-vex.minecraftservices.com") {
        LOG_INFO(Service, "[Online] Redirecting Dungeons II host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }
    // Its Xbox Live sign-in (XAL) too, but only while Dungeons II runs: other titles may use
    // real Xbox Live accounts.
    constexpr u64 DungeonsII = 0x0100A7C01B792000ULL;
    if (program_id == DungeonsII &&
        (host == "xboxlive.com" || host.ends_with(".xboxlive.com") || host == "login.live.com")) {
        LOG_INFO(Service, "[Online] Redirecting Dungeons II host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    // Titles published by Activision/Blizzard reach Demonware rather than Nintendo's own
    // services: auth over TLS, the lobby and NAT discovery on 3074, and the shared
    // stun.<region>.demonware.net responders.
    if (host == "demonware.net" || host.ends_with(".demonware.net")) {
        LOG_INFO(Service, "[Online] Redirecting Demonware host '{}' -> '{}'", host, server_ip);
        return server_ip;
    }

    return std::nullopt;
}

// [Online] Debug-only tap: redirects an "npln" host straight to a local TLS-terminating
// proxy instead of production, for protocol inspection. Independent of enable_online (this
// isn't a Online-server redirect, just a temporary debugging aid) -- unset by default, so it
// never affects a normal run. ONLINE_S3_DEBUG_PROXY_IP=<ip> to enable.
static std::optional<std::string> GetNplnDebugProxyIp(const std::string& host) {
    if (Common::ToLower(host).find("npln") == std::string::npos) {
        return std::nullopt;
    }
    const char* env = std::getenv("ONLINE_S3_DEBUG_PROXY_IP");
    if (!env || !*env) {
        return std::nullopt;
    }
    LOG_INFO(Service, "[Online] Redirecting npln host '{}' -> debug proxy '{}'", host, env);
    return std::string(env);
}

// [Online] Optional delay before the first "npln" host resolution, against a hypothesized
// startup deadlock. Disabled by default (max_wait_ms=0) -- unconfirmed benefit, and a nonzero
// delay now blocks every other socket IPC call too (bsdsocket is single-threaded).
// ONLINE_NPLN_DELAY_MS opts back into a fixed wait if ever needed.
static std::once_flag g_npln_delay_once;

static void MaybeDelayNplnInit(const std::string& host) {
    if (Common::ToLower(host).find("npln") == std::string::npos) {
        return;
    }
    std::call_once(g_npln_delay_once, [] {
        int max_wait_ms = 0;
        if (const char* env = std::getenv("ONLINE_NPLN_DELAY_MS"); env && *env) {
            try {
                const int parsed = std::stoi(env);
                if (parsed >= 0) {
                    max_wait_ms = parsed;
                }
            } catch (const std::exception&) {
                // Malformed override -- keep the default rather than fail resolution over it.
            }
        }
        if (max_wait_ms <= 0) {
            return;
        }

        LOG_INFO(Service,
                 "[Online] Holding the first npln host resolution until the JIT/shader-compile "
                 "burst settles before gRPC's connection setup starts ({} ms) (see "
                 "MaybeDelayNplnInit)",
                 max_wait_ms);

        std::this_thread::sleep_for(std::chrono::milliseconds(max_wait_ms));

        LOG_INFO(Service, "[Online] npln hold finished after {} ms", max_wait_ms);

        // [Online][DIAG] Arm a short window during which any finite, non-trivial
        // WaitSynchronization timeout gets logged -- see online_deadline_watch.h. This is
        // trying to directly OBSERVE the game's gRPC call deadline (if it's implemented as a
        // timed kernel wait) rather than continuing to guess at it via static binary analysis.
        Kernel::Svc::ArmOnlineDeadlineWatch(90000);
        LOG_INFO(Service, "[Online][DIAG] Deadline watch armed for 90000 ms");
    });
}

enum class NetDbError : s32 {
    Internal = -1,
    Success = 0,
    HostNotFound = 1,
    TryAgain = 2,
    NoRecovery = 3,
    NoData = 4,
};

static const constexpr std::array blockedDomains = {
    "srv.nintendo.net", //obvious
    "nintendo.es",
    "nintendowifi.net",
    "nintendo-europe.com",
    "nintendo.com.hk",
    "nintendo.com.au",
    "nintendo.co.kr",
    "nintendo.co.uk",
    "nintendo.co.jp",
    "nintendo.co.nz",
    "nintendo.co.za",
    "nintendo.com",
    "nintendo.jp",
    "nintendo.tw",
    "nintendo.at",
    "nintendo.be",
    "nintendo.dk",
    "nintendo.de",
    "nintendo.fi",
    "nintendo.fr",
    "nintendo.gr",
    "nintendo.hu",
    "nintendo.it",
    "nintendo.nl",
    "nintendo.no",
    "nintendo.pt",
    "nintendo.ru",
    "nintendo.ch",
    "nintendo.se",
    "nintendoswitch.com.cn",
    "nintendoswitch.com",
    "sun.hac.lp1.d4c.nintendo.net",
    "phoenix-api.wbagora.com", //hogwarts legacy
    "battle.net",
    "microsoft.com", //minecraft dungeons + other games
    "mojang.com",
    "xboxlive.com",
    "api.epicgames.dev", // marvel cosmic invasion +?
    "minecraftservices.com"
};

static bool IsBlockedHost(const std::string& host) {
    return std::any_of(
        blockedDomains.begin(), blockedDomains.end(),
        [&host](const std::string& domain) { return host.find(domain) != std::string::npos; });
}

static NetDbError GetAddrInfoErrorToNetDbError(GetAddrInfoError result) {
    // These combinations have been verified on console (but are not
    // exhaustive).
    switch (result) {
    case GetAddrInfoError::SUCCESS:
        return NetDbError::Success;
    case GetAddrInfoError::AGAIN:
        return NetDbError::TryAgain;
    case GetAddrInfoError::NODATA:
        return NetDbError::HostNotFound;
    case GetAddrInfoError::SERVICE:
        return NetDbError::Success;
    default:
        return NetDbError::HostNotFound;
    }
}

static Errno GetAddrInfoErrorToErrno(GetAddrInfoError result) {
    // These combinations have been verified on console (but are not
    // exhaustive).
    switch (result) {
    case GetAddrInfoError::SUCCESS:
        // Note: Sometimes a successful lookup sets errno to EADDRNOTAVAIL for
        // some reason, but that doesn't seem useful to implement.
        return Errno::SUCCESS;
    case GetAddrInfoError::AGAIN:
        return Errno::SUCCESS;
    case GetAddrInfoError::NODATA:
        return Errno::SUCCESS;
    case GetAddrInfoError::SERVICE:
        return Errno::INVAL;
    default:
        return Errno::SUCCESS;
    }
}

// Size of a BSD sockaddr_in on the wire (len, family, port, addr, zero[8]).
constexpr std::size_t SockAddrInWireSize = DnsWire::IPv4AddressSize;

template <typename T>
static void Append(std::vector<u8>& vec, T t) {
    const size_t offset = vec.size();
    vec.resize(offset + sizeof(T));
    std::memcpy(vec.data() + offset, &t, sizeof(T));
}

static void AppendNulTerminated(std::vector<u8>& vec, std::string_view str) {
    const size_t offset = vec.size();
    vec.resize(offset + str.size() + 1);
    std::memmove(vec.data() + offset, str.data(), str.size());
}

// We implement gethostbyname using the host's getaddrinfo rather than the
// host's gethostbyname, because it simplifies portability: e.g., getaddrinfo
// behaves the same on Unix and Windows, unlike gethostbyname where Windows
// doesn't implement h_errno.
static std::vector<u8> SerializeAddrInfoAsHostEnt(const std::vector<Network::AddrInfo>& vec,
                                                  std::string_view host) {

    std::vector<u8> data;
    // h_name: use the input hostname (append nul-terminated)
    AppendNulTerminated(data, host);
    // h_aliases: leave empty

    Append<u32_be>(data, 0); // count of h_aliases
    // (If the count were nonzero, the aliases would be appended as nul-terminated here.)
    Append<u16_be>(data, static_cast<u16>(Domain::INET)); // h_addrtype
    Append<u16_be>(data, sizeof(Network::IPv4Address));   // h_length
    // h_addr_list:
    size_t count = vec.size();
    ASSERT(count <= UINT32_MAX);
    Append<u32_be>(data, static_cast<uint32_t>(count));
    for (const Network::AddrInfo& addrinfo : vec) {
        // On the Switch, this is passed through htonl despite already being
        // big-endian, so it ends up as little-endian.
        Append<u32_le>(data, Network::IPv4AddressToInteger(addrinfo.addr.ip));

        LOG_INFO(Service, "Resolved host '{}' to IPv4 address {}", host,
                 Network::IPv4AddressToString(addrinfo.addr.ip));
    }
    return data;
}

static std::pair<u32, GetAddrInfoError> GetHostByNameRequestImpl(HLERequestContext& ctx,
                                                                 u64 program_id) {
    struct InputParameters {
        u8 use_nsd_resolve;
        u32 cancel_handle;
        u64 process_id;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    IPC::RequestParser rp{ctx};
    const auto parameters = rp.PopRaw<InputParameters>();

    LOG_WARNING(
        Service,
        "called with ignored parameters: use_nsd_resolve={}, cancel_handle={}, process_id={}",
        parameters.use_nsd_resolve, parameters.cancel_handle, parameters.process_id);

    const auto host_buffer = ctx.ReadBuffer(0);
    std::string host = Common::StringFromBuffer(host_buffer);
    // For now, ignore options, which are in input buffer 1 for GetHostByNameRequestWithOptions.

    LOG_INFO(Service, "[Online] DNS resolve (GetHostByName) requested: host={}", host);

    // [Online] See MaybeDelayNplnInit's declaration comment.
    MaybeDelayNplnInit(host);

    Network::IPv6Address ipv6{};
    if (Network::TryParseIPv6Literal(host.substr(0, host.find('%')), ipv6)) {
        // The Horizon hostent wire protocol is IPv4-only; do not reinterpret a numeric IPv6
        // scope suffix as an NSD environment placeholder.
        return {0, GetAddrInfoError::ADDRFAMILY};
    }

    if (parameters.use_nsd_resolve || host.find('%') != std::string::npos) {
        auto pos = host.find('%');
        if (pos != std::string::npos) {
            host.replace(pos, 1, "lp1");
        }
        if (host == "api.accounts.nintendo.com" || host == "accounts.nintendo.com") {
            host = "e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com";
        }
        LOG_INFO(Service, "[sfdnsres] NSD resolved host to '{}'", host);
    }

    // [Online] A redirect takes priority over Eden's blocklist; the blocklist still applies
    // to every host Online does not redirect (and to everything when Online is off).
    std::string query_host = host;
    auto redirect = GetOnlineRedirectIp(host, program_id);
    if (redirect.has_value()) {
        query_host = *redirect;
    } else if (IsBlockedHost(host)) {
        LOG_WARNING(Network, "Resolution of hostname {} requested, returning EAI_AGAIN", host);
        return {0, GetAddrInfoError::AGAIN};
    }

    auto res = Network::GetAddressInfo(query_host, /*service*/ std::nullopt, Network::Domain::INET);
    if (!res.has_value()) {
        return {0, Translate(res.error())};
    }

    const std::vector<u8> data = SerializeAddrInfoAsHostEnt(res.value(), host);
    if (res.value().empty()) {
        return {0, GetAddrInfoError::NODATA};
    }
    if (!ctx.CanWriteBuffer(0) || data.size() > ctx.GetWriteBufferSize(0)) {
        return {0, GetAddrInfoError::OVERFLOW_};
    }
    const u32 data_size = static_cast<u32>(data.size());
    ctx.WriteBuffer(data, 0);

    if (redirect.has_value()) {
        for (const auto& addrinfo : res.value()) {
            if (addrinfo.addr.family == Network::Domain::INET) {
                SetLastHostForIp(Network::IPv4AddressToString(addrinfo.addr.ip), host);
            }
        }
    }

    return {data_size, GetAddrInfoError::SUCCESS};
}

void SFDNSRES::GetHostByNameRequest(HLERequestContext& ctx) {
    auto [data_size, emu_gai_err] =
        GetHostByNameRequestImpl(ctx, system.GetApplicationProcessProgramID());

    struct OutputParameters {
        NetDbError netdb_error;
        Errno bsd_errno;
        u32 data_size;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
        .data_size = data_size,
    });
}

void SFDNSRES::GetHostByNameRequestWithOptions(HLERequestContext& ctx) {
    auto [data_size, emu_gai_err] =
        GetHostByNameRequestImpl(ctx, system.GetApplicationProcessProgramID());

    struct OutputParameters {
        u32 data_size;
        NetDbError netdb_error;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .data_size = data_size,
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
    });
}

static std::vector<u8> SerializeAddrInfo(const std::vector<Network::AddrInfo>& vec,
                                         std::string_view host) {
    // Adapted from
    // https://github.com/switchbrew/libnx/blob/c5a9a909a91657a9818a3b7e18c9b91ff0cbb6e3/nx/source/runtime/resolver.c#L190
    std::vector<u8> data;

    for (const auto& addrinfo : vec) {
        if (!DnsWire::AppendAddressInfo(data, static_cast<u32>(Translate(addrinfo.socket_type)),
                                        static_cast<u32>(Translate(addrinfo.protocol)),
                                        addrinfo.addr, addrinfo.canon_name.value_or(""))) {
            continue;
        }

        // Avoid recording a native IPv6 address as an IPv4 redirect or exposing its full address.
        if (addrinfo.family == Network::Domain::INET) {
            LOG_INFO(Service, "Resolved host '{}' to IPv4 address {}", host,
                     Network::IPv4AddressToString(addrinfo.addr.ip));
        } else {
            LOG_INFO(Service, "Resolved host '{}' to IPv6 address", host);
        }
    }

    data.resize(data.size() + 4, 0); // 4-byte sentinel value

    return data;
}

namespace {
struct ResolverHints {
    Network::Domain family = Network::Domain::Unspecified;
    Network::Type type = Network::Type::Unspecified;
    Network::Protocol protocol = Network::Protocol::Unspecified;
    u32 flags{};
};

GetAddrInfoError DecodeResolverHints(std::span<const u8> input, ResolverHints& result) {
    DnsWire::Hints guest{};
    switch (DnsWire::ReadHints(input, guest)) {
    case DnsWire::HintsError::Invalid:
        return GetAddrInfoError::BADHINTS;
    case DnsWire::HintsError::BadFlags:
        return GetAddrInfoError::BADFLAGS;
    case DnsWire::HintsError::Success:
        break;
    }

    switch (guest.family) {
    case 0:
        result.family = Network::Domain::Unspecified;
        break;
    case DnsWire::IPv4Family:
        result.family = Network::Domain::INET;
        break;
    case DnsWire::IPv6Family:
        result.family = Network::Domain::INET6;
        break;
    default:
        return GetAddrInfoError::FAMILY;
    }

    switch (static_cast<Type>(guest.type)) {
    case Type::Unspecified:
    case Type::STREAM:
    case Type::DGRAM:
    case Type::RAW:
    case Type::SEQPACKET:
        result.type = Translate(static_cast<Type>(guest.type));
        break;
    default:
        return GetAddrInfoError::SOCKTYPE;
    }

    switch (static_cast<Protocol>(guest.protocol)) {
    case Protocol::IP:
        // IPPROTO_IP is also the default/unspecified protocol in getaddrinfo.
        result.protocol = Network::Protocol::Unspecified;
        break;
    case Protocol::TCP:
    case Protocol::UDP:
    case Protocol::ICMP:
    case Protocol::ICMPV6:
        result.protocol = Translate(static_cast<Protocol>(guest.protocol));
        break;
    default:
        return GetAddrInfoError::PROTOCOL;
    }

    const auto set_flag = [&](u32 guest_flag, u32 native_flag) {
        if (guest.flags & guest_flag) {
            result.flags |= native_flag;
        }
    };
    set_flag(DnsWire::Passive, Network::ADDRINFO_PASSIVE);
    set_flag(DnsWire::CanonName, Network::ADDRINFO_CANONNAME);
    set_flag(DnsWire::NumericHost, Network::ADDRINFO_NUMERICHOST);
    set_flag(DnsWire::NumericService, Network::ADDRINFO_NUMERICSERV);
    set_flag(DnsWire::V4Mapped, Network::ADDRINFO_V4MAPPED);
    set_flag(DnsWire::All, Network::ADDRINFO_ALL);
    set_flag(DnsWire::AddrConfig, Network::ADDRINFO_ADDRCONFIG);
    return GetAddrInfoError::SUCCESS;
}

std::pair<u32, GetAddrInfoError> WriteAddrInfoResponse(HLERequestContext& ctx,
                                                    const std::vector<Network::AddrInfo>& entries,
                                                    std::string_view host) {
    if (entries.empty()) {
        return {0, GetAddrInfoError::NODATA};
    }
    const auto data = SerializeAddrInfo(entries, host);
    if (!ctx.CanWriteBuffer(0) || data.size() > ctx.GetWriteBufferSize(0)) {
        return {0, GetAddrInfoError::OVERFLOW_};
    }
    ctx.WriteBuffer(data, 0);
    return {static_cast<u32>(data.size()), GetAddrInfoError::SUCCESS};
}
} // namespace

static std::pair<u32, GetAddrInfoError> GetAddrInfoRequestImpl(HLERequestContext& ctx,
                                                               u64 program_id) {
    struct InputParameters {
        u8 use_nsd_resolve;
        u32 cancel_handle;
        u64 process_id;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    IPC::RequestParser rp{ctx};
    const auto parameters = rp.PopRaw<InputParameters>();

    LOG_WARNING(
        Service,
        "called with ignored parameters: use_nsd_resolve={}, cancel_handle={}, process_id={}",
        parameters.use_nsd_resolve, parameters.cancel_handle, parameters.process_id);

    std::string host;
    if (ctx.CanReadBuffer(0)) {
        host = Common::StringFromBuffer(ctx.ReadBuffer(0));
    }

    LOG_INFO(Service, "[Online] DNS resolve (GetAddrInfo) requested: host={}", host);

    // [Online] See MaybeDelayNplnInit's declaration comment.
    MaybeDelayNplnInit(host);

    // [Online] A literal IP has nothing to resolve -- return it as-is, before any of the
    // redirect/blocklist/NSD-rewrite logic below, all of which exist to turn a HOSTNAME into
    // the right address and have no business touching an address that's already one. See
    // TryParseIPv4Literal's declaration comment in internal_network/network.h. Falling through
    // to a real resolution here made Splatoon 3's gRPC stack build its HTTP/2 :authority from a
    // corrupted canonical name and close its NPLN connections right after the TLS handshake.
    std::optional<std::string> service = std::nullopt;
    if (ctx.CanReadBuffer(1)) {
        const std::span<const u8> service_buffer = ctx.ReadBuffer(1);
        service = Common::StringFromBuffer(service_buffer);
        if (service->empty()) {
            service.reset();
        }
    }

    ResolverHints hints;
    if (ctx.CanReadBuffer(2)) {
        const auto error = DecodeResolverHints(ctx.ReadBuffer(2), hints);
        if (error != GetAddrInfoError::SUCCESS) {
            return {0, error};
        }
    }

    Network::IPv4Address literal_ipv4{};
    Network::IPv6Address literal_ipv6{};
    const bool is_ipv4 = Network::TryParseIPv4Literal(host, literal_ipv4);
    // Test the part before a scope delimiter so scoped numeric IPv6 addresses never go
    // through the NSD '%' placeholder substitution. getaddrinfo validates the scope itself.
    const bool is_ipv6 = Network::TryParseIPv6Literal(host.substr(0, host.find('%')), literal_ipv6);
    if (is_ipv4 || is_ipv6) {
        const auto literal_family = is_ipv6 ? Network::Domain::INET6 : Network::Domain::INET;
        const bool map_ipv4 = is_ipv4 && hints.family == Network::Domain::INET6 &&
                              (hints.flags & Network::ADDRINFO_V4MAPPED) != 0;
        if (!map_ipv4 && hints.family != Network::Domain::Unspecified &&
            hints.family != literal_family) {
            return {0, GetAddrInfoError::ADDRFAMILY};
        }

        // Preserve the existing TCP default for numeric IPv4 addresses and always retain
        // their literal canonical name. Do not record numeric addresses in the redirect cache.
        if (hints.type == Network::Type::Unspecified &&
            hints.protocol == Network::Protocol::Unspecified) {
            hints.type = Network::Type::STREAM;
            hints.protocol = Network::Protocol::TCP;
        }
        const auto literal_flags = (hints.flags | Network::ADDRINFO_NUMERICHOST) &
                                   ~(Network::ADDRINFO_V4MAPPED | Network::ADDRINFO_ALL |
                                     Network::ADDRINFO_ADDRCONFIG);
        auto result = Network::GetAddressInfo(host, service, literal_family, hints.type,
                                               hints.protocol, literal_flags);
        if (!result.has_value()) {
            return {0, Translate(result.error())};
        }
        for (auto& entry : result.value()) {
            entry.canon_name = host;
            if (map_ipv4) {
                DnsWire::MapIPv4Address(entry);
            }
        }
        return WriteAddrInfoResponse(ctx, result.value(), host);
    }

    if (!host.empty() && (hints.flags & Network::ADDRINFO_NUMERICHOST)) {
        return {0, GetAddrInfoError::NONAME};
    }

    if (parameters.use_nsd_resolve || host.find('%') != std::string::npos) {
        auto pos = host.find('%');
        if (pos != std::string::npos) {
            host.replace(pos, 1, "lp1");
        }
        if (host == "api.accounts.nintendo.com" || host == "accounts.nintendo.com") {
            host = "e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com";
        }
        LOG_INFO(Service, "[sfdnsres] NSD resolved host to '{}'", host);
    }

    // [Online] A redirect takes priority over Eden's blocklist; the blocklist still applies
    // to every host Online does not redirect (and to everything when Online is off).
    std::string query_host = host;
    auto redirect = GetNplnDebugProxyIp(host);
    if (!redirect.has_value()) {
        redirect = GetOnlineRedirectIp(host, program_id);
    }
    if (redirect.has_value()) {
        query_host = *redirect;
    } else if (IsBlockedHost(host)) {
        LOG_WARNING(Network, "Resolution of hostname {} requested, returning EAI_AGAIN", host);
        return {0, GetAddrInfoError::AGAIN};
    }

    // The custom Online redirect cache and NAT recovery are IPv4-based. Resolve its target
    // as IPv4, regardless of the host's configured IPv6 DNS, and map only when explicitly asked.
    const bool map_redirect = redirect.has_value() && hints.family == Network::Domain::INET6 &&
                              (hints.flags & Network::ADDRINFO_V4MAPPED) != 0;
    if (redirect.has_value() && hints.family == Network::Domain::INET6 && !map_redirect) {
        return {0, GetAddrInfoError::ADDRFAMILY};
    }
    const auto query_family = redirect.has_value() ? Network::Domain::INET : hints.family;
    const u32 query_flags = redirect.has_value()
                                ? hints.flags & ~(Network::ADDRINFO_V4MAPPED |
                                                  Network::ADDRINFO_ALL | Network::ADDRINFO_ADDRCONFIG)
                                : hints.flags;
    auto res = Network::GetAddressInfo(query_host, service, query_family, hints.type,
                                       hints.protocol, query_flags);
    if (!res.has_value()) {
        return {0, Translate(res.error())};
    }

    // Keep redirect-derived IPv4 values separate from any synthesized mapped endpoint.
    // Publish cache entries only after a response fits in the guest's buffer.
    std::vector<Network::IPv4Address> redirected_addresses;
    if (redirect.has_value()) {
        for (auto& entry : res.value()) {
            entry.canon_name = host;
            if (entry.addr.family == Network::Domain::INET) {
                redirected_addresses.push_back(entry.addr.ip);
                if (map_redirect) {
                    DnsWire::MapIPv4Address(entry);
                }
            }
        }
    }

    const auto response = WriteAddrInfoResponse(ctx, res.value(), host);
    if (response.second != GetAddrInfoError::SUCCESS || redirected_addresses.empty()) {
        return response;
    }

    // [Online] Port-keyed recovery for a client that later loses the resolved IPv4
    // destination. A named service or a non-numeric suffix must not poison the port cache.
    std::optional<u16> service_port;
    if (service) {
        u16 port{};
        const char* const end = service->data() + service->size();
        const auto parsed = std::from_chars(service->data(), end, port);
        if (parsed.ec == std::errc{} && parsed.ptr == end && port != 0) {
            service_port = port;
        }
    }
    for (const auto& ip : redirected_addresses) {
        SetLastHostForIp(Network::IPv4AddressToString(ip), host);
        if (service_port) {
            SetLastIpForPort(*service_port, ip);
        }
    }
    return response;
}

void SFDNSRES::GetAddrInfoRequest(HLERequestContext& ctx) {
    auto [data_size, emu_gai_err] =
        GetAddrInfoRequestImpl(ctx, system.GetApplicationProcessProgramID());

    struct OutputParameters {
        Errno bsd_errno;
        GetAddrInfoError gai_error;
        u32 data_size;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
        .gai_error = emu_gai_err,
        .data_size = data_size,
    });
}

void SFDNSRES::GetGaiStringErrorRequest(HLERequestContext& ctx) {
    struct InputParameters {
        GetAddrInfoError gai_errno;
    };
    IPC::RequestParser rp{ctx};
    auto input = rp.PopRaw<InputParameters>();

    const std::string result = Translate(input.gai_errno);
    ctx.WriteBuffer(result);

    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void SFDNSRES::GetAddrInfoRequestWithOptions(HLERequestContext& ctx) {
    // Additional options are ignored
    auto [data_size, emu_gai_err] =
        GetAddrInfoRequestImpl(ctx, system.GetApplicationProcessProgramID());

    struct OutputParameters {
        u32 data_size;
        GetAddrInfoError gai_error;
        NetDbError netdb_error;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0x10);

    IPC::ResponseBuilder rb{ctx, 6};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .data_size = data_size,
        .gai_error = emu_gai_err,
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
    });
}

void SFDNSRES::ResolverSetOptionRequest(HLERequestContext& ctx) {
    LOG_WARNING(Service, "(STUBBED) called");

    IPC::ResponseBuilder rb{ctx, 3};

    rb.Push(ResultSuccess);
    rb.Push<s32>(0); // bsd errno
}

void SFDNSRES::GetCancelHandleRequest(HLERequestContext& ctx) {
    LOG_WARNING(Service, "(STUBBED) sfdnsres::GetCancelHandleRequest called");
    // GetCancelHandleRequest(u64 pid_placeholder, pid) -> u32 handle
    IPC::ResponseBuilder rb{ctx, 3};
    rb.Push(ResultSuccess);
    rb.Push<u32>(0);
}

void SFDNSRES::CancelRequest(HLERequestContext& ctx) {
    LOG_WARNING(Service, "(STUBBED) sfdnsres::CancelRequest called");
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

// Numeric getnameinfo: Unreal's FInternetAddr::ToString returns "" when this fails, leaving P2P
// joins with no host to connect to. Buffers: in 0 = sockaddr, out 0 = host, out 1 = service.
static GetAddrInfoError GetNameInfoImpl(HLERequestContext& ctx) {
    const auto addr_buffer = ctx.ReadBuffer(0);
    if (addr_buffer.size() < 2) {
        return GetAddrInfoError::FAIL;
    }

    std::string host;
    switch (addr_buffer[1]) {
    case DnsWire::IPv4Family: {
        if (addr_buffer.size() < SockAddrInWireSize) {
            return GetAddrInfoError::FAIL;
        }
        Network::IPv4Address ip{};
        std::copy_n(addr_buffer.begin() + 4, ip.size(), ip.begin());
        host = Network::IPv4AddressToString(ip);
        break;
    }
    case DnsWire::IPv6Family: {
        if (addr_buffer.size() < DnsWire::IPv6AddressSize) {
            return GetAddrInfoError::FAIL;
        }
        Network::IPv6Address ip{};
        std::copy_n(addr_buffer.begin() + 8, ip.size(), ip.begin());
        host = Network::IPv6AddressToString(ip);
        u32 scope_id{};
        std::memcpy(&scope_id, addr_buffer.data() + 24, sizeof(scope_id));
        if (scope_id != 0) {
            host += "%" + std::to_string(scope_id);
        }
        break;
    }
    default:
        return GetAddrInfoError::FAMILY;
    }

    const u16 port = (u16{addr_buffer[2]} << 8) | u16{addr_buffer[3]};
    const std::string service = std::to_string(port);

    const std::size_t host_size = ctx.CanWriteBuffer(0) ? ctx.GetWriteBufferSize(0) : 0;
    const std::size_t service_size = ctx.CanWriteBuffer(1) ? ctx.GetWriteBufferSize(1) : 0;
    if ((host_size != 0 && host.size() >= host_size) ||
        (service_size != 0 && service.size() >= service_size)) {
        return GetAddrInfoError::OVERFLOW_;
    }
    if (host_size != 0) {
        ctx.WriteBuffer(host.c_str(), host.size() + 1, 0);
    }
    if (service_size != 0) {
        ctx.WriteBuffer(service.c_str(), service.size() + 1, 1);
    }
    return GetAddrInfoError::SUCCESS;
}

void SFDNSRES::GetNameInfoRequest(HLERequestContext& ctx) {
    const GetAddrInfoError gai_error = GetNameInfoImpl(ctx);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.PushEnum(gai_error);
    rb.PushEnum(GetAddrInfoErrorToErrno(gai_error));
}

void SFDNSRES::GetNameInfoRequestWithOptions(HLERequestContext& ctx) {
    const GetAddrInfoError gai_error = GetNameInfoImpl(ctx);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushEnum(gai_error);
    rb.PushEnum(GetAddrInfoErrorToNetDbError(gai_error));
    rb.PushEnum(GetAddrInfoErrorToErrno(gai_error));
}

} // namespace Service::Sockets

