/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _BROWSERIDCCACHECONTEXT_H_
#define _BROWSERIDCCACHECONTEXT_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {

/**
 * The only accepted AWS region shape, shared by cache-identity normalization
 * and OIDC endpoint construction so the two cannot drift.
 */
constexpr std::string_view kAwsRegionPattern = "^[a-z]{2,3}(-[a-z]+)+-[0-9]+$";

/** Stable inputs for one direct BrowserIdcAuthPlugin token acquisition. */
struct BrowserIdcContextInputs final {
    /** IAM Identity Center start or issuer URL. */
    std::string issuerUrl;
    /** AWS region hosting the IAM Identity Center instance. */
    std::string idcRegion;
    /** Effective OIDC client display name, preserved byte-exact. */
    std::string effectiveClientDisplayName;
    /** Exact OIDC scopes; order and duplicates do not affect identity. */
    std::vector<std::string> scopes;
    /** Redshift endpoint host used by this connection. */
    std::string endpointHost;
    /** Redshift database name. */
    std::string database;
};

/** Permanent BrowserIdc fields for acquisition-context format version 1. */
enum class BrowserIdcContextField : uint16_t {
    /** Authentication-method discriminator. */
    Method = 1,
    /** Normalized IAM Identity Center issuer URL. */
    IssuerUrl = 2,
    /** Normalized IAM Identity Center region. */
    IdcRegion = 3,
    /** Effective OIDC registered-client display name. */
    EffectiveClientDisplayName = 4,
    /** Sorted and deduplicated requested OIDC scopes. */
    Scopes = 5,
    /** Normalized Redshift endpoint host. */
    EndpointHost = 6,
    /** Database name. */
    Database = 7
};

/** Builds normalized context bytes, or empty when the context is ineligible. */
std::optional<std::vector<uint8_t>> BuildBrowserIdcAcquisitionContext(
    const BrowserIdcContextInputs &in_inputs);

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift

#endif
