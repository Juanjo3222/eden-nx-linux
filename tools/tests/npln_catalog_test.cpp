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
