#ifndef _CREDENTIAL_CACHE_KEY_H_
#define _CREDENTIAL_CACHE_KEY_H_

#include "CacheKeyEncoder.h"
#include "RsSettings.h"

#include <rslog.h>

#if defined(WIN32) || defined(_WIN64)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <lmcons.h>
#else
#include <unistd.h>
#endif

namespace Redshift
{
namespace IamSupport
{
    /// The AuthType value that selects profile based authentication. Spelled here rather
    /// than taken from RsIamHelper.h, which pulls in the ODBC headers.
    /* inline rather than static so that the inline function below names one entity across
       every translation unit that includes this header. */
    inline constexpr char CACHE_KEY_AUTH_TYPE_PROFILE[] = "Profile";

    /// @brief Whether credentials resolved for the given connection may be cached.
    ///
    /// A connection that names an AWS profile, or that sets the InstanceProfile property,
    /// is not cached, and a connection can ask for the cache not to be used at all. Both
    /// the store and the lookup apply this, so that an entry which could never be read is
    /// not stored and does not take up a slot that a usable entry needs.
    ///
    /// The InstanceProfile property is what is tested here, not the AuthType value of the
    /// same name: AuthType is taken as given and is not normalized, so AuthType set to
    /// InstanceProfile resolves credentials from instance metadata and is still cached.
    /// Those credentials belong to the host rather than to anything the connection names,
    /// so two connections sharing a key resolve the same role either way; the entry can
    /// outlive a change to the role attached to the instance, until it expires.
    ///
    /// A connection that names no AWS credentials at all is cached, and what the AWS SDK
    /// then resolves from the ambient environment - environment variables, the shared
    /// credentials file, instance metadata - is not something the connection parameters
    /// describe, so the key cannot tell two such environments apart. That is unchanged
    /// here. An application that varies the environment between connections and needs the
    /// results kept apart can set DisableCache, with one caveat worth knowing before
    /// relying on it: the flag is mapped onto the settings only on the IAM branch, so a
    /// BrowserIdcAuthPlugin connection is cached whether or not it is set. IdpTokenAuthPlugin
    /// is not affected - SetIamSettings forces the flag for it. Making DisableCache reachable
    /// on the BrowserIdcAuthPlugin path is a separate change.
    ///
    /// @param in_settings      Connection settings.
    ///
    /// @return true if the credentials may be cached, else false.
    inline bool IsCredentialCachingAllowed(const RsSettings& in_settings)
    {
        return !in_settings.m_disableCache
            && in_settings.m_authType != CACHE_KEY_AUTH_TYPE_PROFILE
            && in_settings.m_awsProfile.empty()
            && !in_settings.m_useInstanceProfile;
    }

    /// @brief Add a wide component to the key.
    ///
    /// Encodes the value's own bytes rather than a UTF-8 conversion of it.
    /// IAMUtils::convertToUTF8 returns the empty string for every input it cannot convert,
    /// which would put "not set", "converts to nothing" and each distinct value whose
    /// conversion fails onto one component. The credential request is still built from the
    /// value itself, and for m_dbGroups from a conversion applied one token at a time,
    /// which keeps the tokens either side of the one that failed - so a key built from the
    /// whole-string conversion can stop distinguishing two connections that go on to be
    /// issued credentials carrying different group membership.
    ///
    /// The byte image is only meaningful within one process, which is the only place the
    /// key is used.
    ///
    /// @param io_encoder       The encoder to append to.
    /// @param in_value         The component value.
    inline void AddWideCacheKeyComponent(
        CacheKeyEncoder& io_encoder,
        const rs_wstring& in_value)
    {
        io_encoder.Add(
            rs_string(
                reinterpret_cast<const char*>(in_value.data()),
                in_value.size() * sizeof(rs_wstring::value_type)));
    }

    /// @brief Add the identity of the OS user the driver is running as to the key.
    ///
    /// On Windows this is the user of the calling thread, which an application is free to
    /// change between connections. On other platforms it is the effective user id.
    ///
    /// Note that the Windows failure path below encodes an absent component, which is the
    /// same component for every caller whose lookup fails, so two OS users could share an
    /// entry if GetUserNameA failed for both. Declining to cache at all would need the
    /// failure carried out to IsCredentialCachingAllowed, which is left for a change that
    /// can be exercised on Windows.
    ///
    /// @param io_encoder       The encoder to append to.
    inline void AddOsUserCacheKeyComponent(CacheKeyEncoder& io_encoder)
    {
#if defined(WIN32) || defined(_WIN64)
        char uname[UNLEN + 1];
        DWORD unameLength = UNLEN + 1;
        if (GetUserNameA(uname, &unameLength) == 0)
        {
            RS_LOG_DEBUG(
                "IAMHLP",
                "BuildCredentialCacheKey failed to retrieve Windows username, error: %lu",
                GetLastError());

            io_encoder.AddAbsent();
        }
        else
        {
            io_encoder.Add(rs_string(uname));
        }
#else
        io_encoder.AddNumber(static_cast<long long>(geteuid()));
#endif
    }

    /// @brief Build the key the credentials resolved for a connection are cached under.
    ///
    /// Update this function every time an IAM related connection attribute is added. The
    /// key has to cover every connection parameter that decides which credentials a
    /// connection receives, because a lookup that matches hands the caller the cached
    /// credentials and skips authentication entirely. The components are length-prefixed
    /// and hashed, so neither can a component boundary be shifted nor are the values
    /// themselves retained as keys.
    ///
    /// Not every RsSettings member belongs here. The ones that do are those that change
    /// which credentials come back; the many that describe ODBC behaviour instead - fetch
    /// mode, type exposure, keepalives, buffer limits - do not, and the database proxy
    /// settings are excluded deliberately because they configure the database connection
    /// rather than the credential request.
    ///
    /// A member left out is not a compile error, so add a case to the per-parameter test in
    /// unittest/iam_credential_cache_key_test.cpp alongside any component added here. That
    /// test is what fails if a credential-determining parameter stops taking part; without
    /// it, the omission silently lets two connections share one entry.
    ///
    /// @param in_settings      Connection settings.
    ///
    /// @return The key used to store and retrieve the cached credentials.
    inline rs_string BuildCredentialCacheKey(const RsSettings& in_settings)
    {
        CacheKeyEncoder encoder;

        // The OS user the driver runs as.
        AddOsUserCacheKeyComponent(encoder);

        /* The IamAuth connection flag. It takes part in the key because it selects which
           branch of SetIamSettings populates the settings, and so which parameters the
           credentials are resolved from. It does not by itself say whether the connection
           takes the IAM or the native path - BrowserAzureADOAuth2 takes the native path
           with the flag set - so it is m_pluginName, also part of the key, that keeps the
           two paths' entries apart. */
        encoder.AddBool(in_settings.m_iamAuth);

        // Connection target and database credentials.
        encoder.Add(in_settings.m_host);
        encoder.AddNumber(in_settings.m_port);
        encoder.Add(in_settings.m_username);
        encoder.Add(in_settings.m_password);
        encoder.Add(in_settings.m_database);
        encoder.Add(in_settings.m_sslMode);
        encoder.AddBool(in_settings.m_disableCache);
        /* A connection that opted into persistent caching can put a restored token into
           this cache, so a later connection that opted out, or set DisableCache on the
           native route, must not be served that entry. */
        encoder.AddBool(in_settings.m_enablePersistentCache);
        encoder.AddBool(in_settings.m_disablePersistentCache);
        encoder.Add(in_settings.m_managedVpcUrl);

        // HTTPS proxy used to reach the IdP and the AWS endpoints.
        encoder.Add(in_settings.m_httpsProxyHost);
        encoder.AddNumber(in_settings.m_httpsProxyPort);
        encoder.Add(in_settings.m_httpsProxyUsername);
        encoder.Add(in_settings.m_httpsProxyPassword);
        encoder.AddBool(in_settings.m_useProxyForIdpAuth);

        // AWS credentials and the cluster the credentials are requested for.
        encoder.Add(in_settings.m_accessKeyID);
        encoder.Add(in_settings.m_secretAccessKey);
        encoder.Add(in_settings.m_sessionToken);
        encoder.Add(in_settings.m_awsRegion);
        encoder.Add(in_settings.m_clusterIdentifer);
        encoder.Add(in_settings.m_awsProfile);
        encoder.Add(in_settings.m_acctId);
        encoder.Add(in_settings.m_workGroup);
        encoder.AddBool(in_settings.m_isServerless);
        encoder.AddBool(in_settings.m_isCname);
        encoder.Add(in_settings.m_authType);
        encoder.Add(in_settings.m_authProfile);
        AddWideCacheKeyComponent(encoder, in_settings.m_endpointUrl);
        AddWideCacheKeyComponent(encoder, in_settings.m_stsEndpointUrl);
        encoder.AddNumber(in_settings.m_stsConnectionTimeout);
        encoder.AddBool(in_settings.m_useInstanceProfile);

        // What the issued database credentials are asked to grant.
        encoder.Add(in_settings.m_dbUser);
        AddWideCacheKeyComponent(encoder, in_settings.m_dbGroups);
        encoder.Add(in_settings.m_dbGroupsFilter);
        encoder.AddBool(in_settings.m_forceLowercase);
        encoder.AddBool(in_settings.m_userAutoCreate);
        encoder.AddBool(in_settings.m_groupFederation);
        encoder.AddNumber(in_settings.m_accessDuration);
        encoder.AddNumber(in_settings.m_duration);

        // The identity provider and the plugin that talks to it.
        AddWideCacheKeyComponent(encoder, in_settings.m_pluginName);
        AddWideCacheKeyComponent(encoder, in_settings.m_idpHost);
        encoder.AddNumber(in_settings.m_idpPort);
        encoder.Add(in_settings.m_idpTenant);
        encoder.Add(in_settings.m_idpPartition);
        encoder.AddNumber(in_settings.m_idp_response_timeout);
        encoder.Add(in_settings.m_login_url);
        encoder.AddNumber(in_settings.m_listen_port);
        encoder.Add(in_settings.m_clientId);
        encoder.Add(in_settings.m_clientSecret);
        encoder.Add(in_settings.m_scope);
        AddWideCacheKeyComponent(encoder, in_settings.m_appId);
        encoder.Add(in_settings.m_oktaAppName);
        encoder.Add(in_settings.m_partnerSpid);
        encoder.Add(in_settings.m_loginToRp);
        AddWideCacheKeyComponent(encoder, in_settings.m_preferredRole);
        encoder.Add(in_settings.m_role_arn);
        encoder.Add(in_settings.m_role_session_name);
        encoder.Add(in_settings.m_web_identity_token);
        encoder.Add(in_settings.m_idpAuthToken);
        encoder.AddBool(in_settings.m_sslInsecure);
        encoder.Add(in_settings.m_caPath);
        encoder.Add(in_settings.m_caFile);

        // IAM Identity Center.
        encoder.Add(in_settings.m_issuerUrl);
        encoder.Add(in_settings.m_idcRegion);
        encoder.Add(in_settings.m_idcClientDisplayName);

        /* Deliberately left out:
           - m_idpAuthTokenType. The driver copies the token type it received from
             authentication back into the connection properties (see copyIdpTokenType in
             rsconnect.cpp), so the value present when an entry is stored is not the value
             present when the next connection on the same handle looks it up. It is only
             read by IdpTokenAuthPlugin, for which caching is off either way.
           - m_proxyHost, m_proxyPort and m_proxyCredentials. These configure the TCP proxy
             used for the database connection, not the credential request.

           Note that m_web_identity_token, which is part of the key above, is written back
           the same way: copyIdpToken stores the token obtained by the IdC and native
           AzureAD paths into the same connection property the key reads it from. It stays
           in the key because for the JWT plugins the caller-supplied token is what decides
           which credentials come back, so a key without it would serve one token's
           credentials to a connection presenting another. The cost is that a second
           connection on the same handle, on a path that writes the token back, computes a
           different key and authenticates again rather than being served the first
           connection's entry. Connections carrying a DSN are unaffected, because the
           connection properties are reallocated per connection. */

        return encoder.Encode();
    }
}
}

#endif
