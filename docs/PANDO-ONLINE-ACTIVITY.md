# Online activity in Eden

The Online window keeps its existing dark theme, rail, cards and button styles.

- Pando URLs already use `https://pandoproject.net`; no old domain remains in the Online client sources.
- The rail measures HTTPS response time to `/api/health` on a separate connection. This is not peer latency.
- The player counter uses `/api/online-counts`; clicking it shows the per-game breakdown. Failed requests are distinct from successful zero-player responses.
- Favorites use `POST /api/friends/favorite`, the same persistent setting as the website. The detail star and context menu share the action.
- Current Room uses the authenticated `/api/status/live` snapshot and selects only a room containing the signed-in PID in the running title. Players outside that room are not inferred. Private join codes are discarded.
- Room actions open the existing web profile or send/accept a friend request using the existing social API. Empty-state wording applies to any game, not only Smash.

Activity refreshes while the window is open, at the existing 15-second interval. Network work runs outside the UI thread. Responses from an old account or running title are discarded. The UI clears room data while a new account/title is loading.

`tools/tests/online_activity_test.cpp` tests the same parser used by the client: room membership, title matching, private-code handling and malformed counts. It can be built using the `online_activity_tests` CMake target. CI runs it before building Eden; its executable lives under `build/tests`, outside the distributed binaries.

Still requires Windows build and interactive checks against the live service with multiple players. A successful compile alone does not establish end-to-end room or friend-action correctness. No changes to error applets or Vulkan are part of this work.
