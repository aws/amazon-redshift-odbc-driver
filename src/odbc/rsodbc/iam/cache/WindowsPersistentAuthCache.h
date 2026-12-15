/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _WINDOWSPERSISTENTAUTHCACHE_H_
#define _WINDOWSPERSISTENTAUTHCACHE_H_

/*
 * Windows backend of the persistent authentication cache: a current user
 * DPAPI + Credential Manager store, a SID-bound private-namespace lock
 * provider, and the system preferred BCrypt random source. Every operation
 * re-resolves the process user and refuses while the thread impersonates.
 */

#ifdef _WIN32

#include "PersistentAuthCache.h"

#include <windows.h>

#include <string>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {

/**
 * @brief One CRED_TYPE_GENERIC item per entry holding a Credential Manager
 *        frame of a CryptProtectData ciphertext bound to the target name.
 *
 * Items are CRED_PERSIST_LOCAL_MACHINE with no user name, comment, or alias.
 * There is no plaintext fallback; ciphertext beyond the frame capacity is
 * rejected as oversized and never truncated.
 */
class WindowsCredentialStore final : public ICacheStore {
  public:
    /** @param in_targetPrefix  Target name prefix; tests pass their own. */
    explicit WindowsCredentialStore(
        std::wstring in_targetPrefix = ProductTargetPrefix());

    /** Returns L"Amazon.Redshift.ODBC.AuthCache.v1.". */
    static std::wstring ProductTargetPrefix();

    /** Appends the salt or opaque entry suffix to this store's prefix. */
    std::wstring TargetNameFor(const EntryName &in_name) const;

    /** Reads, validates, and DPAPI-decrypts one Credential Manager item. */
    StoreRead Read(const EntryName &in_name,
                   std::size_t in_maxBytes) noexcept override;
    /** DPAPI-encrypts and atomically replaces one Credential Manager item. */
    MutationStatus Replace(const EntryName &in_name, const uint8_t *in_data,
                           std::size_t in_size) noexcept override;
    /**
     * Deletes one item without enumerating the Credential Manager namespace.
     */
    MutationStatus Delete(const EntryName &in_name) noexcept override;

  private:
    /** Prefix prepended to every native Credential Manager target name. */
    std::wstring m_targetPrefix;
};

/**
 * @brief Per-entry mutex inside a private namespace bounded to the user SID
 *        and medium integrity level.
 *
 * The namespace boundary prevents another local user from pre-creating the
 * mutex name. Each mutex is created with the user as owner and a protected
 * DACL of one access-allowed ACE granting exactly kMutexRights. The owner and
 * DACL of the object actually opened are verified before waiting. An abandoned
 * mutex counts as acquired; the coordinator always rereads under the lock.
 * The held lock is released only on the acquiring thread.
 */
class WindowsCacheLockProvider final : public ICacheLockProvider {
  public:
    /** Mutex permissions granted to and required for the current user. */
    static constexpr DWORD kMutexRights =
        SYNCHRONIZE | MUTEX_MODIFY_STATE | READ_CONTROL;

    /**
     * @param in_objectPrefix Must start with ProductObjectPrefix's private
     * namespace alias; tests pass their own suffix inside that namespace.
     */
    explicit WindowsCacheLockProvider(
        std::wstring in_objectPrefix = ProductObjectPrefix());

    /** Returns the production private-namespace and object-name prefix. */
    static std::wstring ProductObjectPrefix();

    /** Returns `<prefix><sha256(SID) hex>.<entry suffix>`, or empty. */
    std::wstring ObjectNameFor(const EntryName &in_name) const;

    /** Creates, validates, and waits for one current-user mutex. */
    LockStatus Acquire(const EntryName &in_name, SteadyTime in_deadline,
                       std::unique_ptr<ICacheLock> &out_lock) noexcept override;

  private:
    /** Private-namespace-qualified prefix prepended to every mutex name. */
    std::wstring m_objectPrefix;
};

/** BCryptGenRandom with the system preferred RNG, in bounded chunks. */
class WindowsSecureRandom final : public ISecureRandom {
  public:
    /** Fills the buffer, or securely clears it after any RNG failure. */
    bool Fill(uint8_t *out_data, std::size_t in_size) noexcept override;
};

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift

#endif // _WIN32

#endif
