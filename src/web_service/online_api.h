// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "common/common_types.h"

// Client of the Online account server (platform-api). Every call blocks: run them off the UI
// thread. Calls for features the server does not offer yet return at once, without any request.
namespace WebService::OnlineApi {

// What the server offers today. The UI hides what is false, and the matching calls below answer
// "not available" without touching the network.
namespace Features {
inline constexpr bool GameInvitations = false;
inline constexpr bool Lobbies = false;      // current lobby and recently met players
inline constexpr bool CloudSaves = false;   // per-title saves and the ACNH island backup
inline constexpr bool SharePosts = false;
inline constexpr bool PlayHistory = false;
inline constexpr bool Catalogs = false;     // legacy game requirements; Pando NPLN is independent
} // namespace Features

// Website pages the emulator links to.
std::string WebsiteUrl(const std::string& path);

struct GameInvitation {
    std::string id;
    u64 sender_pid{};
    std::string sender_name;
    u64 title_id{};
    std::vector<u8> user_data;
    s64 expires_at{}; // Unix seconds
};
struct GameInvitationList {
    bool ok{};
    std::string error;
    std::vector<GameInvitation> invitations;
};
// Not offered by the server yet (Features::GameInvitations).
std::string SendGameInvitation(u64 title_id, const std::vector<u64>& recipients,
                               std::span<const u8> data, std::span<const u8> description);
GameInvitationList GetGameInvitations();
std::string DismissGameInvitation(const std::string& id);

struct LoginResult {
    bool ok = false;
    bool cancelled = false;  // The user pressed Cancel on the website.
    std::string error;       // Set when ok is false.
    u64 pid = 0;
    std::string username;
    std::string friend_code;
    std::string country;
    std::string bio;
    s64 avatar_version = 0;
    std::string token;       // access_token
};

// Whether this account may play online, as the server's gate sees it.
struct OnlineStatus {
    bool queried = false;    // False when the request itself failed (offline, no token).
    bool allow = false;
    std::string reason;      // "" | disabled
    std::string message;     // Human-readable text for the reason.
    bool email_verified = false;
    std::string suspended_until;
    bool suspended_indefinitely = false;
};

// The API base url. ONLINE_API overrides it; only https on the official host or loopback is
// accepted, because these requests carry the account token.
std::string BaseUrl();

// Signs in through the user's browser (OAuth code + PKCE, loopback redirect), so the emulator
// never sees the password. `open_url` is handed the connect URL to open. Blocks until the browser
// reaches the loopback callback (5 minutes at most).
// create_account asks the website to offer sign-up (not sign-in) to a visitor who is signed out.
LoginResult SignInWithBrowser(const std::function<void(const std::string&)>& open_url,
                              bool create_account = false);

// Reports the player offline and ends this emulator's session on the server (best effort,
// short timeouts). The caller forgets the token.
void RevokeSession(const std::string& token);

// Uses the stored account token. Answers only about the caller's own account.
OnlineStatus GetOnlineStatus();

// A short-lived proof, signed by the account server, that the signed-in account is playing
// `title_id`. Game servers trust only this, so it rides inside the id_token (claim "gt").
struct GameToken {
    bool ok = false;
    std::string token;
    s64 expires_in = 0; // seconds
};
// POST /api/game-token with the stored token. Empty when signed out or the server says no.
GameToken GetGameToken(u64 title_id);

struct Me {
    bool ok = false;
    bool signed_out = false; // the server rejected the token; the session was cleared
    std::string error;
    u64 pid = 0;
    std::string username;
    std::string friend_code;
    std::string country;
    std::string bio;
    bool email_verified = false;
    bool verified = false;
    std::string tick;        // profile badge: "gold", "silver", "accent", "blue" or empty
    s64 avatar_version = 0;
    std::string created_at;
    bool appear_offline = false;
    int pending_requests = 0;
    int notifications = 0;
};

// GET /api/me with the stored token.
Me GetMe();

struct HistoryEntry {
    std::string title_id; // 16 uppercase hex digits
    std::string name;
    u64 seconds = 0;
    std::string last_played;  // RFC3339 UTC
    std::string icon_base64;
};

// Not offered by the server yet (Features::PlayHistory): returns at once.
void SyncHistory(const std::vector<HistoryEntry>& entries);

struct Friend {
    u64 pid = 0;
    std::string name;        // account username
    std::string friend_code;
    std::string country;
    std::string bio;
    bool verified = false;
    std::string tick;        // profile badge: "gold", "silver", "accent", "blue" or empty
    bool favorite = false;
    s64 avatar_version = 0;
    std::string last_seen;   // RFC3339; empty when unknown or hidden
    s32 presence_status = 0; // 0 offline, 1 online, 2 in a game
    std::string where;       // "web" | "app" | "private" when online outside a shared game
    std::string device;      // where they are online: "Eden Emulator", "Nintendo Switch" or empty
    std::string app_id;      // title id of the game being played, 16 hex digits; else empty
    std::string app_name;    // the game's name as the playing emulator reported it
    std::string detail;
    std::string since;       // RFC3339, when the current game started
    std::string image_base64; // profile picture (base64 JPEG) from the avatar cache; may be empty

    // Fields of the old network's presence, kept for the guest friend service. Always empty.
    std::string app_field;
    std::string account_hex;
    bool is_console = false;
};

struct FriendList {
    bool ok = false;
    std::string error;
    std::vector<Friend> friends;
    std::vector<Friend> requests; // incoming, awaiting accept/decline
    std::vector<Friend> sent;     // outgoing, waiting for the other player
};

// Friends, incoming and sent requests. Fills image_base64 from the avatar cache (fetching what is
// missing or outdated), so the first call after a change may take a little longer.
FriendList GetFriends();

// One bounded canonical-origin SSE request; events only mark the cache dirty.
struct PresenceWatchResult {
    std::chrono::seconds minimum_retry{};
    bool healthy = false;
};
PresenceWatchResult WatchPresenceEvents(u64 generation, const std::atomic_bool& cancelled,
                                         std::atomic_bool& refresh);

// All return an empty string on success, else a message fit to show the user.
std::string AddFriendByCode(const std::string& friend_code);
std::string AddFriendByUsername(const std::string& username);
std::string AddFriendByPid(u64 pid);
std::string AcceptFriend(u64 pid);
std::string DeclineFriend(u64 pid);
std::string RemoveFriend(u64 pid);
std::string SetFriendFavorite(u64 pid, bool favorite);

// A player card from /api/users/lookup, for the "Add friend" preview.
struct PlayerCard {
    bool ok = false;
    std::string error;
    u64 pid = 0;
    std::string username;
    std::string friend_code;
    std::string country;
    std::string bio;
    bool verified = false;
    std::string tick;        // profile badge: "gold", "silver", "accent", "blue" or empty
    s64 avatar_version = 0;
    std::string created_at;
    std::string relation; // self | friend | sent | received | blocked | none
    bool accepts = true;  // takes friend requests from the viewer
    int friends_count = 0;
};

// q is "@name", a username, a friend code (SW-1234-5678-9012) or a PID.
PlayerCard LookupPlayer(const std::string& query);

// The server has no console nickname: kept for callers, does nothing.
void PushProfileName(const std::string& name);

// A player as seen in the current lobby or in the recent-encounters list (old network only).
struct LobbyPlayer {
    u64 pid = 0;
    std::string name;
    bool known = false;
    std::string avatar_url;
    std::string friend_code;
    bool host = false;
    bool is_me = false;
    std::string title_id;
    std::string seen_at;
};

struct Lobby {
    bool in_lobby = false;
    std::string title_id;
    std::string type;
    std::string state;
    std::string state_code;
    u64 id = 0;
    int count = 0;
    int max = 0;
    std::vector<LobbyPlayer> players;
};

// Not offered by the server yet (Features::Lobbies): empty at once.
Lobby GetMyLobby();
std::vector<LobbyPlayer> GetRecentPlayers();

struct CurrentRoom {
    bool queried = false;
    bool reported = false;
    bool private_room = false;
    std::string error;
    std::string title_id;
    std::string mode;
    std::string join_code;
    std::vector<Friend> players;
};

// Uses the same privacy-filtered room snapshots as the website. No room is inferred.
CurrentRoom GetCurrentRoom(const std::string& title_id);

// A player's profile picture (JPEG bytes), from GET /api/avatar?pid=&v=. Public: the account
// token is never attached. Cached in memory per pid and avatar version. avatar_version 0 means
// the player has no picture (no request); a negative version means "unknown, whatever is current"
// (refetched after a few minutes). Empty when the player has none.
std::vector<u8> GetAvatar(u64 pid, s64 avatar_version);
// Same, as base64 (what older callers expect).
std::string GetAvatarByPid(u64 pid);

// Public display name of any player; empty on failure.
std::string GetNameByPid(u64 pid);

// Reports a player (POST /api/reports). Returns an empty string on success.
std::string ReportPlayer(u64 pid, const std::string& reason, const std::string& comment);

// Tells the server what this player is doing: 0 offline (sign out / exit), 1 emulator open,
// 2 playing title_id (16 hex digits) named game. Reports expire after 2 minutes: refresh about
// every 60 s. The previous service's app_field is reserved for caller compatibility.
void PushPresence(s32 status, const std::string& app_field, const std::string& title_id,
                  const std::string& game);

enum class BcatSeedStatus { NotPublished, Current, Downloaded };

struct BcatSeed {
    BcatSeedStatus status;
    std::vector<u8> bytes;
    std::string sha256;
};

// A missing result means a request failed, not that the title has no published package.
std::optional<BcatSeed> DownloadBcatSeed(u64 title_id, std::string_view installed_hash);

// Public. Maps lowercase-hex title id -> players currently in that game.
std::map<std::string, int> GetOnlineCounts();
std::optional<std::map<std::string, int>> QueryOnlineCounts();

struct OnlineGame {
    std::string title_id;
    std::string name;
    std::string icon_path;
    int players = 0;
};

struct OnlineGameList {
    bool ok = false;
    std::string error;
    std::vector<OnlineGame> games;
};

OnlineGameList GetOnlineGames();
std::vector<u8> DownloadOnlineGameIcon(const std::string& path);

// Not served by this network: 0.
int GetNzpOnlineCount();

// Not offered by the server yet (Features::CloudSaves): nullopt / an error at once.
std::optional<std::vector<u8>> PullSave(const std::string& title_id_hex);
std::string PushSave(const std::string& title_id_hex, std::span<const u8> data);

// Not offered by the server yet (Features::SharePosts): an error at once.
std::string PushSharePost(const std::string& title_id_hex, std::span<const u8> png,
                          const std::string& user_id_hex);

// Island backup of Animal Crossing: New Horizons. Not offered by the server yet
// (Features::CloudSaves): status 0 at once, as if the server were unreachable.
struct IslandResponse {
    int status = 0;
    std::string body;
    std::string save_rev;
};
IslandResponse IslandRequest(const std::string& method, const std::string& title_id_hex,
                             const std::string& suffix, const std::string& body,
                             const std::vector<std::pair<std::string, std::string>>& headers,
                             int timeout_seconds);

struct Profile {
    bool ok = false;
    std::string error;
    std::string name;         // account username
    std::string image_base64; // own profile picture, base64 JPEG; empty if none set
    s64 avatar_version = 0;
    std::string bio;
};

// Uses the stored account token. Own profile only.
Profile GetProfile();

// The account's country (/api/me, account.country), with short timeouts; never signs the session
// out. nullopt when the request failed; an empty string when the account has no country.
std::optional<std::string> GetAccountCountry();

// Not served by this network: nullopt at once.
std::optional<std::string> GetAccountNsa();

// Uploads a new profile picture: raw image bytes (JPEG/PNG/WebP/GIF, 4 MB at most; the server
// crops it to a square). On success returns empty and sets *avatar_version when given.
std::string UploadProfilePicture(std::span<const u8> image, s64* avatar_version = nullptr);
// Same with a base64 image, for older callers.
std::string PushProfilePicture(const std::string& image_base64);
std::string RemoveProfilePicture();

// Renames the account (3-16 chars: letters, digits, '_' or '-'). Returns an error message, or
// empty on success.
std::string SetUsername(const std::string& username);

// Sets the profile bio (160 characters, 3 lines at most). Returns an error message, or empty.
std::string SetBio(const std::string& bio);

struct HistoryItem {
    std::string title_id;
    std::string name;
    std::string icon_base64;
    u64 seconds = 0;
    std::string last_played;
};

struct HistoryList {
    bool ok = false;
    std::string error;
    std::vector<HistoryItem> entries;
};

// Not offered by the server yet (Features::PlayHistory).
HistoryList GetHistory();

// Round-trip time to the server's /api/health in milliseconds, or nullopt on failure.
std::optional<int> PingBackend();

// Real UTC time minus this PC's UTC clock, in seconds, read from the server's HTTP Date header
// (1 s resolution), or nullopt when the server can't be reached.
std::optional<s64> FetchServerTimeSkewSeconds();

} // namespace WebService::OnlineApi
