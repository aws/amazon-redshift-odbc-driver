/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _BROWSERSAMLCACHECONTEXT_H_
#define _BROWSERSAMLCACHECONTEXT_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {

/** Stable, pre-authentication inputs for one direct BrowserSAML acquisition. */
struct BrowserSamlContextInputs final {
    /** Browser identity-provider login URL. */
    std::string loginUrl;
    /** Redshift endpoint host, or empty with a configured target and region. */
    std::string endpointHost;
    /** Configured AWS region, or empty when resolution is deferred. */
    std::string region;
    /** Redshift database name. */
    std::string database;
    /** True for a serverless workgroup; false for a provisioned cluster. */
    bool isServerless = false;
    /** Workgroup or cluster identifier, matching isServerless. */
    std::string targetName;
    /** Whether endpointHost is a custom CNAME. */
    bool isCname = false;
    /**
     * Caller-selected AWS role ARN. Required: an empty value makes the
     * context ineligible, so deferring role selection until login is not
     * cacheable.
     */
    std::string preferredRole;
    /** Exact database user requested before SAML assertion processing. */
    std::string requestedDbUser;
    /** Comma-separated database groups requested before SAML processing. */
    std::string requestedDbGroups;
    /** Requested group-name lowercasing behavior. */
    bool forceLowercase = false;
    /** Requested database-user auto-creation behavior. */
    bool autoCreate = false;
    /** Requested Redshift group-federation behavior. */
    bool groupFederation = false;
    /** Exact group-filter regular expression; empty means no filter. */
    std::string dbGroupsFilter;
    /** Optional custom STS endpoint URL. */
    std::string stsEndpointUrl;
    /** Optional custom Redshift endpoint URL. */
    std::string redshiftEndpointUrl;
    /** Optional requested STS role-session duration in seconds. */
    std::optional<int64_t> requestedStsDurationSeconds;
};

/** Permanent BrowserSAML field IDs for acquisition-context format version 1. */
enum class BrowserSamlContextField : uint16_t {
    /** Authentication-method discriminator. */
    Method = 1,
    /** Normalized identity-provider login URL. */
    LoginUrl = 2,
    /** Normalized Redshift endpoint host. */
    EndpointHost = 3,
    /** Normalized AWS region. */
    Region = 4,
    /** Database name. */
    Database = 5,
    /** Provisioned or serverless target discriminator. */
    TargetKind = 6,
    /** Cluster or workgroup identifier. */
    TargetName = 7,
    /** Custom-CNAME flag. */
    IsCname = 8,
    /** Selected role ARN; required, never absent. */
    PreferredRole = 9,
    /** Requested database user. */
    RequestedDbUser = 10,
    /** Normalized requested database-group list. */
    RequestedDbGroups = 11,
    /** Group-name lowercasing flag. */
    ForceLowercase = 12,
    /** Database-user auto-creation flag. */
    AutoCreate = 13,
    /** Redshift group-federation flag. */
    GroupFederation = 14,
    /** Optional database-group filter. */
    DbGroupsFilter = 15,
    /** Optional normalized custom STS endpoint. */
    StsEndpointUrl = 16,
    /** Optional normalized custom Redshift endpoint. */
    RedshiftEndpointUrl = 17,
    /** Optional requested STS role-session duration. */
    RequestedStsDurationSeconds = 18
};

constexpr std::size_t kBrowserSamlContextFieldCount = 18;

/** Redshift resource type bound into BrowserSAML cache identity. */
enum class BrowserSamlTargetKind : uint16_t {
    /** Provisioned Redshift cluster. */
    Provisioned = 1,
    /** Redshift Serverless workgroup. */
    Serverless = 2
};

/** Builds normalized context bytes, or empty when the context is ineligible. */
std::optional<std::vector<uint8_t>>
BuildBrowserSamlAcquisitionContext(const BrowserSamlContextInputs &in_inputs);

/** Splits effective groups without changing bytes, order, duplicates, or empties. */
std::vector<std::string> SplitEffectiveDbGroups(const std::string &in_value);

/** Reconstructs the exact comma-separated effective group string. */
std::string JoinEffectiveDbGroups(
    const std::vector<std::string> &in_groups);

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift

#endif
