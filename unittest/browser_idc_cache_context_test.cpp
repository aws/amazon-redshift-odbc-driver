/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include <gtest/gtest.h>

#include "BrowserIdcCacheContext.h"
#include "PersistentAuthCacheCodec.h"

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

using namespace Redshift::IamSupport::AuthCache;

namespace {

BrowserIdcContextInputs CompleteInputs() {
    BrowserIdcContextInputs inputs;
    inputs.issuerUrl =
        "https://identitycenter.amazonaws.com/ssoins-1234567890abcdef";
    inputs.idcRegion = "us-east-1";
    inputs.effectiveClientDisplayName = "Amazon Redshift ODBC driver";
    inputs.scopes = {"redshift:connect"};
    inputs.endpointHost =
        "Cluster.Account.US-EAST-1.Redshift.AmazonAWS.com";
    inputs.database = "dev";
    return inputs;
}

std::vector<TaggedField> Fields(const std::vector<uint8_t> &in_context) {
    EXPECT_TRUE(IsValidContext(in_context));
    if (in_context.size() < 2) {
        return {};
    }
    const std::optional<std::vector<TaggedField>> fields =
        ParseTaggedFields(in_context.data() + 2, in_context.size() - 2,
                 kMaxContextFields, kMaxContextFieldBytes);
    EXPECT_TRUE(fields.has_value());
    return fields.value_or(std::vector<TaggedField>());
}

std::string Text(const TaggedField &in_field) {
    return std::string(reinterpret_cast<const char *>(in_field.data),
                       in_field.size);
}

Digest Fingerprint(const BrowserIdcContextInputs &in_inputs) {
    const std::optional<std::vector<uint8_t>> context =
        BuildBrowserIdcAcquisitionContext(in_inputs);
    EXPECT_TRUE(context.has_value());
    if (!context) {
        return {};
    }
    const std::optional<Digest> fingerprint = ContextFingerprint(*context);
    EXPECT_TRUE(fingerprint.has_value());
    return fingerprint.value_or(Digest{});
}

} // namespace

TEST(BrowserIdcCacheContextTest, CarriesExactlySevenApprovedFields) {
    const std::optional<std::vector<uint8_t>> context =
        BuildBrowserIdcAcquisitionContext(CompleteInputs());
    ASSERT_TRUE(context.has_value());
    const std::vector<TaggedField> fields = Fields(*context);
    ASSERT_EQ(fields.size(), 7U);
    for (std::size_t index = 0; index < fields.size(); ++index) {
        EXPECT_EQ(fields[index].id, index + 1);
        EXPECT_EQ(fields[index].flags, 0);
    }
    ASSERT_EQ(fields[0].size, 2U);
    EXPECT_EQ(fields[0].data[0], 0);
    EXPECT_EQ(fields[0].data[1],
              static_cast<uint8_t>(AuthMethod::BrowserIdc));
    EXPECT_EQ(Text(fields[1]),
              "https://identitycenter.amazonaws.com/"
              "ssoins-1234567890abcdef");
    EXPECT_EQ(Text(fields[2]), "us-east-1");
    EXPECT_EQ(Text(fields[3]), "Amazon Redshift ODBC driver");
    const std::optional<std::vector<std::string>> scopes =
        ParseStringList(fields[4].data, fields[4].size,
                        kMaxContextFields, kMaxContextFieldBytes);
    ASSERT_TRUE(scopes.has_value());
    EXPECT_EQ(*scopes, std::vector<std::string>({"redshift:connect"}));
    EXPECT_EQ(Text(fields[5]),
              "cluster.account.us-east-1.redshift.amazonaws.com");
    EXPECT_EQ(Text(fields[6]), "dev");
}

TEST(BrowserIdcCacheContextTest, EveryApprovedInputSeparatesEntries) {
    struct Case final {
        const char *name;
        std::function<void(BrowserIdcContextInputs &)> mutate;
    };
    const Case cases[] = {
        {"issuer", [](auto &io) {
             io.issuerUrl =
                 "https://identitycenter.amazonaws.com/ssoins-other";
         }},
        {"region", [](auto &io) { io.idcRegion = "us-west-2"; }},
        {"display name", [](auto &io) {
             io.effectiveClientDisplayName = "Other client";
         }},
        {"scope", [](auto &io) { io.scopes = {"other:scope"}; }},
        {"host", [](auto &io) { io.endpointHost = "other.example.com"; }},
        {"database", [](auto &io) { io.database = "prod"; }},
    };

    const Digest baseline = Fingerprint(CompleteInputs());
    for (const Case &testCase : cases) {
        BrowserIdcContextInputs inputs = CompleteInputs();
        testCase.mutate(inputs);
        EXPECT_NE(Fingerprint(inputs), baseline) << testCase.name;
    }
}

TEST(BrowserIdcCacheContextTest,
     StableIssuerRegionHostDatabaseAndScopeNormalizationConverges) {
    BrowserIdcContextInputs equivalent = CompleteInputs();
    equivalent.issuerUrl =
        " HTTPS://IDENTITYCENTER.AMAZONAWS.COM:443/"
        "ssoins-1234567890abcdef\t";
    equivalent.idcRegion = " US-EAST-1 ";
    equivalent.endpointHost =
        " cluster.account.us-east-1.redshift.amazonaws.com\t";
    equivalent.database = "\tdev ";
    equivalent.scopes = {"redshift:connect", "redshift:connect"};
    EXPECT_EQ(Fingerprint(equivalent), Fingerprint(CompleteInputs()));

    // A trailing line ending is trimmed by the acquisition path before it
    // builds the OIDC endpoint, so it must not split cache identity either.
    equivalent = CompleteInputs();
    equivalent.idcRegion = "us-east-1\r\n";
    EXPECT_EQ(Fingerprint(equivalent), Fingerprint(CompleteInputs()));
    equivalent = CompleteInputs();
    equivalent.idcRegion = "\tus-east-1 \n";
    EXPECT_EQ(Fingerprint(equivalent), Fingerprint(CompleteInputs()));

    equivalent = CompleteInputs();
    equivalent.effectiveClientDisplayName =
        "Amazon Redshift ODBC driver ";
    EXPECT_NE(Fingerprint(equivalent), Fingerprint(CompleteInputs()));
    equivalent = CompleteInputs();
    equivalent.scopes = {"Redshift:connect"};
    EXPECT_NE(Fingerprint(equivalent), Fingerprint(CompleteInputs()));
}

TEST(BrowserIdcCacheContextTest, ScopeSetOrderDoesNotChangeIdentity) {
    BrowserIdcContextInputs first = CompleteInputs();
    first.scopes = {"scope:b", "redshift:connect", "scope:a"};
    BrowserIdcContextInputs second = CompleteInputs();
    second.scopes = {"scope:a", "scope:b", "redshift:connect"};
    EXPECT_EQ(Fingerprint(first), Fingerprint(second));
}

TEST(BrowserIdcCacheContextTest, EncodedContextBytesAreFrozenForFormatV1) {
    // Pins the wire form, not just the field set. A reordered field, a changed
    // tag or a different encoding would alter every derived entry name and
    // orphan entries already stored on customers' machines, which the
    // "acquisition-context format version 1" contract forbids without a
    // version bump. Update these bytes only alongside that bump.
    const std::optional<std::vector<uint8_t>> context =
        BuildBrowserIdcAcquisitionContext(CompleteInputs());
    ASSERT_TRUE(context.has_value());

    std::string hex;
    hex.reserve(context->size() * 2);
    for (uint8_t byte : *context) {
        static const char *digits = "0123456789abcdef";
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 0x0F]);
    }

    // Layout is version(2) count(2) then, per field, id(2) flags(1)
    // length(4) value.
    const std::string expected =
        "0001"                                  // context format version 1
        "0007"                                  // seven fields
        // field 1: method = BrowserIdc(4)
        "00010000000002"
        "0004"
        // field 2: issuer URL
        "0002000000003c"
        "68747470733a2f2f6964656e7469747963656e7465722e616d617a6f6e617773"
        "2e636f6d2f73736f696e732d31323334353637383930616263646566"
        // field 3: Identity Center region
        "00030000000009"
        "75732d656173742d31"
        // field 4: effective client display name
        "0004000000001b"
        "416d617a6f6e205265647368696674204f44424320647269766572"
        // field 5: scopes: count, length, value
        "00050000000016"
        "00010000001072656473686966743a636f6e6e656374"
        // field 6: endpoint host
        "00060000000030"
        "636c75737465722e6163636f756e742e75732d656173742d312e726564736869"
        "66742e616d617a6f6e6177732e636f6d"
        // field 7: database
        "00070000000003"
        "646576";

    EXPECT_EQ(hex, expected)
        << "encoded BrowserIdc context changed; actual: " << hex;
}

TEST(BrowserIdcCacheContextTest, AcceptsEveryPartitionRegionShape) {
    // Each accepted region must stay eligible and remain its own identity.
    const char *const regions[] = {"us-east-1",      "us-west-2",
                                   "ap-southeast-2", "cn-north-1",
                                   "us-gov-east-1",  "il-central-1"};
    std::vector<Digest> fingerprints;
    for (const char *region : regions) {
        BrowserIdcContextInputs inputs = CompleteInputs();
        inputs.idcRegion = region;
        ASSERT_TRUE(BuildBrowserIdcAcquisitionContext(inputs)) << region;
        fingerprints.push_back(Fingerprint(inputs));
    }
    std::sort(fingerprints.begin(), fingerprints.end());
    EXPECT_EQ(std::unique(fingerprints.begin(), fingerprints.end()),
              fingerprints.end());
}

TEST(BrowserIdcCacheContextTest, AcceptsIssuerUrlsWithoutDefaultPortOrPath) {
    // Equivalent authority spellings converge; distinct ones stay separate.
    BrowserIdcContextInputs noPath = CompleteInputs();
    noPath.issuerUrl = "https://identitycenter.amazonaws.com";
    ASSERT_TRUE(BuildBrowserIdcAcquisitionContext(noPath));
    BrowserIdcContextInputs rootPath = CompleteInputs();
    rootPath.issuerUrl = "https://IdentityCenter.AmazonAWS.com:443/";
    EXPECT_EQ(Fingerprint(noPath), Fingerprint(rootPath));

    BrowserIdcContextInputs query = CompleteInputs();
    query.issuerUrl = "https://identitycenter.amazonaws.com?tenant=one";
    ASSERT_TRUE(BuildBrowserIdcAcquisitionContext(query));
    EXPECT_NE(Fingerprint(query), Fingerprint(noPath));
}

TEST(BrowserIdcCacheContextTest, RejectsMissingMalformedOrOversizedValues) {
    struct Case final {
        const char *name;
        std::function<void(BrowserIdcContextInputs &)> mutate;
    };
    const Case cases[] = {
        {"issuer missing", [](auto &io) { io.issuerUrl.clear(); }},
        {"issuer insecure", [](auto &io) {
             io.issuerUrl = "http://identitycenter.example/start";
         }},
        {"issuer userinfo", [](auto &io) {
             io.issuerUrl = "https://user@identitycenter.example/start";
         }},
        {"region missing", [](auto &io) { io.idcRegion.clear(); }},
        {"region malformed", [](auto &io) { io.idcRegion = "us--east-1"; }},
        {"region unsupported prefix", [](auto &io) {
             io.idcRegion = "eusc-de-east-1";
         }},
        {"region empty segment before suffix", [](auto &io) {
             io.idcRegion = "us-east--1";
         }},
        {"region embedded control", [](auto &io) {
             io.idcRegion = "us-\neast-1";
         }},
        {"display missing", [](auto &io) {
             io.effectiveClientDisplayName.clear();
         }},
        {"scope missing", [](auto &io) { io.scopes.clear(); }},
        {"scope empty", [](auto &io) { io.scopes = {""}; }},
        {"host missing", [](auto &io) { io.endpointHost.clear(); }},
        {"host path", [](auto &io) { io.endpointHost = "host.example/a"; }},
        {"database missing", [](auto &io) { io.database = " \t"; }},
        {"oversized display", [](auto &io) {
             io.effectiveClientDisplayName.assign(
                 kMaxContextFieldBytes + 1, 'd');
         }},
    };
    for (const Case &testCase : cases) {
        BrowserIdcContextInputs inputs = CompleteInputs();
        testCase.mutate(inputs);
        EXPECT_FALSE(BuildBrowserIdcAcquisitionContext(inputs))
            << testCase.name;
    }
}

TEST(BrowserIdcCacheContextTest, MethodSeparatesEntryNamesFromOtherPlugins) {
    const std::optional<std::vector<uint8_t>> context =
        BuildBrowserIdcAcquisitionContext(CompleteInputs());
    ASSERT_TRUE(context.has_value());
    SecretBytes salt(kSaltLength);
    std::fill(salt.Data(), salt.Data() + salt.Size(), 0x5A);
    const std::optional<EntryName> idc =
        DeriveEntryName(salt, AuthMethod::BrowserIdc, *context);
    const std::optional<EntryName> oauth = DeriveEntryName(
        salt, AuthMethod::BrowserAzureAdOAuth2, *context);
    ASSERT_TRUE(idc.has_value());
    ASSERT_TRUE(oauth.has_value());
    EXPECT_NE(idc->digest, oauth->digest);
}
