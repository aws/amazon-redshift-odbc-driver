/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _PERSISTENTAUTHCACHE_H_
#define _PERSISTENTAUTHCACHE_H_

/*
 * Platform neutral persistent authentication cache foundation: secret bytes,
 * reusable authentication state, store/lock/clock/random seams, and the
 * coordinator that reads, coordinates one acquisition, and persists.
 *
 * Nothing in the driver consumes this code yet.
 */

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {

/** Monotonic timestamp used only to bound lock waits. */
using SteadyTime = std::chrono::steady_clock::time_point;
/** SHA-256 digest used for fingerprints, identities, and opaque names. */
using Digest = std::array<uint8_t, 32>;
/** Random identifier proving a readback observes the writer's generation. */
using WriteId = std::array<uint8_t, 16>;

/** Fixed product namespace shared by every stored item and lock name. */
constexpr char kCacheNamespacePrefix[] = "Amazon.Redshift.ODBC.AuthCache.v1.";

/** Number of random bytes in the per-user namespace salt. */
constexpr std::size_t kSaltLength = 32;

/** Maximum bytes accepted for any individual secret value. */
constexpr std::size_t kMaxSecretFieldBytes = 48 * 1024;
/** Maximum UTF-8 bytes accepted for one restored authorization text value. */
constexpr std::size_t kMaxFinalContextTextBytes = 4 * 1024;
/** Maximum number of database groups restored with a role session. */
constexpr std::size_t kMaxFinalContextGroups = 64;

/**
 * @brief Move only byte buffer that securely clears its exact allocation.
 *
 * Allocation failure throws std::bad_alloc; nothing is populated then.
 */
class SecretBytes final {
  public:
    /** Constructs an empty buffer. */
    SecretBytes() noexcept = default;
    /** Constructs a zero-filled buffer of the given length. */
    explicit SecretBytes(std::size_t in_size);
    /** Copies bytes; a null pointer is valid only with a zero length. */
    SecretBytes(const uint8_t *in_data, std::size_t in_size);
    /** Copies the exact bytes of a string view into a secret buffer. */
    static SecretBytes FromString(std::string_view in_text);

    SecretBytes(const SecretBytes &) = delete;
    SecretBytes &operator=(const SecretBytes &) = delete;
    /** Transfers ownership and leaves the source empty. */
    SecretBytes(SecretBytes &&io_other) noexcept;
    /** Clears this buffer, then transfers ownership and empties the source. */
    SecretBytes &operator=(SecretBytes &&io_other) noexcept;
    /** Clears the allocation before releasing it. */
    ~SecretBytes() noexcept { Clear(); }

    /** Returns the read-only allocation, or null when empty. */
    const uint8_t *Data() const noexcept { return m_data.get(); }
    /** Returns the writable allocation, or null when empty. */
    uint8_t *Data() noexcept { return m_data.get(); }
    /** Returns the allocation length in bytes. */
    std::size_t Size() const noexcept { return m_size; }
    /** Returns true when the allocation length is zero. */
    bool Empty() const noexcept { return m_size == 0; }

    /** Zeroes every byte and releases the allocation. */
    void Clear() noexcept;

  private:
    std::unique_ptr<uint8_t[]> m_data;
    std::size_t m_size = 0;
};

/** Authentication methods that may own reusable authentication state. */
enum class AuthMethod : uint16_t {
    /** Browser SAML assertion exchanged for an AWS role session. */
    BrowserSaml = 1,
    /** Browser Azure AD assertion exchanged for an AWS role session. */
    BrowserAzureAd = 2,
    /** Browser Azure AD OAuth 2.0 access token. */
    BrowserAzureAdOAuth2 = 3,
    /** AWS IAM Identity Center browser access token. */
    BrowserIdc = 4
};

/** Shape of the credential inside a reusable authentication state. */
enum class CredentialKind : uint16_t {
    /** AWS access key, secret key, and session token. */
    AwsRoleSession = 1,
    /** OAuth access token issued by an external identity provider. */
    ExternalIdpAccessToken = 2,
    /** Access token issued by AWS IAM Identity Center. */
    IdentityCenterAccessToken = 3
};

/** Returns true only for a defined AuthMethod numeric value. */
bool IsValidAuthMethod(uint16_t in_value) noexcept;

/** The one credential kind a method produces, or empty when unknown. */
std::optional<CredentialKind>
ExpectedCredentialKind(AuthMethod in_method) noexcept;

/**
 * @brief One credential and the final authorization context bound to it.
 *
 * Role sessions use the three role session secrets and the SAML context
 * fields. Access token kinds use only the access token; their context
 * fields stay empty.
 */
struct AuthState final {
    /** Credential payload shape; it must match the requesting method. */
    CredentialKind kind = CredentialKind::AwsRoleSession;
    /** Absolute UTC expiration in Unix epoch milliseconds. */
    int64_t expirationUtcMillis = 0;

    /** AWS role-session access key ID; empty for access-token methods. */
    SecretBytes accessKeyId;
    /** AWS role-session secret access key; empty for access-token methods. */
    SecretBytes secretAccessKey;
    /** AWS role-session token; empty for access-token methods. */
    SecretBytes sessionToken;
    /** External or Identity Center token; empty for role sessions. */
    SecretBytes accessToken;

    /** Effective database user restored with a SAML role session. */
    std::string dbUser;
    /** Effective database groups restored with a SAML role session. */
    std::vector<std::string> dbGroups;
    /** Effective database-group lowercasing decision. */
    bool forceLowercase = false;
    /** Effective database-user auto-create decision. */
    bool autoCreate = false;
    /** Selected AWS role ARN for a SAML role session. */
    std::string roleArn;
    /** Selected SAML provider principal ARN for a role session. */
    std::string principalArn;
};

/**
 * @brief Checks the state is complete, individually bounded, and of the kind
 *        the method produces. Expiration is checked for being positive only.
 *
 * Aggregate record size is enforced by EncodeRecord; each platform store may
 * impose a smaller native capacity without changing state validity.
 */
bool IsValidAuthState(const AuthState &in_state, AuthMethod in_method) noexcept;

/** Opaque store item identity. The digest is unused for the salt item. */
struct EntryName final {
    /** True selects the one salt item; false selects a digest-named entry. */
    bool isSalt = false;
    /** Opaque SHA-256 entry digest; ignored when isSalt is true. */
    Digest digest{};

    /** Returns the distinguished salt-item name. */
    static EntryName Salt() noexcept;
    /** Compares the item kind and digest exactly. */
    bool operator==(const EntryName &in_other) const noexcept {
        return isSalt == in_other.isSalt && digest == in_other.digest;
    }
};

/** `salt` or `entry.<lowercase hex digest>`; carries no context or user data.
 */
std::string EntryNameSuffix(const EntryName &in_name);

enum class ReadStatus : uint8_t {
    /** Item was read and bytes contains the complete plaintext. */
    Found = 1,
    /** No item exists under the requested name. */
    Absent = 2,
    /** Newer platform representation; preserved. */
    Unsupported = 3,
    /** Corrupt platform representation; identity names the exact generation. */
    Malformed = 4,
    /** Exceeds the requested bound; preserved, never truncated. */
    Oversized = 5,
    /** Store or protection operation could not determine usable contents. */
    Unavailable = 6
};

/** Result of reading one protected store item. */
struct StoreRead final {
    /** Classification of the attempted read. */
    ReadStatus status = ReadStatus::Unavailable;
    /** Complete stored bytes when Found. */
    SecretBytes bytes;
    /** Raw generation identity when Malformed. */
    Digest identity{};
};

enum class MutationStatus : uint8_t {
    /** The requested replacement or deletion completed. */
    Changed = 1,
    /** Delete found nothing to remove; idempotent success. */
    Absent = 2,
    /** Nothing changed. */
    Failed = 3,
    /** The item may or may not have changed. */
    Indeterminate = 4,
    /** Exceeds native capacity; nothing written or truncated. */
    Oversized = 5
};

/** Operating-system protected per-user store. */
class ICacheStore {
  public:
    virtual ~ICacheStore() = default;
    /** Reads one item without returning more than in_maxBytes of plaintext. */
    virtual StoreRead Read(const EntryName &in_name,
                           std::size_t in_maxBytes) noexcept = 0;
    /** Atomically replaces one item when the platform can do so. */
    virtual MutationStatus Replace(const EntryName &in_name,
                                   const uint8_t *in_data,
                                   std::size_t in_size) noexcept = 0;
    /** Deletes one item; deleting an absent item returns Absent. */
    virtual MutationStatus Delete(const EntryName &in_name) noexcept = 0;
};

/**
 * Held lock, released by destruction on the acquiring thread. Callers must not
 * recursively acquire the same entry on that thread.
 */
class ICacheLock {
  public:
    virtual ~ICacheLock() = default;
};

enum class LockStatus : uint8_t {
    /** Lock ownership was obtained and out_lock owns it. */
    Acquired = 1,
    /** The deadline elapsed before lock ownership was obtained. */
    TimedOut = 2,
    /** The platform could not safely create, open, or validate the lock. */
    Unavailable = 3
};

/** Cross-process per-entry lock provider. */
class ICacheLockProvider {
  public:
    virtual ~ICacheLockProvider() = default;
    /** Acquires through in_deadline and populates out_lock only on success. */
    virtual LockStatus
    Acquire(const EntryName &in_name, SteadyTime in_deadline,
            std::unique_ptr<ICacheLock> &out_lock) noexcept = 0;
};

/** Wall and monotonic clock seam used by the coordinator and tests. */
class IClock {
  public:
    virtual ~IClock() = default;
    /** Returns current UTC time as Unix epoch milliseconds. */
    virtual int64_t UtcMillis() const noexcept = 0;
    /**
     * Returns current monotonic time in the same clock domain and epoch as
     * std::chrono::steady_clock::now().
     */
    virtual SteadyTime SteadyNow() const noexcept = 0;
};

/** Cryptographically secure random-byte source. */
class ISecureRandom {
  public:
    virtual ~ISecureRandom() = default;
    /** Fills the complete buffer; false leaves the content unusable. */
    virtual bool Fill(uint8_t *out_data, std::size_t in_size) noexcept = 0;
};

/**
 * Minimum remaining credential lifetime every direct browser plug-in requires
 * before reuse. A restored credential must stay valid long enough to finish
 * Redshift login after the cache hit, so it must outlive that login plus
 * client clock skew. The five-second SDK credential grace period is too small,
 * and a credential that expires mid-connect is not retried.
 */
constexpr uint32_t kMinimumRemainingLifetimeMillis = 5 * 60 * 1000;

/** Inputs that uniquely identify and bound one cache lookup. */
struct CacheRequest final {
    /** Deterministic, non-secret context emitted by ContextEncoder. */
    std::vector<uint8_t> context;
    /** Authentication method that owns the entry. */
    AuthMethod method = AuthMethod::BrowserSaml;
    /** Lock wait budget; must be greater than zero. */
    uint32_t idpResponseTimeoutSeconds = 0;
    /** Minimum milliseconds a credential must remain valid for reuse. */
    uint32_t minimumRemainingLifetimeMillis = 0;
    /** Optional earlier deadline that shortens every lock wait. */
    std::optional<SteadyTime> outerDeadline;
};

enum class CacheSource : uint8_t {
    /** No state; the caller continues with its existing flow. */
    Bypass = 0,
    /** Valid state restored from the protected persistent store. */
    Persistent = 1,
    /** The callback's state, returned whether or not it was persisted. */
    Fresh = 2
};

enum class BypassReason : uint8_t {
    /** No bypass occurred. */
    None = 0,
    /** Request context, method, timeout, or callback was invalid. */
    InvalidRequest = 1,
    /** A newer stored representation must be preserved. */
    Unsupported = 2,
    /** A stored representation exceeded a configured bound. */
    Oversized = 3,
    /** Required store, crypto, identity, or lock operation was unavailable. */
    Unavailable = 4,
    /** The per-entry lock deadline elapsed. */
    LockTimeout = 5,
    /** An unexpected cache-only exception was contained. */
    InternalFailure = 6
};

/** Outcome of one persistent-cache lookup or acquisition. */
struct CacheResult final {
    /** Identifies whether state was bypassed, restored, or freshly acquired. */
    CacheSource source = CacheSource::Bypass;
    /** Cache-only reason when source is Bypass. */
    BypassReason reason = BypassReason::None;
    /** Present for Persistent and Fresh results; absent for Bypass. */
    std::optional<AuthState> state;
    /** Fresh only: the record was replaced and read back with its write ID. */
    bool persisted = false;
};

/** Existing authentication flow invoked only when no reusable state exists. */
using AuthCallback = std::function<AuthState()>;

/**
 * @brief Reads reusable state or coordinates one acquisition per entry.
 *
 * Holds only references, so one instance serves concurrent calls. Every
 * cache step before the callback maps failures to a bypass; the callback
 * runs at most once, outside every cache catch, while the entry lock is
 * held, and its exceptions propagate unchanged after the lock is released.
 * Every step after the callback is best effort and the fresh state is
 * always returned.
 *
 * Typical use:
 * @code
 * CacheResult result = cache.GetOrAcquire(request, [&]() {
 *     return AcquireThroughExistingAuthenticationFlow();
 * });
 * @endcode
 */
class PersistentAuthCache final {
  public:
    /** Binds the platform services used by subsequent concurrent calls. */
    PersistentAuthCache(ICacheStore &in_store, ICacheLockProvider &in_locks,
                        IClock &in_clock, ISecureRandom &in_random) noexcept;
    PersistentAuthCache(const PersistentAuthCache &) = delete;
    PersistentAuthCache &operator=(const PersistentAuthCache &) = delete;

    /** Returns restored state, a cache bypass, or freshly acquired state. */
    CacheResult GetOrAcquire(const CacheRequest &in_request,
                             const AuthCallback &in_acquire);

  private:
    /** Internal classification of one decoded store generation. */
    struct Classified;

    /** Validates, names, reads, and locks an entry before acquisition. */
    std::optional<CacheResult> Prepare(const CacheRequest &in_request,
                                       EntryName &out_name,
                                       Digest &out_fingerprint,
                                       std::unique_ptr<ICacheLock> &out_lock);
    /** Loads a valid salt or safely creates/repairs it under its lock. */
    std::optional<BypassReason>
    LoadOrInitializeSalt(const CacheRequest &in_request, SecretBytes &out_salt);
    /** Reads and validates one record against its method and fingerprint. */
    Classified ReadAndClassify(
        const EntryName &in_name, AuthMethod in_method,
        const Digest &in_fingerprint,
        uint32_t in_minimumRemainingLifetimeMillis);
    /** Best-effort record replacement followed by generation readback. */
    bool PersistFresh(const AuthState &in_state, const CacheRequest &in_request,
                      const EntryName &in_name,
                      const Digest &in_fingerprint) noexcept;
    /** Returns the earlier request-budget or outer deadline. */
    SteadyTime WaitDeadline(const CacheRequest &in_request) const noexcept;

    /** Protected-store backend; lifetime exceeds this coordinator. */
    ICacheStore &m_store;
    /** Cross-process lock backend; lifetime exceeds this coordinator. */
    ICacheLockProvider &m_locks;
    /** Wall/monotonic clock source; lifetime exceeds this coordinator. */
    IClock &m_clock;
    /** Cryptographic random source; lifetime exceeds this coordinator. */
    ISecureRandom &m_random;
};

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift

#endif
