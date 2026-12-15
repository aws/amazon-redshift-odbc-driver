#include "BrowserIdcAuthPlugin.h"
#include "rs_secure_zero.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <rslog.h>
#include <random>
#include <string>
#include <algorithm>
#include <regex>
#include <openssl/sha.h>
#include <cstring>
#include "CredentialCache.h"
#include "RegisterClientCacheKey.h"
#include "IAMUtils.h"
#include "WEBServer.h"
#include "../cache/BrowserIdcCacheContext.h"
#include "../cache/PersistentAuthCacheRuntime.h"
#include <aws/core/client/ClientConfiguration.h>
#include <aws/core/utils/DateTime.h>
#include <limits>
#include <mutex>

#if (defined(_WIN32) || defined(_WIN64))
#include <windows.h>
#include <shellapi.h>
#ifdef GetMessage
#undef GetMessage
#endif
#elif (defined(__APPLE__) || defined(__MACH__) || defined(PLATFORM_DARWIN))
#include <CoreFoundation/CFBundle.h>
#include <ApplicationServices/ApplicationServices.h>
#endif

using namespace Redshift::IamSupport;
using namespace Aws::SSOOIDC;
using namespace Aws::SSOOIDC::Model;
using namespace std::chrono;

/*
 * Cache diagnostics must never change an authentication or cache outcome, and
 * RS_LOG can throw, so every persistent-cache log goes through this helper.
 */
#define IDC_SAFE_LOG_DEBUG(...)                                                \
    do {                                                                       \
        try {                                                                  \
            RS_LOG_DEBUG("IAMIDC", __VA_ARGS__);                               \
        } catch (...) {                                                        \
        }                                                                      \
    } while (false)

namespace {
    /**
     * Client name variable.
     */
    static const std::string CLIENT_NAME = "Amazon Redshift ODBC driver";
    /**
     * Client type of client application
     */
    static const std::string CLIENT_TYPE = "public";
    /**
     * Application grant types variable.
     */
    static const std::string AUTH_CODE_GRANT_TYPE = "authorization_code";
    /**
     * Application scope variable.
     */
    static const std::string REDSHIFT_IDC_CONNECT_SCOPE = "redshift:connect";
    /**
     * Application scope variable.
     */
    static const std::string REDSHIFT_IDC_CONNECT_SCOPE_URL = "redshift%3Aconnect";
    /**
     * Key for authorization code.
     */
    static const std::string AUTH_CODE_PARAMETER_NAME = "code";
    /**
     * String containing HTTPS.
     */
    static const std::string CURRENT_INTERACTION_SCHEMA = "https";
    /**
     * String containing OIDC used for building the authorization server endpoint.
     */
    static const std::string OIDC_SCHEMA = "oidc";
    /**
     * String containing amazonaws.com used for building the authorization server endpoint.
     */
    static const std::string AMAZON_COM_SCHEMA = "amazonaws.com";
    /**
     * String containing amazonaws.com.cn used for building the authorization server endpoint.
     */
    static const std::string AMAZON_CHINA_SCHEMA = "amazonaws.com.cn";
    /**
     * Redirect URI of client application
     */
    static const std::string REDIRECT_URI = "http://127.0.0.1";
    /**
     * Redirect URI of client application used for URL building
     */
    static const std::string REDIRECT_URI_URL = "http%3A%2F%2F127.0.0.1%3A";
    /**
     * Authorize endpoint to get authorization code
     */
    static const std::string AUTHORIZE_ENDPOINT = "/authorize";
    /**
     * Method used to hash the code verifier
     */
    static const std::string CHALLENGE_METHOD = "S256";
    /**
     * SHA256 hash used to hash the code verifier
     */
    static const std::string SHA256_METHOD = "SHA-256";
    /**
     * Predefined length of code verifier
     */
    static const short CODE_VERIFIER_LENGTH = 60;
    /**
     * Predefined length of code challenge
     */
    static const short CODE_CHALLENGE_LENGTH = 43;
    /**
     * Valid base64 encoding characters
     */
    static const std::string BASE64_CHAR_LIST = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    /**
     * Valid characters used to generate the state to prevent the cross-site request forgery attacks
     */
    static const char STATE_CHAR_LIST[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    /**
     * The default time in seconds for which the client must wait between attempts
     * when polling for a session. 
     */
    static const int REQUEST_CREATE_TOKEN_INTERVAL = 1;
    /**
     * The default value of browser authentication timeout in seconds
     */
    static const int DEFAULT_BROWSER_AUTH_VERIFY_TIMEOUT = 120;
    /**
     * Cache holding the result of the RegisterClient API call, shared by every
     * connection in the process for as long as the driver is loaded.
     *
     * Held in a function-local static so it is constructed on first use rather than
     * depending on the initialization order of objects in other translation units,
     * and bounded, expiring and internally synchronized because connections reach it
     * concurrently and are not serialized against each other.
     */
    CredentialCache<RegisterClientResult>& GetRegisterClientCache() {
        static CredentialCache<RegisterClientResult> cache;

        return cache;
    }
}

BrowserIdcAuthPlugin::BrowserIdcAuthPlugin(
    const IAMConfiguration &in_config,
    const std::map<rs_string, rs_string> &in_argsMap)
    : NativePluginCredentialsProvider(in_config, in_argsMap) {
    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::BrowserIdcAuthPlugin");
    RS_LOG_DEBUG("IAMIDC", "Current UTC time:%lld",
                 static_cast<long long>(system_clock::to_time_t(system_clock::now())));
    InitArgumentsMap();

    // Activate only for direct BrowserIdcAuthPlugin with explicit opt-in and
    // no cache or profile override.
    const bool persistentCacheActive =
        AuthCache::PersistentBrowserIdcCacheActivates(
            m_config.GetPluginName(), m_config.GetAuthProfile(),
            m_config.GetEnablePersistentCache(), m_config.GetDisableCache());
    IDC_SAFE_LOG_DEBUG(
        "Persistent cache activation: requested=%s, disabled=%s, active=%s",
        m_config.GetEnablePersistentCache() ? "true" : "false",
        m_config.GetDisableCache() ? "true" : "false",
        persistentCacheActive ? "true" : "false");
    if (persistentCacheActive) {
        m_cacheRuntime = AuthCache::CreatePlatformPersistentAuthCacheRuntime();
        IDC_SAFE_LOG_DEBUG("Persistent cache runtime: %s",
                           m_cacheRuntime ? "available" : "unavailable");
    }
}

BrowserIdcAuthPlugin::~BrowserIdcAuthPlugin() {
    ClearFreshAuthToken();
    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::~BrowserIdcAuthPlugin");
}

void BrowserIdcAuthPlugin::InitArgumentsMap() {
    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::InitArgumentsMap");

    const std::string issuer_url = m_config.GetIssuerUrl();
    const std::string idc_region = m_config.GetIdcRegion();
    const short listen_port = m_config.GetListenPort();
    const short idpResponseTimeout  = m_config.GetIdpResponseTimeout();

    if(!IAMUtils::rs_trim(issuer_url).empty()) {
        m_argsMap[KEY_IDC_ISSUER_URL] = issuer_url;
        RS_LOG_DEBUG("IAMIDC", "Setting issuer_url=%s", m_argsMap[KEY_IDC_ISSUER_URL].c_str());
    }

    if(!IAMUtils::rs_trim(idc_region).empty()) {
        m_argsMap[KEY_IDC_REGION] = idc_region;
        RS_LOG_DEBUG("IAMIDC", "Setting idc_region=%s", m_argsMap[KEY_IDC_REGION].c_str());
    }

    if(listen_port != 0) {
        m_argsMap[IAM_KEY_LISTEN_PORT] = std::to_string(listen_port);
        RS_LOG_DEBUG("IAMIDC", "Setting listen_port=%s", m_argsMap[IAM_KEY_LISTEN_PORT].c_str());
    } else {
        m_argsMap[IAM_KEY_LISTEN_PORT] = std::to_string(IAM_DEFAULT_LISTEN_PORT);
        RS_LOG_DEBUG("IAMIDC", "Setting default listen_port=%s", m_argsMap[IAM_KEY_LISTEN_PORT].c_str());
    }

    if (idpResponseTimeout >= 10) { // minimum allowed timeout value is 10 secs 
        m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT] = std::to_string(idpResponseTimeout);
        RS_LOG_DEBUG("IAMIDC", "Setting idp_response_timeout=%s", m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT].c_str());
    } else {
        m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT] = std::to_string(DEFAULT_BROWSER_AUTH_VERIFY_TIMEOUT);
        RS_LOG_DEBUG("IAMIDC", "Setting default idp_response_timeout=%s; provided value=%d", 
            m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT].c_str(), idpResponseTimeout);
    }

    m_idcClientDisplayName = m_config.GetIdcClientDisplayName().empty()
	                                   ? CLIENT_NAME
	                                   : m_config.GetIdcClientDisplayName();

    /* Keyed on the listen port the registration request is built from rather than on
       the port as supplied: the request carries the default when the connection leaves
       it unset, so a connection that omits it and one that sets it to the default
       produce the same request and share one registration. IAM_KEY_LISTEN_PORT is
       always present by this point, so reading it does not add an entry that
       ValidateArgumentsMap would then take for a supplied value. */
    m_registerClientCacheKey = BuildRegisterClientCacheKey(
        issuer_url, idc_region, m_argsMap[IAM_KEY_LISTEN_PORT], m_idcClientDisplayName);
}

void BrowserIdcAuthPlugin::ValidateArgumentsMap() {
    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::ValidateArgumentsMap");

    // Validate the parameters passed in and make sure we have the required fields.
    if (!m_argsMap.count(KEY_IDC_ISSUER_URL)) {
        RS_LOG_ERROR("IAMIDC",
        "IdC authentication failed: issuer_url needs to be provided in connection params");
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed: The issuer URL must be included in the "
            "connection parameters.");
    } else if (!m_argsMap.count(KEY_IDC_REGION)) {
        RS_LOG_ERROR("IAMIDC",
        "IdC authentication failed: idc_region needs to be provided in connection params");
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed: The IdC region must be included in the "
            "connection parameters.");
    }
}

rs_string BrowserIdcAuthPlugin::GetAuthToken() {
    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::GetAuthToken");
    m_returnedTokenExpirationUtcMillis.reset();
    ClearFreshAuthToken();

    // Try persistent state before the unchanged fresh browser acquisition.
    if (m_cacheRuntime) {
        rs_string token;
        if (TryPersistentCache(token)) {
            return token;
        }
    }
    return GetIdcToken();
}

rs_string BrowserIdcAuthPlugin::ProcessCreateTokenResult(
    const CreateTokenResult &in_result) {
    // Reject missing token material before publishing any expiration.
    const rs_string accessToken = in_result.GetAccessToken();
    if (accessToken.empty()) {
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed : The credential token couldn't "
            "be created.");
    }

    // Convert the positive relative lifetime to an overflow-safe UTC deadline.
    m_returnedTokenExpirationUtcMillis.reset();
    const int expiresInSeconds = in_result.GetExpiresIn();
    const int64_t now = Aws::Utils::DateTime::Now().Millis();
    if (expiresInSeconds > 0 && now > 0) {
        const int64_t lifetimeMillis =
            static_cast<int64_t>(expiresInSeconds) * 1000;
        if (lifetimeMillis <=
            (std::numeric_limits<int64_t>::max)() - now) {
            m_returnedTokenExpirationUtcMillis = now + lifetimeMillis;
        }
    }
    return accessToken;
}

void BrowserIdcAuthPlugin::SetPersistentCacheRuntime(
    std::unique_ptr<AuthCache::PersistentAuthCacheRuntime> in_runtime) noexcept {
    m_cacheRuntime = std::move(in_runtime);
}

bool BrowserIdcAuthPlugin::BuildCacheRequest(
    AuthCache::CacheRequest &out_request, const char *&out_reason) const {
    out_reason = "none";
    try {
        // Use the same effective state as token acquisition: IdC arguments and
        // defaults from m_argsMap, the per-instance display name, and target
        // settings from m_config.
        AuthCache::BrowserIdcContextInputs inputs;
        const auto issuer = m_argsMap.find(KEY_IDC_ISSUER_URL);
        inputs.issuerUrl =
            issuer == m_argsMap.end() ? rs_string() : issuer->second;
        const auto region = m_argsMap.find(KEY_IDC_REGION);
        inputs.idcRegion =
            region == m_argsMap.end() ? rs_string() : region->second;
        inputs.effectiveClientDisplayName = m_idcClientDisplayName;
        inputs.scopes.push_back(REDSHIFT_IDC_CONNECT_SCOPE);
        inputs.endpointHost = m_config.GetHost();
        inputs.database = m_config.GetDatabase();

        std::optional<std::vector<uint8_t>> context =
            AuthCache::BuildBrowserIdcAcquisitionContext(inputs);
        if (!context) {
            // Names the ineligible group, never a value: the issuer, region,
            // display name, scope, host and database are all identity.
            out_reason = "context";
            return false;
        }

        // InitArgumentsMap supplies the same timeout used by WEBServer.
        const auto timeout = m_argsMap.find(IAM_KEY_IDP_RESPONSE_TIMEOUT);
        if (timeout == m_argsMap.end()) {
            out_reason = "timeout_absent";
            return false;
        }
        const int timeoutSeconds = std::stoi(timeout->second);
        if (timeoutSeconds <= 0) {
            out_reason = "timeout_invalid";
            return false;
        }
        out_request.context = std::move(*context);
        out_request.method = AuthCache::AuthMethod::BrowserIdc;
        out_request.idpResponseTimeoutSeconds =
            static_cast<uint32_t>(timeoutSeconds);
        out_request.minimumRemainingLifetimeMillis =
            AuthCache::kMinimumRemainingLifetimeMillis;
        // The coordinator restarts the IdP timeout for the salt lock and
        // again for the entry lock. One deadline from the process steady
        // clock, the same source the platform clock reads, bounds the sum of
        // those lock waits by a single browser timeout. It does not bound the
        // connection: a lock timeout still falls through to a fresh browser
        // acquisition with its own timeout.
        out_request.outerDeadline =
            std::chrono::steady_clock::now() +
            std::chrono::seconds(timeoutSeconds);
        return true;
    } catch (...) {
        out_reason = "timeout_malformed";
        return false;
    }
}

AuthCache::AuthState BrowserIdcAuthPlugin::BuildFreshState() const {
    AuthCache::AuthState state;
    if (!m_returnedTokenExpirationUtcMillis || m_freshAuthToken.empty()) {
        return state;
    }

    // Persist only the access token and its exact issuer expiration.
    state.kind = AuthCache::CredentialKind::IdentityCenterAccessToken;
    state.expirationUtcMillis = *m_returnedTokenExpirationUtcMillis;
    state.accessToken = AuthCache::SecretBytes::FromString(m_freshAuthToken);
    return state;
}

bool BrowserIdcAuthPlugin::RestoreState(AuthCache::AuthState &&io_state,
                                        rs_string &out_token) {
    if (!AuthCache::IsValidAuthState(
            io_state, AuthCache::AuthMethod::BrowserIdc) ||
        io_state.kind != AuthCache::CredentialKind::IdentityCenterAccessToken) {
        return false;
    }

    // Copy the validated token and publish its bound expiration together.
    rs_string restored(
        reinterpret_cast<const char *>(io_state.accessToken.Data()),
        io_state.accessToken.Size());
    out_token.swap(restored);
    m_returnedTokenExpirationUtcMillis = io_state.expirationUtcMillis;
    return true;
}

bool BrowserIdcAuthPlugin::TryPersistentCache(rs_string &out_token) {
    AuthCache::CacheRequest request;
    const char *bypassReason = "none";
    if (!BuildCacheRequest(request, bypassReason)) {
        IDC_SAFE_LOG_DEBUG("Persistent cache bypassed: reason=%s",
                           bypassReason);
        return false;
    }

    IDC_SAFE_LOG_DEBUG("Persistent cache lookup started");

    // Let the coordinator restore a token or serialize one browser acquisition.
    AuthCache::CacheResult result = m_cacheRuntime->Cache().GetOrAcquire(
        request, [this]() {
            rs_string fresh = GetIdcToken();
            ClearFreshAuthToken();
            m_freshAuthToken.swap(fresh);
            try {
                return BuildFreshState();
            } catch (...) {
                // Authentication succeeded; persistence remains best effort.
                return AuthCache::AuthState();
            }
        });

    // Fresh results use the callback's token even when persistence failed.
    if (result.source == AuthCache::CacheSource::Fresh) {
        if (m_freshAuthToken.empty()) {
            IAMUtils::ThrowConnectionExceptionWithInfo(
                "IdC authentication failed : The credential token couldn't "
                "be created.");
        }
        out_token = m_freshAuthToken;
        ClearFreshAuthToken();
        IDC_SAFE_LOG_DEBUG(
            "Persistent cache miss: fresh credential acquired, persisted=%s",
            result.persisted ? "true" : "false");
        return true;
    }
    if (result.source != AuthCache::CacheSource::Persistent || !result.state) {
        // The coordinator already logged the specific bypass reason.
        IDC_SAFE_LOG_DEBUG("Persistent cache unavailable; using existing flow");
        return false;
    }

    bool restored = false;
    try {
        restored = RestoreState(std::move(*result.state), out_token);
    } catch (...) {
        IDC_SAFE_LOG_DEBUG("Persistent cache hit restore failed");
        return false;
    }
    IDC_SAFE_LOG_DEBUG(
        "Persistent cache hit: restored=%s, expiresAtUtcMillis=%lld",
        restored ? "true" : "false",
        static_cast<long long>(
            m_returnedTokenExpirationUtcMillis.value_or(0)));
    return restored;
}

void BrowserIdcAuthPlugin::ClearFreshAuthToken() noexcept {
    if (!m_freshAuthToken.empty()) {
        // Clear the temporary persistence copy before releasing its storage.
        rs_secure_zero(&m_freshAuthToken[0], m_freshAuthToken.size());
        m_freshAuthToken.clear();
    }
}

std::string BrowserIdcAuthPlugin::GetIdcToken() {
    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::GetIdcToken");
    ValidateArgumentsMap();

    InitializeIdcClient(m_argsMap[KEY_IDC_REGION]);
    RegisterClientResult registerClientResult = GetRegisterClientResult();
    std::string codeVerifier = GenerateCodeVerifier();
    std::string codeChallenge = GenerateCodeChallenge(codeVerifier);
    std::string authorizationCode = FetchAuthorizationCode(codeChallenge, registerClientResult);
    std::string accessToken = FetchAccessToken(registerClientResult, authorizationCode, codeVerifier);
    
    return accessToken;
}

void BrowserIdcAuthPlugin::InitializeIdcClient(const std::string& in_region) {
    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::InitializeIdcClient");
    pIdcClient_ = std::make_shared<SSOOIDCClient>(BuildIdcClientConfig(in_region));
}

Aws::Client::ClientConfiguration BrowserIdcAuthPlugin::BuildIdcClientConfig(const std::string& in_region) {
    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::BuildIdcClientConfig");
    // IMDS disabled; region is set explicitly from the IdC region.
    Aws::Client::ClientConfiguration client_config = IAMUtils::CreateClientConfiguration();
    client_config.region = in_region;

    // Configure proxy settings if available
    if (m_config.GetUsingHTTPSProxy() && m_config.GetUseProxyIdpAuth()) {
        client_config.proxyHost = m_config.GetHTTPSProxyHost();
        client_config.proxyPort = m_config.GetHTTPSProxyPort();
        if (!m_config.GetHTTPSProxyUser().empty()) {
            client_config.proxyUserName = m_config.GetHTTPSProxyUser();
        }
        if (!m_config.GetHTTPSProxyPassword().empty()) {
            client_config.proxyPassword = m_config.GetHTTPSProxyPassword();
        }
        RS_LOG_DEBUG("IAMIDC", "Using HTTPS Proxy: %s:%u",
                     client_config.proxyHost.c_str(), client_config.proxyPort);
    }

    return client_config;
}

RegisterClientResult BrowserIdcAuthPlugin:: GetRegisterClientResult() {
    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::RegisterClient");

    // Check whether a live RegisterClientResult exists in the cache
    RegisterClientResult cachedResult;
    if (GetRegisterClientCache().Get(m_registerClientCacheKey, cachedResult)) {
        RS_LOG_DEBUG("IAMIDC", "Valid RegisterClientResult found from cache");
        return cachedResult;
    }

    // If the cached RegisterClientResult is not found or has expired, call IdC and register new client
    RegisterClientRequest request;
    request.SetClientName(m_idcClientDisplayName);
    request.SetClientType(CLIENT_TYPE);
    Aws::Vector<Aws::String> idcScopes(1, REDSHIFT_IDC_CONNECT_SCOPE);
    request.SetScopes(idcScopes);
    request.SetIssuerUrl(m_argsMap[KEY_IDC_ISSUER_URL]);
    std::string redirectUri = REDIRECT_URI + ":" + m_argsMap[IAM_KEY_LISTEN_PORT];
    Aws::Vector<Aws::String> redirectUriVector(1, redirectUri);
    request.SetRedirectUris(redirectUriVector);
    Aws::Vector<Aws::String> grantTypes(1, AUTH_CODE_GRANT_TYPE);
    request.SetGrantTypes(grantTypes);

    RegisterClientOutcome outcome = pIdcClient_->RegisterClient(request);

    if(!outcome.IsSuccess()) {
        RS_LOG_DEBUG("IAMIDC", "Failed to register client with IdC");
        HandleRegisterClientError(outcome);
    }

    /* GetClientSecretExpiresAt is a Unix timestamp in seconds; the cache works in
       milliseconds. */
    GetRegisterClientCache().Put(
        m_registerClientCacheKey,
        outcome.GetResult(),
        static_cast<int64_t>(outcome.GetResult().GetClientSecretExpiresAt()) * 1000LL);

    return outcome.GetResult();
}

std::string BrowserIdcAuthPlugin::GenerateCodeVerifier() {
    std::string codeVerifier = "";
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> dis(0, BASE64_CHAR_LIST.size() - 1);

    for (int i = 0; i < CODE_VERIFIER_LENGTH; ++i) {
        codeVerifier += BASE64_CHAR_LIST[dis(gen)];
    }

    return codeVerifier;
}

std::string BrowserIdcAuthPlugin::GenerateCodeChallenge(const std::string& codeVerifier) {
    // Calculate SHA256 hash
    unsigned char sha256Hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(codeVerifier.c_str()), codeVerifier.length(), sha256Hash);

    return IAMUtils::base64urlEncode(sha256Hash, SHA256_DIGEST_LENGTH);
}

std::string BrowserIdcAuthPlugin::FetchAuthorizationCode(
    const std::string& codeChallenge,
    RegisterClientResult& registerClientResult) {
    //  Generate state to include in URI to prevent the cross-site request forgery attacks.
	std::string state = GenerateState();

	WEBServer srv(state, m_argsMap[IAM_KEY_LISTEN_PORT], m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT]);

	// Launch WEB Server to wait the response with the authorization code from authorize/ endpoint
	srv.LaunchServer();
    
    try
	{
        OpenBrowser(state, codeChallenge, registerClientResult);
	}
	catch (RsErrorException & e)
	{
		srv.Join();
		throw e;
	}

    srv.Join();

	if (srv.IsTimeout())
	{
		IAMUtils::ThrowConnectionExceptionWithInfo("Connection timeout. Please verify the connection settings.");
	}

    return srv.GetCode();
}

void BrowserIdcAuthPlugin::OpenBrowser(
    const std::string& state,
    const std::string& codeChallenge,
    RegisterClientResult& registerClientResult) {
    // Generate URI to request an authorization code
    const std::string idcHost = BuildOidcHostUrl(m_argsMap[KEY_IDC_REGION]);
    
    // Check if BuildOidcHostUrl returned empty string (error case)
    if (idcHost.empty()) {
        IAMUtils::ThrowConnectionExceptionWithInfo("Invalid or empty region provided for IdC authentication");
    }
    
    const std::string uri = CURRENT_INTERACTION_SCHEMA + "://" + idcHost +
        "/authorize?response_type=" + AUTH_CODE_PARAMETER_NAME +
        "&client_id=" + registerClientResult.GetClientId().c_str() +
        "&redirect_uri=" + REDIRECT_URI_URL + m_argsMap[IAM_KEY_LISTEN_PORT] +
        "&scopes=" + REDSHIFT_IDC_CONNECT_SCOPE_URL +
        "&state=" + state +
        "&code_challenge=" + codeChallenge +
        "&code_challenge_method=" + CHALLENGE_METHOD;

    // Enforce URL validation
    IAMUtils::ValidateURL(uri);

// LINUX is used in Mac build too, so order of LINUX and APPLE are important
#if (defined(_WIN32) || defined(_WIN64))
	try {
        LaunchBrowser(uri);
    } 
    catch(RsErrorException & e) {
        RS_LOG_ERROR("IAMIDC", "Unable to open the browser. Display environment is not supported");
    }
#elif (defined(__APPLE__) || defined(__MACH__) || defined(PLATFORM_DARWIN))
    try {
        LaunchBrowser(uri);
    } 
    catch(RsErrorException & e) {
        RS_LOG_ERROR("IAMIDC", "Unable to open the browser. Display environment is not supported");
    }
#elif (defined(LINUX) || defined(__linux__))
    char* display = std::getenv("DISPLAY");
    if (display == nullptr || std::strlen(display) == 0) {
        RS_LOG_ERROR("IAMIDC", "Unable to open the browser. Display environment is not supported");
    } 
    else {
        LaunchBrowser(uri);
    }
#endif
}

void BrowserIdcAuthPlugin::LaunchBrowser(const std::string &uri)
{
	RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::LaunchBrowser");

	//  Avoid system calls where possible for LOGIN_URL to help avoid possible remote code execution
// LINUX is used in Mac build too, so order of LINUX and APPLE are important
#if (defined(_WIN32) || defined(_WIN64))
	if (static_cast<int>(
		reinterpret_cast<intptr_t>(
			ShellExecute(
				NULL,
				NULL,
				uri.c_str(),
				NULL,
				NULL,
				SW_SHOWNORMAL))) <= 32)
#elif (defined(__APPLE__) || defined(__MACH__) || defined(PLATFORM_DARWIN))
	CFURLRef url = CFURLCreateWithBytes(
		NULL,                        // allocator
		(UInt8*)uri.c_str(),         // URLBytes
		uri.length(),                // length
		kCFStringEncodingASCII,      // encoding
		NULL                         // baseURL
	);
	if (url)
	{
		LSOpenCFURLRef(url, 0);
		CFRelease(url);
	}
	else
#elif (defined(LINUX) || defined(__linux__))

    rs_string open_uri = command_ + uri + subcommand_;

    if (system(open_uri.c_str()) == -1)
#endif
	{
        RS_LOG_ERROR("IAMIDC", "Failed to open the URL in a web browser");
		IAMUtils::ThrowConnectionExceptionWithInfo("Couldn't open a URI or some error occurred.");
	}
}

 std::string BrowserIdcAuthPlugin::FetchAccessToken(
    const RegisterClientResult &in_registerClientResult,
    const std::string &authCode,
    const std::string &codeVerifier) {

    RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::FetchAccessToken");

    int browser_auth_timeout_in_sec = std::stoi(m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT]);
    auto pollingEndTime = system_clock::now() + seconds(browser_auth_timeout_in_sec);

    CreateTokenRequest request;
    request.WithClientId(in_registerClientResult.GetClientId());
    request.WithClientSecret(in_registerClientResult.GetClientSecret());
    request.WithCode(authCode);
    request.WithGrantType(AUTH_CODE_GRANT_TYPE);
    request.WithCodeVerifier(codeVerifier);
    std::string redirectUri = REDIRECT_URI + ":" + m_argsMap[IAM_KEY_LISTEN_PORT];

    request.WithRedirectUri(redirectUri);
    while (system_clock::now() < pollingEndTime) {
        CreateTokenOutcome createTokenOutcome = pIdcClient_->CreateToken(request);

        if(createTokenOutcome.IsSuccess()) {
            RS_LOG_DEBUG("IAMIDC", "Fetched an IdC token successfully");
            return ProcessCreateTokenResult(createTokenOutcome.GetResult());
        } 
        else {
            const auto errorType = createTokenOutcome.GetError().GetErrorType();
            if (errorType == Aws::SSOOIDC::SSOOIDCErrors::AUTHORIZATION_PENDING) {
                RS_LOG_DEBUG("IAMIDC", "Browser authorization pending from user");
                std::this_thread::sleep_for(seconds(REQUEST_CREATE_TOKEN_INTERVAL));
            } 
            else {
                HandleCreateTokenError(createTokenOutcome);
            }
        }
    }

    // Failed to get access token because of polling timeout
    IAMUtils::ThrowConnectionExceptionWithInfo(
        "IdC authentication failed : The request timed out. Authentication "
        "wasn't completed.");
}

std::string BrowserIdcAuthPlugin::GenerateState()
{
	RS_LOG_DEBUG("IAMIDC", "BrowserIdcAuthPlugin::GenerateState");

	const int chars_size = (sizeof(STATE_CHAR_LIST) / sizeof(*STATE_CHAR_LIST)) - 1;
	const int rand_size = GenerateRandomInteger(9, chars_size - 1);
	std::string state;

	state.reserve(rand_size);

	for (int i = 0; i < rand_size; ++i)
	{
		state.push_back(STATE_CHAR_LIST[GenerateRandomInteger(0, rand_size)]);
	}

	return state;
}

int BrowserIdcAuthPlugin::GenerateRandomInteger(int low, int high)
{
	std::random_device rd;
	std::mt19937 generator(rd());
	std::uniform_int_distribution<> dist(low, high);

	return dist(generator);
}

void BrowserIdcAuthPlugin::HandleRegisterClientError(const RegisterClientOutcome &outcome) {
    switch (outcome.GetError().GetErrorType()) {
    case Aws::SSOOIDC::SSOOIDCErrors::INVALID_REDIRECT_URI:
        LogFailureResponse(
            outcome, "Error: Invalid redirect URI provided");
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed: Invalid redirect URI provided.");
        break;
    case Aws::SSOOIDC::SSOOIDCErrors::INVALID_REQUEST_REGION:
        LogFailureResponse(
            outcome, "Error: Invalid IdC region provided");
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed: Invalid IdC region provided.");
        break;
    default:
        LogFailureResponse(outcome, "Error: Unexpected register client error");
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed: There was an error during "
            "authentication.");
    }
}

void BrowserIdcAuthPlugin::HandleCreateTokenError(
    const CreateTokenOutcome &outcome) {
    switch (outcome.GetError().GetErrorType()) {
    case Aws::SSOOIDC::SSOOIDCErrors::SLOW_DOWN:
        LogFailureResponse(
            outcome, "Error: Too frequent createToken requests made by client");
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed: Requests to the IdC service are too "
            "frequent.");
        break;
    case Aws::SSOOIDC::SSOOIDCErrors::ACCESS_DENIED:
        LogFailureResponse(outcome, "Error: Access denied, please ensure app "
                                    "assignment is done for the user");
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed: You don't have sufficient permission "
            "to perform the action.");
        break;
    case Aws::SSOOIDC::SSOOIDCErrors::INTERNAL_SERVER:
        LogFailureResponse(outcome, "Error: Server error in creating token");
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed: An error occurred during the "
            "create token request.");
        break;
    default:
        LogFailureResponse(outcome, "Error: Unexpected error in create token");
        IAMUtils::ThrowConnectionExceptionWithInfo(
            "IdC authentication failed: There was an error during "
            "authentication.");
    }
}
std::string BrowserIdcAuthPlugin::BuildOidcHostUrl(const std::string& idcRegion) {
    if (idcRegion.empty()) {
        // Return empty string instead of throwing to avoid SDK boundary issues
        return "";
    }
    
    std::string normalizedRegion = idcRegion;
    std::transform(normalizedRegion.begin(), normalizedRegion.end(), normalizedRegion.begin(), 
                   [](unsigned char c){ return std::tolower(c); });
    
    // Trim whitespace
    normalizedRegion.erase(0, normalizedRegion.find_first_not_of(" \t\r\n"));
    size_t lastPos = normalizedRegion.find_last_not_of(" \t\r\n");
    if (lastPos != std::string::npos) {
        normalizedRegion.erase(lastPos + 1);
    }
    
    if (normalizedRegion.empty()) {
        // Return empty string instead of throwing to avoid SDK boundary issues
        return "";
    }
    
    // Validate region format to prevent injection attacks. Cache identity
    // normalization applies the same pattern, so the two cannot drift.
    static const std::regex regionPattern{
        std::string(AuthCache::kAwsRegionPattern)};
    bool isValidRegion = std::regex_match(normalizedRegion, regionPattern);
    
    if (!isValidRegion) {
        // Return empty string instead of throwing to avoid SDK boundary issues
        return "";
    }
    
    const std::string& domain = (normalizedRegion.substr(0, 3) == "cn-") ? AMAZON_CHINA_SCHEMA : AMAZON_COM_SCHEMA;
    return OIDC_SCHEMA + "." + normalizedRegion + "." + domain;
}
