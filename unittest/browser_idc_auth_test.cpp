#include "common.h"
#include "iam/plugins/BrowserIdcAuthPlugin.h"
#include "iam/plugins/RegisterClientCacheKey.h"
#include "iam/core/IAMUtils.h"
#include "iam/core/IAMConfiguration.h"
#include "iam/RsErrorException.h"


using namespace Redshift::IamSupport;

// Simple test class that doesn't access private methods
class BrowserIdcAuthPluginTest {
public:
    static std::string TestRegionValidation(const std::string& region) {
        IAMConfiguration config;
        std::map<rs_string, rs_string> argsMap;
        
        BrowserIdcAuthPlugin plugin(config, argsMap);
        
        // Call BuildOidcHostUrl which validates the region
        return plugin.BuildOidcHostUrl(region);
    }
};

// Test valid regions - verify correct OIDC host URLs
TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_valid_us_region) {
    IAMConfiguration config;
    std::map<rs_string, rs_string> argsMap;
    BrowserIdcAuthPlugin plugin(config, argsMap);

    rs_string result = plugin.BuildOidcHostUrl("us-east-1");
    EXPECT_EQ(result, "oidc.us-east-1.amazonaws.com");
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_valid_china_region) {
    IAMConfiguration config;
    std::map<rs_string, rs_string> argsMap;
    BrowserIdcAuthPlugin plugin(config, argsMap);

    rs_string result = plugin.BuildOidcHostUrl("cn-north-1");
    EXPECT_EQ(result, "oidc.cn-north-1.amazonaws.com.cn");
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_valid_gov_region) {
    std::string result1 = BrowserIdcAuthPluginTest::TestRegionValidation("us-gov-west-1");
    std::string result2 = BrowserIdcAuthPluginTest::TestRegionValidation("us-gov-east-1");
    EXPECT_FALSE(result1.empty());
    EXPECT_FALSE(result2.empty());
    EXPECT_EQ(result1, "oidc.us-gov-west-1.amazonaws.com");
    EXPECT_EQ(result2, "oidc.us-gov-east-1.amazonaws.com");
}

// Test invalid regions - these should return empty strings
TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_injection_attack_prevention) {
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("us-east-1; rm -rf /").empty());
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("us-east-1/../../../etc/passwd").empty());
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("us-east-1\nmalicious.com").empty());
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_invalid_characters) {
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("us_east_1").empty());  // underscores
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("us.east.1").empty());  // dots
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("us@east@1").empty());  // special chars
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_length_validation) {
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("us-1").empty());      // too short
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("a-very-very-very-very-long-region-name-that-exceeds-limits").empty());  // too long
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_double_hyphen_prevention) {
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("us--east-1").empty());
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("us-east--1").empty());
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_empty_region) {
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("").empty());
    EXPECT_TRUE(BrowserIdcAuthPluginTest::TestRegionValidation("   ").empty());  // whitespace only
}

// Test proxy configuration for IdC client initialization
TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_proxy_configuration_enabled) {
    IAMConfiguration config;
    
    // Configure proxy settings
    config.SetHTTPSProxyHost("proxy.example.com");
    config.SetHTTPSProxyPort(8080);
    config.SetHTTPSProxyUser("proxyuser");
    config.SetHTTPSProxyPassword("proxypass");
    config.SetUsingHTTPSProxy(true);
    config.SetUseProxyIdpAuth(true);
    
    // Verify proxy settings are configured
    EXPECT_TRUE(config.GetUsingHTTPSProxy());
    EXPECT_TRUE(config.GetUseProxyIdpAuth());
    EXPECT_EQ(config.GetHTTPSProxyHost(), "proxy.example.com");
    EXPECT_EQ(config.GetHTTPSProxyPort(), 8080);
    EXPECT_EQ(config.GetHTTPSProxyUser(), "proxyuser");
    EXPECT_EQ(config.GetHTTPSProxyPassword(), "proxypass");
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_proxy_configuration_disabled) {
    IAMConfiguration config;
    
    // Configure proxy settings but disable proxy usage
    config.SetHTTPSProxyHost("proxy.example.com");
    config.SetHTTPSProxyPort(8080);
    config.SetUsingHTTPSProxy(false);
    config.SetUseProxyIdpAuth(false);
    
    // Verify proxy is disabled
    EXPECT_FALSE(config.GetUsingHTTPSProxy());
    EXPECT_FALSE(config.GetUseProxyIdpAuth());
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_proxy_without_credentials) {
    IAMConfiguration config;
    
    // Configure proxy without username/password
    config.SetHTTPSProxyHost("proxy.example.com");
    config.SetHTTPSProxyPort(3128);
    config.SetUsingHTTPSProxy(true);
    config.SetUseProxyIdpAuth(true);
    
    // Verify proxy settings without credentials
    EXPECT_TRUE(config.GetUsingHTTPSProxy());
    EXPECT_TRUE(config.GetUseProxyIdpAuth());
    EXPECT_EQ(config.GetHTTPSProxyHost(), "proxy.example.com");
    EXPECT_EQ(config.GetHTTPSProxyPort(), 3128);
    EXPECT_TRUE(config.GetHTTPSProxyUser().empty());
    EXPECT_TRUE(config.GetHTTPSProxyPassword().empty());
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, test_proxy_idp_auth_flag) {
    IAMConfiguration config;
    
    // Test UseProxyIdpAuth flag independently
    config.SetUsingHTTPSProxy(true);
    config.SetUseProxyIdpAuth(false);
    
    EXPECT_TRUE(config.GetUsingHTTPSProxy());
    EXPECT_FALSE(config.GetUseProxyIdpAuth());
    
    // Enable IdP auth for proxy
    config.SetUseProxyIdpAuth(true);
    EXPECT_TRUE(config.GetUseProxyIdpAuth());
}

// =============================================================================
// Client registration cache key
//
// The result of the RegisterClient call is cached for as long as the driver is
// loaded and shared by every connection, so the key has to cover every parameter
// the registration request is built from, and has to delimit them unambiguously:
// an issuer URL carries a ':' of its own, so joining on that character would let
// two different sets of parameters produce one key.
// =============================================================================

TEST(BROWSER_IDC_AUTH_TEST_SUITE, register_client_key_is_stable_for_the_same_parameters) {
    const rs_string first = BuildRegisterClientCacheKey(
        "https://identitycenter.example.com/start", "us-east-1", "7890", "Example application");
    const rs_string second = BuildRegisterClientCacheKey(
        "https://identitycenter.example.com/start", "us-east-1", "7890", "Example application");

    EXPECT_EQ(first, second);
    EXPECT_EQ(first.size(), 64u);
}

TEST(BROWSER_IDC_AUTH_TEST_SUITE, register_client_key_covers_every_parameter) {
    const rs_string baseline = BuildRegisterClientCacheKey(
        "https://identitycenter.example.com/start", "us-east-1", "7890", "Example application");

    EXPECT_NE(baseline, BuildRegisterClientCacheKey(
        "https://other.example.com/start", "us-east-1", "7890", "Example application"));
    EXPECT_NE(baseline, BuildRegisterClientCacheKey(
        "https://identitycenter.example.com/start", "eu-west-1", "7890", "Example application"));
    EXPECT_NE(baseline, BuildRegisterClientCacheKey(
        "https://identitycenter.example.com/start", "us-east-1", "7891", "Example application"));
    EXPECT_NE(baseline, BuildRegisterClientCacheKey(
        "https://identitycenter.example.com/start", "us-east-1", "7890", "Other application"));
}

// A ':'-joined key cannot separate an issuer URL carrying a port from the same URL
// without the port and the port text prefixed to the region. A length-prefixed one can,
// because the length rather than a delimiter fixes where each component ends.
TEST(BROWSER_IDC_AUTH_TEST_SUITE, register_client_key_boundaries_cannot_be_shifted) {
    const rs_string withPortInUrl = BuildRegisterClientCacheKey(
        "https://identitycenter.example.com:443", "us-east-1", "7890", "Example application");
    const rs_string withPortInRegion = BuildRegisterClientCacheKey(
        "https://identitycenter.example.com", "443:us-east-1", "7890", "Example application");

    EXPECT_NE(withPortInUrl, withPortInRegion);

    const rs_string displayNameAbsorbed = BuildRegisterClientCacheKey(
        "https://identitycenter.example.com/start", "us-east-1", "7890", "Example");
    const rs_string displayNameShifted = BuildRegisterClientCacheKey(
        "https://identitycenter.example.com/start", "us-east-1", "789", "0Example");

    EXPECT_NE(displayNameAbsorbed, displayNameShifted);
}
