# Pando NPLN discovery

Eden fetches `https://pandoproject.net/api/npln/v1/titles` once per process on the Online controller worker. A signed empty `titles` array is valid and declares no compatible NPLN titles. Restart Eden to discover titles added after that request.

The pinned Pando Ed25519 public key and discovery endpoint live in `npln_catalog_transport.h`. TLS and document signature verification stay enabled. The unrelated legacy game requirements catalog remains disabled; it has a separate API contract.

Each verified title index replaces the previous snapshot. Publishing the first title or changing any catalog content requires a higher server revision. A lower revision or conflicting content at the same revision is rejected. Disabled and removed titles are no longer discovered through the NPLN index. There is no built-in NPLN compatibility list.

The cache lives under `pando-npln-v1`, separate from the earlier provider. Archived envelopes are verified again on load. Unavailable network requests keep verified local state; a cache write failure does not discard a valid response already in memory.

Before loading a discovered title, Eden queries `/api/npln/v1/patches/{title_id}/{build_id}` for its exact main build. Unknown builds return 404 and continue without a downloaded entry. Existing preparation and loading code otherwise remain unchanged. Metadata discovery does not establish that a game service or a real multiplayer session works.

HTTP ETags identify complete signed envelopes. Signed `index_etag` and `patch_etag` identify content revisions. They must not be compared with each other. HTTP validators are held separately in memory and are sent only while the verified envelope is unexpired. After a restart Eden requests a complete response again. An accepted 304 must match the requested HTTP validator, have no body, and refer to an unexpired verified response.

`npln_catalog_tests` exercises signed empty discovery, first-title publication, cached-state restoration, removal and disabling, rollback/conflict rejection, tampering, wrong authority, expiry, and conditional-response handling. It can optionally receive a downloaded Pando index filename to verify the live production signature with the pinned key. No game patch bytes are used in these tests.

For a release candidate, dispatch the build workflow with `version=v1.4.4` on the candidate branch. This labels the packaged binary without creating a public release. Verify the artifact in Eden before publishing that same package.
