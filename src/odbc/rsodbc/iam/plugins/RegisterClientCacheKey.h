#ifndef _REGISTER_CLIENT_CACHE_KEY_H_
#define _REGISTER_CLIENT_CACHE_KEY_H_

#include "CacheKeyEncoder.h"

namespace Redshift
{
namespace IamSupport
{
    /// @brief Build the key a client registration is cached under.
    ///
    /// Covers every parameter the RegisterClient request is built from. The caller passes
    /// the values the request itself is built from, so that two connections producing the
    /// same request share one registration.
    ///
    /// The components are length-prefixed and hashed rather than joined with a separator,
    /// because an issuer URL contains the ':' that was used as one, which let two
    /// different sets of parameters produce one key.
    ///
    /// The HTTPS proxy settings are not part of this key, although they decide which
    /// endpoint the request is sent through, so a registration obtained through a proxy is
    /// reused by a connection that does not use that proxy. What is cached is a client
    /// registration rather than a credential, and a client id that did not come from the
    /// real Identity Center endpoint fails against it, so the effect is a registration to
    /// retry rather than one connection using another's.
    ///
    /// @param in_issuerUrl            The IdC portal start URL.
    /// @param in_idcRegion            The IdC region.
    /// @param in_listenPort           The port the redirect URI listens on.
    /// @param in_clientDisplayName    The client name sent in the request.
    ///
    /// @return The key used to store and retrieve the cached registration.
    inline rs_string BuildRegisterClientCacheKey(
        const rs_string& in_issuerUrl,
        const rs_string& in_idcRegion,
        const rs_string& in_listenPort,
        const rs_string& in_clientDisplayName)
    {
        CacheKeyEncoder encoder;
        encoder.Add(in_issuerUrl)
               .Add(in_idcRegion)
               .Add(in_listenPort)
               .Add(in_clientDisplayName);

        return encoder.Encode();
    }
}
}

#endif
