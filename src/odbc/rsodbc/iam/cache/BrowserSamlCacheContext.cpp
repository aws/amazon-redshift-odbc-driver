/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include "BrowserSamlCacheContext.h"

#include "AuthCacheNormalize.h"

#include "PersistentAuthCache.h"
#include "PersistentAuthCacheCodec.h"

#include <algorithm>
#include <limits>
#include <string_view>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {
namespace {

constexpr std::size_t kMaxPortTextLength = 5;
constexpr std::string_view kHttpsPrefix = "https://";
constexpr std::string_view kHttpPrefix = "http://";
constexpr uint16_t kHttpsDefaultPort = 443;
constexpr uint16_t kHttpDefaultPort = 80;
constexpr std::string_view kArnPrefix = "arn:";
constexpr std::size_t kArnSeparatorsBeforeResource = 5;

uint16_t Id(BrowserSamlContextField in_field) noexcept {
    return static_cast<uint16_t>(in_field);
}

// Shared with every other acquisition-context normalizer.
using Normalize::ContainsAsciiControl;
using Normalize::IsBounded;
using Normalize::LowerAscii;
using Normalize::NormalizeHost;
using Normalize::StartsWithIgnoreCase;
using Normalize::TrimAscii;

/** Trims, validates, and lowercases one AWS region. */
std::optional<std::string> NormalizeRegion(std::string_view in_value) {
    const std::string_view value = TrimAscii(in_value);
    if (value.empty() || !IsBounded(value) || ContainsAsciiControl(value)) {
        return std::nullopt;
    }
    return LowerAscii(value);
}

// User information and IPv6 literals are intentionally unsupported here.
bool ParseAuthority(std::string_view in_authority,
                    std::string_view &out_host, uint16_t &out_port,
                    bool &out_hasPort) noexcept {
    out_host = std::string_view();
    out_port = 0;
    out_hasPort = false;
    if (in_authority.empty() ||
        in_authority.find_first_of("@[]") != std::string_view::npos) {
        return false;
    }

    std::string_view host = in_authority;
    std::string_view portText;
    const std::size_t colon = in_authority.find(':');
    if (colon != std::string_view::npos) {
        host = in_authority.substr(0, colon);
        portText = in_authority.substr(colon + 1);
        if (portText.empty()) {
            return false;
        }
    }
    if (host.empty() || host.find(':') != std::string_view::npos) {
        return false;
    }

    if (!portText.empty()) {
        if (portText.size() > kMaxPortTextLength ||
            portText.find_first_not_of("0123456789") !=
                std::string_view::npos) {
            return false;
        }
        unsigned long value = 0;
        for (char digit : portText) {
            value = value * 10 + static_cast<unsigned long>(digit - '0');
        }
        if (value == 0 ||
            value > (std::numeric_limits<uint16_t>::max)()) {
            return false;
        }
        out_port = static_cast<uint16_t>(value);
        out_hasPort = true;
    }
    out_host = host;
    return true;
}

// Canonicalize scheme, host, default port, and an omitted root path.
std::optional<std::string> NormalizeUrl(std::string_view in_value) {
    const std::string_view value = TrimAscii(in_value);
    if (value.empty() || !IsBounded(value) || ContainsAsciiControl(value) ||
        value.find_first_of("# ") != std::string_view::npos) {
        return std::nullopt;
    }

    const bool https = StartsWithIgnoreCase(value, kHttpsPrefix);
    const bool http = !https && StartsWithIgnoreCase(value, kHttpPrefix);
    if (!https && !http) {
        return std::nullopt;
    }

    const std::size_t authorityBegin =
        https ? kHttpsPrefix.size() : kHttpPrefix.size();
    const std::size_t separator = value.find_first_of("/?", authorityBegin);
    const std::size_t authorityEnd =
        separator == std::string_view::npos ? value.size() : separator;
    const std::string_view authority =
        value.substr(authorityBegin, authorityEnd - authorityBegin);

    std::string_view host;
    uint16_t port = 0;
    bool hasPort = false;
    if (!ParseAuthority(authority, host, port, hasPort)) {
        return std::nullopt;
    }

    const uint16_t defaultPort =
        https ? kHttpsDefaultPort : kHttpDefaultPort;
    std::string result(https ? kHttpsPrefix : kHttpPrefix);
    result += LowerAscii(host);
    if (hasPort && port != defaultPort) {
        result += ':';
        result += std::to_string(port);
    }
    const std::string_view pathAndQuery = value.substr(authorityEnd);
    if (pathAndQuery.empty() || pathAndQuery.front() == '?') {
        result += '/';
    }
    result.append(pathAndQuery.data(), pathAndQuery.size());
    return IsBounded(result) ? std::optional<std::string>(std::move(result))
                             : std::nullopt;
}

// Empty means absent; malformed nonempty input sets out_rejected.
std::optional<std::string>
NormalizeEndpoint(const std::string &in_value, bool &out_rejected) {
    out_rejected = false;
    const std::string_view value = TrimAscii(in_value);
    if (value.empty()) {
        return std::nullopt;
    }
    std::optional<std::string> result =
        value.find("://") == std::string_view::npos
            ? NormalizeUrl(std::string(kHttpsPrefix) + std::string(value))
            : NormalizeUrl(value);
    out_rejected = !result.has_value();
    return result;
}

/**
 * Copies exact bytes after enforcing the field-size bound. Requested DbUser
 * and DbGroupsFilter remain untrimmed because downstream treats whitespace in
 * those connection values as significant; trimming would alias distinct flows.
 */
std::optional<std::string> NormalizeIdentifier(std::string_view in_value) {
    if (!IsBounded(in_value)) {
        return std::nullopt;
    }
    return std::string(in_value);
}

// Preserve ARN bytes exactly so distinct role selections cannot alias.
std::optional<std::string> NormalizeArnExact(const std::string &in_value) {
    const std::string_view trimmed = TrimAscii(in_value);
    if (trimmed.empty() || trimmed != in_value || !IsBounded(trimmed) ||
        ContainsAsciiControl(trimmed) ||
        !StartsWithIgnoreCase(trimmed, kArnPrefix)) {
        return std::nullopt;
    }
    std::size_t colons = 0;
    std::size_t resourceBegin = std::string_view::npos;
    for (std::size_t i = 0;
         i < trimmed.size() && colons < kArnSeparatorsBeforeResource; ++i) {
        if (trimmed[i] == ':') {
            ++colons;
            if (colons == kArnSeparatorsBeforeResource) {
                resourceBegin = i + 1;
            }
        }
    }
    if (colons < kArnSeparatorsBeforeResource ||
        resourceBegin >= trimmed.size()) {
        return std::nullopt;
    }
    const std::size_t partitionEnd =
        trimmed.find(':', kArnPrefix.size());
    const std::size_t serviceEnd = trimmed.find(':', partitionEnd + 1);
    if (partitionEnd == kArnPrefix.size() ||
        serviceEnd == partitionEnd + 1) {
        return std::nullopt;
    }
    return std::string(trimmed);
}

/** Visits every comma-delimited database-group segment exactly once. */
template <typename Visitor>
void ForEachDbGroupSegment(std::string_view in_value, Visitor in_visit) {
    std::size_t start = 0;
    while (start <= in_value.size()) {
        const std::size_t comma = in_value.find(',', start);
        const std::size_t end =
            comma == std::string_view::npos ? in_value.size() : comma;
        in_visit(in_value.substr(start, end - start));
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
}

std::vector<std::string>
SplitBrowserSamlContextDbGroups(const std::string &in_value) {
    std::vector<std::string> groups;
    ForEachDbGroupSegment(in_value, [&groups](std::string_view in_group) {
        const std::string_view group = TrimAscii(in_group);
        if (!group.empty()) {
            groups.emplace_back(group);
        }
    });
    return groups;
}

bool PutOptional(ContextEncoder &io_encoder,
                 BrowserSamlContextField in_field,
                 const std::optional<std::string> &in_value) noexcept {
    return in_value ? io_encoder.PutString(Id(in_field), *in_value)
                    : io_encoder.PutAbsent(Id(in_field));
}

} // namespace

std::vector<std::string>
SplitEffectiveDbGroups(const std::string &in_value) {
    std::vector<std::string> groups;
    if (in_value.empty()) {
        return groups;
    }
    ForEachDbGroupSegment(in_value, [&groups](std::string_view in_group) {
        groups.emplace_back(in_group);
    });
    return groups;
}

std::string
JoinEffectiveDbGroups(const std::vector<std::string> &in_groups) {
    std::string result;
    for (std::size_t i = 0; i < in_groups.size(); ++i) {
        if (i != 0) {
            result += ',';
        }
        result += in_groups[i];
    }
    return result;
}

std::optional<std::vector<uint8_t>> BuildBrowserSamlAcquisitionContext(
    const BrowserSamlContextInputs &in_inputs) {
    // Normalize the login and database identity first. A direct cluster or
    // workgroup target can identify the endpoint without a host.
    const std::optional<std::string> loginUrl =
        NormalizeUrl(in_inputs.loginUrl);
    std::optional<std::string> host;
    if (!TrimAscii(in_inputs.endpointHost).empty()) {
        host = NormalizeHost(in_inputs.endpointHost);
        if (!host) {
            return std::nullopt;
        }
    }
    const std::string_view trimmedDatabase = TrimAscii(in_inputs.database);
    if (!loginUrl || trimmedDatabase.empty()) {
        return std::nullopt;
    }
    const std::optional<std::string> database =
        NormalizeIdentifier(trimmedDatabase);
    if (!database) {
        return std::nullopt;
    }

    // Normalize optional routing and role selectors without aliasing absence.
    std::optional<std::string> region;
    if (!TrimAscii(in_inputs.region).empty()) {
        region = NormalizeRegion(in_inputs.region);
        if (!region) {
            return std::nullopt;
        }
    }

    std::optional<std::string> targetName;
    const std::string_view trimmedTarget = TrimAscii(in_inputs.targetName);
    if (!trimmedTarget.empty()) {
        targetName = NormalizeIdentifier(trimmedTarget);
        if (!targetName) {
            return std::nullopt;
        }
    }

    if (!host && (!targetName || !region || in_inputs.isCname)) {
        return std::nullopt;
    }

    // Required. Without a configured role the role is chosen from the
    // assertion after sign-in, so it cannot be bound to this context.
    // NormalizeArnExact rejects an empty or whitespace-only value, so it is
    // the single rejection site for this field.
    const std::optional<std::string> preferredRole =
        NormalizeArnExact(in_inputs.preferredRole);
    if (!preferredRole) {
        return std::nullopt;
    }

    std::optional<std::string> requestedDbUser;
    if (!in_inputs.requestedDbUser.empty()) {
        requestedDbUser = NormalizeIdentifier(in_inputs.requestedDbUser);
        if (!requestedDbUser) {
            return std::nullopt;
        }
    }

    std::vector<std::string> requestedGroups =
        SplitBrowserSamlContextDbGroups(in_inputs.requestedDbGroups);
    if (!in_inputs.requestedDbGroups.empty() && requestedGroups.empty()) {
        // Presence changes SAML precedence even when every comma-separated
        // element is empty, so it must not alias an absent request.
        return std::nullopt;
    }

    // Canonicalize caller-requested groups for stable cache identity.
    for (std::string &group : requestedGroups) {
        if (!IsBounded(group)) {
            return std::nullopt;
        }
        if (in_inputs.forceLowercase) {
            group = LowerAscii(group);
        }
    }
    std::sort(requestedGroups.begin(), requestedGroups.end());
    requestedGroups.erase(
        std::unique(requestedGroups.begin(), requestedGroups.end()),
        requestedGroups.end());

    std::optional<std::string> groupsFilter;
    if (!in_inputs.dbGroupsFilter.empty()) {
        groupsFilter = NormalizeIdentifier(in_inputs.dbGroupsFilter);
        if (!groupsFilter) {
            return std::nullopt;
        }
    }

    bool rejected = false;
    const std::optional<std::string> stsEndpoint =
        NormalizeEndpoint(in_inputs.stsEndpointUrl, rejected);
    if (rejected) {
        return std::nullopt;
    }
    const std::optional<std::string> redshiftEndpoint =
        NormalizeEndpoint(in_inputs.redshiftEndpointUrl, rejected);
    if (rejected) {
        return std::nullopt;
    }

    std::optional<int64_t> duration;
    if (in_inputs.requestedStsDurationSeconds &&
        *in_inputs.requestedStsDurationSeconds > 0) {
        duration = in_inputs.requestedStsDurationSeconds;
    }

    // Encode every behavior-affecting pre-authentication input exactly once.
    ContextEncoder encoder;
    const bool ok =
        encoder.PutU16(Id(BrowserSamlContextField::Method),
                       static_cast<uint16_t>(AuthMethod::BrowserSaml)) &&
        encoder.PutString(Id(BrowserSamlContextField::LoginUrl), *loginUrl) &&
        PutOptional(encoder, BrowserSamlContextField::EndpointHost, host) &&
        PutOptional(encoder, BrowserSamlContextField::Region, region) &&
        encoder.PutString(Id(BrowserSamlContextField::Database), *database) &&
        encoder.PutU16(
            Id(BrowserSamlContextField::TargetKind),
            static_cast<uint16_t>(
                in_inputs.isServerless ? BrowserSamlTargetKind::Serverless
                                       : BrowserSamlTargetKind::Provisioned)) &&
        PutOptional(encoder, BrowserSamlContextField::TargetName, targetName) &&
        encoder.PutBool(Id(BrowserSamlContextField::IsCname),
                        in_inputs.isCname) &&
        PutOptional(encoder, BrowserSamlContextField::PreferredRole,
                    preferredRole) &&
        PutOptional(encoder, BrowserSamlContextField::RequestedDbUser,
                    requestedDbUser) &&
        encoder.PutStringList(Id(BrowserSamlContextField::RequestedDbGroups),
                              requestedGroups) &&
        encoder.PutBool(Id(BrowserSamlContextField::ForceLowercase),
                        in_inputs.forceLowercase) &&
        encoder.PutBool(Id(BrowserSamlContextField::AutoCreate),
                        in_inputs.autoCreate) &&
        encoder.PutBool(Id(BrowserSamlContextField::GroupFederation),
                        in_inputs.groupFederation) &&
        PutOptional(encoder, BrowserSamlContextField::DbGroupsFilter,
                    groupsFilter) &&
        PutOptional(encoder, BrowserSamlContextField::StsEndpointUrl,
                    stsEndpoint) &&
        PutOptional(encoder, BrowserSamlContextField::RedshiftEndpointUrl,
                    redshiftEndpoint) &&
        (duration ? encoder.PutI64(
                        Id(BrowserSamlContextField::RequestedStsDurationSeconds),
                        *duration)
                  : encoder.PutAbsent(Id(
                        BrowserSamlContextField::RequestedStsDurationSeconds)));
    return ok ? encoder.Finish() : std::nullopt;
}

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift
