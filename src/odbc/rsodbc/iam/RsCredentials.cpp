#include "RsCredentials.h"

#include <utility>

using namespace RedshiftODBC;
using namespace Redshift::IamSupport;
using namespace Aws::Auth;

/* The expiration is milliseconds since the epoch, around 1.79e12 as of 2026, against a
   signed 32-bit maximum of about 2.15e9. Narrowing it truncates every value handed to
   CredentialCache::Put where the narrower type is 32 bits, the cache then reads the
   result as long past, and every connection authenticates again - a browser prompt, on
   the plugins that open one. Asserted here rather than in a unit test because long is 64
   bits on Linux and macOS, so a narrowing is invisible to anything that only checks a
   value round-tripping on those platforms. Unevaluated, so it needs no linkage. */
static_assert(
    sizeof(decltype(std::declval<const RsCredentials&>().GetExpirationTime())) >= 8,
    "RsCredentials expiration is milliseconds since the epoch and needs a 64-bit type");

////////////////////////////////////////////////////////////////////////////////////////////////////
RsCredentials::RsCredentials(
    const rs_string& in_accessId,
    const rs_string& in_secretKey,
    const rs_string& in_sessionToken) :
    IAMCredentials(in_accessId, in_secretKey, in_sessionToken),
    m_expirationTime(0),
    m_port(0)
{
    /* Do nothing */
}

////////////////////////////////////////////////////////////////////////////////////////////////////
RsCredentials::RsCredentials(
    const rs_string& in_dbUser,
    const rs_string& in_dbPassword,
    int64_t in_expirationTime) :
    IAMCredentials(),
    m_dbUser(in_dbUser),
    m_dbPassword(in_dbPassword),
    m_expirationTime(in_expirationTime),
    m_port(0)
{
    /* Do nothing */
}

////////////////////////////////////////////////////////////////////////////////////////////////////
RsCredentials::RsCredentials(
	const rs_string& idp_token
	) :
	IAMCredentials(),
	m_idpToken(idp_token)
{
	/* Do nothing */
	SetFixExpirationTime();
}

////////////////////////////////////////////////////////////////////////////////////////////////////
RsCredentials::RsCredentials(
    const AWSCredentials& in_credentials) :
    IAMCredentials(in_credentials),
    m_expirationTime(0),
    m_port(0)
{
    /* Do nothing */
}

////////////////////////////////////////////////////////////////////////////////////////////////////
rs_string RsCredentials::GetDbUser() const
{
    return m_dbUser;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsCredentials::SetDbUser(const rs_string& in_dbUser)
{
    m_dbUser = in_dbUser;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
rs_string RsCredentials::GetDbPassword() const
{
    return m_dbPassword;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
rs_string RsCredentials::GetIdpToken() const
{
	return m_idpToken;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsCredentials::SetIdpToken(const rs_string& in_idpToken)
{
	m_idpToken = in_idpToken;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
rs_string RsCredentials::GetIdpTokenType() const
{
	return m_idpTokenType;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsCredentials::SetIdpTokenType(const rs_string& in_idpTokenType)
{
	m_idpTokenType = in_idpTokenType;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsCredentials::SetDbPassword(const rs_string& in_dbPassword)
{
    m_dbPassword = in_dbPassword;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
int64_t RsCredentials::GetExpirationTime() const
{
    return m_expirationTime;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsCredentials::SetFixExpirationTime()
{
	int64_t currentTime = Aws::Utils::DateTime::Now().Millis();

	m_expirationTime = currentTime + (15 * 60 * 1000);
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsCredentials::LowerExpirationTimeIfEarlier(int64_t in_expirationTime)
{
    // Ignore absent/invalid issuer lifetimes and never extend existing expiry.
    if (in_expirationTime > 0 && in_expirationTime < m_expirationTime)
    {
        m_expirationTime = in_expirationTime;
    }
}

void RsCredentials::SetExpirationTime(int64_t in_expirationTime)
{
    m_expirationTime = in_expirationTime;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
rs_string RsCredentials::GetHost() const
{
    return m_host;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsCredentials::SetHost(const rs_string& in_host)
{
    m_host = in_host;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
short RsCredentials::GetPort() const
{
    return m_port;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
void RsCredentials::SetPort(short in_port)
{
    m_port = in_port;
}

///////////////////////////////////////////////////////////////////////////////////////////////////
RsCredentials::~RsCredentials()
{
    /* Do nothing */
}

