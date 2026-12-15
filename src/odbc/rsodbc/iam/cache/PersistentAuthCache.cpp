/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include "PersistentAuthCache.h"

#include "PersistentAuthCacheCodec.h"
#include "rs_secure_zero.h"
#include "rslog.h"

#include <cstring>
#include <stdexcept>
#include <utility>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {

// ---------------------------------------------------------------------------
// SecretBytes
// ---------------------------------------------------------------------------

SecretBytes::SecretBytes(std::size_t in_size)
    : m_data(in_size > 0 ? new uint8_t[in_size]() : nullptr), m_size(in_size) {}

SecretBytes::SecretBytes(const uint8_t *in_data, std::size_t in_size)
    : SecretBytes(in_size) {
    if (in_size > 0) {
        if (in_data == nullptr) {
            throw std::invalid_argument(
                "SecretBytes: null data with nonzero length");
        }
        std::memcpy(m_data.get(), in_data, in_size);
    }
}

SecretBytes SecretBytes::FromString(std::string_view in_text) {
    return SecretBytes(reinterpret_cast<const uint8_t *>(in_text.data()),
                       in_text.size());
}

SecretBytes::SecretBytes(SecretBytes &&io_other) noexcept
    : m_data(std::move(io_other.m_data)), m_size(io_other.m_size) {
    io_other.m_size = 0;
}

SecretBytes &SecretBytes::operator=(SecretBytes &&io_other) noexcept {
    if (this != &io_other) {
        Clear();
        m_data = std::move(io_other.m_data);
        m_size = io_other.m_size;
        io_other.m_size = 0;
    }
    return *this;
}

void SecretBytes::Clear() noexcept {
    if (m_data && m_size > 0) {
        rs_secure_zero(m_data.get(), m_size);
    }
    m_data.reset();
    m_size = 0;
}

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

bool IsValidAuthMethod(uint16_t in_value) noexcept {
    return in_value >= static_cast<uint16_t>(AuthMethod::BrowserSaml) &&
           in_value <= static_cast<uint16_t>(AuthMethod::BrowserIdc);
}

std::optional<CredentialKind>
ExpectedCredentialKind(AuthMethod in_method) noexcept {
    switch (in_method) {
    case AuthMethod::BrowserSaml:
    case AuthMethod::BrowserAzureAd:
        return CredentialKind::AwsRoleSession;
    case AuthMethod::BrowserAzureAdOAuth2:
        return CredentialKind::ExternalIdpAccessToken;
    case AuthMethod::BrowserIdc:
        return CredentialKind::IdentityCenterAccessToken;
    }
    // Deliberately omit default so compilers can flag newly added methods;
    // invalid numeric values take the explicit empty-result path here.
    return std::nullopt;
}

namespace {

/** Returns true when a required secret is present and within its bound. */
bool BoundedSecret(const SecretBytes &in_value) noexcept {
    return !in_value.Empty() && in_value.Size() <= kMaxSecretFieldBytes;
}

/** Returns true when text length is within its inclusive bounds. */
bool BoundedText(const std::string &in_value, std::size_t in_min) noexcept {
    return in_value.size() >= in_min &&
           in_value.size() <= kMaxFinalContextTextBytes;
}

} // namespace

bool IsValidAuthState(const AuthState &in_state,
                      AuthMethod in_method) noexcept {
    const std::optional<CredentialKind> expected =
        ExpectedCredentialKind(in_method);
    if (!expected || in_state.kind != *expected ||
        in_state.expirationUtcMillis <= 0) {
        return false;
    }

    // Token methods carry exactly one access token and no SAML final context.
    if (in_state.kind != CredentialKind::AwsRoleSession) {
        return BoundedSecret(in_state.accessToken) &&
               in_state.accessKeyId.Empty() &&
               in_state.secretAccessKey.Empty() &&
               in_state.sessionToken.Empty() && in_state.dbUser.empty() &&
               in_state.dbGroups.empty() && !in_state.forceLowercase &&
               !in_state.autoCreate && in_state.roleArn.empty() &&
               in_state.principalArn.empty();
    }

    // Role sessions require all three AWS secrets and their bounded SAML
    // authorization context; no access token may be present.
    if (!BoundedSecret(in_state.accessKeyId) ||
        !BoundedSecret(in_state.secretAccessKey) ||
        !BoundedSecret(in_state.sessionToken) ||
        !in_state.accessToken.Empty() || !BoundedText(in_state.dbUser, 0) ||
        !BoundedText(in_state.roleArn, 1) ||
        !BoundedText(in_state.principalArn, 1) ||
        in_state.dbGroups.size() > kMaxFinalContextGroups) {
        return false;
    }
    for (const std::string &group : in_state.dbGroups) {
        if (!BoundedText(group, 0)) {
            return false;
        }
    }
    return true;
}

EntryName EntryName::Salt() noexcept {
    EntryName name;
    name.isSalt = true;
    return name;
}

std::string EntryNameSuffix(const EntryName &in_name) {
    if (in_name.isSalt) {
        return "salt";
    }
    static const char kHex[] = "0123456789abcdef";
    std::string suffix = "entry.";
    suffix.reserve(suffix.size() + in_name.digest.size() * 2);
    for (uint8_t byte : in_name.digest) {
        suffix.push_back(kHex[byte >> 4]);
        suffix.push_back(kHex[byte & 0x0F]);
    }
    return suffix;
}

// ---------------------------------------------------------------------------
// Coordinator
// ---------------------------------------------------------------------------

struct PersistentAuthCache::Classified final {
    enum class Kind : uint8_t {
        /** Decoded, bound, and unexpired record. */
        Valid,
        /** No native item exists. */
        Absent,
        /** Valid record whose expiration has passed. */
        Expired,
        /** Corrupt record with a deletable generation identity. */
        Malformed,
        /** Recognized record from a newer format generation. */
        Unsupported,
        /** Native item or plaintext exceeds its configured bound. */
        Oversized,
        /** Item could not be safely classified. */
        Unavailable
    };

    /** Final classification of the native item. */
    Kind kind = Kind::Unavailable;
    /** Decoded state, populated only for Valid. */
    std::optional<AuthState> state;
    /** Decoded generation ID used to validate successful writes. */
    WriteId writeId{};
    /** Raw identity of an expired or malformed generation. */
    std::optional<Digest> identity;

    /** Returns true only for generations eligible for guarded deletion. */
    bool IsDeletionCandidate() const noexcept {
        return kind == Kind::Expired || kind == Kind::Malformed;
    }

    /** Returns true when both observations identify one deletion candidate. */
    bool SameGeneration(const Classified &in_other) const noexcept {
        return IsDeletionCandidate() && kind == in_other.kind && identity &&
               in_other.identity && *identity == *in_other.identity;
    }
};

namespace {

constexpr const char *kAuthMethodNames[] = {
    "unknown",                // Unrecognized method value.
    "BrowserSAML",            // BrowserSaml.
    "BrowserAzureAD",         // BrowserAzureAd.
    "BrowserAzureADOAuth2",   // BrowserAzureAdOAuth2.
    "BrowserIdcAuthPlugin"};  // BrowserIdc.
constexpr const char *kReadStatusNames[] = {
    "unknown",      // Unrecognized read result.
    "found",        // Complete bytes were read.
    "absent",       // No stored item exists.
    "unsupported",  // A newer representation must be preserved.
    "malformed",    // Corrupt bytes have a generation identity.
    "oversized",    // The item exceeds the requested bound.
    "unavailable"}; // The store could not classify the item safely.
constexpr const char *kMutationStatusNames[] = {
    "unknown",        // Unrecognized mutation result.
    "changed",        // Replacement or deletion completed.
    "absent",         // Delete found no item.
    "failed",         // Nothing changed.
    "indeterminate",  // The item may have changed.
    "oversized"};     // The replacement exceeds native capacity.
constexpr const char *kLockStatusNames[] = {
    "unknown",      // Unrecognized lock result.
    "acquired",     // Lock ownership was obtained.
    "timed_out",    // The wait deadline elapsed.
    "unavailable"}; // The lock could not be created or validated safely.
constexpr const char *kBypassReasonNames[] = {
    "none",              // No bypass occurred.
    "invalid_request",   // Request or callback validation failed.
    "unsupported",       // A newer stored representation was found.
    "oversized",         // Stored data exceeded its bound.
    "unavailable",       // A required cache operation was unavailable.
    "lock_timeout",      // The lock wait deadline elapsed.
    "internal_failure"}; // An unexpected cache-only failure was contained.

/** Returns a bounded enum diagnostic name without exposing a public API. */
template <typename Enum, std::size_t Size>
const char *DiagnosticName(Enum in_value,
                           const char *const (&in_names)[Size]) noexcept {
    const std::size_t index = static_cast<std::size_t>(in_value);
    return index < Size ? in_names[index] : "unknown";
}

static_assert(static_cast<std::size_t>(AuthMethod::BrowserIdc) + 1 ==
                  sizeof(kAuthMethodNames) / sizeof(kAuthMethodNames[0]),
              "update authentication method diagnostics");
static_assert(static_cast<std::size_t>(ReadStatus::Unavailable) + 1 ==
                  sizeof(kReadStatusNames) / sizeof(kReadStatusNames[0]),
              "update read status diagnostics");
static_assert(static_cast<std::size_t>(MutationStatus::Oversized) + 1 ==
                  sizeof(kMutationStatusNames) /
                      sizeof(kMutationStatusNames[0]),
              "update mutation status diagnostics");
static_assert(static_cast<std::size_t>(LockStatus::Unavailable) + 1 ==
                  sizeof(kLockStatusNames) / sizeof(kLockStatusNames[0]),
              "update lock status diagnostics");
static_assert(static_cast<std::size_t>(BypassReason::InternalFailure) + 1 ==
                  sizeof(kBypassReasonNames) /
                      sizeof(kBypassReasonNames[0]),
              "update bypass reason diagnostics");

/** Returns whether expiration exceeds now by the required margin. */
bool HasMinimumRemainingLifetime(
    int64_t in_now, int64_t in_expiration,
    uint32_t in_minimumRemainingLifetimeMillis) noexcept {
    if (in_now < 0 || in_expiration <= in_now) {
        return false;
    }
    const uint64_t remaining = static_cast<uint64_t>(in_expiration) -
                               static_cast<uint64_t>(in_now);
    return remaining >= in_minimumRemainingLifetimeMillis;
}

/** Constructs a bypass result without authentication state. */
CacheResult Bypass(BypassReason in_reason) noexcept {
    CacheResult result;
    result.reason = in_reason;
    return result;
}

} // namespace

PersistentAuthCache::PersistentAuthCache(ICacheStore &in_store,
                                         ICacheLockProvider &in_locks,
                                         IClock &in_clock,
                                         ISecureRandom &in_random) noexcept
    : m_store(in_store), m_locks(in_locks), m_clock(in_clock),
      m_random(in_random) {}

CacheResult PersistentAuthCache::GetOrAcquire(const CacheRequest &in_request,
                                              const AuthCallback &in_acquire) {
    const char *method = DiagnosticName(in_request.method, kAuthMethodNames);
    /** Emits a best-effort, secret-free reason for a cache bypass. */
    auto logBypass = [method](BypassReason in_reason) noexcept {
        try {
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache bypass: method=%s, reason=%s", method,
                DiagnosticName(in_reason, kBypassReasonNames));
        } catch (...) {
            // Diagnostics never change cache or authentication outcomes.
        }
    };
    if (!in_acquire) {
        logBypass(BypassReason::InvalidRequest);
        return Bypass(BypassReason::InvalidRequest);
    }

    // The entry lock lives in this frame so it spans the callback and is
    // released by unwinding before a callback exception leaves this call.
    std::unique_ptr<ICacheLock> lock;
    EntryName name;
    Digest fingerprint{};
    std::optional<CacheResult> early;
    try {
        early = Prepare(in_request, name, fingerprint, lock);
    } catch (...) {
        logBypass(BypassReason::InternalFailure);
        return Bypass(BypassReason::InternalFailure);
    }
    if (early) {
        try {
            if (early->source == CacheSource::Persistent) {
                RS_LOG_DEBUG("IAMCACHE",
                             "Persistent cache hit: method=%s", method);
            } else {
                RS_LOG_DEBUG(
                    "IAMCACHE",
                    "Persistent cache bypass: method=%s, reason=%s", method,
                    DiagnosticName(early->reason, kBypassReasonNames));
            }
        } catch (...) {
            // Diagnostics never discard a valid hit or alter a bypass.
        }
        return std::move(*early);
    }

    // The existing authentication flow, outside every cache catch.
    AuthState fresh = in_acquire();

    CacheResult result;
    result.persisted = PersistFresh(fresh, in_request, name, fingerprint);
    lock.reset();
    result.source = CacheSource::Fresh;
    result.state = std::move(fresh);
    try {
        RS_LOG_DEBUG("IAMCACHE",
                     "Persistent cache fresh result: method=%s, persisted=%s",
                     method, result.persisted ? "true" : "false");
    } catch (...) {
        // Diagnostics must not discard a successfully acquired credential.
    }
    return result;
}

std::optional<CacheResult>
PersistentAuthCache::Prepare(const CacheRequest &in_request,
                             EntryName &out_name, Digest &out_fingerprint,
                             std::unique_ptr<ICacheLock> &out_lock) {
    using Kind = Classified::Kind;
    /** Maps internal entry classifications to secret-free diagnostic text. */
    auto kindName = [](Kind in_kind) noexcept -> const char * {
        switch (in_kind) {
        case Kind::Valid:
            return "valid";
        case Kind::Absent:
            return "absent";
        case Kind::Expired:
            return "expired";
        case Kind::Malformed:
            return "malformed";
        case Kind::Unsupported:
            return "unsupported";
        case Kind::Oversized:
            return "oversized";
        case Kind::Unavailable:
            return "unavailable";
        }
        return "unknown";
    };

    if (!IsValidAuthMethod(static_cast<uint16_t>(in_request.method)) ||
        in_request.idpResponseTimeoutSeconds == 0 ||
        !IsValidContext(in_request.context)) {
        return Bypass(BypassReason::InvalidRequest);
    }
    const std::optional<Digest> fingerprint =
        ContextFingerprint(in_request.context);
    if (!fingerprint) {
        return Bypass(BypassReason::InternalFailure);
    }

    std::optional<EntryName> name;
    {
        SecretBytes salt;
        if (const std::optional<BypassReason> saltFailure =
                LoadOrInitializeSalt(in_request, salt)) {
            return Bypass(*saltFailure);
        }
        name = DeriveEntryName(salt, in_request.method, in_request.context);
    }
    if (!name) {
        return Bypass(BypassReason::InternalFailure);
    }
    out_name = *name;
    out_fingerprint = *fingerprint;

    // Maps a final classification to its result; empty for absent and stale.
    auto terminal = [](Classified &io_read) -> std::optional<CacheResult> {
        switch (io_read.kind) {
        case Kind::Valid: {
            CacheResult hit;
            hit.source = CacheSource::Persistent;
            hit.state = std::move(io_read.state);
            return std::optional<CacheResult>(std::move(hit));
        }
        case Kind::Unsupported:
            return Bypass(BypassReason::Unsupported);
        case Kind::Oversized:
            return Bypass(BypassReason::Oversized);
        case Kind::Unavailable:
            return Bypass(BypassReason::Unavailable);
        case Kind::Absent:
        case Kind::Expired:
        case Kind::Malformed:
            break;
        }
        return std::nullopt;
    };

    // Unlocked read; never mutates.
    Classified initial = ReadAndClassify(
        *name, in_request.method, *fingerprint,
        in_request.minimumRemainingLifetimeMillis);
    RS_LOG_DEBUG("IAMCACHE",
                 "Persistent cache initial entry read: result=%s",
                 kindName(initial.kind));
    if (std::optional<CacheResult> result = terminal(initial)) {
        return result;
    }

    const LockStatus entryLockStatus =
        m_locks.Acquire(*name, WaitDeadline(in_request), out_lock);
    RS_LOG_DEBUG("IAMCACHE", "Persistent cache entry lock: status=%s",
                 DiagnosticName(entryLockStatus, kLockStatusNames));
    switch (entryLockStatus) {
    case LockStatus::Acquired:
        if (out_lock) {
            break;
        }
        return Bypass(BypassReason::Unavailable);
    case LockStatus::TimedOut:
        return Bypass(BypassReason::LockTimeout);
    default:
        return Bypass(BypassReason::Unavailable);
    }

    // Mandatory locked reread.
    Classified locked = ReadAndClassify(
        *name, in_request.method, *fingerprint,
        in_request.minimumRemainingLifetimeMillis);
    RS_LOG_DEBUG("IAMCACHE",
                 "Persistent cache locked entry read: result=%s",
                 kindName(locked.kind));
    if (std::optional<CacheResult> result = terminal(locked)) {
        return result;
    }
    if (locked.kind == Kind::Absent) {
        return std::nullopt;
    }
    // Expired state can be replaced atomically after fresh acquisition; only
    // malformed state must be removed before the callback may run.
    if (locked.kind == Kind::Expired) {
        return std::nullopt;
    }

    // Malformed under the lock. Delete only the generation seen both before and
    // under the lock; otherwise one confirming reread must show it is stable.
    if (!locked.identity) {
        return Bypass(BypassReason::Unavailable);
    }
    if (!initial.SameGeneration(locked)) {
        Classified confirm = ReadAndClassify(
            *name, in_request.method, *fingerprint,
            in_request.minimumRemainingLifetimeMillis);
        if (std::optional<CacheResult> result = terminal(confirm)) {
            return result;
        }
        if (confirm.kind == Kind::Absent) {
            return std::nullopt;
        }
        if (!confirm.SameGeneration(locked)) {
            return Bypass(BypassReason::Unavailable);
        }
    }

    const MutationStatus deleted = m_store.Delete(*name);
    if (deleted == MutationStatus::Changed ||
        deleted == MutationStatus::Absent) {
        return std::nullopt;
    }
    return Bypass(BypassReason::Unavailable);
}

std::optional<BypassReason>
PersistentAuthCache::LoadOrInitializeSalt(const CacheRequest &in_request,
                                          SecretBytes &out_salt) {
    const EntryName saltName = EntryName::Salt();

    struct SaltRead final {
        enum class Kind : uint8_t {
            Found,
            Absent,
            Repairable,
            Preserve
        };
        Kind kind = Kind::Preserve;
        std::optional<Digest> identity;
    };

    /**
     * Reads and classifies the current salt representation without mutation.
     */
    auto readSalt = [&]() -> SaltRead {
        // Read enough bounded plaintext to identify and repair any current
        // representation whose length is not the fixed salt length.
        StoreRead read = m_store.Read(saltName, kMaxRecordBytes);
        RS_LOG_DEBUG(
            "IAMCACHE",
            "Persistent cache salt read: status=%s, bytes=%zu",
            DiagnosticName(read.status, kReadStatusNames), read.bytes.Size());
        SaltRead observed;
        if (read.status == ReadStatus::Absent) {
            observed.kind = SaltRead::Kind::Absent;
            return observed;
        }
        if (read.status == ReadStatus::Found) {
            if (read.bytes.Size() == kSaltLength) {
                out_salt = std::move(read.bytes);
                observed.kind = SaltRead::Kind::Found;
                return observed;
            }
            observed.identity =
                Sha256(read.bytes.Data(), read.bytes.Size());
            if (observed.identity) {
                observed.kind = SaltRead::Kind::Repairable;
            }
            return observed;
        }
        if (read.status == ReadStatus::Malformed) {
            observed.kind = SaltRead::Kind::Repairable;
            observed.identity = read.identity;
        }
        // Unsupported, oversized, and unavailable representations are
        // preserved. A future format or uncertain native operation must not
        // be overwritten by an older process.
        return observed;
    };

    const SaltRead first = readSalt();
    if (first.kind == SaltRead::Kind::Found) {
        return std::nullopt;
    }
    if (first.kind == SaltRead::Kind::Preserve) {
        return BypassReason::Unavailable;
    }

    std::unique_ptr<ICacheLock> lock;
    const LockStatus status =
        m_locks.Acquire(saltName, WaitDeadline(in_request), lock);
    RS_LOG_DEBUG("IAMCACHE", "Persistent cache salt lock: status=%s",
                 DiagnosticName(status, kLockStatusNames));
    if (status == LockStatus::TimedOut) {
        return BypassReason::LockTimeout;
    }
    if (status != LockStatus::Acquired || !lock) {
        return BypassReason::Unavailable;
    }

    const SaltRead second = readSalt();
    if (second.kind == SaltRead::Kind::Found) {
        return std::nullopt;
    }
    if (second.kind == SaltRead::Kind::Preserve) {
        return BypassReason::Unavailable;
    }
    if (second.kind == SaltRead::Kind::Repairable) {
        // Confirm the same corrupt generation while holding the cooperative
        // salt lock before replacing it. A changing or unidentifiable item is
        // preserved rather than clobbered.
        const SaltRead confirm = readSalt();
        if (confirm.kind == SaltRead::Kind::Found) {
            return std::nullopt;
        }
        if (confirm.kind != SaltRead::Kind::Repairable ||
            !second.identity || !confirm.identity ||
            *second.identity != *confirm.identity) {
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache salt repair skipped: generation changed");
            return BypassReason::Unavailable;
        }
        RS_LOG_DEBUG("IAMCACHE",
                     "Persistent cache salt repair: replacing corrupt salt");
    }

    SecretBytes generated(kSaltLength);
    if (!m_random.Fill(generated.Data(), generated.Size())) {
        RS_LOG_DEBUG("IAMCACHE",
                     "Persistent cache salt generation failed");
        return BypassReason::Unavailable;
    }
    const MutationStatus replaced =
        m_store.Replace(saltName, generated.Data(), generated.Size());
    RS_LOG_DEBUG("IAMCACHE", "Persistent cache salt write: status=%s",
                 DiagnosticName(replaced, kMutationStatusNames));
    if (replaced != MutationStatus::Changed) {
        return BypassReason::Unavailable;
    }
    // Every process adopts the durable readback, not the bytes it generated.
    if (readSalt().kind != SaltRead::Kind::Found) {
        RS_LOG_DEBUG("IAMCACHE",
                     "Persistent cache salt readback failed");
        return BypassReason::Unavailable;
    }
    return std::nullopt;
}

PersistentAuthCache::Classified
PersistentAuthCache::ReadAndClassify(
    const EntryName &in_name, AuthMethod in_method,
    const Digest &in_fingerprint,
    uint32_t in_minimumRemainingLifetimeMillis) {
    using Kind = Classified::Kind;
    Classified result;

    // Classify native-store outcomes before parsing any record bytes.
    StoreRead read = m_store.Read(in_name, kMaxRecordBytes);
    RS_LOG_DEBUG(
        "IAMCACHE",
        "Persistent cache entry read: method=%s, status=%s, bytes=%zu",
        DiagnosticName(in_method, kAuthMethodNames),
        DiagnosticName(read.status, kReadStatusNames), read.bytes.Size());
    switch (read.status) {
    case ReadStatus::Found:
        break;
    case ReadStatus::Absent:
        result.kind = Kind::Absent;
        return result;
    case ReadStatus::Unsupported:
        result.kind = Kind::Unsupported;
        return result;
    case ReadStatus::Oversized:
        result.kind = Kind::Oversized;
        return result;
    case ReadStatus::Malformed:
        result.kind = Kind::Malformed;
        result.identity = read.identity;
        return result;
    default:
        result.kind = Kind::Unavailable;
        return result;
    }

    const SecretBytes &bytes = read.bytes;
    // Beyond the record bound nothing is hashed, decoded, or deleted; only the
    // fixed prefix separates a newer envelope from an oversized item.
    if (bytes.Size() > kMaxRecordBytes) {
        const bool newer =
            bytes.Size() >= kRecordMagic.size() + 2 &&
            std::memcmp(bytes.Data(), kRecordMagic.data(),
                        kRecordMagic.size()) == 0 &&
            ((bytes.Data()[kRecordMagic.size()] << 8) |
             bytes.Data()[kRecordMagic.size() + 1]) >
                kRecordFormatVersion;
        result.kind = newer ? Kind::Unsupported : Kind::Oversized;
        return result;
    }

    result.identity = Sha256(bytes.Data(), bytes.Size());

    // Decode and bind the record to the expected method and request context.
    AuthState state;
    switch (DecodeRecord(bytes.Data(), bytes.Size(), in_method, in_fingerprint,
                         state, result.writeId)) {
    case RecordStatus::Ok:
        break;
    case RecordStatus::Unsupported:
        result.kind = Kind::Unsupported;
        return result;
    default:
        result.kind = Kind::Malformed;
        return result;
    }

    // Treat records inside the caller's safety margin as expired.
    if (HasMinimumRemainingLifetime(
            m_clock.UtcMillis(), state.expirationUtcMillis,
            in_minimumRemainingLifetimeMillis)) {
        result.kind = Kind::Valid;
        result.state = std::move(state);
    } else {
        result.kind = Kind::Expired;
    }
    return result;
}

bool PersistentAuthCache::PersistFresh(const AuthState &in_state,
                                       const CacheRequest &in_request,
                                       const EntryName &in_name,
                                       const Digest &in_fingerprint) noexcept {
    try {
        // Refuse incomplete state or state inside the caller's safety margin
        // before allocating a generation identifier or mutating the store.
        const int64_t now = m_clock.UtcMillis();
        if (!IsValidAuthState(in_state, in_request.method) ||
            !HasMinimumRemainingLifetime(
                now, in_state.expirationUtcMillis,
                in_request.minimumRemainingLifetimeMillis)) {
            return false;
        }

        // Bind a random generation ID into the encoded replacement.
        WriteId writeId{};
        if (!m_random.Fill(writeId.data(), writeId.size())) {
            return false;
        }
        std::optional<SecretBytes> encoded = EncodeRecord(
            in_state, in_request.method, in_fingerprint, writeId, now);
        if (!encoded ||
            m_store.Replace(in_name, encoded->Data(), encoded->Size()) !=
                MutationStatus::Changed) {
            return false;
        }
        // Readback proves this generation, by write ID, is the visible one.
        const Classified readback = ReadAndClassify(
            in_name, in_request.method, in_fingerprint,
            in_request.minimumRemainingLifetimeMillis);
        return readback.kind == Classified::Kind::Valid &&
               readback.writeId == writeId;
    } catch (...) {
        return false;
    }
}

SteadyTime PersistentAuthCache::WaitDeadline(
    const CacheRequest &in_request) const noexcept {
    SteadyTime deadline =
        m_clock.SteadyNow() +
        std::chrono::seconds(in_request.idpResponseTimeoutSeconds);
    if (in_request.outerDeadline && *in_request.outerDeadline < deadline) {
        deadline = *in_request.outerDeadline;
    }
    return deadline;
}

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift
