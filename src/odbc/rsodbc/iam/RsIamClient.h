#ifndef _RS_IAMCLIENT_H_
#define _RS_IAMCLIENT_H_

#include "RsIamHelper.h"
#include "rs_iam_support.h"
#include "IAMFactory.h"
#include "IAMConfiguration.h"
#include "RsCredentials.h"
#include "rslock.h"

#include <aws/core/Aws.h>
#include <aws/redshift/RedshiftClient.h>
#include <aws/core/auth/AWSCredentialsProvider.h>

#include <aws/redshift-serverless/RedshiftServerlessClient.h>

#include <cstdint>
#include <optional>

namespace RedshiftODBC
{
    class RsIamClient
    {
    public:
        /// @brief Constructor.
        ///
        /// @param in_settings      The connection settings.
        RsIamClient(const RsSettings& in_settings);

		/// @brief Connect to retrieve AWS IAM Credentials.
		void Connect();

        /// @brief Lowers the process-cache expiration to an issuer deadline,
        ///        keeping the same safety margin the persistent cache requires
        ///        for reuse. Without the margin this cache would serve a token
        ///        with milliseconds of validity left that the persistent cache
        ///        in front of it would have refused.
        ///
        /// @param io_credentials       Credentials whose expiry may be lowered
        /// @param in_issuerExpiration  Issuer UTC expiry in epoch milliseconds,
        ///                             absent when the issuer gave none
        /// @param in_persistentCacheActive  True only when persistent caching
        ///                             is active for this connection. When
        ///                             false the existing window is kept, so
        ///                             a caller who did not opt in sees no
        ///                             change in process-cache behavior.
        static void ApplyIssuerExpirationMargin(
            RsCredentials &io_credentials,
            const std::optional<int64_t> &in_issuerExpiration,
            bool in_persistentCacheActive);

        /// @brief Gets the PGOCredentials of the Iam Client.
        ///
        /// @return the the PGOCredentials of the Iam Client.
        RsCredentials GetCredentials() const;

        /// @brief Set the PGOCredentials of the Iam client.
        ///
        /// @param in_credentials
        void SetCredentials(const RsCredentials& in_credentials);

		rs_string ReadAuthProfile(rs_string auth_profile_name,
			rs_string accessKey,
			rs_string secretKey,
			rs_string host,
			rs_string region);

        // count the number of PGOIamClient be initialized, used to InitAPI and ShutdownAPI
        static int s_iamClientCount;

        // The critical section used for Aws InitAPI LOCK
        static MUTEX_HANDLE s_criticalSection;
        ~RsIamClient();

    protected:
        /// @brief Infer the credentials provider to used given the connection attribute
        rs_string InferCredentialsProvider();

        /// @brief Create IAM Configuration based on the AuthType given
        ///
        /// @param in_authType          IAM Auth Type
        ///
        /// @return A IAMConfiguration object for the given AuthType
        Redshift::IamSupport::IAMConfiguration CreateIAMConfiguration(
            const rs_string& in_authType = rs_string());

    private:
        /// @brief Send Describe cluster request to retrieve host and port
        ///
        /// @param in_client          The Redshift client
        /// @param in_clusterId       The cluster identifier to be described
        /// 
        /// @return The endpoint that the cluster belongs (domain and port)
        /// 
        /// @exception ErrorException if cannot describe cluster or cluster is not fully created.
        Aws::Redshift::Model::Endpoint DescribeCluster(
            const Aws::Redshift::RedshiftClient& in_client,
            const rs_string& in_clusterId);

		/// @brief Send Describe configuration request to retrieve host and port
		///
		/// @param in_client          The Redshift client
		/// 
		/// @return The endpoint of the configuration (domain and port)
		/// 
		/// @exception ErrorException if cannot describe configuration.
/*		Aws::RedshiftArcadiaCoralService::Model::Endpoint DescribeConfiguration(
			const Aws::RedshiftArcadiaCoralService::RedshiftArcadiaCoralServiceClient& in_client);
*/

        /// @brief Send cluster credentials request 
        ///
        /// @param in_credentialsProvider   
        /// 
        /// @return The GetClusterCredentialsOutcome upon no exception occurs.
        Aws::Redshift::Model::GetClusterCredentialsOutcome SendClusterCredentialsRequest(
            const std::shared_ptr<Aws::Auth::AWSCredentialsProvider>& in_credentialsProvider);


		/// @brief Send cluster credentials request with IAM
		///
		/// @param in_credentialsProvider   
		/// 
		/// @return The GetClusterCredentialsOutcome upon no exception occurs.
		Aws::Redshift::Model::GetClusterCredentialsWithIAMOutcome SendClusterCredentialsWithIAMRequest(
			const std::shared_ptr<Aws::Auth::AWSCredentialsProvider>& in_credentialsProvider);

		/// @brief Send serverless credentials request 
		///
		/// @param in_credentialsProvider   
		/// 
		/// @return The GetCredentialsOutcome upon no exception occurs.
		Aws::RedshiftServerless::Model::GetCredentialsOutcome SendCredentialsRequest(
			const std::shared_ptr<Aws::Auth::AWSCredentialsProvider>& in_credentialsProvider);

        /// @brief Process the cluster credentials request outcome
        ///
        /// @param in_outcome
        /// 
        /// @exception ErrorException when GetClusterCredentialsOutcome indicates failure.
        void ProcessClusterCredentialsOutcome(
            const Aws::Redshift::Model::GetClusterCredentialsOutcome& in_outcome);

		/// @brief Process the cluster credentials request with IAM outcome
		///
		/// @param in_outcome
		/// 
		/// @exception ErrorException when GetClusterCredentialsWithIAMOutcome indicates failure.
		void ProcessClusterCredentialsWithIAMOutcome(
			const Aws::Redshift::Model::GetClusterCredentialsWithIAMOutcome& in_outcome);

		/// @brief Process the serverless credentials request outcome
		///
		/// @param in_outcome
		/// 
		/// @exception ErrorException when GetCredentialsOutcome indicates failure.
		void ProcessServerlessCredentialsOutcome(
			const Aws::RedshiftServerless::Model::GetCredentialsOutcome& in_outcome);

        /// @brief Get cluster credentials request 
        ///
        /// @param in_credentialsProvider   
        ///
        /// @exception ErrorException when GetClusterCredentialsOutcome indicates failure.
        void GetClusterCredentials(
            const std::shared_ptr<Aws::Auth::AWSCredentialsProvider>& in_credentialsProvider);

		/// @brief Get cluster credentials request with IAM
		///
		/// @param in_credentialsProvider   
		///
		/// @exception ErrorException when GetClusterCredentialsWithIAMOutcome indicates failure.
		void GetClusterCredentialsWithIAM(
			const std::shared_ptr<Aws::Auth::AWSCredentialsProvider>& in_credentialsProvider);

		/// @brief Get serverless credentials request 
		///
		/// @param in_credentialsProvider   
		///
		/// @exception ErrorException when GetCredentialsOutcome indicates failure.
		void GetServerlessCredentials(
			const std::shared_ptr<Aws::Auth::AWSCredentialsProvider>& in_credentialsProvider);

        /// @brief Throw a PGOConnectError exception with error message
        ///
        /// @param in_error
        /// 
        /// @exception ErrorException with the error message indicated.
        void ThrowExceptionWithError(
            const Aws::Client::AWSError<Aws::Redshift::RedshiftErrors>& in_error);

        /// @brief Validate the connection attributes in PGOSettings
        /// 
        /// @exception ErrorException when any attribute in PGOSettings is not valid.
        void ValidateConnectionAttributes(const rs_string& in_authType);

        /// @brief Get the plugin name
        rs_string GetPluginName();

        /// @brief Disabled assignment operator to avoid warning.
        ///
        /// @param in_pgoIamClient   The PGOIamClient to assign to the current PGOIamClient.
        ///
        /// @return A reference to the current PGOIamClient.
        RsIamClient& operator=(const RsIamClient& in_pgoIamClient);

        // The settings contains all connection attributes for overall PGOSetting (NOT OWN).
        const RsSettings& m_settings;

        /* credentials holder that stores all IAM authentication related credentials */
        RsCredentials m_credentials;

        // The driver log. (NOT OWN)
    };

}


#endif
