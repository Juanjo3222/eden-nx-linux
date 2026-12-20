// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace WebService::NplnPatchCatalog {

inline constexpr std::string_view PandoPublicKey =
    "MkTBb3NZKtP5KSI3hrMPz/0epMiYE7Vm3G6mMStFBxk=";
inline constexpr std::string_view TitleIndexEndpoint = "/api/npln/v1/titles";

// HTTP validators describe an envelope; signed content tags describe its revision.
// Remember a validator only after verifying the corresponding signed document.
class ConditionalCatalogResponse {
public:
    void Remember(std::string response_etag, std::int64_t document_expires_at) {
        http_etag = std::move(response_etag);
        expires_at = document_expires_at;
    }

    std::string RequestETag(std::int64_t current_time) const {
        return current_time < expires_at ? http_etag : std::string{};
    }

    bool AcceptNotModified(std::string_view request_etag, std::string_view response_etag,
                           std::string_view response_body, std::int64_t current_time) const {
        return !request_etag.empty() && request_etag == RequestETag(current_time) &&
               response_etag == request_etag && response_body.empty();
    }

private:
    std::string http_etag;
    std::int64_t expires_at{};
};

} // namespace WebService::NplnPatchCatalog
