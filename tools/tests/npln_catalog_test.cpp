// SPDX-License-Identifier: GPL-2.0-or-later

#include <ctime>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include "common/npln_version_policy.h"
#include "web_service/npln_catalog_transport.h"
#include "web_service/npln_patch_manifest.h"

namespace Catalog = WebService::NplnPatchCatalog;
using Json = nlohmann::json;
using SigningKey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

void Require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Callback>
void RequireRejected(Callback callback, const char* message) {
    try {
        callback();
    } catch (const std::exception&) {
        return;
    }

    throw std::runtime_error(message);
}

std::string Base64(const unsigned char* bytes, std::size_t size) {
    std::string encoded(4 * ((size + 2) / 3), '\0');
    EVP_EncodeBlock(reinterpret_cast<unsigned char*>(encoded.data()), bytes,
                    static_cast<int>(size));
    return encoded;
}

std::string PublicKey(EVP_PKEY* signing_key) {
    unsigned char public_key[32];
    std::size_t size = sizeof(public_key);
    Require(EVP_PKEY_get_raw_public_key(signing_key, public_key, &size) == 1,
            "Cannot export test public key");
    return Base64(public_key, size);
}

std::string SignedIndex(EVP_PKEY* signing_key, std::uint64_t revision,
                        const Json& titles, char content_tag = 'a') {
    const Json document{
        {"document_type", "npln_title_index"},
        {"schema_version", 1},
        {"revision", revision},
        {"issued_at", "2026-12-20T12:00:00Z"},
        {"expires_at", "2026-12-21T12:00:00Z"},
        {"index_etag", "\"" + std::string(64, content_tag) + "\""},
        {"titles", titles},
    };
    const auto payload = document.dump();

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                 EVP_MD_CTX_free);
    Require(context && EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, signing_key) == 1,
            "Cannot initialize test signature");

    unsigned char signature[64];
    std::size_t signature_size = sizeof(signature);
    Require(EVP_DigestSign(context.get(), signature, &signature_size,
                           reinterpret_cast<const unsigned char*>(payload.data()),
                           payload.size()) == 1,
            "Cannot sign test index");

    return Json{
        {"key_id", "npln-patches-key-1"},
        {"payload", Base64(reinterpret_cast<const unsigned char*>(payload.data()), payload.size())},
        {"signature", Base64(signature, signature_size)},
    }.dump();
}

void TestDiscovery(EVP_PKEY* signing_key) {
    constexpr std::int64_t now = 1797769800; // Inside the fixture's validity window.
    constexpr std::uint64_t title_id = 0x0100000000000001ULL;
    const auto public_key = PublicKey(signing_key);
    const auto empty_envelope = SignedIndex(signing_key, 1, Json::array());
    const auto empty_index = Catalog::VerifyTitleIndex(empty_envelope, public_key, now);

    Catalog::TitleIndexState state;
    state.Remember(empty_index);
    Require(state.Revision() == 1 && !state.HasTitle(title_id),
            "Empty catalog must be accepted without implying compatibility");

    const auto first_title = Json::array({{{"title_id", "0100000000000001"}, {"enabled", true}}});
    const auto published = Catalog::VerifyTitleIndex(
        SignedIndex(signing_key, 2, first_title, 'b'), public_key, now);
    state.Remember(published);
    Require(state.HasTitle(title_id), "First published title must be discovered dynamically");
    state.Remember(published);
    Require(state.HasTitle(title_id), "Renewal at the same content revision must remain valid");

    Catalog::TitleIndexState restarted;
    restarted.Remember(empty_index);
    restarted.Remember(published);
    Require(restarted.HasTitle(title_id), "Verified cache must restore discovery after restart");

    RequireRejected([&] { state.Remember(empty_index); }, "Rollback must be rejected");
    const auto conflicting = Catalog::VerifyTitleIndex(
        SignedIndex(signing_key, 2, first_title, 'c'), public_key, now);
    RequireRejected([&] { state.Remember(conflicting); }, "Conflicting revision must be rejected");
    Require(state.HasTitle(title_id), "Rejected updates must preserve the last verified snapshot");

    state.Remember(Catalog::VerifyTitleIndex(
        SignedIndex(signing_key, 3, Json::array(), 'c'), public_key, now));
    Require(!state.HasTitle(title_id), "An empty replacement must remove stale compatibility");

    const auto disabled = Json::array({{{"title_id", "0100000000000001"}, {"enabled", false}}});
    state.Remember(Catalog::VerifyTitleIndex(
        SignedIndex(signing_key, 4, disabled, 'd'), public_key, now));
    Require(!state.HasTitle(title_id), "Disabled title must not be considered compatible");

    RequireRejected(
        [&] { Catalog::VerifyTitleIndex(empty_envelope, public_key, now + 172800); },
        "Expired network documents must be rejected");
    const auto cached = Catalog::VerifyTitleIndex(empty_envelope, public_key, now + 172800, true);
    Require(cached.titles.empty(), "Verified expired cache remains readable for offline fallback");

    auto tampered = Json::parse(empty_envelope);
    tampered["payload"] = Base64(reinterpret_cast<const unsigned char*>("{}"), 2);
    RequireRejected([&] { Catalog::VerifyTitleIndex(tampered.dump(), public_key, now); },
                    "Tampered payload must be rejected");
    RequireRejected(
        [&] {
            Catalog::VerifyTitleIndex(empty_envelope, std::string(Catalog::PandoPublicKey), now);
        },
        "A different catalog authority must be rejected");
}

void TestSignedVersionPolicy(EVP_PKEY* signing_key) {
    constexpr std::int64_t now = 1797769800;
    namespace Policy = Online::NplnVersionPolicy;
    constexpr auto title = Policy::Splatoon3TitleId;
    constexpr std::uint64_t splatoon2 = 0x0100f8f0000a2000ULL;
    const auto public_key = PublicKey(signing_key);
    const std::string build(64, 'A');
    const std::string other_build(64, 'B');
    const std::string title_id = "0100c2500fc20000";
    Json accepted = Json::array({{{"game_version", "12.0.1"}, {"build_id", build}}});
    const auto make_titles = [&](const Json& builds, bool enabled = true) {
        return Json::array({{{"title_id", title_id}, {"enabled", enabled},
                             {"accepted_builds", builds}}});
    };
    const auto verify = [&](std::uint64_t revision, const Json& entries, char tag) {
        return Catalog::VerifyTitleIndex(SignedIndex(signing_key, revision, entries, tag),
                                         public_key, now);
    };

    Catalog::TitleIndexState state;
    state.Remember(verify(1, make_titles(accepted), 'a'));
    Require(state.HasVersionPolicy(title) && !state.HasVersionPolicy(splatoon2),
            "Only explicitly policy-managed NPLN titles should be gated");
    Require(state.ApprovedVersions(title, build, now) == std::vector<std::string>{"12.0.1"},
            "Verified exact build must select its approved version");
    Require(state.ApprovedVersions(title, other_build, now).empty(),
            "Unknown build must be refused even if display version matches");
    Policy::Clear();
    Require(Policy::Evaluate(title, "12.0.1", now) == false &&
                !Policy::Evaluate(splatoon2, "5.5.2", now).has_value(),
            "No boot decision: S3 fail closed, legacy S2 unchanged");
    Policy::Publish({title, state.Expires(), state.ApprovedVersions(title, build, now), build});
    Require(Policy::Evaluate(title, "12.0.1", now) == false,
            "Approved pair alone cannot substitute for applied guarded patch");
    Policy::MarkPatchApplied(title, other_build);
    Require(Policy::Evaluate(title, "12.0.1", now) == false,
            "A different main module must not mark this boot as approved");
    Policy::MarkPatchApplied(title, build);
    Require(Policy::Evaluate(title, "12.0.1", now) == true,
            "Approved build and exact display version allow online identity");
    Require(Policy::Evaluate(title, "11.3.0", now) == false &&
                Policy::Evaluate(title, "12.0.1.0", now) == false &&
                Policy::Evaluate(title, "", now) == false,
            "Wrong or unknown display version must be refused");
    Require(Policy::Evaluate(title, "12.0.1", state.Expires()) == false,
            "Admission must expire independently of archived patches");
    Require(!Policy::Evaluate(splatoon2, "5.5.2", now).has_value(),
            "Another boot title must never inherit the approved decision");

    auto malformed = accepted;
    malformed.push_back(accepted.front());
    RequireRejected([&] { verify(2, make_titles(malformed), 'b'); },
                    "Duplicate build/version pair must be rejected");
    malformed = accepted;
    malformed[0]["build_id"] = std::string(64, 'a');
    RequireRejected([&] { verify(2, make_titles(malformed), 'b'); },
                    "Noncanonical Build ID must be rejected");
    malformed = accepted;
    malformed[0]["game_version"] = "";
    RequireRejected([&] { verify(2, make_titles(malformed), 'b'); },
                    "Empty accepted version must be rejected");
    RequireRejected([&] { verify(2, make_titles(nullptr), 'b'); },
                    "Null version policy must be rejected");

    state.Remember(verify(2, make_titles(accepted, false), 'b'));
    Require(state.ApprovedVersions(title, build, now).empty(),
            "Disabled title must deny previously accepted builds");
    RequireRejected([&] { state.Remember(verify(1, make_titles(accepted), 'a')); },
                    "Old signed policy must not roll back a withdrawal");
    state.Remember(verify(3, make_titles(Json::array()), 'c'));
    Require(state.HasVersionPolicy(title) && state.ApprovedVersions(title, build, now).empty(),
            "Explicit empty list is deny-all");
    state.Remember(verify(4, Json::array(), 'd'));
    Require(state.HasVersionPolicy(title) && state.ApprovedVersions(title, build, now).empty(),
            "Removed managed title must not fall back to legacy online admission");
    Policy::Clear();

    Catalog::Patch fixture{};
    fixture.guards.push_back({1, {1, 2}, {3, 4}});
    const std::vector<std::uint8_t> original{0, 1, 2, 0};
    const std::vector<std::uint8_t> patched{0, 3, 4, 0};
    const std::vector<std::uint8_t> truncated{0, 3};
    Require(Catalog::CheckGuards(fixture, original) &&
                !Catalog::CheckPatchedGuards(fixture, original),
            "Original image must first be patched before authenticating");
    Require(Catalog::CheckPatchedGuards(fixture, patched) &&
                !Catalog::CheckPatchedGuards(fixture, truncated),
            "Only complete expected patched bytes satisfy the admission hook");
}

void TestConditionalRequests() {
    Catalog::ConditionalCatalogResponse cache;
    Require(cache.RequestETag(100).empty(), "An uncached response cannot request a 304");
    Require(!cache.AcceptNotModified("", "", "", 100), "Unsolicited 304 must be rejected");

    cache.Remember("\"http-envelope-1\"", 200);
    const auto request_etag = cache.RequestETag(100);
    Require(cache.AcceptNotModified(request_etag, request_etag, "", 100),
            "Verified unexpired envelope can be reused on 304");
    Require(!cache.AcceptNotModified(request_etag, "wrong", "", 100),
            "Mismatched HTTP validator must be rejected");
    Require(!cache.AcceptNotModified(request_etag, request_etag, "unexpected", 100),
            "304 with a response body must be rejected");
    Require(cache.RequestETag(200).empty() &&
                !cache.AcceptNotModified(request_etag, request_etag, "", 200),
            "Expired envelopes must be refreshed with a complete signed response");

    cache.Remember("\"http-envelope-2\"", 300);
    Require(cache.RequestETag(200) != request_etag,
            "Renewed envelope may have a new HTTP tag without a new content revision");
}

int main(int argc, char** argv) {
    try {
        unsigned char test_seed[32]{};
        test_seed[0] = 1;
        SigningKey signing_key(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
                                                           test_seed, sizeof(test_seed)), EVP_PKEY_free);
        Require(signing_key != nullptr, "Cannot create fixture signing key");

        TestDiscovery(signing_key.get());
        TestSignedVersionPolicy(signing_key.get());
        TestConditionalRequests();

        if (argc == 2) {
            std::ifstream input(argv[1], std::ios::binary);
            Require(input.good(), "Cannot read live Pando fixture");
            const std::string envelope{std::istreambuf_iterator<char>(input), {}};
            const auto index = Catalog::VerifyTitleIndex(
                envelope, std::string(Catalog::PandoPublicKey), std::time(nullptr));
            std::cout << "Live Pando signature verified, titles: " << index.titles.size() << '\n';
        }

        std::cout << "NPLN catalog tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
