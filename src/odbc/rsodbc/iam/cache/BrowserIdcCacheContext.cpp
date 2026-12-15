/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include "BrowserIdcCacheContext.h"

#include "AuthCacheNormalize.h"

#include "PersistentAuthCache.h"
#include "PersistentAuthCacheCodec.h"

#include <algorithm>
#include <regex>
#include <string_view>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {
namespace {

/** Canonical lowercase HTTPS scheme prefix. */
constexpr std::string_view kHttpsPrefix = "https://";
/** Default HTTPS authority suffix removed before hashing the issuer. */
constexpr std::string_view kHttpsDefaultPortSuffix = ":443";
/**
 * A fragment or a space makes two issuer spellings hash differently while
 * naming the same endpoint, so both are refused rather than normalized.
 */
constexpr std::string_view kForbiddenIssuerChars = "# ";
/**
 * User information and IPv6 literals are unsupported in the authority, so
 * their delimiters are refused rather than parsed.
 */
constexpr std::string_view kForbiddenAuthorityChars = "@[]";

// Shared with every other acquisition-context normalizer.
using Normalize::ContainsAsciiControl;
using Normalize::IsBounded;
using Normalize::LowerAscii;
using Normalize::NormalizeHost;
using Normalize::StartsWithIgnoreCase;
using Normalize::TrimAscii;
using Normalize::TrimAsciiWhitespace;

uint16_t Id(BrowserIdcContextField in_field) noexcept {
    return static_cast<uint16_t>(in_field);
}

// Require HTTPS, lowercase the host, remove :443, and preserve path/query.
std::optional<std::string> NormalizeIssuerUrl(std::string_view in_value) {
    const std::string_view value = TrimAscii(in_value);
    if (value.empty() || !IsBounded(value) || ContainsAsciiControl(value) ||
        value.find_first_of(kForbiddenIssuerChars) !=
            std::string_view::npos ||
        !StartsWithIgnoreCase(value, kHttpsPrefix)) {
        return std::nullopt;
    }

    const std::size_t authorityBegin = kHttpsPrefix.size();
    const std::size_t separator = value.find_first_of("/?", authorityBegin);
    const std::size_t authorityEnd =
        separator == std::string_view::npos ? value.size() : separator;
    std::string_view authority =
        value.substr(authorityBegin, authorityEnd - authorityBegin);
    if (authority.empty() ||
        authority.find_first_of(kForbiddenAuthorityChars) !=
            std::string_view::npos) {
        return std::nullopt;
    }

    std::string_view host = authority;
    const std::size_t colon = authority.find(':');
    if (colon != std::string_view::npos) {
        if (authority.substr(colon) != kHttpsDefaultPortSuffix ||
            authority.find(':', colon + 1) != std::string_view::npos) {
            return std::nullopt;
        }
        host = authority.substr(0, colon);
    }
    if (host.empty()) {
        return std::nullopt;
    }

    std::string result = std::string(kHttpsPrefix) + LowerAscii(host);
    const std::string_view pathAndQuery = value.substr(authorityEnd);
    if (pathAndQuery.empty() || pathAndQuery.front() == '?') {
        result += '/';
    }
    result.append(pathAndQuery.data(), pathAndQuery.size());
    return IsBounded(result) ? std::optional<std::string>(std::move(result))
                             : std::nullopt;
}

/** Validates and lowercases an AWS region's partition-area-number shape. */
std::optional<std::string> NormalizeRegion(std::string_view in_value) {
    // Trim the same set BuildOidcHostUrl trims, so a region that
    // authenticates cannot be silently ineligible for the cache.
    const std::string_view value = TrimAsciiWhitespace(in_value);
    if (value.empty() || !IsBounded(value) || ContainsAsciiControl(value)) {
        return std::nullopt;
    }
    const std::string region = LowerAscii(value);
    // The one shape BuildOidcHostUrl accepts, so the accepted region grammar
    // cannot drift, applied after the same trimming. Case folding there is
    // locale-dependent while this is ASCII-only, which can only make this
    // side more permissive, never less.
    // Its two-to-three letter prefix also keeps
    // the four-letter EUSC prefix ineligible until `.amazonaws.eu` endpoint
    // construction, SDK partition support, region parsing, and end-to-end
    // coverage land together.
    static const std::regex pattern{std::string(kAwsRegionPattern)};
    return std::regex_match(region, pattern)
               ? std::optional<std::string>(region)
               : std::nullopt;
}

/** Trims and validates a nonempty database name. */
std::optional<std::string> NormalizeDatabase(std::string_view in_value) {
    const std::string_view value = TrimAscii(in_value);
    if (value.empty() || !IsBounded(value) || ContainsAsciiControl(value)) {
        return std::nullopt;
    }
    return std::string(value);
}

// Preserve client display-name and scope bytes after validation.
std::optional<std::string> ExactRequired(const std::string &in_value) {
    if (in_value.empty() || !IsBounded(in_value) ||
        ContainsAsciiControl(in_value)) {
        return std::nullopt;
    }
    return in_value;
}

/** Validates, sorts, and deduplicates exact OIDC scopes. */
std::optional<std::vector<std::string>>
NormalizeScopes(const std::vector<std::string> &in_scopes) {
    if (in_scopes.empty()) {
        return std::nullopt;
    }
    std::vector<std::string> scopes;
    scopes.reserve(in_scopes.size());
    for (const std::string &scope : in_scopes) {
        const std::optional<std::string> normalized = ExactRequired(scope);
        if (!normalized) {
            return std::nullopt;
        }
        scopes.push_back(*normalized);
    }
    // Canonicalize set semantics so caller order cannot split cache identity.
    std::sort(scopes.begin(), scopes.end());
    scopes.erase(std::unique(scopes.begin(), scopes.end()), scopes.end());
    return scopes;
}

} // namespace

std::optional<std::vector<uint8_t>> BuildBrowserIdcAcquisitionContext(
    const BrowserIdcContextInputs &in_inputs) {
    // Normalize routing identity and canonicalize OIDC registration inputs.
    const std::optional<std::string> issuer =
        NormalizeIssuerUrl(in_inputs.issuerUrl);
    const std::optional<std::string> region =
        NormalizeRegion(in_inputs.idcRegion);
    const std::optional<std::string> displayName =
        ExactRequired(in_inputs.effectiveClientDisplayName);
    const std::optional<std::vector<std::string>> scopes =
        NormalizeScopes(in_inputs.scopes);
    const std::optional<std::string> host =
        NormalizeHost(in_inputs.endpointHost);
    const std::optional<std::string> database =
        NormalizeDatabase(in_inputs.database);
    if (!issuer || !region || !displayName || !scopes || !host || !database) {
        return std::nullopt;
    }

    // Encode every input that can change the IdC token or downstream session.
    ContextEncoder encoder;
    const bool ok =
        encoder.PutU16(Id(BrowserIdcContextField::Method),
                       static_cast<uint16_t>(AuthMethod::BrowserIdc)) &&
        encoder.PutString(Id(BrowserIdcContextField::IssuerUrl), *issuer) &&
        encoder.PutString(Id(BrowserIdcContextField::IdcRegion), *region) &&
        encoder.PutString(
            Id(BrowserIdcContextField::EffectiveClientDisplayName),
            *displayName) &&
        encoder.PutStringList(Id(BrowserIdcContextField::Scopes), *scopes) &&
        encoder.PutString(Id(BrowserIdcContextField::EndpointHost), *host) &&
        encoder.PutString(Id(BrowserIdcContextField::Database), *database);
    return ok ? encoder.Finish() : std::nullopt;
}

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift
