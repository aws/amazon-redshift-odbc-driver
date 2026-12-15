/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _PERSISTENTAUTHCACHECODEC_H_
#define _PERSISTENTAUTHCACHECODEC_H_

/*
 * Byte formats of the persistent authentication cache: SHA-256, bounded
 * big-endian tagged fields, acquisition contexts, entry naming, RSAC records,
 * and Credential Manager frames. Platform neutral; no Windows headers.
 *
 * These formats are intentionally explicit rather than library-serialized:
 * deterministic sorted bytes keep fingerprints and entry names stable across
 * dependency upgrades, SecretBytes avoids unwipeable bearer-token copies, and
 * the small bounded parser limits attack surface for same-user-writable input.
 */

#include "PersistentAuthCache.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {

/** SHA-256 of exactly the given bytes, or empty when it cannot be computed. */
std::optional<Digest> Sha256(const uint8_t *in_data,
                             std::size_t in_size) noexcept;

/** Incremental SHA-256. Any failure is sticky and Finish reports it. */
class Sha256Hasher final {
  public:
    /** Initializes an OpenSSL SHA-256 context; failure becomes sticky. */
    Sha256Hasher() noexcept;
    /** Releases the OpenSSL context. */
    ~Sha256Hasher() noexcept;
    Sha256Hasher(const Sha256Hasher &) = delete;
    Sha256Hasher &operator=(const Sha256Hasher &) = delete;

    /** Zero length accepts a null pointer; failures are sticky. */
    bool Update(const uint8_t *in_data, std::size_t in_size) noexcept;
    /** Adds one unsigned 32-bit value in big-endian order. */
    bool UpdateU32(uint32_t in_value) noexcept;
    /** Finalizes once; a second call or prior failure returns empty. */
    std::optional<Digest> Finish() noexcept;

  private:
    void *m_context;
    bool m_failed;
};

// ---------------------------------------------------------------------------
// Tagged fields use type-length-value encoding: the 16-bit field id is the
// type, the 32-bit length bounds the value, and flags describe compatibility
// semantics.
// Encoding: field_count:u16 || (id:u16 || flags:u8 || length:u32 || value)*.
// Ids are strictly ascending. Only Critical and Absent flag bits are valid;
// Absent requires zero length, and the parser must consume the input exactly.
// ---------------------------------------------------------------------------

/** Reject a record when an unrecognized field carries this flag. */
constexpr uint8_t kFieldFlagCritical = 0x01;
/** Represent an explicitly absent value; the encoded length must be zero. */
constexpr uint8_t kFieldFlagAbsent = 0x02;

/** Borrowed view of one parsed tagged field. */
struct TaggedField final {
    /** Numeric field type. */
    uint16_t id = 0;
    /** Compatibility flags; only Critical and Absent are defined. */
    uint8_t flags = 0;
    /** Points into the parser input and does not own the value bytes. */
    const uint8_t *data = nullptr;
    /** Value length in bytes. */
    std::size_t size = 0;
};

/**
 * @brief Collects fields into exact size secret buffers and emits them sorted.
 *
 * After the first failure every call fails, and Finish rejects duplicates.
 */
class TaggedFieldWriter final {
  public:
    /** Creates a single-use writer with field, total, and value-size bounds. */
    TaggedFieldWriter(std::size_t in_maxFields, std::size_t in_maxBytes,
                      std::size_t in_maxFieldBytes) noexcept;

    /** Adds raw field bytes. Any invalid input makes failure sticky. */
    bool Put(uint16_t in_id, uint8_t in_flags, const uint8_t *in_data,
             std::size_t in_size) noexcept;
    /** Adds an unsigned 16-bit big-endian value. */
    bool PutU16(uint16_t in_id, uint8_t in_flags, uint16_t in_value) noexcept;
    /** Adds a canonical one-byte boolean value. */
    bool PutBool(uint16_t in_id, uint8_t in_flags, bool in_value) noexcept;
    /** Adds a signed 64-bit big-endian value. */
    bool PutI64(uint16_t in_id, uint8_t in_flags, int64_t in_value) noexcept;
    /** Adds the exact bytes of a string view. */
    bool PutString(uint16_t in_id, uint8_t in_flags,
                   std::string_view in_value) noexcept;
    /** Adds an absent field with an empty value. */
    bool PutAbsent(uint16_t in_id, uint8_t in_flags) noexcept;
    /** Adds count:u16 followed by repeated length:u32 and string bytes. */
    bool PutStringList(uint16_t in_id, uint8_t in_flags,
                       const std::vector<std::string> &in_values) noexcept;

    /** Sorts and encodes once; empty means a prior error or duplicate id. */
    std::optional<SecretBytes> Finish() noexcept;

  private:
    /** Owned field retained until Finish sorts and emits the record. */
    struct Pending final {
        /** Numeric field type. */
        uint16_t id;
        /** Encoded compatibility flags. */
        uint8_t flags;
        /** Owned field value that is cleared on failure or destruction. */
        SecretBytes value;
    };
    /** Discards fields, makes failure sticky, and returns false. */
    bool Fail() noexcept;

    /** Maximum number of fields accepted by this writer. */
    std::size_t m_maxFields;
    /** Maximum encoded tagged-field sequence length in bytes. */
    std::size_t m_maxBytes;
    /** Maximum encoded value length for one field. */
    std::size_t m_maxFieldBytes;
    /** Encoded size accumulated so far, including the count. */
    std::size_t m_size;
    /** Sticky failure and single-use marker. */
    bool m_failed;
    /** Fields awaiting deterministic sorting and encoding. */
    std::vector<Pending> m_fields;
};

/**
 * @brief Strict parse; fields borrow the input. Empty when rejected.
 *
 * Decoders throw only std::bad_alloc, so an allocation failure is never
 * mistaken for a malformed input.
 */
std::optional<std::vector<TaggedField>>
ParseTaggedFields(const uint8_t *in_data, std::size_t in_size,
                  std::size_t in_maxFields,
                  std::size_t in_maxFieldBytes);

/** Strict parse of a PutStringList value. */
std::optional<std::vector<std::string>>
ParseStringList(const uint8_t *in_data, std::size_t in_size,
                std::size_t in_maxItems, std::size_t in_maxItemBytes);

// ---------------------------------------------------------------------------
// Acquisition context: version:u16 || tagged fields, at most 64 KiB,
// 64 fields, and 4 KiB per field value. Entry name:
// SHA-256(salt || method:u16 big-endian || context).
// ---------------------------------------------------------------------------

/** Current acquisition-context envelope version. */
constexpr uint16_t kContextFormatVersion = 1;
/** Maximum encoded acquisition-context length. */
constexpr std::size_t kMaxContextBytes = 64 * 1024;
/** Maximum number of acquisition-context fields. */
constexpr std::size_t kMaxContextFields = 64;
/** Maximum byte length of one acquisition-context field. */
constexpr std::size_t kMaxContextFieldBytes = 4 * 1024;

/**
 * Builds deterministic context bytes from caller-supplied field ids.
 * Context fields must contain stable identifiers only, never credentials or
 * other secrets.
 *
 * Typical use:
 * @code
 * ContextEncoder context;
 * context.PutString(1, issuer);
 * context.PutAbsent(2);
 * std::optional<std::vector<uint8_t>> bytes = context.Finish();
 * @endcode
 */
class ContextEncoder final {
  public:
    /** Creates a single-use encoder with the context-format bounds. */
    ContextEncoder() noexcept;

    /** Adds an unsigned 16-bit context field. */
    bool PutU16(uint16_t in_id, uint16_t in_value) noexcept;
    /** Adds a boolean context field. */
    bool PutBool(uint16_t in_id, bool in_value) noexcept;
    /** Adds a signed 64-bit context field. */
    bool PutI64(uint16_t in_id, int64_t in_value) noexcept;
    /** Adds the exact bytes of a string context field. */
    bool PutString(uint16_t in_id, std::string_view in_value) noexcept;
    /** Distinguishes an absent field from an empty present field. */
    bool PutAbsent(uint16_t in_id) noexcept;
    /** Adds a deterministic ordered list of string values. */
    bool PutStringList(uint16_t in_id,
                       const std::vector<std::string> &in_values) noexcept;

    /** Empty when any put failed, an id repeated, or a bound was exceeded. */
    std::optional<std::vector<uint8_t>> Finish() noexcept;

  private:
    TaggedFieldWriter m_writer;
};

/** True when the bytes are a complete, bounded, current version context. */
bool IsValidContext(const std::vector<uint8_t> &in_context);

/** SHA-256 of the context bytes. */
std::optional<Digest>
ContextFingerprint(const std::vector<uint8_t> &in_context) noexcept;

/** SHA-256(salt || method:u16 big-endian || context); empty unless the
    salt is kSaltLength bytes and the method is known. */
std::optional<EntryName>
DeriveEntryName(const SecretBytes &in_salt, AuthMethod in_method,
                const std::vector<uint8_t> &in_context) noexcept;

// ---------------------------------------------------------------------------
// Record: "RSAC" || version:u16 || tagged fields, at most 64 KiB.
// ---------------------------------------------------------------------------

/** Current RSAC record envelope version. */
constexpr uint16_t kRecordFormatVersion = 1;
/** Four-byte marker that identifies an RSAC authentication record. */
constexpr std::array<uint8_t, 4> kRecordMagic = {{'R', 'S', 'A', 'C'}};
/** Maximum encoded RSAC record length. */
constexpr std::size_t kMaxRecordBytes = 64 * 1024;

enum class RecordStatus : uint8_t {
    /** Record decoded and all bindings validated. */
    Ok = 1,
    /** Record uses a newer recognized envelope or context version. */
    Unsupported = 2,
    /** Record violates the current framing, fields, or bindings. */
    Malformed = 3
};

/**
 * @brief Encodes a valid state. Empty when the state is invalid for the
 *        method, created is not positive or follows expiration, or a bound
 *        is exceeded.
 */
std::optional<SecretBytes> EncodeRecord(const AuthState &in_state,
                                        AuthMethod in_method,
                                        const Digest &in_fingerprint,
                                        const WriteId &in_writeId,
                                        int64_t in_createdUtcMillis) noexcept;

/**
 * @brief Strictly decodes and validates against the expected method and
 *        fingerprint. Outputs are written only when Ok.
 *
 * A newer envelope or context version is Unsupported; everything else that
 * fails a check, including an unknown critical field, is Malformed. Throws
 * only std::bad_alloc.
 */
RecordStatus DecodeRecord(const uint8_t *in_data, std::size_t in_size,
                          AuthMethod in_method, const Digest &in_fingerprint,
                          AuthState &out_state, WriteId &out_writeId);

// ---------------------------------------------------------------------------
// Credential Manager frame. One DPAPI ciphertext is split across one generic
// credential's blob and attributes. The existing `RSACW201` magic bytes are
// retained so this identifier-only rename does not change the storage format.
// kStorageVersion independently versions the frame bytes. The blob holds:
//   magic[8] || version:u16 || header_size:u16 || ciphertext_length:u32 ||
//   segment_count:u16 || reserved:u16 || ciphertext_sha256[32]
// followed by the first ciphertext segment; attributes p000..p063 hold the
// remaining ciphertext in 256-byte segments.
// ---------------------------------------------------------------------------

namespace CredentialFrame {

/** Native limits: CRED_MAX_CREDENTIAL_BLOB_SIZE, CRED_MAX_ATTRIBUTES,
    CRED_MAX_VALUE_SIZE, CRED_MAX_STRING_LENGTH. */
/** Maximum CredentialBlob bytes accepted by Windows Credential Manager. */
constexpr std::size_t kBlobLimit = 5 * 512;
/** Maximum number of attributes on one Credential Manager item. */
constexpr std::size_t kAttributeLimit = 64;
/** Maximum bytes stored in one Credential Manager attribute value. */
constexpr std::size_t kAttributeValueLimit = 256;
/** Maximum UTF-16 code units in one attribute keyword. */
constexpr std::size_t kKeywordUnitLimit = 256;

/** Existing marker retained so the identifier rename does not change bytes. */
constexpr std::array<uint8_t, 8> kMagic = {
    {'R', 'S', 'A', 'C', 'W', '2', '0', '1'}};
/** Current version of the Credential Manager frame bytes. */
constexpr uint16_t kStorageVersion = 1;
/** Fixed Credential Manager frame-header length. */
constexpr std::size_t kHeaderSize = 8 + 2 + 2 + 4 + 2 + 2 + 32;
/** Ciphertext bytes available in CredentialBlob after the frame header. */
constexpr std::size_t kFirstSegmentLimit = kBlobLimit - kHeaderSize;
/** Total ciphertext capacity across CredentialBlob and all attributes. */
constexpr std::size_t kMaxCiphertextBytes =
    kFirstSegmentLimit + kAttributeLimit * kAttributeValueLimit;
/** UTF-16 units in a segment keyword such as p000. */
constexpr std::size_t kKeywordLength = 4;

static_assert(kHeaderSize == 52,
              "Credential Manager frame header must be 52 bytes");
static_assert(kFirstSegmentLimit == 2508,
              "first frame segment must be 2,508 bytes");
static_assert(kMaxCiphertextBytes == 18892,
              "frame capacity must be 18,892 bytes");

/** Borrowed native attribute; the keyword is UTF-16 without terminator. */
struct SegmentView final {
    /** Borrowed segment keyword such as u"p000". */
    const char16_t *keyword = nullptr;
    /** Measured units, or kKeywordUnitLimit + 1 when unterminated. */
    std::size_t keywordLength = 0;
    /** Native attribute flags; current frames require zero. */
    uint32_t flags = 0;
    /** Borrowed ciphertext segment bytes. */
    const uint8_t *value = nullptr;
    /** Declared ciphertext segment length. */
    std::size_t valueSize = 0;
};

/** Borrowed view of one complete native Credential Manager item. */
struct FrameView final {
    /** CredentialBlob bytes containing the header and first segment. */
    const uint8_t *blob = nullptr;
    /** Declared CredentialBlob length. */
    std::size_t blobSize = 0;
    /** Borrowed attribute views containing remaining segments. */
    const SegmentView *segments = nullptr;
    /** Number of borrowed attribute views. */
    std::size_t segmentCount = 0;
};

enum class ParseStatus : uint8_t {
    /** Frame validated and ciphertext was reconstructed. */
    Ok = 1,
    /** Frame violates the current layout or checksum. */
    Malformed = 2,
    /** Frame has the recognized magic and a newer version. */
    Unsupported = 3,
    /** Hashing failed, so corruption cannot be established. */
    Unavailable = 4
};

/** Validates everything before copying; out_ciphertext is set only when Ok.
    Unavailable reports an operational hashing failure rather than corrupt data.
    Throws only std::bad_alloc. */
ParseStatus ParseFrame(const FrameView &in_frame, SecretBytes &out_ciphertext);

/**
 * Frame pieces ready for one native item. Blob contains the header and first
 * segment; keywords and values are parallel arrays for remaining attributes.
 */
struct BuiltFrame final {
    /** Header plus the first ciphertext segment. */
    SecretBytes blob;
    /** Ordered attribute keywords p000 through p063 as needed. */
    std::vector<std::u16string> keywords;
    /** Ordered remaining ciphertext segments corresponding to keywords. */
    std::vector<SecretBytes> values;
};

/** False when the ciphertext is empty or exceeds kMaxCiphertextBytes; never
    truncates. Throws only std::bad_alloc. */
bool BuildFrame(const uint8_t *in_ciphertext, std::size_t in_size,
                BuiltFrame &out_frame);

/**
 * @brief SHA-256 over the caller's metadata bytes and the complete native
 *        generation. Empty when any declared size exceeds its native limit
 *        or a pointer is missing, so the caller preserves the item.
 */
std::optional<Digest> RawFrameIdentity(const FrameView &in_frame,
                                       const uint8_t *in_metadata,
                                       std::size_t in_metadataSize) noexcept;

/** Returns u"p000" through u"p063", or empty when out of range. */
std::u16string SegmentKeyword(std::size_t in_index);

/** Parses a canonical pNNN keyword and rejects out-of-range indices. */
std::optional<std::size_t> ParseSegmentKeyword(const char16_t *in_keyword,
                                               std::size_t in_length) noexcept;

} // namespace CredentialFrame

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift

#endif
