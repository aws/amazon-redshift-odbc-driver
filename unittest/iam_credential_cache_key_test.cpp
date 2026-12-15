// iam_credential_cache_key_test.cpp
//
// Unit tests for the key the driver's IAM credential cache is keyed on, for the policy
// that decides whether a connection's credentials may be cached at all, and for the
// connection properties behind both.
//
// A lookup that matches hands the caller cached credentials and skips authentication
// altogether: no browser is opened, no token is exchanged and no call to STS or
// GetClusterCredentials is made. The key therefore has to cover every connection
// parameter that decides which credentials a connection receives, while staying
// identical for a connection configured the same way, because a key that is merely
// unique would make every connection authenticate again.
#include "common.h"
#include "iam/RsIamHelper.h"
#include "iam/RsSettings.h"
#include "iam/core/CredentialCache.h"
#include "iam/core/CredentialCacheKey.h"

#include <chrono>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <vector>

using namespace Redshift::IamSupport;

namespace {
    long long NowMillis() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    long long LiveExpiration() { return NowMillis() + 60LL * 60LL * 1000LL; }

    // Settings for a browser based IAM Identity Center connection: the case where no
    // other parameter distinguishes the connection, so the Identity Center components
    // carry the whole key.
    RsSettings MakeBrowserIdcSettings() {
        RsSettings settings;
        settings.m_iamAuth = false;
        settings.m_pluginName = L"BrowserIdcAuthPlugin";
        settings.m_host = "cluster.abc123.us-east-1.redshift.amazonaws.com";
        settings.m_port = 5439;
        settings.m_database = "dev";
        settings.m_sslMode = "verify-full";
        settings.m_issuerUrl = "https://identitycenter.example.com/start";
        settings.m_idcRegion = "us-east-1";
        settings.m_idcClientDisplayName = "Example application";
        settings.m_listen_port = 7890;

        return settings;
    }

    // Settings for an IAM connection that resolves database credentials through
    // GetClusterCredentials.
    RsSettings MakeIamSettings() {
        RsSettings settings;
        settings.m_iamAuth = true;
        settings.m_pluginName = L"okta";
        settings.m_host = "cluster.abc123.us-east-1.redshift.amazonaws.com";
        settings.m_port = 5439;
        settings.m_database = "dev";
        settings.m_username = "user@example.com";
        settings.m_password = "placeholder-not-a-secret";
        settings.m_awsRegion = "us-east-1";
        settings.m_clusterIdentifer = "cluster";
        settings.m_dbUser = "analyst";
        settings.m_idpHost = L"idp.example.com";
        settings.m_idpPort = 443;

        return settings;
    }

    void ZeroProps(RS_IAM_CONN_PROPS_INFO &out_props) {
        memset(&out_props, 0, sizeof(out_props));
    }
}

// =============================================================================
// The key itself
// =============================================================================

TEST(IAM_CACHE_KEY_TEST_SUITE, key_is_stable_for_identical_settings) {
    const RsSettings first = MakeBrowserIdcSettings();
    const RsSettings second = MakeBrowserIdcSettings();

    EXPECT_EQ(BuildCredentialCacheKey(first), BuildCredentialCacheKey(first));
    EXPECT_EQ(BuildCredentialCacheKey(first), BuildCredentialCacheKey(second));

    const RsSettings iam = MakeIamSettings();
    EXPECT_EQ(BuildCredentialCacheKey(iam), BuildCredentialCacheKey(MakeIamSettings()));
}

TEST(IAM_CACHE_KEY_TEST_SUITE, key_is_a_fixed_length_hash) {
    const rs_string key = BuildCredentialCacheKey(MakeBrowserIdcSettings());

    EXPECT_EQ(key.size(), 64u);
    EXPECT_EQ(key.find_first_not_of("0123456789abcdef"), rs_string::npos);
}

// Two connections to two different Identity Center instances must not share an entry.
TEST(IAM_CACHE_KEY_TEST_SUITE, issuer_url_changes_the_key_for_the_browser_idc_plugin) {
    RsSettings first = MakeBrowserIdcSettings();
    first.m_issuerUrl = "https://identitycenter-a.example.com/start";

    RsSettings second = MakeBrowserIdcSettings();
    second.m_issuerUrl = "https://identitycenter-b.example.com/start";

    EXPECT_NE(BuildCredentialCacheKey(first), BuildCredentialCacheKey(second));
}

TEST(IAM_CACHE_KEY_TEST_SUITE, idc_region_changes_the_key_for_the_browser_idc_plugin) {
    RsSettings first = MakeBrowserIdcSettings();
    RsSettings second = MakeBrowserIdcSettings();
    second.m_idcRegion = "eu-west-1";

    EXPECT_NE(BuildCredentialCacheKey(first), BuildCredentialCacheKey(second));
}

// Adjacent components must not be able to absorb each other: user "ab" with password
// "c" is a different connection from user "a" with password "bc".
TEST(IAM_CACHE_KEY_TEST_SUITE, boundary_between_adjacent_parameters_cannot_be_shifted) {
    RsSettings first = MakeIamSettings();
    first.m_username = "ab";
    first.m_password = "c";

    RsSettings second = MakeIamSettings();
    second.m_username = "a";
    second.m_password = "bc";

    EXPECT_NE(BuildCredentialCacheKey(first), BuildCredentialCacheKey(second));

    RsSettings thirdIdc = MakeBrowserIdcSettings();
    thirdIdc.m_issuerUrl = "https://example.com/startus-east-1";
    thirdIdc.m_idcRegion = "";

    RsSettings fourthIdc = MakeBrowserIdcSettings();
    fourthIdc.m_issuerUrl = "https://example.com/start";
    fourthIdc.m_idcRegion = "us-east-1";

    EXPECT_NE(BuildCredentialCacheKey(thirdIdc), BuildCredentialCacheKey(fourthIdc));
}

/* A wide parameter takes part in the key as the value itself, not as a conversion of it.
   Converting to UTF-8 yields the empty string for every input it cannot represent, so a
   key built from the conversion would stop telling apart two connections whose values
   both fail to convert, and would equate either of them with the parameter being unset.
   DbGroups is the parameter where that matters most: the credentials issued for it carry
   the group membership it names, and the request is built by converting one token at a
   time, which keeps the tokens either side of a token that fails.

   Which inputs the conversion rejects depends on the standard library facet, and the
   unpaired surrogate below is converted rather than rejected by the facet used off
   Windows. So this case pins the invariant on every platform but only distinguishes the
   two implementations where the facet is strict; it is not a reproduction of one
   platform's failure. */
TEST(IAM_CACHE_KEY_TEST_SUITE, wide_parameters_that_do_not_convert_still_separate_connections) {
    // An unpaired surrogate, which is not representable in UTF-8.
    const rs_wstring unpairedSurrogate(1, static_cast<wchar_t>(0xD800));

    RsSettings firstGroups = MakeIamSettings();
    firstGroups.m_dbGroups = unpairedSurrogate + L",superuser_grp";

    RsSettings secondGroups = MakeIamSettings();
    secondGroups.m_dbGroups = unpairedSurrogate + L",readonly_grp";

    RsSettings noGroups = MakeIamSettings();
    noGroups.m_dbGroups = L"";

    const rs_string firstKey = BuildCredentialCacheKey(firstGroups);
    const rs_string secondKey = BuildCredentialCacheKey(secondGroups);
    const rs_string noGroupsKey = BuildCredentialCacheKey(noGroups);

    EXPECT_NE(firstKey, secondKey)
        << "two different DbGroups values must not share a key";
    EXPECT_NE(firstKey, noGroupsKey)
        << "a DbGroups value must not key the same as DbGroups being unset";
    EXPECT_NE(secondKey, noGroupsKey);

    // The same property for the other wide parameters.
    RsSettings firstRole = MakeIamSettings();
    firstRole.m_preferredRole = unpairedSurrogate + L"role-a";

    RsSettings secondRole = MakeIamSettings();
    secondRole.m_preferredRole = unpairedSurrogate + L"role-b";

    EXPECT_NE(BuildCredentialCacheKey(firstRole), BuildCredentialCacheKey(secondRole));
    EXPECT_NE(BuildCredentialCacheKey(firstRole), BuildCredentialCacheKey(MakeIamSettings()));
}

TEST(IAM_CACHE_KEY_TEST_SUITE, every_credential_determining_parameter_changes_the_key) {
    typedef std::function<void(RsSettings &)> Mutator;
    std::vector<std::pair<std::string, Mutator> > mutators;

    const auto add = [&mutators](const std::string &name, Mutator mutator) {
        mutators.push_back(std::make_pair(name, mutator));
    };

    add("m_iamAuth", [](RsSettings &s) { s.m_iamAuth = true; });
    add("m_host", [](RsSettings &s) { s.m_host = "other.abc123.us-east-1.redshift.amazonaws.com"; });
    add("m_port", [](RsSettings &s) { s.m_port = 5440; });
    add("m_username", [](RsSettings &s) { s.m_username = "other-user"; });
    add("m_password", [](RsSettings &s) { s.m_password = "other-placeholder"; });
    add("m_database", [](RsSettings &s) { s.m_database = "other-db"; });
    add("m_sslMode", [](RsSettings &s) { s.m_sslMode = "require"; });
    add("m_managedVpcUrl", [](RsSettings &s) { s.m_managedVpcUrl = "vpc.example.com"; });
    add("m_httpsProxyHost", [](RsSettings &s) { s.m_httpsProxyHost = "proxy.example.com"; });
    add("m_httpsProxyPort", [](RsSettings &s) { s.m_httpsProxyPort = 8080; });
    add("m_httpsProxyUsername", [](RsSettings &s) { s.m_httpsProxyUsername = "proxy-user"; });
    add("m_httpsProxyPassword", [](RsSettings &s) { s.m_httpsProxyPassword = "proxy-placeholder"; });
    add("m_useProxyForIdpAuth", [](RsSettings &s) { s.m_useProxyForIdpAuth = true; });
    add("m_accessKeyID", [](RsSettings &s) { s.m_accessKeyID = "AKIAEXAMPLEKEYID1234"; });
    add("m_secretAccessKey", [](RsSettings &s) { s.m_secretAccessKey = "example-secret-value"; });
    add("m_sessionToken", [](RsSettings &s) { s.m_sessionToken = "example-session-token"; });
    add("m_awsRegion", [](RsSettings &s) { s.m_awsRegion = "eu-west-1"; });
    add("m_clusterIdentifer", [](RsSettings &s) { s.m_clusterIdentifer = "other-cluster"; });
    add("m_awsProfile", [](RsSettings &s) { s.m_awsProfile = "other-profile"; });
    add("m_acctId", [](RsSettings &s) { s.m_acctId = "123456789012"; });
    add("m_workGroup", [](RsSettings &s) { s.m_workGroup = "other-workgroup"; });
    add("m_isServerless", [](RsSettings &s) { s.m_isServerless = true; });
    add("m_isCname", [](RsSettings &s) { s.m_isCname = true; });
    add("m_authType", [](RsSettings &s) { s.m_authType = "Static"; });
    add("m_authProfile", [](RsSettings &s) { s.m_authProfile = "other-auth-profile"; });
    add("m_endpointUrl", [](RsSettings &s) { s.m_endpointUrl = L"https://redshift.example.com"; });
    add("m_stsEndpointUrl", [](RsSettings &s) { s.m_stsEndpointUrl = L"https://sts.example.com"; });
    add("m_stsConnectionTimeout", [](RsSettings &s) { s.m_stsConnectionTimeout = 30; });
    add("m_useInstanceProfile", [](RsSettings &s) { s.m_useInstanceProfile = true; });
    add("m_dbUser", [](RsSettings &s) { s.m_dbUser = "other-db-user"; });
    add("m_dbGroups", [](RsSettings &s) { s.m_dbGroups = L"group-a,group-b"; });
    add("m_dbGroupsFilter", [](RsSettings &s) { s.m_dbGroupsFilter = "group-.*"; });
    add("m_forceLowercase", [](RsSettings &s) { s.m_forceLowercase = true; });
    add("m_userAutoCreate", [](RsSettings &s) { s.m_userAutoCreate = true; });
    add("m_groupFederation", [](RsSettings &s) { s.m_groupFederation = true; });
    add("m_accessDuration", [](RsSettings &s) { s.m_accessDuration = 1800; });
    add("m_duration", [](RsSettings &s) { s.m_duration = 900; });
    add("m_pluginName", [](RsSettings &s) { s.m_pluginName = L"IdpTokenAuthPlugin"; });
    add("m_idpHost", [](RsSettings &s) { s.m_idpHost = L"other-idp.example.com"; });
    add("m_idpPort", [](RsSettings &s) { s.m_idpPort = 8443; });
    add("m_idpTenant", [](RsSettings &s) { s.m_idpTenant = "other-directory"; });
    add("m_idpPartition", [](RsSettings &s) { s.m_idpPartition = "us-gov"; });
    add("m_idp_response_timeout", [](RsSettings &s) { s.m_idp_response_timeout = 30; });
    add("m_login_url", [](RsSettings &s) { s.m_login_url = "https://login.example.com"; });
    add("m_listen_port", [](RsSettings &s) { s.m_listen_port = 7891; });
    add("m_clientId", [](RsSettings &s) { s.m_clientId = "other-client-id"; });
    add("m_clientSecret", [](RsSettings &s) { s.m_clientSecret = "other-client-secret"; });
    add("m_scope", [](RsSettings &s) { s.m_scope = "openid email"; });
    add("m_appId", [](RsSettings &s) { s.m_appId = L"other-app-id"; });
    add("m_oktaAppName", [](RsSettings &s) { s.m_oktaAppName = "other-app-name"; });
    add("m_partnerSpid", [](RsSettings &s) { s.m_partnerSpid = "urn:amazon:webservices"; });
    add("m_loginToRp", [](RsSettings &s) { s.m_loginToRp = "urn:federation:other"; });
    add("m_preferredRole", [](RsSettings &s) { s.m_preferredRole = L"arn:aws:iam::123456789012:role/other"; });
    add("m_role_arn", [](RsSettings &s) { s.m_role_arn = "arn:aws:iam::123456789012:role/role-a"; });
    add("m_role_session_name", [](RsSettings &s) { s.m_role_session_name = "other-session"; });
    add("m_web_identity_token", [](RsSettings &s) { s.m_web_identity_token = "other-web-identity-token"; });
    add("m_idpAuthToken", [](RsSettings &s) { s.m_idpAuthToken = "other-idp-auth-token"; });
    add("m_sslInsecure", [](RsSettings &s) { s.m_sslInsecure = true; });
    add("m_caPath", [](RsSettings &s) { s.m_caPath = "/etc/other-ca"; });
    add("m_caFile", [](RsSettings &s) { s.m_caFile = "/etc/other-ca/bundle.pem"; });
    add("m_issuerUrl", [](RsSettings &s) { s.m_issuerUrl = "https://other.example.com/start"; });
    add("m_idcRegion", [](RsSettings &s) { s.m_idcRegion = "ap-south-1"; });
    add("m_idcClientDisplayName", [](RsSettings &s) { s.m_idcClientDisplayName = "Other application"; });
    add("m_disableCache", [](RsSettings &s) { s.m_disableCache = true; });
    add("m_enablePersistentCache", [](RsSettings &s) { s.m_enablePersistentCache = true; });
    add("m_disablePersistentCache", [](RsSettings &s) { s.m_disablePersistentCache = true; });

    const RsSettings baseline = MakeBrowserIdcSettings();
    const rs_string baselineKey = BuildCredentialCacheKey(baseline);

    std::set<rs_string> keys;
    keys.insert(baselineKey);

    for (const auto &entry : mutators) {
        RsSettings mutated = MakeBrowserIdcSettings();
        entry.second(mutated);

        const rs_string key = BuildCredentialCacheKey(mutated);
        EXPECT_NE(key, baselineKey) << "changing " << entry.first
                                    << " left the cache key unchanged";
        EXPECT_TRUE(keys.insert(key).second)
            << "changing " << entry.first << " produced a key already in use";
    }

    EXPECT_EQ(keys.size(), mutators.size() + 1);
}

// =============================================================================
// The key and the cache together
//
// The driver holds one CredentialCache keyed by BuildCredentialCacheKey. These cases
// drive that pair the way the driver does, to cover which connection is and is not
// served an entry another connection stored.
// =============================================================================

TEST(IAM_CACHE_KEY_TEST_SUITE, an_entry_is_served_to_an_identical_connection) {
    CredentialCache<rs_string> cache;
    cache.Put(BuildCredentialCacheKey(MakeBrowserIdcSettings()), "token-a", LiveExpiration());

    rs_string served;
    ASSERT_TRUE(cache.Get(BuildCredentialCacheKey(MakeBrowserIdcSettings()), served));
    EXPECT_EQ(served, "token-a");
}

// The entry belongs to a connection to a different Identity Center instance, so it
// must not be served; the connection has to authenticate for itself.
TEST(IAM_CACHE_KEY_TEST_SUITE, an_entry_is_not_served_when_the_issuer_url_differs) {
    RsSettings stored = MakeBrowserIdcSettings();
    stored.m_issuerUrl = "https://identitycenter-a.example.com/start";

    RsSettings other = MakeBrowserIdcSettings();
    other.m_issuerUrl = "https://identitycenter-b.example.com/start";

    CredentialCache<rs_string> cache;
    cache.Put(BuildCredentialCacheKey(stored), "token-a", LiveExpiration());

    rs_string served;
    EXPECT_FALSE(cache.Get(BuildCredentialCacheKey(other), served));

    // The connection the entry does belong to still finds it.
    ASSERT_TRUE(cache.Get(BuildCredentialCacheKey(stored), served));
    EXPECT_EQ(served, "token-a");
}

// One entry per distinct connection, and the number of entries stays bounded however
// many end users an application authenticates. Keyed apart here by DbUser, the parameter
// that names the end user the issued credentials are for.
TEST(IAM_CACHE_KEY_TEST_SUITE, entries_for_many_end_users_stay_bounded) {
    CredentialCache<rs_string> cache;

    for (int i = 0; i < 400; ++i) {
        RsSettings settings = MakeIamSettings();
        settings.m_dbUser = "analyst-" + std::to_string(i);
        cache.Put(BuildCredentialCacheKey(settings),
                  "token-" + std::to_string(i),
                  LiveExpiration());
    }

    EXPECT_EQ(cache.Size(), CredentialCache<rs_string>::DEFAULT_MAX_ENTRIES);

    // The most recent entries are still served and the earliest have been dropped.
    RsSettings recent = MakeIamSettings();
    recent.m_dbUser = "analyst-399";

    rs_string served;
    ASSERT_TRUE(cache.Get(BuildCredentialCacheKey(recent), served));
    EXPECT_EQ(served, "token-399");

    RsSettings earliest = MakeIamSettings();
    earliest.m_dbUser = "analyst-0";
    EXPECT_FALSE(cache.Get(BuildCredentialCacheKey(earliest), served));
}

// The two authentication paths cache different things - the native path an IdP token, the
// IAM path a database user and password - so an entry stored by one must not answer a
// lookup from the other. This pairs two whole connections as an application would present
// them, so it differs in every parameter the two paths differ in rather than isolating
// one; m_iamAuth and m_pluginName are each isolated against this same baseline by
// every_credential_determining_parameter_changes_the_key above. Pairing the Identity
// Center plugin with IamAuth set is deliberately not used here, because RsIamClient
// rejects that combination outright.
TEST(IAM_CACHE_KEY_TEST_SUITE, an_entry_is_not_served_across_the_authentication_paths) {
    const RsSettings native = MakeBrowserIdcSettings();
    const RsSettings iamPath = MakeIamSettings();

    CredentialCache<rs_string> cache;
    cache.Put(BuildCredentialCacheKey(native), "token-a", LiveExpiration());

    rs_string served;
    EXPECT_FALSE(cache.Get(BuildCredentialCacheKey(iamPath), served));
}


// =============================================================================
// Whether a connection's credentials may be cached at all
//
// The same policy gates the store and the lookup. An entry stored for a connection the
// lookup will never serve cannot be read again and would hold a slot in the bounded
// cache that a usable entry needs.
// =============================================================================

TEST(IAM_CACHE_POLICY_TEST_SUITE, a_plugin_connection_may_be_cached) {
    EXPECT_TRUE(IsCredentialCachingAllowed(MakeIamSettings()));
    EXPECT_TRUE(IsCredentialCachingAllowed(MakeBrowserIdcSettings()));
}

TEST(IAM_CACHE_POLICY_TEST_SUITE, a_connection_that_disabled_the_cache_may_not_be_cached) {
    RsSettings settings = MakeIamSettings();
    settings.m_disableCache = true;

    EXPECT_FALSE(IsCredentialCachingAllowed(settings));
}

TEST(IAM_CACHE_POLICY_TEST_SUITE, profile_based_authentication_may_not_be_cached) {
    RsSettings namedProfile = MakeIamSettings();
    namedProfile.m_awsProfile = "example-profile";
    EXPECT_FALSE(IsCredentialCachingAllowed(namedProfile));

    RsSettings profileAuthType = MakeIamSettings();
    profileAuthType.m_authType = IAM_AUTH_TYPE_PROFILE;
    EXPECT_FALSE(IsCredentialCachingAllowed(profileAuthType));

    RsSettings instanceProfile = MakeIamSettings();
    instanceProfile.m_useInstanceProfile = true;
    EXPECT_FALSE(IsCredentialCachingAllowed(instanceProfile));
}

// =============================================================================
// Connection property handling
// =============================================================================

TEST(IAM_CACHE_SETTINGS_TEST_SUITE, the_browser_idc_plugin_caches_by_default) {
    RS_IAM_CONN_PROPS_INFO props;
    ZeroProps(props);
    strcpy(props.szPluginName, PLUGIN_BROWSER_IDC_AUTH);
    props.isDisableCache = false;

    RsSettings settings;
    RsIamHelper::SetIamSettings(false, &props, NULL, settings);

    EXPECT_FALSE(settings.m_disableCache);
    EXPECT_TRUE(IsCredentialCachingAllowed(settings));
}

// Caching is off for the programmatic IdC plugin whatever the user asked for: it is
// handed a token directly, so there is nothing to save a round trip to.
TEST(IAM_CACHE_SETTINGS_TEST_SUITE, the_idp_token_plugin_never_caches) {
    RS_IAM_CONN_PROPS_INFO props;
    ZeroProps(props);
    strcpy(props.szPluginName, PLUGIN_IDP_TOKEN_AUTH);
    props.isDisableCache = false;

    RsSettings settings;
    RsIamHelper::SetIamSettings(false, &props, NULL, settings);

    EXPECT_TRUE(settings.m_disableCache);
}

TEST(IAM_CACHE_SETTINGS_TEST_SUITE, disable_cache_is_honoured_on_the_iam_path) {
    RS_IAM_CONN_PROPS_INFO props;
    ZeroProps(props);
    strcpy(props.szPluginName, "okta");
    props.isDisableCache = true;

    RsSettings settings;
    RsIamHelper::SetIamSettings(true, &props, NULL, settings);

    EXPECT_TRUE(settings.m_disableCache);
}

// The settings belong to the connection handle and outlive a single authentication, so
// a second connection on the same handle must not be keyed on, or have its caching
// decided by, values left over from the first. The Identity Center branch assigns only
// a handful of members, so without a reset an earlier IAM connection's user, profile
// and IdP settings would carry into the key.
TEST(IAM_CACHE_SETTINGS_TEST_SUITE, settings_do_not_carry_over_between_connections) {
    RS_IAM_CONN_PROPS_INFO idcProps;
    ZeroProps(idcProps);
    strcpy(idcProps.szPluginName, PLUGIN_BROWSER_IDC_AUTH);
    strcpy(idcProps.szIssuerUrl, "https://identitycenter.example.com/start");
    strcpy(idcProps.szIdcRegion, "us-east-1");

    // A handle that has already served an IAM connection.
    RsSettings reused = MakeIamSettings();
    reused.m_awsProfile = "example-profile";
    /* DisableCache is read on the IAM branch and not on the Identity Center branch, so
       the reset is the only thing that stops an earlier IAM connection's setting from
       deciding caching, and changing the key, for an Identity Center connection that
       follows it on the same handle. */
    reused.m_disableCache = true;
    RsIamHelper::SetIamSettings(false, &idcProps, NULL, reused);

    // A freshly opened handle given the same connection properties.
    RsSettings fresh;
    RsIamHelper::SetIamSettings(false, &idcProps, NULL, fresh);

    EXPECT_EQ(BuildCredentialCacheKey(reused), BuildCredentialCacheKey(fresh));
    EXPECT_TRUE(reused.m_username.empty());
    EXPECT_TRUE(reused.m_awsProfile.empty());
    EXPECT_FALSE(reused.m_disableCache);
    EXPECT_TRUE(IsCredentialCachingAllowed(reused));
}
