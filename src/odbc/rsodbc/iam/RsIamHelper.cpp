#include "RsIamHelper.h"
#include "RsIamClient.h"
#include "CredentialCache.h"
#include "CredentialCacheKey.h"
#include "IAMUtils.h"
#include "rslock.h"
#include <rslog.h>
#include <regex>
#include <iostream>
#include <sstream>
#include <string>
#include <locale>
#include <codecvt>
#include <type_traits>
#ifdef WIN32
#include <lmcons.h>
#endif


/* Json::JsonValue class contains a member function: GetObject. There is a predefined
MACRO GetObject in wingdi.h that will cause the conflict. We need to undef GetObject
in order to use the GetObject memeber function from Json::JsonValue */
#ifdef GetObject
#undef GetObject
#endif

#include "aws/core/utils/json/JsonSerializer.h"


using namespace Redshift::IamSupport;

// Static ==========================================================================================
namespace
{
    /// @brief Holds the IAM helper lock for a scope.
    ///
    /// Building a cache key and storing an entry allocate, so the lock is released on the
    /// way out of the scope however the scope ends; releasing it by hand after the call
    /// would leave it held for the life of the loaded driver if the call threw.
    class ScopedIamHelperLock
    {
    public:
        ScopedIamHelperLock()
        {
            rsLockMutex(RsIamHelper::s_iam_helper_criticalSection);
        }

        ~ScopedIamHelperLock()
        {
            rsUnlockMutex(RsIamHelper::s_iam_helper_criticalSection);
        }

    private:
        ScopedIamHelperLock(const ScopedIamHelperLock&);
        ScopedIamHelperLock& operator=(const ScopedIamHelperLock&);
    };

    /// @brief The credentials cached for the lifetime of the loaded driver, keyed by the
    ///        full set of connection parameters that decide which credentials a
    ///        connection receives (see RsIamHelper::GetCacheKey).
    ///
    /// Held in a function-local static so that it is constructed on first use, whichever
    /// connection gets there first, rather than depending on the initialization order of
    /// objects in other translation units.
    CredentialCache<RsCredentials>& GetIamCredentialsCache()
    {
        static CredentialCache<RsCredentials> cache;

        return cache;
    }

    /// @brief Whether the cached credentials hold the values the given authentication
    ///        path needs.
    ///
    /// @param in_credentials   The cached credentials.
    /// @param in_isNativeAuth  Whether the lookup is for the native (IdP token) path.
    ///
    /// @return true if the credentials are usable, else false.
    bool AreCachedCredentialsUsable(const RsCredentials& in_credentials, bool in_isNativeAuth)
    {
        if (in_isNativeAuth)
        {
            return !in_credentials.GetIdpToken().empty();
        }

        return !in_credentials.GetDbUser().empty() && !in_credentials.GetDbPassword().empty();
    }

    /// @brief Look up credentials that may be reused for the given connection settings.
    ///
    /// @param in_settings          Connection settings.
    /// @param in_isNativeAuth      Whether the lookup is for the native (IdP token) path.
    /// @param out_credentials      Receives the credentials on a hit. May be NULL.
    ///
    /// @return true if credentials usable by this connection were found, else false.
    bool LookupCachedCredentials(
        const RsSettings& in_settings,
        bool in_isNativeAuth,
        RsCredentials* out_credentials)
    {
        if (!IsCredentialCachingAllowed(in_settings))
        {
            return false;
        }

        const rs_string cacheKey = BuildCredentialCacheKey(in_settings);

        RsCredentials cachedCredentials;
        if (!GetIamCredentialsCache().Get(cacheKey, cachedCredentials))
        {
            RS_LOG_DEBUG(
                "IAMHLP",
                "RsIamHelper: no live cached credentials for this connection, native:%d",
                static_cast<int>(in_isNativeAuth));

            return false;
        }

        if (!AreCachedCredentialsUsable(cachedCredentials, in_isNativeAuth))
        {
            // The entry cannot serve this connection, so it is of no use to any other
            // connection with the same key either.
            GetIamCredentialsCache().Erase(cacheKey);

            return false;
        }

        if (out_credentials)
        {
            *out_credentials = cachedCredentials;
        }

        return true;
    }
}

std::regex hostPattern("(.+)\\.(.+)\\.(.+).redshift(-dev)?\\.amazonaws\\.com(.)*");
std::regex serverlessWorkgroupHostPattern("(.+)\\.(.+)\\.(.+).redshift-serverless(-dev)?\\.amazonaws\\.com(.)*");
std::regex nlbHostPattern("(.+)\\.elb\\.(.+)\\.amazonaws\\.com(.)*");


MUTEX_HANDLE RsIamHelper::s_iam_helper_criticalSection = rsCreateMutex();;


////////////////////////////////////////////////////////////////////////////////////////////////////
void RsIamHelper::IamAuthentication(
                  bool isIAMAuth,
                  RS_IAM_CONN_PROPS_INFO *pIamProps,
                  RS_PROXY_CONN_PROPS_INFO *pHttpsProps,
                  RsSettings& settings)
{
    RsCredentials credentials;

    // Set connection props from RS_CONN_INFO to settings
    SetIamSettings(isIAMAuth, pIamProps, pHttpsProps, settings);

    if (!GetIamCachedSettings(credentials, settings, false))
    {
        RsIamClient iamClient(settings);

        // Connect to retrieve dbUser and dbPassword using AWS credentials
        iamClient.Connect();
        credentials = iamClient.GetCredentials();
        SetIamCachedSettings(credentials, settings);
    }

    /* update the corresponding connection attributes using
       the new setting retrieved from IAM authentication */
    UpdateConnectionSettingsWithCredentials(credentials, settings, false);
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsIamHelper::NativePluginAuthentication(
    bool isIAMAuth,
    RS_IAM_CONN_PROPS_INFO *pIamProps,
    RS_PROXY_CONN_PROPS_INFO *pHttpsProps,
    RsSettings& settings)
{
    RsCredentials credentials;

    // Set connection props from RS_CONN_INFO to settings
    SetIamSettings(isIAMAuth, pIamProps, pHttpsProps, settings);

    if (!GetIamCachedSettings(credentials, settings, true))
    {
        RsIamClient iamClient(settings);

        RS_LOG_DEBUG("IAMHLP", "RsIamHelper::NativePluginAuthentication not from cache");

        // Connect to retrieve idp token credentials
        iamClient.Connect();
        credentials = iamClient.GetCredentials();
        SetIamCachedSettings(credentials, settings);
    }
    else
    {
        RS_LOG_DEBUG("IAMHLP", "RsIamHelper::NativePluginAuthentication from cache\n");
    }

    /* update the corresponding connection attributes using
    the new setting retrieved from IAM authentication */
    UpdateConnectionSettingsWithCredentials(credentials, settings, true);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
bool RsIamHelper::GetIamCachedSettings(
    RsCredentials& out_iamCredentials,
    const RsSettings& in_settings,
    bool isNativeAuth)
{
    ScopedIamHelperLock lock;

    return LookupCachedCredentials(in_settings, isNativeAuth, &out_iamCredentials);
}

////////////////////////////////////////////////////////////////////////////////////////////////////
bool RsIamHelper::IsValidIamCachedSettings(const RsSettings& in_settings, bool isNativeAuth)
{
    /* The lookup reads an entry and may then erase it by key. Without this hold, a store
       landing between the two is the entry erased, dropping credentials a connection just
       authenticated for. The cache locks each call, but it is the pair that must be atomic. */
    ScopedIamHelperLock lock;

    return LookupCachedCredentials(in_settings, isNativeAuth, NULL);
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsIamHelper::SetIamCachedSettings(
    const RsCredentials& in_iamCredentials,
    const RsSettings& in_settings)
{
    /* The same policy the lookup applies. An entry stored for a connection the lookup
       will never serve cannot be read again, and would take up a slot in the bounded
       cache that a usable entry needs. */
    if(IsCredentialCachingAllowed(in_settings)) {
        ScopedIamHelperLock lock;

        /* Put declines a value that has already expired, so both times are logged: a wrong
           unit otherwise looks like a cache that never hits. */
        const int64_t expiration = in_iamCredentials.GetExpirationTime();
        const int64_t now = Aws::Utils::DateTime::Now().Millis();

        RS_LOG_DEBUG(
            "IAMHLP",
            "RsIamHelper::SetIamCachedSettings storing credentials, expiration:%lld now:%lld%s",
            static_cast<long long>(expiration),
            static_cast<long long>(now),
            expiration <= now ? " (already expired, will not be stored)" : "");

        rs_string cacheKey = GetCacheKey(in_settings);
        GetIamCredentialsCache().Put(cacheKey, in_iamCredentials, expiration);
    }
    else
    {
        RS_LOG_DEBUG(
            "IAMHLP",
            "RsIamHelper::SetIamCachedSettings not caching: this connection's credentials "
            "are not cacheable");
    }
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsIamHelper::UpdateConnectionSettingsWithCredentials(
    const RsCredentials& in_credentials,
    RsSettings& settings,
    bool isNativeAuth)
{
    if (!isNativeAuth)
    {
        settings.m_username = in_credentials.GetDbUser();
        settings.m_password = in_credentials.GetDbPassword();

        const rs_string& host = in_credentials.GetHost();
        short port = in_credentials.GetPort();

        if (!host.empty())
        {
            settings.m_host = host;
        }

        if (port != 0)
        {
            settings.m_port = port;
        }
    }
    else
    {
        settings.m_web_identity_token = in_credentials.GetIdpToken();
        
        // Propagate token type from RsCredentials to RsSettings for identity-enhanced credentials flow
        // Token type will be copied from RsSettings to connection properties so it can be propagated
        // to server
        const rs_string& tokenType = in_credentials.GetIdpTokenType();
        if (!tokenType.empty()) {
            RS_LOG_DEBUG("IAMHLP", "RsIamHelper::IamAuthentication token type: %s", tokenType.c_str());
            settings.m_idpAuthTokenType = tokenType;
        }
    }
}


////////////////////////////////////////////////////////////////////////////////////////////////////
void RsIamHelper::SetIamSettings(
    bool isIAMAuth,
    RS_IAM_CONN_PROPS_INFO *pIamProps,
    RS_PROXY_CONN_PROPS_INFO *pHttpsProps,
    RsSettings& settings)
{
    RS_LOG_DEBUG("IAMHLP", "RsIamHelper::SetIamSettings");
    rs_string temp;

    /* The settings belong to the connection handle and outlive a single authentication,
       and the branches below do not each assign every member. Start from a clean state so
       that what the cache key is built from is a function of this connection's properties
       alone, rather than carrying values over from an earlier connection on the same
       handle. */
    settings = RsSettings();

    settings.m_iamAuth = isIAMAuth;
    // Reset the BrowserIdc-only persistence override before route dispatch.
    settings.m_disablePersistentCache = false;
    SetCommonFederatedAuthSettings(pIamProps, settings);

    if(settings.m_iamAuth == true) {
        settings.m_username = pIamProps->szUser;
        settings.m_password = pIamProps->szPassword;

        std::vector<rs_string> hostnameTokens = IAMUtils::TokenizeSetting(settings.m_host, ".");
        rs_string workGroup;
        rs_string acctId;
        rs_string requiredClusterId;
        if (hostnameTokens.size() >= 6 && (hostnameTokens[3].find("serverless") != rs_string::npos))
            {
                /*Serverless_cluster's host examples:
                e.g., default.518627716765.us-east-1.redshift-serverless.amazonaws.com
                */ 
                workGroup = hostnameTokens[0];
                acctId = hostnameTokens[1];
                settings.m_isServerless = true;
                if (settings.m_awsRegion.empty()) {
                    settings.m_awsRegion = hostnameTokens[2];
                }

            }
            else if (hostnameTokens.size() >= 6)
            {
                /*provisioned_cluster_host examples: 
                e.g., redshiftj-iam-test.c2mf5zd3u3sv.us-west-2.redshift.amazonaws.com
                e.g., redshiftj-iam-test.c2mf5zd3u3sv.us-west-2.redshift.amazonaws.com.cn
                */
                requiredClusterId = hostnameTokens[0];
                if (settings.m_awsRegion.empty()) {
                    settings.m_awsRegion = hostnameTokens[2];
                }
            }

        settings.m_isServerless = pIamProps->isServerless;
        settings.m_workGroup = pIamProps->szWorkGroup;
        std::smatch mProvisioned;
        std::smatch mServerless;
        std::smatch mNlb;

        bool provisionedMatches = std::regex_match(settings.m_host, mProvisioned, hostPattern);
        bool serverlessMatches = std::regex_match(settings.m_host, mServerless, serverlessWorkgroupHostPattern);
        bool nlbMatches = std::regex_match(settings.m_host, mNlb, nlbHostPattern);
        rs_string clusterId;

        // replace host value if user has provided a managed VPC URL.
        settings.m_managedVpcUrl = pIamProps->szManagedVpcUrl;
        if (!settings.m_managedVpcUrl.empty()) {
            if (!workGroup.empty()) {
                settings.m_workGroup = workGroup;
            }
            settings.m_host = settings.m_managedVpcUrl;
        }

        if(provisionedMatches){
            RS_LOG_DEBUG("IAMHLP", "Code flow for regular provisioned cluster");
            if (strlen(pIamProps->szClusterId) > 0) {
                clusterId = pIamProps->szClusterId;
            } else {
                clusterId = requiredClusterId;
            }
        }
        else if(serverlessMatches){
            // serverless vanilla
            // do nothing, regular serverless logic flow
            RS_LOG_DEBUG("IAMHLP", "Code flow for regular serverless cluster");
            settings.m_isServerless=true;
        }
        else if (nlbMatches && !settings.m_isServerless) {
            // Workflow for connection with NLB for provisioned clusters
            RS_LOG_DEBUG("IAMHLP", "Code flow for nlb provisioned cluster");
            if (strlen(pIamProps->szClusterId) > 0) {
                clusterId = pIamProps->szClusterId;
            }
        }
        else if(settings.m_isServerless){
            // hostname doesn't match serverless regex but serverless set to true explicitly by user
            // when ready for implementation, remove setting of the isServerless property automatically in parseUrl(),
            // set it here instead
            if(!(settings.m_workGroup.empty())){
                // workgroup specified by user - serverless nlb call
                // check for serverlessAcctId to enter serverless NLB logic flow, for when we implement this for serverless after server side is ready
                // currently do nothing as regular code flow is sufficient
                RS_LOG_DEBUG("IAMHLP", "Code flow for nlb serverless cluster");
            }
            else if (strlen(pIamProps->szClusterId) > 0) {
                // Workflow for using GetClusterCredentials API with serverless cluster
                RS_LOG_DEBUG("IAMHLP", "Code flow for using GetClusterCredentials with serverless cluster");
                clusterId = pIamProps->szClusterId;
                settings.m_isServerless = false;
            }
            else{
                // attempt serverless cname call
                // currently sets isCname to true which will be asserted on later
                RS_LOG_DEBUG("IAMHLP", "Code flow for cname serverless cluster");
                settings.m_isCname = true;
            }
        }
        else {
            // Workflow for using CNAME with provisioned cluster
            RS_LOG_DEBUG("IAMHLP", "Code flow for cname provisioned cluster");
            clusterId = pIamProps->szClusterId;
            // attempt provisioned cname call
            // cluster id will be fetched upon describing custom domain name
            settings.m_isCname = true;
        }
        
        settings.m_accessKeyID = pIamProps->szAccessKeyID;
        settings.m_secretAccessKey = pIamProps->szSecretAccessKey;
        settings.m_sessionToken = pIamProps->szSessionToken;
        settings.m_accessDuration = pIamProps->lIAMDuration;
        if (settings.m_accessDuration > 3600)
            settings.m_accessDuration = 3600;
        else
        if (settings.m_accessDuration < 900)
            settings.m_accessDuration = 900;

        settings.m_clusterIdentifer = clusterId;
        RS_LOG_DEBUG("IAMHLP", "Cluster Identifier:%s",
                     settings.m_clusterIdentifer.c_str());
        //settings.m_clusterIdentifer = pIamProps->szClusterId;


        if(!settings.m_isServerless && !settings.m_isCname && (settings.m_clusterIdentifer.empty())){
            RS_LOG_DEBUG("IAMHLP", "Invalid connection property setting. cluster_identifier must be provided when IAM is enabled");
        }

        settings.m_dbUser = pIamProps->szDbUser;
        temp = pIamProps->szDbGroups;
        settings.m_dbGroups = IAMUtils::convertStringToWstring(temp);
        settings.m_awsProfile = pIamProps->szProfile;
        temp = pIamProps->szStsEndpointUrl;
        settings.m_stsEndpointUrl = IAMUtils::convertStringToWstring(temp);

        settings.m_oktaAppName = pIamProps->szAppName;
        settings.m_partnerSpid = pIamProps->szPartnerSpid;
        settings.m_loginToRp = pIamProps->szLoginToRp;
        temp = pIamProps->szIdpHost;
        settings.m_idpHost = IAMUtils::convertStringToWstring(temp);
        settings.m_idpPort = pIamProps->iIdpPort;

        settings.m_idpTenant = pIamProps->szIdpTenant;
        settings.m_idpPartition = pIamProps->szIdpPartition;
        settings.m_clientSecret = pIamProps->szClientSecret;
        settings.m_clientId = pIamProps->szClientId;
        settings.m_scope = pIamProps->szScope;
        settings.m_idp_response_timeout = pIamProps->lIdpResponseTimeout;
        settings.m_login_url = pIamProps->szLoginUrl;
        settings.m_role_arn = pIamProps->szRoleArn;
        //Added the autoCreate keyword from the user input connection string
        settings.m_userAutoCreate = pIamProps->isAutoCreate;

        settings.m_duration = pIamProps->lDuration;
        settings.m_role_session_name = pIamProps->szRoleSessionName;
        settings.m_dbGroupsFilter = pIamProps->szDbGroupsFilter;
        settings.m_listen_port = pIamProps->lListenPort;
        temp = pIamProps->szAppId;
        settings.m_appId = IAMUtils::convertStringToWstring(temp);
        temp = pIamProps->szPreferredRole;
        settings.m_preferredRole = IAMUtils::convertStringToWstring(temp);

        settings.m_useInstanceProfile = pIamProps->isInstanceProfile;
        settings.m_disableCache = pIamProps->isDisableCache;
        settings.m_stsConnectionTimeout = pIamProps->iStsConnectionTimeout;

        settings.m_groupFederation = pIamProps->isGroupFederation;
    } else { 
        // Only IdC based programmatic and browser based plugins follow this flow.
        settings.m_managedVpcUrl = pIamProps->szManagedVpcUrl;
        if (!settings.m_managedVpcUrl.empty()) {
            settings.m_host = settings.m_managedVpcUrl;
        }
        settings.m_clusterIdentifer = pIamProps->szClusterId;
        settings.m_idpAuthToken = pIamProps->szBasicAuthToken;
        settings.m_idpAuthTokenType = pIamProps->szTokenType;
        settings.m_issuerUrl = pIamProps->szIssuerUrl;
        settings.m_idcRegion = pIamProps->szIdcRegion;
        settings.m_listen_port = pIamProps->lListenPort;
        settings.m_idp_response_timeout = pIamProps->lIdpResponseTimeout;
        settings.m_idcClientDisplayName = pIamProps->szIdcClientDisplayName;
        settings.m_disablePersistentCache = pIamProps->isDisableCache;

        if (pIamProps->szPluginName[0] != '\0' && (_stricmp(pIamProps->szPluginName, PLUGIN_IDP_TOKEN_AUTH) == 0)) {
            // Explicitly disable caching for idc programmatic plugin. This is set false by default in RsSettings.h
            settings.m_disableCache = true;
        }
    }

    settings.m_caPath = pIamProps->szCaPath;
    settings.m_caFile = pIamProps->szCaFile;

    // Set AWS credentials for identity-enhanced credentials flow (IdpTokenAuthPlugin)
    // These need to be set regardless of isIAMAuth for native plugin authentication    
    if (pIamProps->szAccessKeyID[0] != '\0') {
        settings.m_accessKeyID = pIamProps->szAccessKeyID;
        RS_LOG_DEBUG("IAMHLP", "SetIamSettings: set m_accessKeyID");
    }
    if (pIamProps->szSecretAccessKey[0] != '\0') {
        settings.m_secretAccessKey = pIamProps->szSecretAccessKey;
        RS_LOG_DEBUG("IAMHLP", "SetIamSettings: set m_secretAccessKey");
    }
    if (pIamProps->szSessionToken[0] != '\0') {
        settings.m_sessionToken = pIamProps->szSessionToken;
        RS_LOG_DEBUG("IAMHLP", "SetIamSettings: set m_sessionToken");
    }
    
    if (pHttpsProps) {
        settings.m_httpsProxyHost = pHttpsProps->szHttpsHost;
        settings.m_httpsProxyPort = pHttpsProps->iHttpsPort;
        settings.m_httpsProxyUsername = pHttpsProps->szHttpsUser;
        settings.m_httpsProxyPassword = pHttpsProps->szHttpsPassword;
        settings.m_useProxyForIdpAuth = pHttpsProps->isUseProxyForIdp;
    }
}

void RsIamHelper::SetCommonFederatedAuthSettings(RS_IAM_CONN_PROPS_INFO *pIamProps, RsSettings &settings) {
    settings.m_sslMode = pIamProps->szSslMode;
    settings.m_host = pIamProps->szHost;
    settings.m_port = (pIamProps->szPort[0] != '\0') ? std::stoi(pIamProps->szPort) : 0;
    settings.m_database = pIamProps->szDatabase;
    settings.m_awsRegion = pIamProps->szRegion;
    settings.m_endpointUrl = IAMUtils::convertStringToWstring(pIamProps->szEndpointUrl);
    settings.m_pluginName = IAMUtils::convertStringToWstring(pIamProps->szPluginName);

    if (pIamProps->pszJwt) {
        settings.m_web_identity_token = pIamProps->pszJwt;
    }

    settings.m_sslInsecure = pIamProps->isSslInsecure;
    settings.m_authType = pIamProps->szAuthType;

    /* Both routes carry the same persistent-cache consent and profile. */
    settings.m_authProfile = pIamProps->szAuthProfile;
    settings.m_enablePersistentCache = pIamProps->isEnablePersistentCache;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
rs_string RsIamHelper::GetCacheKey(const RsSettings& in_settings)
{
    return BuildCredentialCacheKey(in_settings);
}

/*======================================================================================*/

char * RsIamHelper::ReadAuthProfile(
    bool isIAMAuth,
    RS_IAM_CONN_PROPS_INFO *pIamProps,
    RS_PROXY_CONN_PROPS_INFO *pHttpsProps)
{
    // The contents of the Auth Profile as JSON object
    Aws::Utils::Json::JsonValue profileValue;
    rs_string auth_profile_name = pIamProps->szAuthProfile;
    rs_string accessKey = pIamProps->szAccessKeyID;
    rs_string secretKey = pIamProps->szSecretAccessKey;
    rs_string host = pIamProps->szHost;
    rs_string region = pIamProps->szRegion;

    if(pIamProps->szAccessKeyID[0] == '\0'
         || pIamProps->szSecretAccessKey[0] == '\0')
    {
        rs_string errorMsg = "Missing AccessKeyID or SecretAccessKey for AuthProfile.";
        RS_LOG_ERROR("IAMH", "%s", errorMsg.c_str());
        IAMUtils::ThrowConnectionExceptionWithInfo(errorMsg);
    }

    RsSettings settings;
    RsIamClient iamClient(settings);

    profileValue = Aws::Utils::Json::JsonValue(iamClient.ReadAuthProfile(auth_profile_name, accessKey, secretKey, host, region));

    Aws::Utils::Json::JsonView profileView = profileValue.View();
    if (!profileView.IsNull())
    {
        // Read values
        rs_string connect_string = "";

        Aws::Map<Aws::String, Aws::Utils::Json::JsonView> attributesJsonMap = profileView.GetAllObjects();
        for (auto& attributesItem : attributesJsonMap)
        {
            rs_string key = attributesItem.first;
            rs_string val = attributesItem.second.AsString();

            connect_string += key + "=" + val + ";";
        }

        return strdup(connect_string.c_str());
    }

    return NULL;
}

template <typename T>
void STRINGIFY_MEMBER(std::stringstream &ss, const T &member) {
    ss << member;
}

template <>
void STRINGIFY_MEMBER(std::stringstream &ss, const std::wstring &member) {
    std::wstring_convert<std::codecvt_utf8<wchar_t>, wchar_t> converter;
    ss << converter.to_bytes(member);
}

#define STRINGIFY_MEMBER(stream, obj, member)                                  \
    do {                                                                       \
        stream << "[" << #member << ":";                                       \
        STRINGIFY_MEMBER(stream, obj.member);                                  \
        stream << "]";                                                         \
    } while (0)

rs_string RsIamHelper::printRsSettings(const RsSettings &in_settings) {
    const RsSettings &obj = in_settings;
    std::stringstream stream;

    STRINGIFY_MEMBER(stream, in_settings, m_host);
    STRINGIFY_MEMBER(stream, in_settings, m_port);
    STRINGIFY_MEMBER(stream, in_settings, m_username);
    STRINGIFY_MEMBER(stream, in_settings, m_password);
    STRINGIFY_MEMBER(stream, in_settings, m_database);
    STRINGIFY_MEMBER(stream, in_settings, m_sslMode);
    STRINGIFY_MEMBER(stream, in_settings, m_disableCache);
    STRINGIFY_MEMBER(stream, in_settings, m_proxyHost);
    STRINGIFY_MEMBER(stream, in_settings, m_proxyPort);
    STRINGIFY_MEMBER(stream, in_settings, m_proxyCredentials);
    STRINGIFY_MEMBER(stream, in_settings, m_httpsProxyHost);
    STRINGIFY_MEMBER(stream, in_settings, m_httpsProxyPort);
    STRINGIFY_MEMBER(stream, in_settings, m_httpsProxyUsername);
    STRINGIFY_MEMBER(stream, in_settings, m_httpsProxyPassword);
    STRINGIFY_MEMBER(stream, in_settings, m_useProxyForIdpAuth);
    STRINGIFY_MEMBER(stream, in_settings, m_accessKeyID);
    STRINGIFY_MEMBER(stream, in_settings, m_secretAccessKey);
    STRINGIFY_MEMBER(stream, in_settings, m_sessionToken);
    STRINGIFY_MEMBER(stream, in_settings, m_awsRegion);
    STRINGIFY_MEMBER(stream, in_settings, m_clusterIdentifer);
    STRINGIFY_MEMBER(stream, in_settings, m_awsProfile);
    STRINGIFY_MEMBER(stream, in_settings, m_dbUser);
    STRINGIFY_MEMBER(stream, in_settings, m_authType);
    STRINGIFY_MEMBER(stream, in_settings, m_caPath);
    STRINGIFY_MEMBER(stream, in_settings, m_caFile);
    STRINGIFY_MEMBER(stream, in_settings, m_partnerSpid);
    STRINGIFY_MEMBER(stream, in_settings, m_loginToRp);
    STRINGIFY_MEMBER(stream, in_settings, m_oktaAppName);
    STRINGIFY_MEMBER(stream, in_settings, m_acctId);
    STRINGIFY_MEMBER(stream, in_settings, m_workGroup);
    STRINGIFY_MEMBER(stream, in_settings, m_accessDuration);
    STRINGIFY_MEMBER(stream, in_settings, m_idpPort);
    STRINGIFY_MEMBER(stream, in_settings, m_pluginName);
    STRINGIFY_MEMBER(stream, in_settings, m_dbGroups);
    STRINGIFY_MEMBER(stream, in_settings, m_endpointUrl);
    STRINGIFY_MEMBER(stream, in_settings, m_stsEndpointUrl);
    STRINGIFY_MEMBER(stream, in_settings, m_idpHost);
    STRINGIFY_MEMBER(stream, in_settings, m_idpTenant);
    STRINGIFY_MEMBER(stream, in_settings, m_idpPartition);
    STRINGIFY_MEMBER(stream, in_settings, m_idp_response_timeout);
    STRINGIFY_MEMBER(stream, in_settings, m_login_url);
    STRINGIFY_MEMBER(stream, in_settings, m_dbGroupsFilter);
    STRINGIFY_MEMBER(stream, in_settings, m_listen_port);
    STRINGIFY_MEMBER(stream, in_settings, m_clientSecret);
    STRINGIFY_MEMBER(stream, in_settings, m_clientId);
    STRINGIFY_MEMBER(stream, in_settings, m_scope);
    STRINGIFY_MEMBER(stream, in_settings, m_appId);
    STRINGIFY_MEMBER(stream, in_settings, m_preferredRole);
    STRINGIFY_MEMBER(stream, in_settings, m_role_arn);
    STRINGIFY_MEMBER(stream, in_settings, m_web_identity_token);
    STRINGIFY_MEMBER(stream, in_settings, m_role_session_name);
    STRINGIFY_MEMBER(stream, in_settings, m_duration);
    STRINGIFY_MEMBER(stream, in_settings, m_authProfile);
    STRINGIFY_MEMBER(stream, in_settings, m_stsConnectionTimeout);
    STRINGIFY_MEMBER(stream, in_settings, m_idpAuthToken);
    STRINGIFY_MEMBER(stream, in_settings, m_idpAuthTokenType);
    STRINGIFY_MEMBER(stream, in_settings, m_disablePersistentCache);
    STRINGIFY_MEMBER(stream, in_settings, m_iamAuth);
    STRINGIFY_MEMBER(stream, in_settings, m_forceLowercase);
    STRINGIFY_MEMBER(stream, in_settings, m_userAutoCreate);
    STRINGIFY_MEMBER(stream, in_settings, m_sslInsecure);
    STRINGIFY_MEMBER(stream, in_settings, m_useInstanceProfile);
    STRINGIFY_MEMBER(stream, in_settings, m_groupFederation);
    STRINGIFY_MEMBER(stream, in_settings, m_isCname);
    STRINGIFY_MEMBER(stream, in_settings, m_isServerless);
    return stream.str();
}



