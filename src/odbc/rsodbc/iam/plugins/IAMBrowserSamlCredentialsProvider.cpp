#include "IAMBrowserSamlCredentialsProvider.h"
#include "rs_secure_zero.h"
#include "IAMUtils.h"
#include "IAMHttpClient.h"
#include "WEBServer.h"

#include "../cache/BrowserSamlCacheContext.h"
#include "../cache/PersistentAuthCacheRuntime.h"

#include <aws/core/auth/AWSCredentialsProvider.h>
#include <aws/core/client/ClientConfiguration.h>
#include <aws/core/http/HttpClient.h>
#include <aws/core/http/HttpClientFactory.h>
#include <aws/core/http/HttpRequest.h>
#include <aws/core/http/HttpResponse.h>
#include <aws/core/utils/base64/Base64.h>
#include <aws/core/utils/json/JsonSerializer.h>
#include <aws/core/utils/StringUtils.h>

#include <random>
#include <sstream>
#include <unordered_map>

#if (defined(_WIN32) || defined(_WIN64))
#include <shellapi.h>
#elif (defined(__APPLE__) || defined(__MACH__) || defined(PLATFORM_DARWIN))
#include <CoreFoundation/CFBundle.h>
#include <ApplicationServices/ApplicationServices.h>
#endif

using namespace Redshift::IamSupport;
using namespace Aws::Auth;
using namespace Aws::Client;
using namespace Aws::Utils;
using namespace Aws::Http;

namespace
{
    /** Seconds allowed for the browser callback server to begin listening. */
    static const int SERVER_START_TIMEOUT = 10;

    /** Temporary SDK string copy that clears secret bytes on destruction. */
    class ScopedSecretText final
    {
    public:
        /** Copies one secret byte buffer for SDK setter compatibility. */
        explicit ScopedSecretText(const AuthCache::SecretBytes& in_bytes) :
            m_text(reinterpret_cast<const char*>(in_bytes.Data()),
                   in_bytes.Size())
        {
        }

        ScopedSecretText(const ScopedSecretText&) = delete;
        ScopedSecretText& operator=(const ScopedSecretText&) = delete;

        /** Clears the temporary string allocation before release. */
        ~ScopedSecretText() noexcept
        {
            if (!m_text.empty())
            {
                rs_secure_zero(&m_text[0], m_text.size());
            }
        }

        /** Returns the temporary string for an immediate SDK copy. */
        const rs_string& Text() const noexcept { return m_text; }

    private:
        rs_string m_text;
    };
}

////////////////////////////////////////////////////////////////////////////////////////////////////
IAMBrowserSamlCredentialsProvider::IAMBrowserSamlCredentialsProvider(
        const IAMConfiguration& in_config,
    const std::map<rs_string, rs_string>& in_argsMap) :
    IAMSamlPluginCredentialsProvider( in_config, in_argsMap)
{
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::IAMBrowserSamlCredentialsProvider");

    InitArgumentsMap();

    // Activate only for direct BrowserSAML, explicit opt-in, and no override.
    const bool persistentCacheActive =
        AuthCache::PersistentBrowserSamlCacheActivates(
            m_config.GetPluginName(), m_config.GetAuthProfile(),
            m_config.GetEnablePersistentCache(),
            m_config.GetDisableCache());
    RS_LOG_DEBUG(
        "IAMCACHE",
        "BrowserSAML persistent cache activation: requested=%s, "
        "disabled=%s, active=%s",
        m_config.GetEnablePersistentCache() ? "true" : "false",
        m_config.GetDisableCache() ? "true" : "false",
        persistentCacheActive ? "true" : "false");
    if (persistentCacheActive)
    {
        m_cacheRuntime =
            AuthCache::CreatePlatformPersistentAuthCacheRuntime();
        RS_LOG_DEBUG("IAMCACHE", "BrowserSAML persistent cache runtime: %s",
                     m_cacheRuntime ? "available" : "unavailable");
    }
}

void IAMBrowserSamlCredentialsProvider::OnSamlRoleSelected(
    const rs_string& in_roleArn,
    const rs_string& in_principalArn) noexcept
{
    try
    {
        rs_string roleArn(in_roleArn);
        rs_string principalArn(in_principalArn);
        m_selectedRoleArn.swap(roleArn);
        m_selectedPrincipalArn.swap(principalArn);
    }
    catch (...)
    {
        // Capturing persistence metadata must not turn successful STS auth into
        // a connection failure.
        m_selectedRoleArn.clear();
        m_selectedPrincipalArn.clear();
    }
}

void IAMBrowserSamlCredentialsProvider::SetPersistentCacheRuntime(
    std::unique_ptr<AuthCache::PersistentAuthCacheRuntime> in_runtime) noexcept
{
    m_cacheRuntime = std::move(in_runtime);
}

bool IAMBrowserSamlCredentialsProvider::PreserveStsExpiration() const noexcept
{
    return m_cacheRuntime != nullptr;
}

bool IAMBrowserSamlCredentialsProvider::BuildCacheRequest(
    AuthCache::CacheRequest& out_request, const char*& out_reason) const
{
    out_reason = "none";
    try
    {
        // These two paths send no database user with the credential request,
        // so Redshift derives the database identity from the role session
        // rather than from a connection setting. Nothing available here
        // identifies that identity, so the context cannot bind it.
        if (m_config.GetGroupFederation())
        {
            out_reason = "group_federation";
            return false;
        }
        if (m_config.GetIsServerless())
        {
            out_reason = "serverless";
            return false;
        }

        // Follow the existing authentication flow's sources: plug-in
        // arguments/defaults come from m_argsMap; target and session settings
        // come from m_config.
        AuthCache::BrowserSamlContextInputs inputs;
        const auto login = m_argsMap.find(IAM_KEY_LOGIN_URL);
        inputs.loginUrl =
            login == m_argsMap.end() ? rs_string() : login->second;
        inputs.endpointHost = m_config.GetHost();
        inputs.region = m_config.GetRegion();
        inputs.database = m_config.GetDatabase();
        inputs.isServerless = m_config.GetIsServerless();
        inputs.targetName = inputs.isServerless ? m_config.GetWorkgroup()
                                                : m_config.GetClusterId();
        inputs.isCname = m_config.GetIsCname();
        const auto preferredRole = m_argsMap.find(IAM_KEY_PREFERRED_ROLE);
        if (preferredRole != m_argsMap.end())
        {
            inputs.preferredRole = preferredRole->second;
        }
        inputs.requestedDbUser = m_config.GetDbUser();
        inputs.requestedDbGroups = m_config.GetDbGroups();
        inputs.forceLowercase = m_config.GetForceLowercase();
        inputs.autoCreate = m_config.GetAutoCreate();
        inputs.groupFederation = m_config.GetGroupFederation();
        if (!m_dbGroupsFilter.empty())
        {
            inputs.dbGroupsFilter = m_dbGroupsFilter;
        }
        inputs.stsEndpointUrl = m_config.GetStsEndpointUrl();
        inputs.redshiftEndpointUrl = m_config.GetEndpointUrl();
        const int duration = GetAssumeRoleDurationSeconds();
        if (duration > 0)
        {
            inputs.requestedStsDurationSeconds = duration;
        }

        std::optional<std::vector<uint8_t>> context =
            AuthCache::BuildBrowserSamlAcquisitionContext(inputs);
        if (!context)
        {
            // Names the ineligible input group, never a value.
            out_reason = IAMUtils::rs_trim(
                             m_argsMap.count(IAM_KEY_PREFERRED_ROLE)
                                 ? m_argsMap.at(IAM_KEY_PREFERRED_ROLE)
                                 : rs_string())
                             .empty()
                             ? "preferred_role_absent"
                             : "context";
            return false;
        }

        // ValidateArgumentsMap supplies the same timeout used by WEBServer.
        const auto timeout = m_argsMap.find(IAM_KEY_IDP_RESPONSE_TIMEOUT);
        if (timeout == m_argsMap.end())
        {
            out_reason = "timeout_absent";
            return false;
        }
        int timeoutSeconds = 0;
        try
        {
            timeoutSeconds = std::stoi(timeout->second);
        }
        catch (...)
        {
            out_reason = "timeout_malformed";
            return false;
        }
        if (timeoutSeconds <= 0)
        {
            out_reason = "timeout_invalid";
            return false;
        }
        out_request.context = std::move(*context);
        out_request.method = AuthCache::AuthMethod::BrowserSaml;
        out_request.idpResponseTimeoutSeconds =
            static_cast<uint32_t>(timeoutSeconds);
        out_request.minimumRemainingLifetimeMillis =
            AuthCache::kMinimumRemainingLifetimeMillis;
        out_request.outerDeadline.reset();
        return true;
    }
    catch (...)
    {
        // Reached only by an unexpected failure such as allocation, so it
        // must not be reported as any specific ineligible setting.
        out_reason = "exception";
        return false;
    }
}

AuthCache::AuthState IAMBrowserSamlCredentialsProvider::BuildFreshState(
    const AWSCredentials& in_credentials) const
{
    AuthCache::AuthState state;
    if (m_selectedRoleArn.empty() || m_selectedPrincipalArn.empty())
    {
        return state;
    }

    // The effective database context must equal the connection settings the
    // acquisition context binds. A configured value always wins over the
    // assertion, so a difference means the assertion supplied this field and
    // the context does not cover it.
    if (m_credentials.GetDbUser() != m_config.GetDbUser() ||
        m_credentials.GetDbGroups() != m_config.GetDbGroups() ||
        m_credentials.GetForceLowercase() != m_config.GetForceLowercase() ||
        m_credentials.GetAutoCreate() != m_config.GetAutoCreate())
    {
        return state;
    }

    // Persist exact STS expiry, credential bytes, and effective final context.
    state.kind = AuthCache::CredentialKind::AwsRoleSession;
    state.expirationUtcMillis = in_credentials.GetExpiration().Millis();
    state.accessKeyId = AuthCache::SecretBytes::FromString(
        in_credentials.GetAWSAccessKeyId());
    state.secretAccessKey = AuthCache::SecretBytes::FromString(
        in_credentials.GetAWSSecretKey());
    state.sessionToken = AuthCache::SecretBytes::FromString(
        in_credentials.GetSessionToken());
    state.dbUser = m_credentials.GetDbUser();
    state.dbGroups =
        AuthCache::SplitEffectiveDbGroups(m_credentials.GetDbGroups());
    state.forceLowercase = m_credentials.GetForceLowercase();
    state.autoCreate = m_credentials.GetAutoCreate();
    state.roleArn = m_selectedRoleArn;
    state.principalArn = m_selectedPrincipalArn;
    return state;
}

bool IAMBrowserSamlCredentialsProvider::RestoreState(
    AuthCache::AuthState&& io_state,
    AWSCredentials& out_credentials)
{
    if (!AuthCache::IsValidAuthState(
            io_state, AuthCache::AuthMethod::BrowserSaml))
    {
        return false;
    }

    // Convert secret buffers only for the immediate SDK credential copy.
    const ScopedSecretText accessKey(io_state.accessKeyId);
    const ScopedSecretText secretKey(io_state.secretAccessKey);
    const ScopedSecretText sessionToken(io_state.sessionToken);

    AWSCredentials credentials;
    credentials.SetExpiration(
        Aws::Utils::DateTime(io_state.expirationUtcMillis));
    credentials.SetAWSSecretKey(secretKey.Text());
    credentials.SetSessionToken(sessionToken.Text());
    credentials.SetAWSAccessKeyId(accessKey.Text());

    const rs_string dbUser = io_state.dbUser;
    const rs_string dbGroups =
        AuthCache::JoinEffectiveDbGroups(io_state.dbGroups);

    // Apply final SAML settings after all credential and context copies succeed.
    IAMCredentials holder;
    holder.SetAWSCredentials(credentials);
    holder.SetDbUser(dbUser);
    holder.SetDbGroups(dbGroups);
    holder.SetForceLowercase(io_state.forceLowercase);
    holder.SetAutoCreate(io_state.autoCreate);

    m_credentials = holder;
    out_credentials = std::move(credentials);
    return true;
}

bool IAMBrowserSamlCredentialsProvider::TryPersistentCache(
    AWSCredentials& out_credentials)
{
    if (!m_cacheRuntime)
    {
        return false;
    }

    AuthCache::CacheRequest request;
    const char* bypassReason = "none";
    if (!BuildCacheRequest(request, bypassReason))
    {
        try
        {
            RS_LOG_DEBUG("IAMCRD",
                         "Persistent cache bypassed: reason=%s",
                         bypassReason);
        }
        catch (...)
        {
            // Diagnostics never change cache or authentication outcomes.
        }
        return false;
    }

    AWSCredentials acquiredCredentials;
    // Let the coordinator restore state or serialize one browser acquisition.
    AuthCache::CacheResult result = m_cacheRuntime->Cache().GetOrAcquire(
        request, [this, &acquiredCredentials]() {
            m_selectedRoleArn.clear();
            m_selectedPrincipalArn.clear();
            acquiredCredentials = AcquireFreshSamlCredentials();
            try
            {
                return BuildFreshState(acquiredCredentials);
            }
            catch (...)
            {
                // Authentication succeeded; persistence remains best effort.
                return AuthCache::AuthState();
            }
        });

    // Fresh results already updated provider-local state in the callback.
    if (result.source == AuthCache::CacheSource::Fresh)
    {
        out_credentials = std::move(acquiredCredentials);
        return true;
    }

    if (result.source != AuthCache::CacheSource::Persistent || !result.state)
    {
        return false;
    }

    // A restored record still fails open to the unchanged browser flow.
    try
    {
        return RestoreState(std::move(*result.state), out_credentials);
    }
    catch (...)
    {
        return false;
    }
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void IAMBrowserSamlCredentialsProvider::InitArgumentsMap()
{
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::InitArgumentsMap");
    
    /* We grab the parameters needed to get the SAML Assertion and get the temporary IAM Credentials.
    We are using the base class implementation but we override for logging purposes. */
    IAMPluginCredentialsProvider::InitArgumentsMap();
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void IAMBrowserSamlCredentialsProvider::ValidateArgumentsMap()
{
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::ValidateArgumentsMap");
    
    /* We validate the parameters passed in and make sure we have the required fields. */
    if (!m_argsMap.count(IAM_KEY_LOGIN_URL))
    {
        IAMUtils::ThrowConnectionExceptionWithInfo("Authentication failed, please verify that LOGIN_URL is provided.");
    }
	else
	{
		// Enforce URL regex in LOGIN_URL to avoid possible remote code execution
		IAMUtils::ValidateURL(m_argsMap[IAM_KEY_LOGIN_URL]);
	}


    /* Use default timeout parameter if user didn't provide timeout in configuration field. */
    if (!m_argsMap.count(IAM_KEY_IDP_RESPONSE_TIMEOUT))
    {
        m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT] = std::to_string(IAM_DEFAULT_BROWSER_PLUGIN_TIMEOUT);
    }
    /* Use default listen port parameter if user didn't provide listen port in configuration field. */
    if (!m_argsMap.count(IAM_KEY_LISTEN_PORT))
    {
        m_argsMap[IAM_KEY_LISTEN_PORT] = std::to_string(IAM_DEFAULT_LISTEN_PORT);
    }
}

////////////////////////////////////////////////////////////////////////////////////////////////////
rs_string IAMBrowserSamlCredentialsProvider::GetSamlAssertion()
{
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::GetSamlAssertion");
    
    /* All plugins must have this method implemented. We need to return the SAML Response back to base class.
    It is also good to make an entrance log to this method. */
    return RequestSamlAssertion();
}

////////////////////////////////////////////////////////////////////////////////////////////////////
int IAMBrowserSamlCredentialsProvider::GenerateRandomInteger(int low, int high)
 {
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::GenerateLength");

    std::random_device rd;
    std::mt19937 generator(rd());
    std::uniform_int_distribution<> dist(low, high);

    return dist(generator);
}

////////////////////////////////////////////////////////////////////////////////////////////////////
rs_string IAMBrowserSamlCredentialsProvider::GenerateState()
{
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::GenerateState");

    const char chars[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    const int chars_size = (sizeof(chars) / sizeof(*chars)) - 1;
    const int rand_size = GenerateRandomInteger(9, chars_size - 1);
    rs_string state;

    state.reserve(rand_size);

    for (int i = 0; i < rand_size; ++i)
    {
        state.push_back(chars[GenerateRandomInteger(0, rand_size)]);
    }

    return state;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void IAMBrowserSamlCredentialsProvider::LaunchBrowser(const rs_string& uri)
{
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::LaunchBrowser");

	// Avoid system calls where possible for LOGIN_URL to help avoid possible remote code execution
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
        IAMUtils::ThrowConnectionExceptionWithInfo("Couldn't open a URI or some error occurred.");
    }
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void IAMBrowserSamlCredentialsProvider::EraseLineFeeds(rs_string& str)
{
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::EraseLineFeeds");

    const rs_string linefeed = "\r\n";
    size_t pos = 0;

    while ((pos = str.find(linefeed)) != std::string::npos)
    {
        str.erase(pos, linefeed.size());
    }
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void IAMBrowserSamlCredentialsProvider::WaitForServer(WEBServer& srv)
{
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::WaitForServer");

    auto start = std::chrono::system_clock::now();

    while ((std::chrono::system_clock::now() - start < std::chrono::seconds(SERVER_START_TIMEOUT)) && !srv.IsListening())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    if (!srv.IsListening())
    {
        IAMUtils::ThrowConnectionExceptionWithInfo("Server couldn't start listening.");
    }
}

////////////////////////////////////////////////////////////////////////////////////////////////////
rs_string IAMBrowserSamlCredentialsProvider::RequestSamlAssertion()
{
    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::RequestSamlAssertion");
    
    /*  Generate state to include in URI to prevent the cross-site request forgery attacks.
    This state will be verified in the token response.  */
    rs_string state = GenerateState();
    
    WEBServer srv(state,
    m_argsMap[IAM_KEY_LISTEN_PORT],
    m_argsMap[IAM_KEY_IDP_RESPONSE_TIMEOUT]);
    
    /* Launch WEB Server to wait for the SAML response. */
    srv.LaunchServer();
    
	try
	{
		WaitForServer(srv);

		LaunchBrowser(m_argsMap[IAM_KEY_LOGIN_URL]);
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
    
    rs_string SAMLResponse(srv.GetSamlResponse());
    
    SAMLResponse = StringUtils::URLDecode(SAMLResponse.c_str());

    EraseLineFeeds(SAMLResponse);

    RS_LOG_DEBUG("IAMCRD", "IAMBrowserSamlCredentialsProvider::RequestSamlAssertion %zu\n",
        SAMLResponse.length());
    
    return SAMLResponse;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
IAMBrowserSamlCredentialsProvider::~IAMBrowserSamlCredentialsProvider()
{
    ; // Do nothing.
}
