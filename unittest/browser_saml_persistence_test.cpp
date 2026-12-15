/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include <gtest/gtest.h>

#include "BrowserSamlCacheTestProbe.h"
#include "PersistentAuthCacheRuntime.h"

#include <string>

using namespace Redshift::IamSupport::AuthCache;

namespace {

std::string BrowserCacheScenarioName(
    const ::testing::TestParamInfo<int> &in_info) {
    switch (in_info.param) {
    case RS_BROWSER_SAML_PROBE_COLD_WARM_EXPIRY:
        return "ColdWarmExpiry";
    case RS_BROWSER_SAML_PROBE_SEPARATION_RESTORE:
        return "SeparationRestore";
    case RS_BROWSER_SAML_PROBE_FAILURES_ERRORS:
        return "FailuresErrors";
    case RS_BROWSER_SAML_PROBE_FORBIDDEN_MATERIAL:
        return "ForbiddenMaterial";
    case RS_BROWSER_SAML_PROBE_SETTINGS_PROPAGATION:
        return "SettingsPropagation";
    case RS_BROWSER_SAML_PROBE_RUNTIME_FALLBACK:
        return "RuntimeFallback";
    case RS_BROWSER_SAML_PROBE_POST_AUTH_REJECTION:
        return "PostAuthPersistenceRejection";
    case RS_BROWSER_SAML_PROBE_CONFIGURED_REGION:
        return "ConfiguredRegionContext";
    case RS_BROWSER_IDC_PROBE_COLD_WARM_EXPIRY:
        return "IdcColdWarmExpiry";
    case RS_BROWSER_IDC_PROBE_ISOLATION_RESTORE:
        return "IdcIsolationRestore";
    case RS_BROWSER_IDC_PROBE_FAILURES_ERRORS:
        return "IdcFailuresErrors";
    case RS_BROWSER_IDC_PROBE_FORBIDDEN_MATERIAL:
        return "IdcForbiddenMaterial";
    case RS_BROWSER_SAML_PROBE_REQUIRES_ROLE:
        return "PersistenceRequiresConfiguredRole";
    case RS_BROWSER_SAML_PROBE_ASSERTED_IDENTITY:
        return "AssertionSuppliedIdentityIsNotPersisted";
    case RS_BROWSER_SAML_PROBE_UNSUPPORTED_PATHS:
        return "UnsupportedCredentialPathsAreNotPersisted";
    default:
        return "Unknown";
    }
}

} // namespace

TEST(PersistentBrowserSamlActivationTest, DefaultsOffAndDisableCacheWins) {
    EXPECT_FALSE(PersistentBrowserSamlCacheActivates(
        "BrowserSAML", "", false, false));
    EXPECT_TRUE(PersistentBrowserSamlCacheActivates(
        "browsersaml", "", true, false));
    EXPECT_FALSE(PersistentBrowserSamlCacheActivates(
        "BrowserSAML", "", true, true));
}

TEST(PersistentBrowserSamlActivationTest, BypassesProfilesAndOtherPlugins) {
    EXPECT_FALSE(PersistentBrowserSamlCacheActivates(
        "BrowserSAML", "production-profile", true, false));
    EXPECT_FALSE(PersistentBrowserSamlCacheActivates(
        "BrowserAzureAD", "", true, false));
    EXPECT_FALSE(PersistentBrowserSamlCacheActivates(
        "BrowserSAML-extra", "", true, false));
}

TEST(PersistentBrowserIdcActivationTest,
     ExactPluginDefaultsOffDisableCacheWinsAndUnsupportedNativeBypasses) {
    EXPECT_FALSE(PersistentBrowserIdcCacheActivates(
        "BrowserIdcAuthPlugin", "", false, false));
    EXPECT_TRUE(PersistentBrowserIdcCacheActivates(
        "BrowserIdcAuthPlugin", "", true, false));
    EXPECT_TRUE(PersistentBrowserIdcCacheActivates(
        "browseridcauthplugin", "", true, false));
    EXPECT_FALSE(PersistentBrowserIdcCacheActivates(
        "BrowserIdcAuthPlugin", "", true, true));
    EXPECT_FALSE(PersistentBrowserIdcCacheActivates(
        "BrowserIdcAuthPlugin", "production-profile", true, false));
    EXPECT_FALSE(PersistentBrowserIdcCacheActivates(
        "IdpTokenAuthPlugin", "", true, false));
    EXPECT_FALSE(PersistentBrowserIdcCacheActivates(
        "BrowserAzureADOAuth2", "", true, false));
    EXPECT_FALSE(PersistentBrowserIdcCacheActivates(
        "BrowserIdcAuthPlugin-extra", "", true, false));
}

#ifndef _WIN32
TEST(PersistentBrowserSamlActivationTest, PlatformRuntimeIsUnavailableOffWindows) {
    EXPECT_EQ(CreatePlatformPersistentAuthCacheRuntime(), nullptr);
}
#endif

class BrowserSamlCacheProbeTest
    : public ::testing::TestWithParam<int> {};

TEST_P(BrowserSamlCacheProbeTest, ScenarioPasses) {
    char error[512] = {};
    EXPECT_EQ(RS_BrowserSamlCacheTestProbe(GetParam(), error, sizeof(error)), 0)
        << error;
}

INSTANTIATE_TEST_SUITE_P(
    CrossPlatformBrowserPersistence,
    BrowserSamlCacheProbeTest,
    ::testing::Values(
        RS_BROWSER_SAML_PROBE_COLD_WARM_EXPIRY,
        RS_BROWSER_SAML_PROBE_SEPARATION_RESTORE,
        RS_BROWSER_SAML_PROBE_FAILURES_ERRORS,
        RS_BROWSER_SAML_PROBE_FORBIDDEN_MATERIAL,
        RS_BROWSER_SAML_PROBE_SETTINGS_PROPAGATION,
        RS_BROWSER_SAML_PROBE_RUNTIME_FALLBACK,
        RS_BROWSER_SAML_PROBE_POST_AUTH_REJECTION,
        RS_BROWSER_SAML_PROBE_CONFIGURED_REGION,
        RS_BROWSER_IDC_PROBE_COLD_WARM_EXPIRY,
        RS_BROWSER_IDC_PROBE_ISOLATION_RESTORE,
        RS_BROWSER_IDC_PROBE_FAILURES_ERRORS,
        RS_BROWSER_IDC_PROBE_FORBIDDEN_MATERIAL,
        RS_BROWSER_SAML_PROBE_REQUIRES_ROLE,
        RS_BROWSER_SAML_PROBE_ASSERTED_IDENTITY,
        RS_BROWSER_SAML_PROBE_UNSUPPORTED_PATHS),
    BrowserCacheScenarioName);
