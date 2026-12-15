#ifndef _RS_CREDENTIALS_H_
#define _RS_CREDENTIALS_H_


// #include "RsIamHelper.h"
#include "IAMCredentials.h"
#include "RsSettings.h"
#include <cstdint>

#include <aws/core/auth/AWSCredentialsProvider.h>

#include <cstdint>

namespace RedshiftODBC
{
    class RsCredentials : public Redshift::IamSupport::IAMCredentials
    {
    public:
        /// @brief Constructor
        ///
        /// @param in_accessId            The AWS Access ID
        /// @param in_secretKey           The AWS Secret Access Key
        /// @param in_sessionToken        The AWS Session Token
        explicit RsCredentials(
            const rs_string& in_accessId     = rs_string(),
            const rs_string& in_secretKey    = rs_string(),
            const rs_string& in_sessionToken = rs_string());

        /// @brief Constructor
        ///
        /// @param in_dbUser               The Redshift cluster database user
        /// @param in_dbPassword           The Redshift cluster database password
        /// @param in_expirationTime       The Redshift cluster dbUser and dbPassword expiration time
        RsCredentials(
            const rs_string& in_dbUser,
            const rs_string& in_dbPassword,
            int64_t in_expirationTime);

        /// @brief Constructor
        ///
        /// @param in_credentials          The AWS credentials
        explicit RsCredentials(
            const Aws::Auth::AWSCredentials& in_credentials);

		/// @brief Constructor
		///
		/// @param idp_token          The native IDP tokens
		explicit RsCredentials(
			const rs_string& idp_token);

        /// @brief Returns the database user of the credentials holder
        ///
        /// @return the dbUser of the credentials holder.
        rs_string GetDbUser() const;

        /// @brief Sets the database user of the credentials holder
        ///
        /// @param in_dbUser               The Redshift cluster database user
        void SetDbUser(const rs_string& in_dbUser);

        /// @brief Returns the database password of the credentials holder
        ///
        /// @return the dbPassword of the credentials holder.
        rs_string GetDbPassword() const;

        /// @brief Sets the database password of the credentials holder
        ///
        /// @param in_dbPassword           The Redshift cluster database password
        void SetDbPassword(const rs_string& in_dbPassword);

        /// @brief Sets the expiration time of the credentials holder
        ///
        /// @param in_expirationTime       The Redshift cluster credentials expiration time,
        ///                                in milliseconds since the epoch
        void SetExpirationTime(int64_t in_expirationTime);

        /// @brief Returns the Redshift cluster credentials expiration time of the credentials holder
        ///
        /// @return The Redshift cluster credentials expiration time of the credentials holder.
        int64_t GetExpirationTime() const;

        /// @brief Sets the host of the credentials holder
        ///
        /// @param in_host       The Redshift cluster host address
        void SetHost(const rs_string& in_host);

        /// @brief Returns the Redshift cluster host address of the credentials holder
        ///
        /// @return The Redshift cluster host address expiration time of the credentials holder.
        rs_string GetHost() const;

        /// @brief Sets the port of the credentials holder
        ///
        /// @param in_port       The Redshift cluster host port
        void SetPort(short in_port);

        /// @brief Returns the Redshift cluster host port of the credentials holder
        ///
        /// @return The Redshift cluster host port expiration time of the credentials holder.
        short GetPort() const;

		/// @brief Sets the idp token of the credentials holder
		///
		/// @param in_dbPassword           The Redshift cluster database password
		void SetIdpToken(const rs_string& in_idpToken);

		/// @brief Returns the idp token of the native credentials holder
		///
		/// @return the idp token of the credentials holder.
		rs_string GetIdpToken() const;

		/// @brief Sets the idp token type of the credentials holder
		///
		/// @param in_idpTokenType         The token type (e.g., "ACCESS_TOKEN", "SUBJECT_TOKEN")
		void SetIdpTokenType(const rs_string& in_idpTokenType);

		/// @brief Returns the idp token type of the native credentials holder
		///
		/// @return the idp token type of the credentials holder.
		rs_string GetIdpTokenType() const;


		/// @brief Sets fix 15 min timeout for native auth
		///
		/// 
		void SetFixExpirationTime();

        /// @brief Lowers expiration when a positive candidate is earlier.
        /// @param in_expirationTime Candidate UTC epoch time in milliseconds.
        void LowerExpirationTimeIfEarlier(int64_t in_expirationTime);

        /// @brief Destructor.
        ~RsCredentials();

    private:
        /* Redshift cluster credentials cached by the credentials holder */
        rs_string m_dbUser;
        rs_string m_dbPassword;
        /* Milliseconds since the epoch, which exceeds a signed 32-bit range. A 64-bit type
           is required: long is 32 bits on Windows, where the value would be truncated. */
        int64_t m_expirationTime;

        /* Host and port retrieved from DescribeCluster call */
        rs_string m_host;
        short m_port;

		/* native IDP token */
		rs_string m_idpToken;

		/* native IDP token type (e.g., "ACCESS_TOKEN", "SUBJECT_TOKEN") */
		rs_string m_idpTokenType;
    };
}

#endif
