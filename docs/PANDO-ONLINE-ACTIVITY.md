# Online activity in Eden

The Online window keeps its existing dark theme, rail, cards and button styles.

- Pando URLs already use `https://pandoproject.net`; no old domain remains in the Online client sources.
- The rail measures HTTPS response time to `/api/health` on a separate connection. This is not peer latency.
- The player counter and Games page use `/api/online-games`. Names, title IDs, versioned artwork paths and counts come from the server. There is no local game-name list. The page searches and filters a scrollable list, orders active games first and lazily loads visible artwork with at most two concurrent requests. Failed catalog requests differ from successful zero-player responses.
- Favorites use `POST /api/friends/favorite`, the same persistent setting as the website. The detail star and context menu share the action.
- Current Room uses the authenticated `/api/status/live` snapshot and selects only a room containing the signed-in PID in the running title. Players outside that room are not inferred. Private join codes are discarded.
- Room actions open the existing web profile or send/accept a friend request using the existing social API. Empty-state wording applies to any game, not only Smash.

Activity refreshes while the window is open, at the existing 15-second interval. Network work runs outside the UI thread. Responses from an old account or running title are discarded. The UI clears room data while a new account/title is loading.

`tools/tests/online_activity_test.cpp` tests the same parser used by the client: room membership, title matching, private-code handling and malformed counts. It can be built using the `online_activity_tests` CMake target. CI runs it before building Eden; its executable lives under `build/tests`, outside the distributed binaries.

Still requires Windows build and interactive checks against the live service with multiple players. A successful compile alone does not establish end-to-end room or friend-action correctness. No changes to error applets or Vulkan are part of this work.

## Server contract and manual sign-in

The server's Games admin panel owns catalog names and artwork. Adding a new online game includes registering its metadata there; clients pick it up on the next refresh without an Eden release. Missing metadata is shown explicitly as pending, never replaced by another game's name or cover. Artwork must reference its own title ID on Pando's image endpoint. Cache keys include the server version so edited images are refreshed.

App sessions must allow exactly `POST /api/friends/favorite` and `GET /api/status/live` in addition to their previous routes. These permissions are covered by the server tests; password, email, account deletion and staff routes remain website-only.

The welcome screen always exposes Copy sign-in link. It can start a manual authorization attempt without launching a browser, or copy the current still-pending attempt. The copied URL uses the same state/PKCE challenge and loopback callback, with `signup=1` so a signed-out browser starts at registration and returns to approval. An already signed-in browser approves directly. Expiry clears the in-app URL, and a later click generates a fresh attempt. Reopening Online during an attempt retains its link through OnlineController.

Parser tests include 50 dynamic games and rejection of artwork paths belonging to a different title. A Windows build and interactive UI/service checks are still required for each new build; compilation does not prove the whole sign-in flow.
