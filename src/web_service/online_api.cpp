// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Client of the Online account server (platform-api, https://pandoproject.net).

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <httplib.h>
#include <nlohmann/json.hpp>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/x509_vfy.h>

#include "common/fs/file.h"
#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/online_account.h"
#include "common/string_util.h"
#include "web_service/online_api.h"
#include "web_service/online_activity.h"
#include "web_service/online_app_field.h"
#include "web_service/presence_event_parser.h"

#if __has_include("web_service/online_secrets.h")
#include "web_service/online_secrets.h"
#else
namespace WebService::OnlineApi {
// Public client id of the emulator (not a secret). CI writes the same value into the header.
constexpr const char* AppClientId = "oe_q7Lm2Vx9Tc4R";
} // namespace WebService::OnlineApi
#endif

namespace WebService::OnlineApi {

namespace {

constexpr const char* CanonicalUrl = "https://pandoproject.net";
constexpr const char* CanonicalHost = "pandoproject.net";
constexpr const char* ClientId = AppClientId;
constexpr int TimeoutSeconds = 15;
constexpr int ShortTimeoutSeconds = 3;
constexpr auto UnknownAvatarLifetime = std::chrono::minutes(5);
std::mutex presence_mutex;

constexpr const char* UnreachableMessage = "Could not reach the Online server.";
constexpr const char* NotSignedInMessage = "You are not signed in.";
constexpr const char* SessionEndedMessage = "Your Online session ended. Sign in again.";
constexpr const char* NotAvailableMessage = "This isn't available on the Online network yet.";

struct Callback {
    std::mutex mutex;
    std::condition_variable cv;
    bool received = false;
    std::string code;
    std::string error;
};

std::string Base64Url(std::span<const u8> data) {
    static constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);

    for (std::size_t i = 0; i < data.size(); i += 3) {
        const auto remaining = data.size() - i;
        const u32 triple = (static_cast<u32>(data[i]) << 16) |
                           (remaining > 1 ? static_cast<u32>(data[i + 1]) << 8 : 0) |
                           (remaining > 2 ? static_cast<u32>(data[i + 2]) : 0);

        out += alphabet[(triple >> 18) & 0x3F];
        out += alphabet[(triple >> 12) & 0x3F];
        if (remaining > 1) {
            out += alphabet[(triple >> 6) & 0x3F];
        }
        if (remaining > 2) {
            out += alphabet[triple & 0x3F];
        }
    }

    return out;
}

// Standard (RFC 4648, padded) base64, for the image_base64 fields older callers read.
std::string Base64StdEncode(std::span<const u8> data) {
    static constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);

    std::size_t i = 0;
    for (; i + 3 <= data.size(); i += 3) {
        const u32 triple = (static_cast<u32>(data[i]) << 16) |
                           (static_cast<u32>(data[i + 1]) << 8) | static_cast<u32>(data[i + 2]);
        out += alphabet[(triple >> 18) & 0x3F];
        out += alphabet[(triple >> 12) & 0x3F];
        out += alphabet[(triple >> 6) & 0x3F];
        out += alphabet[triple & 0x3F];
    }
    const auto remaining = data.size() - i;
    if (remaining == 1) {
        const u32 triple = static_cast<u32>(data[i]) << 16;
        out += alphabet[(triple >> 18) & 0x3F];
        out += alphabet[(triple >> 12) & 0x3F];
        out += "==";
    } else if (remaining == 2) {
        const u32 triple =
            (static_cast<u32>(data[i]) << 16) | (static_cast<u32>(data[i + 1]) << 8);
        out += alphabet[(triple >> 18) & 0x3F];
        out += alphabet[(triple >> 12) & 0x3F];
        out += alphabet[(triple >> 6) & 0x3F];
        out += '=';
    }
    return out;
}

std::vector<u8> Base64StdDecode(std::string_view text) {
    static constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::array<s8, 256> table;
    table.fill(-1);
    for (std::size_t i = 0; i < alphabet.size(); ++i) {
        table[static_cast<u8>(alphabet[i])] = static_cast<s8>(i);
    }

    std::vector<u8> out;
    out.reserve(text.size() / 4 * 3);

    u32 buffer = 0;
    int bits = 0;
    for (const char c : text) {
        if (c == '=') {
            break;
        }
        const s8 value = table[static_cast<u8>(c)];
        if (value < 0) {
            continue;
        }
        buffer = (buffer << 6) | static_cast<u32>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<u8>((buffer >> bits) & 0xFF));
        }
    }
    return out;
}

std::vector<u8> Sha256(std::string_view text) {
    std::vector<u8> digest(SHA256_DIGEST_LENGTH);
    SHA256(reinterpret_cast<const unsigned char*>(text.data()), text.size(), digest.data());
    return digest;
}

std::string RandomUrlSafe(std::size_t bytes) {
    std::vector<u8> buffer(bytes);
    if (RAND_bytes(buffer.data(), static_cast<int>(buffer.size())) != 1) {
        return {};
    }
    return Base64Url(buffer);
}

// A random id for this installation, kept in the config folder. Signing in again from the
// same installation replaces its old session on the server instead of adding another.
std::string InstallId() {
    namespace FS = Common::FS;
    static std::mutex mutex;
    std::lock_guard lock{mutex};

    const auto path = FS::GetEdenPath(FS::EdenPath::ConfigDir) / "online_install_id.txt";
    std::string id = FS::ReadStringFromFile(path, FS::FileType::TextFile);
    id.erase(std::remove_if(id.begin(), id.end(),
                            [](unsigned char c) { return std::isspace(c) != 0; }),
             id.end());
    const bool valid = id.size() == 32 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
                           return std::isdigit(c) || (c >= 'a' && c <= 'f');
                       });
    if (valid) {
        return id;
    }

    std::array<u8, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        return {};
    }
    id = Common::HexToString(bytes, false);
    void(FS::WriteStringToFile(path, FS::FileType::TextFile, id));
    return id;
}

// The computer's name, shown next to the app in the website's device list.
std::string DeviceName() {
#ifdef _WIN32
    const char* name = std::getenv("COMPUTERNAME");
#else
    const char* name = std::getenv("HOSTNAME");
#endif
    return name ? std::string{name} : std::string{};
}

std::string PercentEncode(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' ||
            c == '~') {
            out += c;
        } else {
            out += fmt::format("%{:02X}", static_cast<unsigned char>(c));
        }
    }
    return out;
}

// After the loopback callback the browser goes back to the website, which shows the result in
// the same style as the rest of the sign-in. Nothing secret is in that address.
std::string FinishPageUrl(bool ok, bool cancelled) {
    const char* result = ok ? "connected" : cancelled ? "cancelled" : "failed";
    return fmt::format("{}/connect?done={}", BaseUrl(), result);
}

bool IsLoopback(const std::string& host) {
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]" || host == "::1";
}

// CMakeModules/openssl_build.cmake links web_service against a static OpenSSL whose default cert
// paths point into the build tree. On Linux, point at the distro bundle; on Windows/macOS httplib
// loads the native store.
void ApplyCaCertPath(httplib::Client& client) {
#ifdef __linux__
    static constexpr std::array<const char*, 4> candidates{
        "/etc/ssl/certs/ca-certificates.crt", // Debian/Ubuntu/Arch
        "/etc/pki/tls/certs/ca-bundle.crt",   // Fedora/RHEL/CentOS
        "/etc/ssl/cert.pem",                  // Alpine
        "/etc/ssl/ca-bundle.pem",             // openSUSE
    };
    for (const char* path : candidates) {
        if (std::filesystem::exists(path)) {
            client.set_ca_cert_path(path);
            return;
        }
    }
    LOG_ERROR(WebService, "ApplyCaCertPath: no known system CA bundle found");
#else
    (void)client;
#endif
}

// Validates an override of the base url. The account token rides on these requests, so only the
// official host over https, or loopback for local testing, may receive it.
std::optional<std::string> SanitizeBaseUrl(std::string raw) {
    raw = Common::StripSpaces(raw);
    while (!raw.empty() && raw.back() == '/') {
        raw.pop_back();
    }
    if (raw.empty()) {
        return std::nullopt;
    }

    const auto scheme_end = raw.find("://");
    if (scheme_end == std::string::npos) {
        return std::nullopt;
    }
    const std::string scheme = raw.substr(0, scheme_end);
    const std::string authority = raw.substr(scheme_end + 3);
    if (authority.empty() || authority.find('/') != std::string::npos ||
        authority.find_first_of("@?#\\ \t\r\n") != std::string::npos) {
        return std::nullopt;
    }

    std::string host = authority;
    if (const auto colon = host.rfind(':'); colon != std::string::npos && host.back() != ']') {
        host = host.substr(0, colon);
    }

    if ((scheme == "https" || scheme == "http") && IsLoopback(host)) {
        const auto port = authority.substr(host.size());
        if (port.empty() || (port.starts_with(':') && port.size() > 1 &&
                             port.find_first_not_of("0123456789", 1) == std::string::npos)) {
            return raw;
        }
    }
    if (scheme == "https" && Common::ToLower(authority) == CanonicalHost) {
        return std::string{CanonicalUrl};
    }
    return std::nullopt;
}

const std::string& UserAgent() {
    static const std::string agent = "Eden/" NX_VERSION;
    return agent;
}

httplib::Headers BaseHeaders() {
    return httplib::Headers{{"User-Agent", UserAgent()}, {"Accept", "application/json"}};
}

void Configure(httplib::Client& client, int timeout_seconds) {
    client.set_connection_timeout(timeout_seconds);
    client.set_read_timeout(timeout_seconds);
    client.set_write_timeout(timeout_seconds);
    client.set_follow_location(false);
    ApplyCaCertPath(client);
}

httplib::Result Send(const std::string& method, const std::string& path, const std::string& body,
                     const std::string& bearer, const char* content_type = "application/json") {
    // One keep-alive connection for account calls; avatars use their own (see FetchAvatar).
    static std::mutex client_mutex;
    static httplib::Client client = [] {
        httplib::Client c{BaseUrl()};
        Configure(c, TimeoutSeconds);
        c.set_keep_alive(true);
        return c;
    }();
    std::lock_guard lock{client_mutex};

    httplib::Headers headers = BaseHeaders();
    if (!bearer.empty()) {
        headers.emplace("Authorization", "Bearer " + bearer);
    }

    httplib::Result result = method == "GET"      ? client.Get(path, headers)
                             : method == "PUT"    ? client.Put(path, headers, body, content_type)
                             : method == "DELETE" ? client.Delete(path, headers)
                                                  : client.Post(path, headers, body, content_type);
    if (!result) {
        LOG_WARNING(WebService, "Online {} {}: {}", method, path.substr(0, path.find('?')),
                    httplib::to_string(result.error()));
    }
    return result;
}

// A 401 means the token is gone (signed out elsewhere, password changed, app removed on the
// website, or a token of the old network). Drop the session, but only if it is still the one the
// request carried: a sign-in that finished meanwhile must survive. Network errors and 5xx never
// clear a session.
bool ClearSessionIfRejected(const httplib::Result& result, const std::string& token) {
    if (!result || result->status != 401) {
        return false;
    }
    if (Common::OnlineAccount::ClearIfTokenMatches(token)) {
        LOG_WARNING(WebService, "The Online server rejected the stored session; signing out");
    }
    return true;
}

// The server answers failures with {"error": "<code>", "message": "<text for people>"}.
std::string ErrorFrom(const std::string& payload, const std::string& fallback) {
    try {
        const auto json = nlohmann::json::parse(payload);
        if (const auto it = json.find("message"); it != json.end() && it->is_string() &&
                                                  !it->get<std::string>().empty()) {
            return it->get<std::string>();
        }
        if (const auto it = json.find("error"); it != json.end() && it->is_string()) {
            return it->get<std::string>();
        }
    } catch (const nlohmann::json::exception&) {
    }
    return fallback;
}

std::string ErrorCodeFrom(const std::string& payload) {
    try {
        const auto json = nlohmann::json::parse(payload);
        if (const auto it = json.find("error"); it != json.end() && it->is_string()) {
            return it->get<std::string>();
        }
    } catch (const nlohmann::json::exception&) {
    }
    return {};
}

// Shared shape of the mutations: empty string on success, else a message for people.
std::string Mutate(const std::string& method, const std::string& path, const std::string& body,
                   const char* content_type = "application/json",
                   std::string* response_body = nullptr) {
    const std::string token = Common::OnlineAccount::GetToken();
    if (token.empty()) {
        return NotSignedInMessage;
    }
    const auto result = Send(method, path, body, token, content_type);
    if (ClearSessionIfRejected(result, token)) {
        return SessionEndedMessage;
    }
    if (!result) {
        return UnreachableMessage;
    }
    if (result->status < 200 || result->status >= 300) {
        return ErrorFrom(result->body,
                         fmt::format("The request failed (HTTP {}).", result->status));
    }
    if (response_body) {
        *response_body = result->body;
    }
    return {};
}

template <typename T>
T JsonValue(const nlohmann::json& json, const char* key, T fallback) {
    const auto it = json.find(key);
    if (it == json.end() || it->is_null()) {
        return fallback;
    }
    try {
        return it->get<T>();
    } catch (const nlohmann::json::exception&) {
        return fallback;
    }
}

// The badge next to a name, as on the website: gold for the owner and founders, silver for
// admins, the accent color for staff and verified players.
std::string TickFrom(const nlohmann::json& user) {
    std::vector<std::string> tags;
    if (const auto it = user.find("tags"); it != user.end() && it->is_array()) {
        for (const auto& tag : *it) {
            if (tag.is_string()) {
                tags.push_back(tag.get<std::string>());
            }
        }
    }
    const auto has = [&tags](const char* tag) {
        return std::find(tags.begin(), tags.end(), tag) != tags.end();
    };
    if (has("owner") || has("founder")) {
        return "gold";
    }
    if (has("admin")) {
        return "silver";
    }
    if (has("staff") || JsonValue<bool>(user, "verified", false)) {
        return "accent";
    }
    return {};
}

// ---- Avatar cache --------------------------------------------------------------------------

struct AvatarEntry {
    s64 version = -1; // version the bytes belong to; -1 when fetched without knowing it
    std::vector<u8> bytes;
    std::chrono::steady_clock::time_point fetched;
};

std::mutex avatar_mutex;
std::unordered_map<u64, AvatarEntry> avatar_cache;

// Fetches the picture on its own connection, so a slow account call never holds avatars back.
// nullopt on a network error; an empty vector when the player has no picture.
std::optional<std::vector<u8>> FetchAvatar(u64 pid, s64 version) {
    static std::mutex client_mutex;
    static httplib::Client client = [] {
        httplib::Client c{BaseUrl()};
        Configure(c, 8);
        c.set_keep_alive(true);
        return c;
    }();

    // No bearer: /api/avatar is public. The path is built from numbers only.
    const std::string path = version > 0 ? fmt::format("/api/avatar?pid={}&v={}", pid, version)
                                         : fmt::format("/api/avatar?pid={}", pid);
    httplib::Headers headers{{"User-Agent", UserAgent()}, {"Accept", "image/jpeg"}};

    std::lock_guard lock{client_mutex};
    const auto result = client.Get(path, headers);
    if (!result) {
        return std::nullopt;
    }
    if (result->status == 404) {
        return std::vector<u8>{};
    }
    if (result->status != 200) {
        return std::nullopt;
    }
    return std::vector<u8>(result->body.begin(), result->body.end());
}

} // Anonymous namespace

// ---- Base -------------------------------------------------------------------------------------

std::string BaseUrl() {
    static const std::string url = [] {
        const char* env = std::getenv("ONLINE_API");
        if (env && *env) {
            if (const auto sanitized = SanitizeBaseUrl(env)) {
                return *sanitized;
            }
            LOG_WARNING(WebService,
                        "Ignoring ONLINE_API=\"{}\": only https://{} or loopback may receive "
                        "the account token",
                        env, CanonicalHost);
        }
        return std::string{CanonicalUrl};
    }();

    return url;
}

std::string WebsiteUrl(const std::string& path) {
    return BaseUrl() + path;
}

// ---- Sign in / out ----------------------------------------------------------------------------

LoginResult SignInWithBrowser(const std::function<void(const std::string&)>& open_url,
                              bool create_account) {
    LoginResult out;

    if (*ClientId == '\0') {
        out.error = "This build has no Online client id.";
        return out;
    }

    const std::string verifier = RandomUrlSafe(48); // 64 chars of [A-Za-z0-9_-]
    const std::string challenge = Base64Url(Sha256(verifier));
    const std::string state = RandomUrlSafe(24);
    if (verifier.empty() || state.empty()) {
        out.error = "Could not prepare a secure sign-in.";
        return out;
    }

    Callback callback;
    httplib::Server server;

    server.Get("/callback", [&](const httplib::Request& request, httplib::Response& response) {
        response.set_header("Cache-Control", "no-store");
        response.set_header("Referrer-Policy", "no-referrer");
        if (request.get_param_value("state") != state) {
            response.set_redirect(FinishPageUrl(false, false), 303);
            return;
        }
        {
            std::lock_guard lock{callback.mutex};
            if (!callback.received) {
                callback.code = request.get_param_value("code");
                callback.error = request.get_param_value("error");
                callback.received = true;
            }
            const bool cancelled = callback.error == "access_denied";
            const bool received_code = callback.error.empty() && !callback.code.empty();
            response.set_redirect(FinishPageUrl(received_code, cancelled), 303);
        }
        callback.cv.notify_all();
    });

    int port = -1;
    for (int attempt = 0; attempt < 5 && port < 1024; ++attempt) {
        port = server.bind_to_any_port("127.0.0.1");
    }
    if (port < 1024) {
        out.error = "Could not open a local port for the sign-in.";
        LOG_ERROR(WebService, "SignInWithBrowser: no usable loopback port (got {})", port);
        return out;
    }

    std::thread listener{[&server] { void(server.listen_after_bind()); }};
    const std::string redirect_uri = fmt::format("http://127.0.0.1:{}/callback", port);

    const std::string connect_url =
        fmt::format("{}/connect?client_id={}&redirect_uri={}&state={}&code_challenge={}"
                    "&code_challenge_method=S256{}",
                    BaseUrl(), PercentEncode(ClientId), PercentEncode(redirect_uri), state,
                    challenge, create_account ? "&signup=1" : "");
    LOG_INFO(WebService, "SignInWithBrowser: opening the connect page");
    open_url(connect_url);

    {
        std::unique_lock lock{callback.mutex};
        callback.cv.wait_for(lock, std::chrono::minutes{5},
                             [&callback] { return callback.received; });
    }

    server.stop();
    listener.join();

    if (!callback.received) {
        out.error = "Sign-in timed out. Try again.";
        return out;
    }
    if (callback.error == "access_denied") {
        out.cancelled = true;
        out.error = "Sign-in cancelled.";
        return out;
    }
    if (!callback.error.empty()) {
        out.error = fmt::format("Sign-in failed ({}).", callback.error);
        return out;
    }
    if (callback.code.empty()) {
        out.error = "The browser returned no sign-in code.";
        return out;
    }

    const httplib::Params form{
        {"grant_type", "authorization_code"}, {"code", callback.code},
        {"client_id", ClientId},              {"redirect_uri", redirect_uri},
        {"code_verifier", verifier},
        {"device_id", InstallId()},           {"device_name", DeviceName()},
    };

    httplib::Client client{BaseUrl()};
    Configure(client, TimeoutSeconds);
    const auto result = client.Post("/api/oauth/token", BaseHeaders(), form);
    if (!result) {
        out.error = UnreachableMessage;
        LOG_ERROR(WebService, "SignInWithBrowser: token exchange failed: {}",
                  httplib::to_string(result.error()));
        return out;
    }
    if (result->status != 200) {
        out.error = ErrorFrom(result->body, "The sign-in could not be completed.");
        LOG_ERROR(WebService, "SignInWithBrowser: token exchange refused (HTTP {})",
                  result->status);
        return out;
    }

    try {
        const auto json = nlohmann::json::parse(result->body);
        const auto& account = json.at("account");

        out.pid = account.at("pid").get<u64>();
        out.username = JsonValue<std::string>(account, "username", {});
        out.friend_code = JsonValue<std::string>(account, "friend_code", {});
        out.country = JsonValue<std::string>(account, "country", {});
        out.bio = JsonValue<std::string>(account, "bio", {});
        out.avatar_version = JsonValue<s64>(account, "avatar_version", 0);
        out.token = JsonValue<std::string>(json, "access_token", {});

        if (out.pid == 0 || out.token.empty()) {
            out.error = "The server returned an incomplete sign-in.";
            return out;
        }
        out.ok = true;
        LOG_INFO(WebService, "Online sign-in completed");
    } catch (const nlohmann::json::exception& e) {
        out.error = "The server returned an unexpected sign-in.";
        LOG_ERROR(WebService, "SignInWithBrowser: unreadable token response: {}", e.what());
    }

    return out;
}

void RevokeSession(const std::string& token) {
    if (token.empty()) {
        return;
    }
    std::lock_guard lock{presence_mutex};
    httplib::Client client{BaseUrl()};
    Configure(client, ShortTimeoutSeconds);
    httplib::Headers headers = BaseHeaders();
    headers.emplace("Authorization", "Bearer " + token);
    // Friends see the player go offline at once rather than after the 2-minute expiry.
    void(client.Post("/api/presence", headers, R"({"status":0})", "application/json"));
    const auto result = client.Post("/api/oauth/revoke", headers, "", "application/json");
    if (!result || (result->status != 200 && result->status != 401)) {
        LOG_WARNING(WebService, "Online sign-out: the server did not confirm (HTTP {})",
                    result ? result->status : 0);
    }
}

// ---- Account ----------------------------------------------------------------------------------

OnlineStatus GetOnlineStatus() {
    OnlineStatus out;

    const std::string token = Common::OnlineAccount::GetToken();
    if (token.empty()) {
        return out;
    }

    const auto result = Send("GET", "/api/online-status", {}, token);
    if (ClearSessionIfRejected(result, token) || !result) {
        return out;
    }
    if (result->status == 403) {
        out.queried = true;
        out.allow = false;
        const std::string code = ErrorCodeFrom(result->body);
        out.reason = code == "account_disabled" ? "disabled" : code;
        out.message = ErrorFrom(result->body, "Your account can't play online.");
        return out;
    }
    if (result->status != 200) {
        return out;
    }

    try {
        const auto json = nlohmann::json::parse(result->body);
        out.allow = JsonValue<bool>(json, "allow", false);
        out.reason = JsonValue<std::string>(json, "reason", {});
        out.message = JsonValue<std::string>(json, "message", {});
        out.email_verified = JsonValue<bool>(json, "email_verified", false);
        out.queried = true;
    } catch (const nlohmann::json::exception&) {
    }

    return out;
}

GameToken GetGameToken(u64 title_id) {
    GameToken out;
    const std::string token = Common::OnlineAccount::GetToken();
    if (token.empty() || title_id == 0) {
        return out;
    }
    const std::string body = fmt::format(R"({{"title_id":"{:016x}"}})", title_id);
    const auto result = Send("POST", "/api/game-token", body, token);
    if (ClearSessionIfRejected(result, token) || !result) {
        return out;
    }
    if (result->status != 200) {
        LOG_WARNING(WebService, "Online game token refused: HTTP {} {}", result->status,
                    ErrorCodeFrom(result->body));
        return out;
    }
    try {
        const auto json = nlohmann::json::parse(result->body);
        out.token = JsonValue<std::string>(json, "token", {});
        out.expires_in = JsonValue<s64>(json, "expires_in", 0);
        out.ok = !out.token.empty() && out.expires_in > 0;
    } catch (const nlohmann::json::exception&) {
    }
    return out;
}

Me GetMe() {
    Me out;

    const std::string token = Common::OnlineAccount::GetToken();
    if (token.empty()) {
        out.error = NotSignedInMessage;
        return out;
    }

    const auto result = Send("GET", "/api/me", {}, token);
    if (ClearSessionIfRejected(result, token)) {
        out.signed_out = true;
        out.error = SessionEndedMessage;
        return out;
    }
    if (!result) {
        out.error = UnreachableMessage;
        return out;
    }
    if (result->status != 200) {
        out.error = ErrorFrom(result->body,
                              fmt::format("Could not load your account (HTTP {}).", result->status));
        return out;
    }

    try {
        const auto json = nlohmann::json::parse(result->body);
        const auto& account = json.at("account");
        out.pid = JsonValue<u64>(account, "pid", 0);
        out.username = JsonValue<std::string>(account, "username", {});
        out.friend_code = JsonValue<std::string>(account, "friend_code", {});
        out.country = JsonValue<std::string>(account, "country", {});
        out.bio = JsonValue<std::string>(account, "bio", {});
        out.email_verified = JsonValue<bool>(account, "email_verified", false);
        out.verified = JsonValue<bool>(account, "verified", false);
        out.tick = TickFrom(account);
        out.avatar_version = JsonValue<s64>(account, "avatar_version", 0);
        out.created_at = JsonValue<std::string>(account, "created_at", {});
        if (const auto presence = json.find("presence");
            presence != json.end() && presence->is_object()) {
            out.appear_offline = JsonValue<bool>(*presence, "appear_offline", false);
        }
        if (const auto counts = json.find("counts"); counts != json.end() && counts->is_object()) {
            out.pending_requests = JsonValue<int>(*counts, "requests", 0);
            out.notifications = JsonValue<int>(*counts, "notifications", 0);
        }
        out.ok = out.pid != 0;
        if (!out.ok) {
            out.error = "The server returned an incomplete account.";
        }
    } catch (const nlohmann::json::exception&) {
        out.error = "The server returned an unexpected account.";
    }

    return out;
}

Profile GetProfile() {
    Profile out;
    const Me me = GetMe();
    if (!me.ok) {
        out.error = me.error;
        return out;
    }
    out.ok = true;
    out.name = me.username;
    out.bio = me.bio;
    out.avatar_version = me.avatar_version;
    const auto picture = GetAvatar(me.pid, me.avatar_version);
    if (!picture.empty()) {
        out.image_base64 = Base64StdEncode(picture);
    }
    return out;
}

std::optional<std::string> GetAccountCountry() {
    const std::string token = Common::OnlineAccount::GetToken();
    if (token.empty()) {
        return std::nullopt;
    }

    // Own client with short timeouts: the game may be waiting for this answer. A 401 is not acted
    // on here; a best-effort lookup must never sign the player out.
    httplib::Client client{BaseUrl()};
    Configure(client, ShortTimeoutSeconds);
    httplib::Headers headers = BaseHeaders();
    headers.emplace("Authorization", "Bearer " + token);

    const auto result = client.Get("/api/me", headers);
    if (!result || result->status != 200) {
        return std::nullopt;
    }

    try {
        const auto json = nlohmann::json::parse(result->body);
        const auto account = json.find("account");
        if (account == json.end() || !account->is_object()) {
            return std::nullopt;
        }
        return JsonValue<std::string>(*account, "country", {});
    } catch (const nlohmann::json::exception&) {
        return std::nullopt;
    }
}

std::optional<std::string> GetAccountNsa() {
    return std::nullopt;
}

std::string UploadProfilePicture(std::span<const u8> image, s64* avatar_version) {
    if (image.empty()) {
        return "Choose a picture first.";
    }
    if (image.size() > 4 * 1024 * 1024) {
        return "This picture is too large (4 MB at most).";
    }
    const char* type = "application/octet-stream";
    if (image.size() > 3 && image[0] == 0xFF && image[1] == 0xD8) {
        type = "image/jpeg";
    } else if (image.size() > 8 && image[0] == 0x89 && image[1] == 'P' && image[2] == 'N') {
        type = "image/png";
    } else if (image.size() > 6 && image[0] == 'G' && image[1] == 'I' && image[2] == 'F') {
        type = "image/gif";
    } else if (image.size() > 12 && image[0] == 'R' && image[8] == 'W' && image[9] == 'E') {
        type = "image/webp";
    }

    std::string body;
    const std::string error =
        Mutate("POST", "/api/avatar",
               std::string(reinterpret_cast<const char*>(image.data()), image.size()), type, &body);
    if (!error.empty()) {
        return error;
    }
    s64 version = 0;
    try {
        version = JsonValue<s64>(nlohmann::json::parse(body), "avatar_version", 0);
    } catch (const nlohmann::json::exception&) {
    }
    if (version > 0) {
        // Forget the old picture: the next request for this version fetches the new one.
        std::lock_guard lock{avatar_mutex};
        avatar_cache.erase(Common::OnlineAccount::GetPid());
    }
    if (avatar_version) {
        *avatar_version = version;
    }
    return {};
}

std::string PushProfilePicture(const std::string& image_base64) {
    const auto bytes = Base64StdDecode(image_base64);
    return UploadProfilePicture(bytes);
}

std::string RemoveProfilePicture() {
    const std::string error = Mutate("DELETE", "/api/avatar", {});
    if (error.empty()) {
        std::lock_guard lock{avatar_mutex};
        avatar_cache.erase(Common::OnlineAccount::GetPid());
    }
    return error;
}

std::string SetUsername(const std::string& username) {
    return Mutate("PUT", "/api/username", nlohmann::json{{"username", username}}.dump());
}

std::string SetBio(const std::string& bio) {
    return Mutate("PUT", "/api/bio", nlohmann::json{{"bio", bio}}.dump());
}

void PushProfileName(const std::string& name) {
    (void)name;
}

PresenceWatchResult WatchPresenceEvents(u64 generation, const std::atomic_bool& cancelled,
                                         std::atomic_bool& refresh) {
    using namespace std::chrono_literals;
    constexpr auto failure_delay = 10s;
    constexpr auto disabled_delay = 5min;
    constexpr auto healthy_delay = 2s;
    // Unlike other development API calls, SSE never forwards the account token
    // to an overridden host, including loopback.
    if (BaseUrl() != CanonicalUrl) {
        return {disabled_delay, false};
    }

    const auto current = [&] {
        return !cancelled.load() && generation == Common::OnlineAccount::GetGeneration();
    };
    const auto token = Common::OnlineAccount::GetToken();
    if (token.empty() || !current()) {
        return {disabled_delay, false};
    }

    httplib::Client client{CanonicalUrl};
    Configure(client, ShortTimeoutSeconds);
    client.set_read_timeout(32s);
    client.set_max_timeout(36s);
    auto headers = BaseHeaders();
    headers.erase("Accept");
    headers.emplace("Accept", "text/event-stream");
    headers.emplace("Authorization", "Bearer " + token);
    Detail::PresenceEventParser parser;
    auto retry = failure_delay;
    bool healthy = false;

    const auto response_handler = [&](const httplib::Response& response) {
        if (response.status == 429) {
            const auto value = response.get_header_value("Retry-After");
            int seconds = 0;
            const auto end = value.data() + value.size();
            const auto [parsed, error] = std::from_chars(value.data(), end, seconds);
            if (error == std::errc{} && parsed == end && seconds > 0) {
                retry = std::chrono::seconds{std::clamp(seconds, 1, 300)};
            } else {
                retry = 30s;
            }
            return false;
        }
        if (response.status != 200) {
            return false;
        }
        const auto type = response.get_header_value("Content-Type");
        const auto media_type = std::string_view{type}.substr(0, type.find(';'));
        if (media_type != "text/event-stream" || !current()) {
            return false;
        }
        retry = healthy_delay;
        healthy = true;
        // A refresh on reconnect also catches changes made in the gap.
        refresh.store(true);
        return true;
    };
    const auto receiver = [&](const char* bytes, std::size_t len) {
        if (!current()) {
            return false;
        }
        if (!parser.Feed(std::string_view{bytes, len}, [&] { refresh.store(true); })) {
            retry = failure_delay;
            healthy = false;
            return false;
        }
        return true;
    };
    static_cast<void>(client.Get("/api/presence/events", headers, response_handler, receiver));
    return {retry, healthy};
}

// ---- Friends ----------------------------------------------------------------------------------

namespace {

Friend ParseFriend(const nlohmann::json& json) {
    Friend out;
    out.pid = JsonValue<u64>(json, "pid", 0);
    out.name = JsonValue<std::string>(json, "username", {});
    out.friend_code = JsonValue<std::string>(json, "friend_code", {});
    out.country = JsonValue<std::string>(json, "country", {});
    out.bio = JsonValue<std::string>(json, "bio", {});
    out.verified = JsonValue<bool>(json, "verified", false);
    out.tick = TickFrom(json);
    out.favorite = JsonValue<bool>(json, "favorite", false);
    out.avatar_version = JsonValue<s64>(json, "avatar_version", 0);
    out.last_seen = JsonValue<std::string>(json, "last_seen", {});
    if (const auto presence = json.find("presence");
        presence != json.end() && presence->is_object()) {
        const std::string status = JsonValue<std::string>(*presence, "status", {});
        if (status == "online") {
            out.app_id = JsonValue<std::string>(*presence, "title_id", {});
            out.app_name = JsonValue<std::string>(*presence, "game", {});
            out.detail = JsonValue<std::string>(*presence, "detail", {});
            out.since = JsonValue<std::string>(*presence, "since", {});
            out.where = JsonValue<std::string>(*presence, "where", {});
            out.device = JsonValue<std::string>(*presence, "app", {});
            if (!out.app_id.empty()) {
                out.app_field = Detail::ParsePresenceAppField(*presence);
            }
            out.presence_status = out.app_id.empty() ? 1 : 2;
        }
    }
    return out;
}

void LogFriendPresencePoll(std::size_t announced, std::size_t decoded) {
    using Clock = std::chrono::steady_clock;
    using Counts = std::array<std::size_t, 2>;
    static std::mutex mutex;
    static std::optional<Counts> last_counts;
    static Clock::time_point last_log;
    constexpr auto cooldown = std::chrono::seconds{30};

    const Counts counts{announced, decoded};
    std::lock_guard lock{mutex};
    const auto now = Clock::now();
    if (last_counts && (*last_counts == counts || now - last_log < cooldown)) {
        return;
    }

    last_counts = counts;
    last_log = now;
    LOG_INFO(WebService, "[Online] Friend presence poll: announced={} decoded={}", announced,
             decoded);
}

void FillAvatars(std::vector<Friend>& people) {
    for (auto& person : people) {
        const auto picture = GetAvatar(person.pid, person.avatar_version);
        if (!picture.empty()) {
            person.image_base64 = Base64StdEncode(picture);
        }
    }
}

} // Anonymous namespace

FriendList GetFriends() {
    FriendList out;

    const std::string token = Common::OnlineAccount::GetToken();
    if (token.empty()) {
        out.error = NotSignedInMessage;
        return out;
    }

    const auto result = Send("GET", "/api/friends", {}, token);
    if (ClearSessionIfRejected(result, token)) {
        out.error = SessionEndedMessage;
        return out;
    }
    if (!result) {
        out.error = UnreachableMessage;
        return out;
    }
    if (result->status != 200) {
        out.error = ErrorFrom(result->body,
                              fmt::format("Could not load friends (HTTP {}).", result->status));
        return out;
    }

    try {
        const auto json = nlohmann::json::parse(result->body);
        if (!json.is_object() || json.find("friends") == json.end() ||
            !json["friends"].is_array()) {
            out.error = "The server returned an unexpected friends list.";
            return out;
        }
        std::size_t announced = 0;
        std::size_t decoded = 0;
        const auto read = [&](const char* key, std::vector<Friend>& into, bool measure = false) {
            const auto it = json.find(key);
            if (it == json.end() || !it->is_array()) {
                return;
            }
            for (const auto& entry : *it) {
                if (entry.is_object()) {
                    auto parsed = ParseFriend(entry);
                    if (measure) {
                        const auto presence = entry.find("presence");
                        if (presence != entry.end() && presence->is_object() &&
                            JsonValue<std::string>(*presence, "status", {}) == "online") {
                            const auto field = presence->find("app_field");
                            if (field != presence->end() && !field->is_null()) {
                                ++announced;
                            }
                        }
                        if (!parsed.app_field.empty()) {
                            ++decoded;
                        }
                    }
                    into.push_back(std::move(parsed));
                }
            }
        };
        read("friends", out.friends, true);
        read("requests", out.requests);
        read("sent", out.sent);
        LogFriendPresencePoll(announced, decoded);
        out.ok = true;
    } catch (const nlohmann::json::exception&) {
        out.error = "The server returned an unexpected friends list.";
        LOG_WARNING(WebService, "GetFriends: unexpected friends response");
        return out;
    }

    FillAvatars(out.friends);
    FillAvatars(out.requests);
    FillAvatars(out.sent);
    return out;
}

std::string AddFriendByCode(const std::string& friend_code) {
    return Mutate("POST", "/api/friends", nlohmann::json{{"friend_code", friend_code}}.dump());
}

std::string AddFriendByUsername(const std::string& username) {
    std::string name = username;
    if (!name.empty() && name.front() == '@') {
        name.erase(name.begin());
    }
    return Mutate("POST", "/api/friends", nlohmann::json{{"username", name}}.dump());
}

std::string AddFriendByPid(u64 pid) {
    return Mutate("POST", "/api/friends", nlohmann::json{{"pid", pid}}.dump());
}

std::string AcceptFriend(u64 pid) {
    return Mutate("POST", "/api/friends/accept", nlohmann::json{{"pid", pid}}.dump());
}

std::string DeclineFriend(u64 pid) {
    return Mutate("POST", "/api/friends/decline", nlohmann::json{{"pid", pid}}.dump());
}

std::string RemoveFriend(u64 pid) {
    return Mutate("POST", "/api/friends/remove", nlohmann::json{{"pid", pid}}.dump());
}

std::string SetFriendFavorite(u64 pid, bool favorite) {
    return Mutate("POST", "/api/friends/favorite",
                  nlohmann::json{{"pid", pid}, {"favorite", favorite}}.dump());
}

CurrentRoom GetCurrentRoom(const std::string& title_id) {
    CurrentRoom room;
    if (title_id.empty()) {
        room.queried = true;
        return room;
    }
    const auto token = Common::OnlineAccount::GetToken();
    const auto own_pid = Common::OnlineAccount::GetPid();
    if (token.empty()) {
        room.error = NotSignedInMessage;
        return room;
    }
    const auto result = Send("GET", "/api/status/live", {}, token);
    if (ClearSessionIfRejected(result, token)) {
        room.error = SessionEndedMessage;
        return room;
    }
    if (!result || result->status != 200) {
        room.error = UnreachableMessage;
        return room;
    }
    try {
        room = Detail::ParseCurrentRoom(nlohmann::json::parse(result->body), own_pid, title_id);
        FillAvatars(room.players);
    } catch (const nlohmann::json::exception& error) {
        room = {};
        room.error = "The server returned unexpected room information.";
        LOG_WARNING(WebService, "GetCurrentRoom: {}", error.what());
    }
    return room;
}

PlayerCard LookupPlayer(const std::string& query) {
    PlayerCard out;

    const std::string trimmed = Common::StripSpaces(query);
    if (trimmed.empty()) {
        out.error = "Enter a friend code or a username.";
        return out;
    }
    const std::string token = Common::OnlineAccount::GetToken();
    if (token.empty()) {
        out.error = NotSignedInMessage;
        return out;
    }

    const auto result = Send("GET", "/api/users/lookup?q=" + PercentEncode(trimmed), {}, token);
    if (ClearSessionIfRejected(result, token)) {
        out.error = SessionEndedMessage;
        return out;
    }
    if (!result) {
        out.error = UnreachableMessage;
        return out;
    }
    if (result->status == 404) {
        out.error = "No player found.";
        return out;
    }
    if (result->status == 429) {
        out.error = "Too many searches. Wait a moment and try again.";
        return out;
    }
    if (result->status != 200) {
        out.error = ErrorFrom(result->body, "Could not look up this player.");
        return out;
    }

    try {
        const auto json = nlohmann::json::parse(result->body);
        const auto& user = json.at("user");
        out.pid = JsonValue<u64>(user, "pid", 0);
        out.username = JsonValue<std::string>(user, "username", {});
        out.friend_code = JsonValue<std::string>(user, "friend_code", {});
        out.country = JsonValue<std::string>(user, "country", {});
        out.bio = JsonValue<std::string>(user, "bio", {});
        out.verified = JsonValue<bool>(user, "verified", false);
        out.tick = TickFrom(user);
        out.avatar_version = JsonValue<s64>(user, "avatar_version", 0);
        out.created_at = JsonValue<std::string>(user, "created_at", {});
        out.relation = JsonValue<std::string>(user, "relation", "none");
        // "everyone", "friends_of_friends" or "nobody"; the server makes the final call.
        out.accepts = JsonValue<std::string>(user, "accepts", "everyone") != "nobody";
        out.friends_count = JsonValue<int>(user, "friends_count", 0);
        out.ok = out.pid != 0;
        if (!out.ok) {
            out.error = "No player found.";
        }
    } catch (const nlohmann::json::exception&) {
        out.error = "The server returned an unexpected player.";
    }
    return out;
}

std::string GetNameByPid(u64 pid) {
    if (pid == 0) {
        return {};
    }
    if (pid == Common::OnlineAccount::GetPid()) {
        const Me me = GetMe();
        return me.ok ? me.username : std::string{};
    }
    const PlayerCard card = LookupPlayer(std::to_string(pid));
    return card.ok && card.pid == pid ? card.username : std::string{};
}

std::string ReportPlayer(u64 pid, const std::string& reason, const std::string& comment) {
    return Mutate("POST", "/api/reports",
                  nlohmann::json{{"pid", pid}, {"reason", reason}, {"comment", comment}}.dump());
}

// ---- Avatars ----------------------------------------------------------------------------------

std::vector<u8> GetAvatar(u64 pid, s64 avatar_version) {
    if (pid == 0 || avatar_version == 0) {
        return {};
    }

    std::vector<u8> stale;
    {
        std::lock_guard lock{avatar_mutex};
        if (const auto it = avatar_cache.find(pid); it != avatar_cache.end()) {
            const auto& entry = it->second;
            const bool fresh =
                avatar_version > 0
                    ? entry.version == avatar_version
                    : std::chrono::steady_clock::now() - entry.fetched < UnknownAvatarLifetime;
            if (fresh) {
                return entry.bytes;
            }
            if (avatar_version < 0) {
                stale = entry.bytes;
            }
        }
    }

    auto fetched = FetchAvatar(pid, avatar_version);
    if (!fetched) {
        return stale; // offline: keep showing what we had
    }

    std::lock_guard lock{avatar_mutex};
    auto& entry = avatar_cache[pid];
    entry.version = avatar_version;
    entry.bytes = *fetched;
    entry.fetched = std::chrono::steady_clock::now();
    return entry.bytes;
}

std::string GetAvatarByPid(u64 pid) {
    const auto bytes = GetAvatar(pid, -1);
    return bytes.empty() ? std::string{} : Base64StdEncode(bytes);
}

// ---- Presence and public ----------------------------------------------------------------------

// A UserPresence app field is NUL-terminated key and value strings, back to back, ended by an
// empty key. Consoles publish it as a JSON object of strings; so do we. Empty when it has none.
static std::string AppFieldJson(const std::string& blob) {
    nlohmann::json fields = nlohmann::json::object();
    std::size_t pos = 0;
    const auto next = [&]() -> std::optional<std::string> {
        const auto end = blob.find('\0', pos);
        if (end == std::string::npos) {
            return std::nullopt;
        }
        std::string text = blob.substr(pos, end - pos);
        pos = end + 1;
        return text;
    };
    while (pos < blob.size()) {
        const auto name = next();
        if (!name || name->empty()) {
            break;
        }
        const auto value = next();
        if (!value) {
            break;
        }
        fields[*name] = *value;
    }
    if (fields.empty()) {
        return {};
    }
    return fields.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void PushPresence(s32 status, const std::string& app_field, const std::string& title_id,
                  const std::string& game) {
    std::lock_guard lock{presence_mutex};
    const std::string token = Common::OnlineAccount::GetToken();
    if (token.empty()) {
        return;
    }

    nlohmann::json body{{"status", status}, {"detail", ""}};
    if (status == 2) {
        if (title_id.size() != 16) {
            body["status"] = 1;
        } else {
            body["title_id"] = title_id;
            body["game"] = game;
            if (auto fields = AppFieldJson(app_field); !fields.empty()) {
                body["app_field"] = std::move(fields);
            }
        }
    }

    // A replacement character instead of throwing on a name that isn't valid UTF-8.
    const std::string payload =
        body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    // Keep heartbeats independent from the profile and friends requests.
    httplib::Client client{BaseUrl()};
    Configure(client, ShortTimeoutSeconds);
    auto headers = BaseHeaders();
    headers.emplace("Authorization", "Bearer " + token);
    const auto result = client.Post("/api/presence", headers, payload, "application/json");
    if (ClearSessionIfRejected(result, token)) {
        return;
    }
    if (!result || result->status != 200) {
        LOG_WARNING(WebService, "Online presence push failed (HTTP {})",
                    result ? result->status : 0);
    }
}

std::map<std::string, int> GetOnlineCounts() {
    return QueryOnlineCounts().value_or(std::map<std::string, int>{});
}

std::optional<std::map<std::string, int>> QueryOnlineCounts() {
    const auto result = Send("GET", "/api/online-counts", {}, {});
    if (!result || result->status != 200) {
        return std::nullopt;
    }
    try {
        return Detail::ParseOnlineCounts(nlohmann::json::parse(result->body));
    } catch (const std::exception& error) {
        LOG_WARNING(WebService, "Unexpected online-counts response: {}", error.what());
        return std::nullopt;
    }
}

OnlineGameList GetOnlineGames() {
    OnlineGameList games;
    const auto result = Send("GET", "/api/online-games", {}, {});
    if (!result || result->status != 200) {
        games.error = "Could not load the online games. Retrying shortly.";
        return games;
    }
    try {
        return Detail::ParseOnlineGames(nlohmann::json::parse(result->body));
    } catch (const std::exception& error) {
        games.error = "The server returned an unexpected game list.";
        LOG_WARNING(WebService, "GetOnlineGames: {}", error.what());
    }
    return games;
}

std::vector<u8> DownloadOnlineGameIcon(const std::string& path) {
    if (!path.starts_with("/api/game-icon/") || path.find("..") != std::string::npos ||
        path.find_first_of("\r\n#") != std::string::npos) {
        return {};
    }
    httplib::Client client{BaseUrl()};
    Configure(client, 12);
    std::vector<u8> image;
    constexpr std::size_t max_icon_size = 4 * 1024 * 1024;
    const auto result = client.Get(path, BaseHeaders(), [&image](const char* data, std::size_t size) {
        if (size > max_icon_size - image.size()) {
            return false;
        }
        image.insert(image.end(), data, data + size);
        return true;
    });
    if (!result || result->status != 200 || image.size() < 3 ||
        image[0] != 0xff || image[1] != 0xd8 || image[2] != 0xff) {
        return {};
    }
    return image;
}

int GetNzpOnlineCount() {
    return 0;
}

std::optional<int> PingBackend() {
    httplib::Client client{BaseUrl()};
    Configure(client, ShortTimeoutSeconds);
    const auto start = std::chrono::steady_clock::now();
    const auto result = client.Get("/api/health", BaseHeaders());
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);

    if (!result || result->status != 200) {
        return std::nullopt;
    }
    return static_cast<int>(elapsed_ms.count());
}

// ---- Not on the server yet --------------------------------------------------------------------
// Each returns at once, without a request; the UI hides these features (see Features).

std::string SendGameInvitation(u64, const std::vector<u64>&, std::span<const u8>,
                               std::span<const u8>) {
    return NotAvailableMessage;
}

GameInvitationList GetGameInvitations() {
    GameInvitationList out;
    out.error = NotAvailableMessage;
    return out;
}

std::string DismissGameInvitation(const std::string&) {
    return {};
}

void SyncHistory(const std::vector<HistoryEntry>&) {}

HistoryList GetHistory() {
    HistoryList out;
    out.error = NotAvailableMessage;
    return out;
}

Lobby GetMyLobby() {
    return {};
}

std::vector<LobbyPlayer> GetRecentPlayers() {
    return {};
}

namespace {

constexpr std::size_t MaxBcatManifestSize = 4096;
constexpr std::size_t MaxBcatPackageSize = 32 * 1024 * 1024;

bool IsLowercaseSha256(std::string_view value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") ==
                                     std::string_view::npos;
}

struct BcatResponse {
    int status = 0;
    std::string body;
};

BcatResponse GetBcatResponse(httplib::Client& client, const std::string& path, const char* accept,
                             std::size_t max_size) {
    BcatResponse payload;
    const httplib::Headers headers{{"Accept", accept}, {"User-Agent", UserAgent()}};
    const auto result = client.Get(
        path, headers,
        [&](const httplib::Response& response) {
            payload.status = response.status;
            return payload.status == 200;
        },
        [&](const char* data, std::size_t length) {
            if (length > max_size - payload.body.size()) {
                return false;
            }
            payload.body.append(data, length);
            return true;
        });
    if (!result || payload.status != 200) {
        payload.body.clear();
    }
    return payload;
}

} // namespace

std::optional<BcatSeed> DownloadBcatSeed(u64 title_id, std::string_view installed_hash) {
    if (title_id == 0) {
        return std::nullopt;
    }

    // This public endpoint takes no account token. Do not use account URL overrides.
    httplib::Client client{CanonicalUrl};
    Configure(client, ShortTimeoutSeconds);
    const auto title = fmt::format("{:016x}", title_id);
    const auto base_path = "/api/bcat/v1/titles/" + title;
    const auto response =
        GetBcatResponse(client, base_path + "/manifest", "application/json", MaxBcatManifestSize);
    if (response.status == 404) {
        return BcatSeed{BcatSeedStatus::NotPublished, {}, {}};
    }
    if (response.status != 200 || response.body.empty()) {
        LOG_WARNING(WebService, "BCAT: could not fetch the manifest for {}", title);
        return std::nullopt;
    }

    const auto manifest = nlohmann::json::parse(response.body, nullptr, false);
    if (!manifest.is_object()) {
        LOG_WARNING(WebService, "BCAT: invalid manifest for {}", title);
        return std::nullopt;
    }
    const auto manifest_title = JsonValue<std::string>(manifest, "title_id", {});
    const auto version = JsonValue<std::string>(manifest, "version", {});
    const auto digest = JsonValue<std::string>(manifest, "sha256", {});
    const auto package_path = base_path + "/packages/" + version;
    const auto size_field = manifest.find("size");
    if (manifest_title != title || !IsLowercaseSha256(digest) || version != digest ||
        JsonValue<std::string>(manifest, "package_url", {}) != package_path ||
        size_field == manifest.end() || !size_field->is_number_unsigned()) {
        LOG_WARNING(WebService, "BCAT: rejected the manifest for {}", title);
        return std::nullopt;
    }
    const auto size = size_field->get<u64>();
    if (size == 0 || size > MaxBcatPackageSize) {
        LOG_WARNING(WebService, "BCAT: invalid package size for {}", title);
        return std::nullopt;
    }
    if (digest == installed_hash) {
        return BcatSeed{BcatSeedStatus::Current, {}, digest};
    }

    const auto package =
        GetBcatResponse(client, package_path, "application/zip", static_cast<std::size_t>(size));
    if (package.status != 200 || package.body.size() != size ||
        Common::HexToString(Sha256(package.body), false) != digest) {
        LOG_WARNING(WebService, "BCAT: package download or integrity check failed for {}", title);
        return std::nullopt;
    }
    return BcatSeed{BcatSeedStatus::Downloaded,
                    std::vector<u8>(package.body.begin(), package.body.end()), digest};
}

std::optional<std::vector<u8>> PullSave(const std::string&) {
    return std::nullopt;
}

std::string PushSave(const std::string&, std::span<const u8>) {
    return NotAvailableMessage;
}

std::string PushSharePost(const std::string&, std::span<const u8>, const std::string&) {
    return NotAvailableMessage;
}

IslandResponse IslandRequest(const std::string&, const std::string&, const std::string&,
                             const std::string&,
                             const std::vector<std::pair<std::string, std::string>>&, int) {
    return {};
}

// ---- Clock ------------------------------------------------------------------------------------

namespace {
// Seconds since the Unix epoch for an RFC 7231 HTTP date ("Sun, 15 Nov 2026 06:40:00 GMT").
std::optional<s64> ParseHttpDate(const std::string& value) {
    static constexpr std::array<const char*, 12> months{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char weekday[4]{}, month_name[4]{}, zone[4]{};
    int day = 0, year = 0, hour = 0, minute = 0, second = 0;
    if (std::sscanf(value.c_str(), "%3s, %d %3s %d %d:%d:%d %3s", weekday, &day, month_name, &year,
                    &hour, &minute, &second, zone) != 8 ||
        std::string_view{zone} != "GMT") {
        return std::nullopt;
    }
    const auto month_it = std::find_if(months.begin(), months.end(), [&](const char* name) {
        return std::string_view{name} == month_name;
    });
    if (month_it == months.end() || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) {
        return std::nullopt;
    }
    // Days from civil (Howard Hinnant's algorithm), valid for the proleptic Gregorian calendar.
    const int month = static_cast<int>(month_it - months.begin()) + 1;
    const int y = year - (month <= 2 ? 1 : 0);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const int yoe = y - era * 400;
    const int doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const s64 days = static_cast<s64>(era) * 146097 + doe - 719468;
    return days * 86400 + hour * 3600 + minute * 60 + second;
}
} // namespace

std::optional<s64> FetchServerTimeSkewSeconds() {
    const auto host_before = std::chrono::system_clock::now();
    const auto result = Send("GET", "/api/online-counts", {}, {});
    const auto host_after = std::chrono::system_clock::now();
    if (!result || !result->has_header("Date")) {
        return std::nullopt;
    }
    const auto server = ParseHttpDate(result->get_header_value("Date"));
    if (!server) {
        LOG_WARNING(WebService, "Server time: unreadable Date header \"{}\"",
                    result->get_header_value("Date"));
        return std::nullopt;
    }
    const auto host_mid = host_before + (host_after - host_before) / 2;
    const s64 host_s =
        std::chrono::duration_cast<std::chrono::seconds>(host_mid.time_since_epoch()).count();
    return *server - host_s;
}

} // namespace WebService::OnlineApi
