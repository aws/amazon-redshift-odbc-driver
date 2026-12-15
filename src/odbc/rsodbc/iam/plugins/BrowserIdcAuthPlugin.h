#ifndef _BrowserIdcAuthPlugin_H_
#define _BrowserIdcAuthPlugin_H_
	 
#include "NativePluginCredentialsProvider.h"

#include <aws/sso-oidc/model/CreateTokenRequest.h>
#include <aws/sso-oidc/model/RegisterClientRequest.h>
#include <aws/sso-oidc/model/StartDeviceAuthorizationRequest.h>
#include <aws/sso-oidc/model/CreateTokenResult.h>
#include <aws/sso-oidc/model/RegisterClientResult.h>
#include <aws/sso-oidc/model/StartDeviceAuthorizationResult.h>
#include <aws/sso-oidc/SSOOIDCClient.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace Redshift
{
    namespace IamSupport
    {
        namespace AuthCache
        {
            struct AuthState;
            struct CacheRequest;
            class PersistentAuthCacheRuntime;
        }

        class BrowserIdcAuthPlugin : public NativePluginCredentialsProvider
        {
        public:
            explicit BrowserIdcAuthPlugin(
                const IAMConfiguration& in_config = IAMConfiguration(),
                const std::map<rs_string, rs_string>& in_argsMap = std::map<rs_string, rs_string>());

            // @brief Get the IdC token
            rs_string GetAuthToken() override;

            /// @brief Returns expiration captured for the returned token.
            /// @return Issuer UTC expiration in epoch milliseconds, if valid.
            std::optional<int64_t>
            GetReturnedTokenExpirationUtcMillis() const noexcept
            {
                return m_returnedTokenExpirationUtcMillis;
            }

            /// @brief Reports whether persistent caching is active for this
            ///        connection, meaning the caller opted in, no override
            ///        applies, and the platform supplied a runtime. Callers
            ///        that change existing behavior for the sake of the
            ///        persistent cache must do so only when this is true.
            /// @return True when a persistent-cache runtime is in use.
            bool IsPersistentCacheActive() const noexcept
            {
                return m_cacheRuntime != nullptr;
            }

            // @brief Destructor
            ~BrowserIdcAuthPlugin();

            // @brief Builds the OIDC host URL with region validation
            std::string BuildOidcHostUrl(const std::string& idcRegion);

        protected:
            // @brief Build the IdC client configuration: region and HTTPS proxy
            Aws::Client::ClientConfiguration BuildIdcClientConfig(const std::string& in_region);

            // @brief Gets an IdC token using browser based IdC authentication
            virtual std::string GetIdcToken();

            /// Validates one CreateToken response and captures issuer expiry.
            rs_string ProcessCreateTokenResult(
                const Aws::SSOOIDC::Model::CreateTokenResult &in_result);
            /// Builds cache identity from the existing flow's effective
            /// inputs. On failure out_reason names the ineligible input group
            /// so an operator can tell which setting to fix; it never carries
            /// a value.
            bool BuildCacheRequest(AuthCache::CacheRequest &out_request,
                                   const char *&out_reason) const;
            /// Restores a validated token and its exact expiration.
            bool RestoreState(AuthCache::AuthState &&io_state,
                              rs_string &out_token);
            /// Replaces the runtime through a protected injection seam.
            void SetPersistentCacheRuntime(
                std::unique_ptr<AuthCache::PersistentAuthCacheRuntime>
                    in_runtime) noexcept;

        private:
            /// Issuer expiration for the token returned to the caller.
            std::optional<int64_t> m_returnedTokenExpirationUtcMillis;
            /** Present only when activation and platform setup both succeed. */
            std::unique_ptr<AuthCache::PersistentAuthCacheRuntime>
                m_cacheRuntime;
            /// Converts the current fresh token and expiration for storage.
            AuthCache::AuthState BuildFreshState() const;
            /// Tries persistence; false continues the unchanged browser flow.
            bool TryPersistentCache(rs_string &out_token);
            /// Securely clears the temporary fresh-token copy.
            void ClearFreshAuthToken() noexcept;

            // @brief Client to call IdC functions
            std::shared_ptr<Aws::SSOOIDC::SSOOIDCClient> pIdcClient_;

            /// Retained only until the coordinator finishes persistence.
            rs_string m_freshAuthToken;

            // @brief Key under which this connection's client registration is cached.
            //        Covers the parameters the registration request is built from.
            rs_string m_registerClientCacheKey;

            // @brief Client name sent in the client registration request
            rs_string m_idcClientDisplayName;

            // @brief Initialize the arguments map
            void InitArgumentsMap() override;

            // @brief Validate the arguments map
	        void ValidateArgumentsMap() override;

            // @brief Initialize the IdC client
            void InitializeIdcClient(const std::string& in_region);

            // @brief Register the client with IdC
            Aws::SSOOIDC::Model::RegisterClientResult GetRegisterClientResult();

            // @brief Create the code verifier
            std::string GenerateCodeVerifier();

            // @brief Create the code challenge
            std::string GenerateCodeChallenge(const std::string& codeVerifier);

            // @brief Retrieve the authorization code from the IdC server
            std::string FetchAuthorizationCode(
                const std::string& codeVerifier,
                Aws::SSOOIDC::Model::RegisterClientResult& registerClientResult);

            // @brief Generates a random state to be used in browser authentication
            std::string GenerateState();

            // @brief Generates a random integer between low and high
            int GenerateRandomInteger(int low, int high);

            // @brief Constructs and validates the URI used to launch the browser
            void OpenBrowser(
                const std::string& state,
                const std::string& codeChallenge,
                Aws::SSOOIDC::Model::RegisterClientResult& registerClientResult
            );

            // @brief Launches browser at the provided uri
            void LaunchBrowser(const std::string& uri);

            // @brief Fetch the access token from the IdC server
            std::string FetchAccessToken(
                const Aws::SSOOIDC::Model::RegisterClientResult& in_registerClientResult,
                const std::string &authCode,
                const std::string &codeVerifier);

            // @brief Handle the register client API error
            void HandleRegisterClientError(
                const Aws::SSOOIDC::Model::RegisterClientOutcome &outcome);

            // @brief Handle create access token API errors
            void HandleCreateTokenError(
                const Aws::SSOOIDC::Model::CreateTokenOutcome &outcome);

            // @brief Logs IdC API failure responses
            template <typename T, typename R> 
            void LogFailureResponse(
                const Aws::Utils::Outcome<T, R> &outcome, const std::string &operation) {
                int responseCode = static_cast<int>(outcome.GetError().GetResponseCode());
                std::string exceptionName = outcome.GetError().GetExceptionName();
                std::string errorMessage = (outcome.GetError()).GetMessage();
                RS_LOG_DEBUG("IAMIDC", "%s - Response code:%d; Exception name:%s; Error message:%s", 
                    operation.c_str(), responseCode, exceptionName.c_str(), errorMessage.c_str());
            }

// LINUX is used in Mac build too, so order of LINUX and APPLE are important
#if (defined(_WIN32) || defined(_WIN64))
            const char* command_ = "start \"\" \"";
            const char* subcommand_ = "\"";
#elif (defined(__APPLE__) || defined(__MACH__) || defined(PLATFORM_DARWIN))
            const char* command_ = "open \"";
            const char* subcommand_ = "\"";
#elif (defined(LINUX) || defined(__linux__))
            const char* command_ = "URL=\"";
            // Trying so hard to open browser on Linux as some commands couldn't work.
            const char* subcommand_ = "\"; xdg-open $URL || sensible-browser $URL || x-www-browser $URL || gnome-open $URL";
#endif
        };
    }
}

#endif
