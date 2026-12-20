# 1.4.4 source consolidation

The candidate also merges the other agent's `release/1.4.4-splatoon` branch through `45dc5b68e`, retaining its unified app-field/event tests. Main, the NPLN candidate and the Splatoon release branch must point to this same consolidated source before another build.

The candidate combines the complete histories of the released 1.4.1, 1.4.2 and 1.4.3 tags with the Pando NPLN work. The 1.4.3 branch had started from 1.4.0 and omitted the BCAT and friend presence commits shipped on the other release line.

Included in this candidate:

- Existing Online interface, dynamic Games list, favorites, Current Room, manual browser linking and domain migration.
- Splatoon 2 BCAT installation from Pando, package integrity checks, safe replacement and BCAT discovery by active title ID (`874ca4088`, `9857062dc`).
- Friend room metadata passed back to the guest with bounded parsing (`bd94168af`).
- Presence delivery diagnostics without private room data (`3156311ed`).
- Server-sent presence invalidations, serialized friend snapshots, stale-room cleanup and polling fallback (`af160ca9f`).
- Verified Pando Online Deluxe installer and profile badges from 1.4.3 (`ed277fd10`, `854640eac`).
- Signed Pando NPLN title discovery, separate Pando cache and HTTP validators, dynamic compatibility and empty-catalog support (`f9cfd99de`).
- Windows system libraries required by the standalone NPLN test executable (`7f282e5e7`).

The duplicate app-field branch contains the same changes under different commit IDs. The older SSE stash is superseded by the committed SSE implementation; it must not be reapplied over this candidate. The old partial stash was explicitly archived as superseded and is not a release source. The incomplete initializing checkout is not a separate change set.

Local activity, badge, room metadata and presence event parser tests pass together. The NPLN tests passed locally against the signed production empty index, and passed on Windows in Actions before that run was cancelled. The full consolidated Windows binary still needs compilation and interactive checks, including real Splatoon 2 presence between clients.

Actions run 50689322853 was cancelled at the user's request. No replacement run or public release is started by this consolidation. The source commit uses `[skip ci]` so updating main does not trigger an automatic build. A later manual candidate build can still use `version=v1.4.4`.
