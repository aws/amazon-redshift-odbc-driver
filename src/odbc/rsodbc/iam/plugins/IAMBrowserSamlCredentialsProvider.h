#ifndef _IAMBROWSERSAMLCREDENTIALSPROVIDER_H_
#define _IAMBROWSERSAMLCREDENTIALSPROVIDER_H_

#include "IAMSamlPluginCredentialsProvider.h"

#include <map>
#include <memory>
#include <aws/core/utils/xml/XmlSerializer.h>

#include "../rs_iam_support.h"
#include "WEBServer.h"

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

        /// @brief IAMPluginCredentialsProvider implementation class.
        ///        Retrieves AWSCredentials using URI plug-in.
        class IAMBrowserSamlCredentialsProvider : public IAMSamlPluginCredentialsProvider
        {
        public:
            /// @brief Constructor          Construct credentials provider using argument map
            ///
            /// @param in_config            The IAM Connection Configuration
            /// @param in_argsMap           Optional arguments map passed to the credentials provider
            explicit IAMBrowserSamlCredentialsProvider(
                                const IAMConfiguration& in_config = IAMConfiguration(),
                const std::map<rs_string, rs_string>& in_argsMap
                    = std::map<rs_string, rs_string>());

            /// Initialize default values for argument map
            ///
            /// @exception ErrorException if required arguments do not exist
            void InitArgumentsMap() override;

            /// Validate values for argument map.
            ///
            /// @exception ErrorException if required arguments do not exist
            void ValidateArgumentsMap() override;

            /// @brief Get saml assertion from given connection settings
            ///
            /// @return Saml assertion
            rs_string GetSamlAssertion() override;

            /// @brief  Launch Browser to open URI link
            ///
            /// @param uri                  The URI used to login IdP
            void LaunchBrowser(const rs_string& uri);

            /// @brief Get random number between low and high
            ///
            /// @param low                  The minimum integer to generate
            /// @param high                 The maximum integer to generate
            ///
            /// @return generated integer
            int GenerateRandomInteger(int low, int high);
                
            /// @brief Generate random string to use in URI state parameter
            ///
            /// @return generated string
            rs_string GenerateState();

            /// @brief Request an authorization code from /oauth2/authorize/
            ///
            /// @return authorization code
            rs_string RequestSamlAssertion();

            /// @brief Erase \r\n symbols from string
            ///
            /// @param str                  The string to be modified
            void EraseLineFeeds(rs_string& str);

            /// @brief Waiting for the server to start listening
            ///
            /// @param srv                  The HTTP web server
            ///
            /// @exception Exception will be thrown if SERVER_START_TIMEOUT is reached
            void WaitForServer(WEBServer& srv);

            /// @brief Destructor
            ~IAMBrowserSamlCredentialsProvider();

        protected:
            /// Captures the selected role only after a successful STS exchange.
            void OnSamlRoleSelected(
                const rs_string& in_roleArn,
                const rs_string& in_principalArn) noexcept override;

            /**
             * @brief Keeps STS expiration only while this cache is active.
             * @return True when a persistent cache runtime is available.
             */
            bool PreserveStsExpiration() const noexcept override;

            /// Builds cache identity from the existing flow's effective
            /// inputs. On failure out_reason names the ineligible input
            /// group so an operator can tell which setting to fix; it
            /// never carries a value.
            bool BuildCacheRequest(AuthCache::CacheRequest& out_request,
                                   const char*& out_reason) const;
            /// Restores or coordinates acquisition; false continues fresh auth.
            bool TryPersistentCache(
                Aws::Auth::AWSCredentials& out_credentials) override;
            /// Replaces the runtime through a protected injection seam.
            void SetPersistentCacheRuntime(
                std::unique_ptr<AuthCache::PersistentAuthCacheRuntime>
                    in_runtime) noexcept;

        private:
            /** Present only when activation and platform setup both succeed. */
            std::unique_ptr<AuthCache::PersistentAuthCacheRuntime>
                m_cacheRuntime;

            /// Converts fresh STS credentials and final SAML state for storage.
            AuthCache::AuthState BuildFreshState(
                const Aws::Auth::AWSCredentials& in_credentials) const;
            /// Restores one validated role session into provider-local state.
            bool RestoreState(AuthCache::AuthState&& io_state,
                              Aws::Auth::AWSCredentials& out_credentials);

            /// Role ARN selected by the successful SAML exchange.
            rs_string m_selectedRoleArn;
            /// Principal ARN selected by the successful SAML exchange.
            rs_string m_selectedPrincipalArn;

            /// @brief Disabled assignment operator to avoid warning.
            IAMBrowserSamlCredentialsProvider& operator=(const IAMBrowserSamlCredentialsProvider& in_URIProvider);
            // LINUX is used in Mac build too, so order of LINUX and APPLE are important
            #if (defined(_WIN32) || defined(_WIN64))
            const char* command_ = "start \"\" \"";
            const char* subcommand_ = "\"";
            #elif (defined(__APPLE__) || defined(__MACH__) || defined(PLATFORM_DARWIN))
            const char* command_ = "open \"";
            const char* subcommand_ = "\"";
            #elif (defined(LINUX) || defined(__linux__))
            const char* command_ = "URL=\"";
            // Trying so hard to open URI on Linux as some commands couldn't work.
            const char* subcommand_ = "\"; xdg-open $URL || sensible-URI $URL || x-www-URI $URL || gnome-open $URL";
            #endif
        };
    }
}

#endif
