/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include <gtest/gtest.h>

#include "BrowserSamlCacheContext.h"
#include "PersistentAuthCacheCodec.h"

#include <string>
#include <vector>

using namespace Redshift::IamSupport::AuthCache;

namespace {

BrowserSamlContextInputs CompleteInputs() {
    BrowserSamlContextInputs inputs;
    inputs.loginUrl = "HTTPS://Login.Example.COM:443/saml?tenant=One";
    inputs.endpointHost =
        "Cluster.Account.US-WEST-2.Redshift.AmazonAWS.com";
    inputs.region = " US-WEST-2 ";
    inputs.database = " dev ";
    inputs.targetName = " cluster-one ";
    inputs.isCname = true;
    inputs.preferredRole =
        "arn:aws:iam::123456789012:role/Preferred";
    inputs.requestedDbUser = "Alice";
    inputs.requestedDbGroups = " GroupB,groupA,, GroupB ";
    inputs.forceLowercase = true;
    inputs.autoCreate = true;
    inputs.groupFederation = false;
    inputs.dbGroupsFilter = "^skip$";
    inputs.stsEndpointUrl = "STS.Example.COM:443";
    inputs.redshiftEndpointUrl = "https://API.Example.COM:443";
    inputs.requestedStsDurationSeconds = 3600;
    return inputs;
}

std::vector<TaggedField> Fields(const std::vector<uint8_t> &in_context) {
    EXPECT_TRUE(IsValidContext(in_context));
    std::optional<std::vector<TaggedField>> fields =
        ParseTaggedFields(in_context.data() + 2, in_context.size() - 2,
                 kMaxContextFields, kMaxContextFieldBytes);
    EXPECT_TRUE(fields.has_value());
    return fields ? *fields : std::vector<TaggedField>();
}

} // namespace

TEST(BrowserSamlCacheContextTest, CarriesStableFieldsOneThroughEighteen) {
    const std::optional<std::vector<uint8_t>> context =
        BuildBrowserSamlAcquisitionContext(CompleteInputs());
    ASSERT_TRUE(context.has_value());
    const std::vector<TaggedField> fields = Fields(*context);
    ASSERT_EQ(fields.size(), kBrowserSamlContextFieldCount);
    for (std::size_t i = 0; i < fields.size(); ++i) {
        EXPECT_EQ(fields[i].id, i + 1);
    }

    ASSERT_EQ(fields[0].size, 2U);
    EXPECT_EQ(fields[0].data[0], 0U);
    EXPECT_EQ(fields[0].data[1],
              static_cast<uint8_t>(AuthMethod::BrowserSaml));
    ASSERT_EQ(fields[17].size, 8U);
    int64_t duration = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        duration = (duration << 8) | fields[17].data[i];
    }
    EXPECT_EQ(duration, 3600);
}

TEST(BrowserSamlCacheContextTest, CanonicalizesOnlyApprovedIdentityRules) {
    BrowserSamlContextInputs canonical = CompleteInputs();
    canonical.loginUrl = "https://login.example.com/saml?tenant=One";
    canonical.endpointHost =
        "cluster.account.us-west-2.redshift.amazonaws.com";
    canonical.region = "us-west-2";
    canonical.database = "dev";
    canonical.targetName = "cluster-one";
    canonical.requestedDbGroups = "groupa,groupb";
    canonical.stsEndpointUrl = "https://sts.example.com/";
    canonical.redshiftEndpointUrl = "https://api.example.com/";

    const auto lhs = BuildBrowserSamlAcquisitionContext(CompleteInputs());
    const auto rhs = BuildBrowserSamlAcquisitionContext(canonical);
    ASSERT_TRUE(lhs.has_value());
    ASSERT_TRUE(rhs.has_value());
    EXPECT_EQ(*lhs, *rhs);

    canonical.requestedDbUser = "alice";
    const auto differentUser = BuildBrowserSamlAcquisitionContext(canonical);
    ASSERT_TRUE(differentUser.has_value());
    EXPECT_NE(*lhs, *differentUser);
}

TEST(BrowserSamlCacheContextTest,
     TargetPreferredRoleAndGroupFederationAreDistinct) {
    BrowserSamlContextInputs base = CompleteInputs();
    const auto baseline = BuildBrowserSamlAcquisitionContext(base);
    ASSERT_TRUE(baseline.has_value());

    base.targetName = "cluster-two";
    const auto target = BuildBrowserSamlAcquisitionContext(base);
    ASSERT_TRUE(target.has_value());
    EXPECT_NE(*baseline, *target);

    base = CompleteInputs();
    base.preferredRole = "arn:aws:iam::123456789012:role/Other";
    const auto role = BuildBrowserSamlAcquisitionContext(base);
    ASSERT_TRUE(role.has_value());
    EXPECT_NE(*baseline, *role);

    base = CompleteInputs();
    base.groupFederation = true;
    const auto federation = BuildBrowserSamlAcquisitionContext(base);
    ASSERT_TRUE(federation.has_value());
    EXPECT_NE(*baseline, *federation);
}


TEST(BrowserSamlCacheContextTest, EveryVariableFieldAffectsIdentity) {
    const BrowserSamlContextInputs original = CompleteInputs();
    const auto baseline = BuildBrowserSamlAcquisitionContext(original);
    ASSERT_TRUE(baseline.has_value());
    auto expectDistinct = [&baseline](BrowserSamlContextInputs inputs,
                                      const char *name) {
        const auto changed = BuildBrowserSamlAcquisitionContext(inputs);
        ASSERT_TRUE(changed.has_value()) << name;
        EXPECT_NE(*baseline, *changed) << name;
    };

    BrowserSamlContextInputs inputs = original;
    inputs.loginUrl = "https://login.example.com/other";
    expectDistinct(inputs, "loginUrl");
    inputs = original;
    inputs.endpointHost = "other.example.com";
    expectDistinct(inputs, "endpointHost");
    inputs = original;
    inputs.region.clear();
    expectDistinct(inputs, "region presence");
    inputs = original;
    inputs.database = "Dev";
    expectDistinct(inputs, "database");
    inputs = original;
    inputs.isServerless = true;
    expectDistinct(inputs, "target kind");
    inputs = original;
    inputs.targetName = "cluster-two";
    expectDistinct(inputs, "target name");
    inputs = original;
    inputs.isCname = false;
    expectDistinct(inputs, "isCname");
    inputs = original;
    inputs.preferredRole =
        "arn:aws:iam::123456789012:role/Other";
    expectDistinct(inputs, "preferredRole");
    inputs = original;
    inputs.requestedDbUser = "alice";
    expectDistinct(inputs, "requestedDbUser");
    inputs = original;
    inputs.requestedDbGroups = "groupC";
    expectDistinct(inputs, "requestedDbGroups");
    inputs = original;
    inputs.forceLowercase = false;
    expectDistinct(inputs, "forceLowercase");
    inputs = original;
    inputs.autoCreate = false;
    expectDistinct(inputs, "autoCreate");
    inputs = original;
    inputs.groupFederation = true;
    expectDistinct(inputs, "groupFederation");
    inputs = original;
    inputs.dbGroupsFilter = "^other$";
    expectDistinct(inputs, "dbGroupsFilter");
    inputs = original;
    inputs.stsEndpointUrl = "https://other-sts.example.com";
    expectDistinct(inputs, "stsEndpointUrl");
    inputs = original;
    inputs.redshiftEndpointUrl = "https://other.example.com";
    expectDistinct(inputs, "redshiftEndpointUrl");
    inputs = original;
    inputs.requestedStsDurationSeconds = 900;
    expectDistinct(inputs, "requestedStsDurationSeconds");
}

TEST(BrowserSamlCacheContextTest,
     CanonicalizesDefaultPortsAndPreservesNondefaultHttpsPort) {
    BrowserSamlContextInputs explicitHttpDefault = CompleteInputs();
    explicitHttpDefault.loginUrl = "HTTP://Login.Example.COM:80/saml";
    BrowserSamlContextInputs implicitHttpDefault = explicitHttpDefault;
    implicitHttpDefault.loginUrl = "http://login.example.com/saml";

    const auto explicitHttpContext =
        BuildBrowserSamlAcquisitionContext(explicitHttpDefault);
    const auto implicitHttpContext =
        BuildBrowserSamlAcquisitionContext(implicitHttpDefault);
    ASSERT_TRUE(explicitHttpContext.has_value());
    ASSERT_TRUE(implicitHttpContext.has_value());
    EXPECT_EQ(*explicitHttpContext, *implicitHttpContext);

    BrowserSamlContextInputs explicitHttpsDefault = CompleteInputs();
    explicitHttpsDefault.loginUrl =
        "https://login.example.com:443/saml";
    BrowserSamlContextInputs nondefaultHttps = explicitHttpsDefault;
    nondefaultHttps.loginUrl = "https://login.example.com:8443/saml";
    const auto explicitHttpsContext =
        BuildBrowserSamlAcquisitionContext(explicitHttpsDefault);
    const auto nondefaultHttpsContext =
        BuildBrowserSamlAcquisitionContext(nondefaultHttps);
    ASSERT_TRUE(explicitHttpsContext.has_value());
    ASSERT_TRUE(nondefaultHttpsContext.has_value());
    EXPECT_NE(*explicitHttpsContext, *nondefaultHttpsContext);
}

TEST(BrowserSamlCacheContextTest,
     RejectsFragmentsControlBytesAndOverlongUrls) {
    BrowserSamlContextInputs inputs = CompleteInputs();
    inputs.loginUrl = "https://login.example.com/saml#fragment";
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.loginUrl = "https://login.example.com/saml\n";
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.loginUrl = "https://login.example.com/" +
                      std::string(kMaxContextFieldBytes, 'a');
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());
}

TEST(BrowserSamlCacheContextTest,
     PreservesRequestedGroupCaseWhenLowercasingIsDisabled) {
    BrowserSamlContextInputs upper = CompleteInputs();
    upper.forceLowercase = false;
    upper.requestedDbGroups = "GroupA";
    BrowserSamlContextInputs lower = upper;
    lower.requestedDbGroups = "groupa";

    const auto upperContext = BuildBrowserSamlAcquisitionContext(upper);
    const auto lowerContext = BuildBrowserSamlAcquisitionContext(lower);
    ASSERT_TRUE(upperContext.has_value());
    ASSERT_TRUE(lowerContext.has_value());
    EXPECT_NE(*upperContext, *lowerContext);
}

TEST(BrowserSamlCacheContextTest,
     SupportsHostlessConnectionsWithStableTargetAndRegion) {
    BrowserSamlContextInputs inputs = CompleteInputs();
    inputs.endpointHost.clear();
    inputs.isCname = false;
    EXPECT_TRUE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs.region.clear();
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.endpointHost.clear();
    inputs.targetName.clear();
    inputs.isCname = false;
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.endpointHost.clear();
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());
}

TEST(BrowserSamlCacheContextTest, RejectsAmbiguousOrIncompleteIdentity) {
    BrowserSamlContextInputs inputs = CompleteInputs();
    inputs.loginUrl.clear();
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.endpointHost = "host.example.com/path";
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.database = " \t ";
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.preferredRole =
        " arn:aws:iam::123456789012:role/Preferred ";
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.stsEndpointUrl = "https://user@sts.example.com";
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.loginUrl = "https://login.example.com:65535/saml";
    EXPECT_TRUE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs.loginUrl = "https://login.example.com:65536/saml";
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs.loginUrl = "https://login.example.com:100000/saml";
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());

    inputs = CompleteInputs();
    inputs.requestedDbGroups = ", ,\t,";
    EXPECT_FALSE(BuildBrowserSamlAcquisitionContext(inputs).has_value());
}

TEST(BrowserSamlCacheContextTest, EffectiveGroupsRoundTripByteExactly) {
    const std::vector<std::string> values = {
        "", "one", " one ", "one,,two", ",leading", "trailing,",
        "a,\tb ,a"};
    for (const std::string &value : values) {
        EXPECT_EQ(JoinEffectiveDbGroups(SplitEffectiveDbGroups(value)), value)
            << value;
    }
}
