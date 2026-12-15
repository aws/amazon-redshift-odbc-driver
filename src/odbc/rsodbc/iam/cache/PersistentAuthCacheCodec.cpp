/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include "PersistentAuthCacheCodec.h"

#include "rs_secure_zero.h"

#include <openssl/evp.h>

#include <algorithm>
#include <cstring>
#include <limits>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {

namespace {

// Fixed-width framing sizes from tagged fields and the record wire format.
constexpr std::size_t kCountBytes = 2; // Unsigned 16-bit field count.
constexpr std::size_t kFieldHeaderBytes =
    2 + 1 + 4; // Field id, flags, and unsigned 32-bit value length.
constexpr std::size_t kVersionBytes = 2; // Unsigned 16-bit format version.
constexpr std::size_t kRecordHeaderBytes =
    kRecordMagic.size() + kVersionBytes; // Magic plus record version.
/** Maximum fields accepted in one top-level authentication record. */
constexpr std::size_t kMaxRecordFields = 64;
/** Maximum fields accepted in a nested payload or final context. */
constexpr std::size_t kMaxNestedFields = 64;

// Top-level fields in one persisted authentication record.
enum RecordField : uint16_t {
    kFieldContextVersion = 1, // Acquisition-context format version.
    kFieldMethod = 2, // Browser authentication method that produced state.
    kFieldCredentialKind = 3, // Role session or access-token payload shape.
    kFieldFingerprint = 4, // Digest binding state to acquisition context.
    kFieldWriteId = 5, // Random generation id used for writeback validation.
    kFieldCreated = 6, // UTC creation timestamp in milliseconds.
    kFieldExpiration = 7, // Issuer expiration timestamp in milliseconds.
    kFieldPayload = 8, // Nested secret credential fields.
    kFieldFinalContext = 9 // Nested authorization state needed on restore.
};

// Fields inside the secret credential payload.
enum PayloadField : uint16_t {
    kPayloadAccessKeyId = 1, // Temporary AWS access-key id.
    kPayloadSecretAccessKey = 2, // Temporary AWS secret access key.
    kPayloadSessionToken = 3, // Temporary AWS role-session token.
    kPayloadTokenKind = 4, // External IdP or Identity Center token marker.
    kPayloadToken = 5 // Access-token bytes.
};

// Fields inside the final authorization context restored with a credential.
enum FinalContextField : uint16_t {
    kFinalKind = 1, // SAML authorization state or native-token marker.
    kFinalDbUser = 2, // Effective Redshift database user.
    kFinalDbGroups = 3, // Effective Redshift database groups.
    kFinalForceLowercase = 4, // Effective group-lowercasing decision.
    kFinalAutoCreate = 5, // Effective database-user auto-create decision.
    kFinalRoleArn = 6, // Selected AWS role ARN.
    kFinalPrincipalArn = 7 // Selected SAML provider principal ARN.
};

/** Capacity for direct field-ID indexing; element zero remains unused. */
constexpr std::size_t kFieldIndexSize = 16;
static_assert(kFieldFinalContext < kFieldIndexSize,
              "record field IDs must fit FieldIndex");
static_assert(kPayloadToken < kFieldIndexSize,
              "payload field IDs must fit FieldIndex");
static_assert(kFinalPrincipalArn < kFieldIndexSize,
              "final-context field IDs must fit FieldIndex");

// Stored token-kind and final-context discriminator values.
/** Payload marker for an external identity-provider access token. */
constexpr uint16_t kTokenKindExternal = 1;
/** Payload marker for an IAM Identity Center access token. */
constexpr uint16_t kTokenKindIdentityCenter = 2;
/** Final-context marker for restored SAML authorization state. */
constexpr uint16_t kFinalKindSaml = 1;
/** Final-context marker for token methods with no extra authorization state. */
constexpr uint16_t kFinalKindNative = 2;

// Reject size arithmetic that would wrap before applying format bounds.
bool CheckedAdd(std::size_t in_lhs, std::size_t in_rhs,
                std::size_t &out_sum) noexcept {
    if (in_lhs > (std::numeric_limits<std::size_t>::max)() - in_rhs) {
        return false;
    }
    out_sum = in_lhs + in_rhs;
    return true;
}

/** Reads an unsigned 16-bit big-endian value. */
uint16_t ReadU16(const uint8_t *in_data) noexcept {
    return static_cast<uint16_t>((in_data[0] << 8) | in_data[1]);
}

/** Reads an unsigned 32-bit big-endian value. */
uint32_t ReadU32(const uint8_t *in_data) noexcept {
    return (static_cast<uint32_t>(in_data[0]) << 24) |
           (static_cast<uint32_t>(in_data[1]) << 16) |
           (static_cast<uint32_t>(in_data[2]) << 8) |
           static_cast<uint32_t>(in_data[3]);
}

/** Reads a signed 64-bit value from its big-endian bit representation. */
int64_t ReadI64(const uint8_t *in_data) noexcept {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value = (value << 8) | in_data[i];
    }
    return static_cast<int64_t>(value);
}

/** Writes an unsigned 16-bit value in big-endian order. */
void WriteU16(uint8_t *out_data, uint16_t in_value) noexcept {
    out_data[0] = static_cast<uint8_t>(in_value >> 8);
    out_data[1] = static_cast<uint8_t>(in_value);
}

/** Writes an unsigned 32-bit value in big-endian order. */
void WriteU32(uint8_t *out_data, uint32_t in_value) noexcept {
    for (int i = 0; i < 4; ++i) {
        out_data[i] = static_cast<uint8_t>(in_value >> (24 - 8 * i));
    }
}

// Known fields by id, so lookups never depend on input order.
struct FieldIndex final {
    std::array<const TaggedField *, kFieldIndexSize> fields{};
    std::size_t knownCount = 0;

    const TaggedField *Get(uint16_t in_id) const noexcept {
        return in_id < fields.size() ? fields[in_id] : nullptr;
    }
};

// Indexes ids 1..in_maxKnownId; an unknown critical field rejects the input
// and an unknown noncritical field is ignored.
bool IndexFields(const std::vector<TaggedField> &in_fields,
                 uint16_t in_maxKnownId,
                 FieldIndex &out_index) noexcept {
    if (in_maxKnownId >= out_index.fields.size()) {
        return false;
    }
    for (const TaggedField &field : in_fields) {
        if (field.id >= 1 && field.id <= in_maxKnownId) {
            out_index.fields[field.id] = &field;
            ++out_index.knownCount;
        } else if ((field.flags & kFieldFlagCritical) != 0) {
            return false;
        }
    }
    return true;
}

// A required field: present, flagged exactly critical, and within the length
// range.
const TaggedField *Required(const FieldIndex &in_index, uint16_t in_id,
                            std::size_t in_min,
                            std::size_t in_max) noexcept {
    const TaggedField *field = in_index.Get(in_id);
    if (field == nullptr || field->flags != kFieldFlagCritical ||
        field->size < in_min || field->size > in_max) {
        return nullptr;
    }
    return field;
}

/** Copies a borrowed tagged-field value into a string. */
std::string ToString(const TaggedField &in_field) {
    return std::string(reinterpret_cast<const char *>(in_field.data),
                       in_field.size);
}

/** Encodes the credential-kind-specific secret payload. */
std::optional<SecretBytes> EncodePayload(const AuthState &in_state) {
    TaggedFieldWriter writer(kMaxNestedFields, kMaxRecordBytes,
                             kMaxSecretFieldBytes);
    bool ok = true;
    if (in_state.kind == CredentialKind::AwsRoleSession) {
        ok = writer.Put(kPayloadAccessKeyId, kFieldFlagCritical,
                        in_state.accessKeyId.Data(),
                        in_state.accessKeyId.Size()) &&
             writer.Put(kPayloadSecretAccessKey, kFieldFlagCritical,
                        in_state.secretAccessKey.Data(),
                        in_state.secretAccessKey.Size()) &&
             writer.Put(kPayloadSessionToken, kFieldFlagCritical,
                        in_state.sessionToken.Data(),
                        in_state.sessionToken.Size());
    } else {
        const uint16_t tokenKind =
            in_state.kind == CredentialKind::IdentityCenterAccessToken
                ? kTokenKindIdentityCenter
                : kTokenKindExternal;
        ok =
            writer.PutU16(kPayloadTokenKind, kFieldFlagCritical, tokenKind) &&
            writer.Put(kPayloadToken, kFieldFlagCritical,
                       in_state.accessToken.Data(),
                       in_state.accessToken.Size());
    }
    if (!ok) {
        return std::nullopt;
    }
    return writer.Finish();
}

/** Encodes the authorization context needed when state is restored. */
std::optional<SecretBytes> EncodeFinalContext(const AuthState &in_state) {
    TaggedFieldWriter writer(kMaxNestedFields, kMaxRecordBytes,
                             kMaxRecordBytes);
    bool ok = true;
    if (in_state.kind == CredentialKind::AwsRoleSession) {
        ok = writer.PutU16(kFinalKind, kFieldFlagCritical, kFinalKindSaml) &&
             writer.PutString(kFinalDbUser, kFieldFlagCritical,
                              in_state.dbUser) &&
             writer.PutStringList(kFinalDbGroups, kFieldFlagCritical,
                                  in_state.dbGroups) &&
             writer.PutBool(kFinalForceLowercase, kFieldFlagCritical,
                            in_state.forceLowercase) &&
             writer.PutBool(kFinalAutoCreate, kFieldFlagCritical,
                            in_state.autoCreate) &&
             writer.PutString(kFinalRoleArn, kFieldFlagCritical,
                              in_state.roleArn) &&
             writer.PutString(kFinalPrincipalArn, kFieldFlagCritical,
                              in_state.principalArn);
    } else {
        ok = writer.PutU16(kFinalKind, kFieldFlagCritical, kFinalKindNative);
    }
    if (!ok) {
        return std::nullopt;
    }
    return writer.Finish();
}

// Decodes the credential payload into io_state; false when malformed.
// The caller validates the completed AuthState after both nested sections.
bool DecodePayload(const TaggedField &in_payload, CredentialKind in_kind,
                   AuthState &io_state) {
    std::optional<std::vector<TaggedField>> fields =
        ParseTaggedFields(in_payload.data, in_payload.size, kMaxNestedFields,
                 kMaxSecretFieldBytes);
    FieldIndex index;
    if (!fields || !IndexFields(*fields, kPayloadToken, index)) {
        return false;
    }

    if (in_kind == CredentialKind::AwsRoleSession) {
        const TaggedField *keyId =
            Required(index, kPayloadAccessKeyId, 1, kMaxSecretFieldBytes);
        const TaggedField *secret =
            Required(index, kPayloadSecretAccessKey, 1, kMaxSecretFieldBytes);
        const TaggedField *session =
            Required(index, kPayloadSessionToken, 1, kMaxSecretFieldBytes);
        if (keyId == nullptr || secret == nullptr || session == nullptr ||
            index.knownCount != 3) {
            return false;
        }
        io_state.accessKeyId = SecretBytes(keyId->data, keyId->size);
        io_state.secretAccessKey = SecretBytes(secret->data, secret->size);
        io_state.sessionToken = SecretBytes(session->data, session->size);
        return true;
    }

    const TaggedField *tokenKind = Required(index, kPayloadTokenKind, 2, 2);
    const TaggedField *token =
        Required(index, kPayloadToken, 1, kMaxSecretFieldBytes);
    if (tokenKind == nullptr || token == nullptr || index.knownCount != 2) {
        return false;
    }
    const uint16_t expectedTokenKind =
        in_kind == CredentialKind::IdentityCenterAccessToken
            ? kTokenKindIdentityCenter
            : kTokenKindExternal;
    if (ReadU16(tokenKind->data) != expectedTokenKind) {
        return false;
    }
    io_state.accessToken = SecretBytes(token->data, token->size);
    return true;
}

// Decodes final authorization context into io_state; false when malformed.
// Token records require the native marker and no additional context fields.
bool DecodeFinalContext(const TaggedField &in_context, CredentialKind in_kind,
                        AuthState &io_state) {
    std::optional<std::vector<TaggedField>> fields = ParseTaggedFields(
        in_context.data, in_context.size, kMaxNestedFields, kMaxRecordBytes);
    FieldIndex index;
    if (!fields || !IndexFields(*fields, kFinalPrincipalArn, index)) {
        return false;
    }
    const TaggedField *kind = Required(index, kFinalKind, 2, 2);
    if (kind == nullptr) {
        return false;
    }
    const uint16_t kindValue = ReadU16(kind->data);

    if (in_kind != CredentialKind::AwsRoleSession) {
        return kindValue == kFinalKindNative && index.knownCount == 1;
    }
    if (kindValue != kFinalKindSaml) {
        return false;
    }

    const TaggedField *dbUser =
        Required(index, kFinalDbUser, 0, kMaxFinalContextTextBytes);
    const TaggedField *groups =
        Required(index, kFinalDbGroups, kCountBytes, kMaxRecordBytes);
    const TaggedField *lowercase = Required(index, kFinalForceLowercase, 1, 1);
    const TaggedField *autoCreate = Required(index, kFinalAutoCreate, 1, 1);
    const TaggedField *roleArn =
        Required(index, kFinalRoleArn, 1, kMaxFinalContextTextBytes);
    const TaggedField *principalArn =
        Required(index, kFinalPrincipalArn, 1, kMaxFinalContextTextBytes);
    if (dbUser == nullptr || groups == nullptr || lowercase == nullptr ||
        autoCreate == nullptr || roleArn == nullptr ||
        principalArn == nullptr || lowercase->data[0] > 1 ||
        autoCreate->data[0] > 1) {
        return false;
    }
    std::optional<std::vector<std::string>> groupList =
        ParseStringList(groups->data, groups->size, kMaxFinalContextGroups,
                        kMaxFinalContextTextBytes);
    if (!groupList) {
        return false;
    }
    io_state.dbUser = ToString(*dbUser);
    io_state.dbGroups = std::move(*groupList);
    io_state.forceLowercase = lowercase->data[0] == 1;
    io_state.autoCreate = autoCreate->data[0] == 1;
    io_state.roleArn = ToString(*roleArn);
    io_state.principalArn = ToString(*principalArn);
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// SHA-256
// ---------------------------------------------------------------------------

Sha256Hasher::Sha256Hasher() noexcept
    : m_context(EVP_MD_CTX_new()), m_failed(false) {
    if (m_context == nullptr ||
        EVP_DigestInit_ex(static_cast<EVP_MD_CTX *>(m_context), EVP_sha256(),
                          nullptr) != 1) {
        m_failed = true;
    }
}

Sha256Hasher::~Sha256Hasher() noexcept {
    if (m_context != nullptr) {
        EVP_MD_CTX_free(static_cast<EVP_MD_CTX *>(m_context));
    }
}

bool Sha256Hasher::Update(const uint8_t *in_data,
                          std::size_t in_size) noexcept {
    if (m_failed) {
        return false;
    }
    if (in_size == 0) {
        return true;
    }
    if (in_data == nullptr ||
        EVP_DigestUpdate(static_cast<EVP_MD_CTX *>(m_context), in_data,
                         in_size) != 1) {
        m_failed = true;
    }
    return !m_failed;
}

bool Sha256Hasher::UpdateU32(uint32_t in_value) noexcept {
    uint8_t bytes[4];
    WriteU32(bytes, in_value);
    return Update(bytes, sizeof(bytes));
}

std::optional<Digest> Sha256Hasher::Finish() noexcept {
    if (m_failed) {
        return std::nullopt;
    }
    // Finish is terminal; a second call reports failure.
    m_failed = true;
    Digest digest{};
    unsigned int length = 0;
    if (EVP_DigestFinal_ex(static_cast<EVP_MD_CTX *>(m_context), digest.data(),
                           &length) != 1 ||
        length != digest.size()) {
        return std::nullopt;
    }
    return digest;
}

std::optional<Digest> Sha256(const uint8_t *in_data,
                             std::size_t in_size) noexcept {
    Sha256Hasher hasher;
    if (!hasher.Update(in_data, in_size)) {
        return std::nullopt;
    }
    return hasher.Finish();
}

// ---------------------------------------------------------------------------
// Tagged fields
// ---------------------------------------------------------------------------

TaggedFieldWriter::TaggedFieldWriter(std::size_t in_maxFields,
                                     std::size_t in_maxBytes,
                                     std::size_t in_maxFieldBytes) noexcept
    : m_maxFields(in_maxFields), m_maxBytes(in_maxBytes),
      m_maxFieldBytes(in_maxFieldBytes), m_size(kCountBytes), m_failed(false) {
    if (in_maxFields > 0xFFFFu || in_maxBytes < kCountBytes) {
        Fail();
    }
}

bool TaggedFieldWriter::Fail() noexcept {
    // Each pending SecretBytes clears itself when destroyed.
    m_failed = true;
    std::vector<Pending>().swap(m_fields);
    m_size = kCountBytes;
    return false;
}

bool TaggedFieldWriter::Put(uint16_t in_id, uint8_t in_flags,
                            const uint8_t *in_data,
                            std::size_t in_size) noexcept {
    if (m_failed) {
        return false;
    }
    std::size_t fieldBytes = 0;
    std::size_t newSize = 0;
    if (m_fields.size() >= m_maxFields || in_size > m_maxFieldBytes ||
        in_size > 0xFFFFFFFFu || (in_size > 0 && in_data == nullptr) ||
        (in_flags & ~(kFieldFlagCritical | kFieldFlagAbsent)) != 0 ||
        ((in_flags & kFieldFlagAbsent) != 0 && in_size != 0) ||
        !CheckedAdd(kFieldHeaderBytes, in_size, fieldBytes) ||
        !CheckedAdd(m_size, fieldBytes, newSize) || newSize > m_maxBytes) {
        return Fail();
    }
    try {
        m_fields.push_back(
            Pending{in_id, in_flags, SecretBytes(in_data, in_size)});
    } catch (...) {
        return Fail();
    }
    m_size = newSize;
    return true;
}

bool TaggedFieldWriter::PutU16(uint16_t in_id, uint8_t in_flags,
                               uint16_t in_value) noexcept {
    uint8_t bytes[2];
    WriteU16(bytes, in_value);
    return Put(in_id, in_flags, bytes, sizeof(bytes));
}

bool TaggedFieldWriter::PutBool(uint16_t in_id, uint8_t in_flags,
                                bool in_value) noexcept {
    const uint8_t byte = in_value ? 1 : 0;
    return Put(in_id, in_flags, &byte, 1);
}

bool TaggedFieldWriter::PutI64(uint16_t in_id, uint8_t in_flags,
                               int64_t in_value) noexcept {
    uint8_t bytes[8];
    const uint64_t bits = static_cast<uint64_t>(in_value);
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    }
    return Put(in_id, in_flags, bytes, sizeof(bytes));
}

bool TaggedFieldWriter::PutString(uint16_t in_id, uint8_t in_flags,
                                  std::string_view in_value) noexcept {
    return Put(in_id, in_flags,
               reinterpret_cast<const uint8_t *>(in_value.data()),
               in_value.size());
}

bool TaggedFieldWriter::PutAbsent(uint16_t in_id, uint8_t in_flags) noexcept {
    return Put(in_id, static_cast<uint8_t>(in_flags | kFieldFlagAbsent),
               nullptr, 0);
}

bool TaggedFieldWriter::PutStringList(
    uint16_t in_id, uint8_t in_flags,
    const std::vector<std::string> &in_values) noexcept {
    if (m_failed) {
        return false;
    }
    if (in_values.size() > 0xFFFFu) {
        return Fail();
    }
    std::size_t total = kCountBytes;
    for (const std::string &value : in_values) {
        if (value.size() > 0xFFFFFFFFu || !CheckedAdd(total, 4, total) ||
            !CheckedAdd(total, value.size(), total) ||
            total > m_maxFieldBytes) {
            return Fail();
        }
    }
    try {
        SecretBytes encoded(total);
        uint8_t *out = encoded.Data();
        WriteU16(out, static_cast<uint16_t>(in_values.size()));
        std::size_t offset = kCountBytes;
        for (const std::string &value : in_values) {
            WriteU32(out + offset, static_cast<uint32_t>(value.size()));
            offset += 4;
            if (!value.empty()) {
                std::memcpy(out + offset, value.data(), value.size());
            }
            offset += value.size();
        }
        return Put(in_id, in_flags, encoded.Data(), encoded.Size());
    } catch (...) {
        return Fail();
    }
}

std::optional<SecretBytes> TaggedFieldWriter::Finish() noexcept {
    if (m_failed) {
        return std::nullopt;
    }
    try {
        std::sort(m_fields.begin(), m_fields.end(),
                  [](const Pending &lhs, const Pending &rhs) {
                      return lhs.id < rhs.id;
                  });
        for (std::size_t i = 1; i < m_fields.size(); ++i) {
            if (m_fields[i - 1].id == m_fields[i].id) {
                Fail();
                return std::nullopt;
            }
        }
        SecretBytes out(m_size);
        uint8_t *bytes = out.Data();
        WriteU16(bytes, static_cast<uint16_t>(m_fields.size()));
        std::size_t offset = kCountBytes;
        for (const Pending &field : m_fields) {
            WriteU16(bytes + offset, field.id);
            bytes[offset + 2] = field.flags;
            WriteU32(bytes + offset + 3,
                     static_cast<uint32_t>(field.value.Size()));
            offset += kFieldHeaderBytes;
            if (!field.value.Empty()) {
                std::memcpy(bytes + offset, field.value.Data(),
                            field.value.Size());
                offset += field.value.Size();
            }
        }
        // Single use: clear pending values and refuse further puts.
        Fail();
        return std::optional<SecretBytes>(std::move(out));
    } catch (...) {
        Fail();
        return std::nullopt;
    }
}

std::optional<std::vector<TaggedField>>
ParseTaggedFields(const uint8_t *in_data, std::size_t in_size,
                  std::size_t in_maxFields,
                  std::size_t in_maxFieldBytes) {
    if (in_data == nullptr || in_size < kCountBytes) {
        return std::nullopt;
    }
    const std::size_t count = ReadU16(in_data);
    if (count > in_maxFields) {
        return std::nullopt;
    }
    std::vector<TaggedField> fields;
    fields.reserve(count);
    std::size_t offset = kCountBytes;
    for (std::size_t i = 0; i < count; ++i) {
        std::size_t headerEnd = 0;
        if (!CheckedAdd(offset, kFieldHeaderBytes, headerEnd) ||
            headerEnd > in_size) {
            return std::nullopt;
        }
        TaggedField field;
        field.id = ReadU16(in_data + offset);
        field.flags = in_data[offset + 2];
        const uint32_t length = ReadU32(in_data + offset + 3);
        std::size_t valueEnd = 0;
        if ((field.flags & ~(kFieldFlagCritical | kFieldFlagAbsent)) != 0 ||
            ((field.flags & kFieldFlagAbsent) != 0 && length != 0) ||
            (!fields.empty() && field.id <= fields.back().id) ||
            length > in_maxFieldBytes ||
            !CheckedAdd(headerEnd, length, valueEnd) || valueEnd > in_size) {
            return std::nullopt;
        }
        field.data = in_data + headerEnd;
        field.size = length;
        fields.push_back(field);
        offset = valueEnd;
    }
    if (offset != in_size) {
        return std::nullopt;
    }
    return fields;
}

std::optional<std::vector<std::string>>
ParseStringList(const uint8_t *in_data, std::size_t in_size,
                std::size_t in_maxItems, std::size_t in_maxItemBytes) {
    if (in_data == nullptr || in_size < kCountBytes) {
        return std::nullopt;
    }
    const std::size_t count = ReadU16(in_data);
    if (count > in_maxItems) {
        return std::nullopt;
    }
    std::vector<std::string> values;
    values.reserve(count);
    std::size_t offset = kCountBytes;
    for (std::size_t i = 0; i < count; ++i) {
        std::size_t lengthEnd = 0;
        if (!CheckedAdd(offset, 4, lengthEnd) || lengthEnd > in_size) {
            return std::nullopt;
        }
        const uint32_t length = ReadU32(in_data + offset);
        std::size_t valueEnd = 0;
        if (length > in_maxItemBytes ||
            !CheckedAdd(lengthEnd, length, valueEnd) || valueEnd > in_size) {
            return std::nullopt;
        }
        values.emplace_back(reinterpret_cast<const char *>(in_data + lengthEnd),
                            length);
        offset = valueEnd;
    }
    if (offset != in_size) {
        return std::nullopt;
    }
    return values;
}

// ---------------------------------------------------------------------------
// Acquisition context and naming
// ---------------------------------------------------------------------------

ContextEncoder::ContextEncoder() noexcept
    : m_writer(kMaxContextFields, kMaxContextBytes - kVersionBytes,
               kMaxContextFieldBytes) {}

bool ContextEncoder::PutU16(uint16_t in_id, uint16_t in_value) noexcept {
    return m_writer.PutU16(in_id, 0, in_value);
}

bool ContextEncoder::PutBool(uint16_t in_id, bool in_value) noexcept {
    return m_writer.PutBool(in_id, 0, in_value);
}

bool ContextEncoder::PutI64(uint16_t in_id, int64_t in_value) noexcept {
    return m_writer.PutI64(in_id, 0, in_value);
}

bool ContextEncoder::PutString(uint16_t in_id,
                               std::string_view in_value) noexcept {
    return m_writer.PutString(in_id, 0, in_value);
}

bool ContextEncoder::PutAbsent(uint16_t in_id) noexcept {
    return m_writer.PutAbsent(in_id, 0);
}

bool ContextEncoder::PutStringList(
    uint16_t in_id, const std::vector<std::string> &in_values) noexcept {
    return m_writer.PutStringList(in_id, 0, in_values);
}

std::optional<std::vector<uint8_t>> ContextEncoder::Finish() noexcept {
    std::optional<SecretBytes> fields = m_writer.Finish();
    if (!fields) {
        return std::nullopt;
    }
    try {
        std::vector<uint8_t> bytes(kVersionBytes + fields->Size());
        WriteU16(bytes.data(), kContextFormatVersion);
        std::memcpy(bytes.data() + kVersionBytes, fields->Data(),
                    fields->Size());
        return bytes;
    } catch (...) {
        return std::nullopt;
    }
}

bool IsValidContext(const std::vector<uint8_t> &in_context) {
    if (in_context.size() < kVersionBytes + kCountBytes ||
        in_context.size() > kMaxContextBytes ||
        ReadU16(in_context.data()) != kContextFormatVersion) {
        return false;
    }
    return ParseTaggedFields(in_context.data() + kVersionBytes,
                    in_context.size() - kVersionBytes, kMaxContextFields,
                    kMaxContextFieldBytes)
        .has_value();
}

std::optional<Digest>
ContextFingerprint(const std::vector<uint8_t> &in_context) noexcept {
    return Sha256(in_context.data(), in_context.size());
}

std::optional<EntryName>
DeriveEntryName(const SecretBytes &in_salt, AuthMethod in_method,
                const std::vector<uint8_t> &in_context) noexcept {
    if (in_salt.Size() != kSaltLength ||
        !IsValidAuthMethod(static_cast<uint16_t>(in_method))) {
        return std::nullopt;
    }
    uint8_t methodBytes[2];
    WriteU16(methodBytes, static_cast<uint16_t>(in_method));
    Sha256Hasher hasher;
    hasher.Update(in_salt.Data(), in_salt.Size());
    hasher.Update(methodBytes, sizeof(methodBytes));
    hasher.Update(in_context.data(), in_context.size());
    std::optional<Digest> digest = hasher.Finish();
    if (!digest) {
        return std::nullopt;
    }
    EntryName name;
    name.digest = *digest;
    return name;
}

// ---------------------------------------------------------------------------
// Record
// ---------------------------------------------------------------------------

std::optional<SecretBytes> EncodeRecord(const AuthState &in_state,
                                        AuthMethod in_method,
                                        const Digest &in_fingerprint,
                                        const WriteId &in_writeId,
                                        int64_t in_createdUtcMillis) noexcept {
    if (!IsValidAuthState(in_state, in_method) || in_createdUtcMillis <= 0 ||
        in_createdUtcMillis > in_state.expirationUtcMillis) {
        return std::nullopt;
    }
    try {
        std::optional<SecretBytes> payload = EncodePayload(in_state);
        std::optional<SecretBytes> finalContext = EncodeFinalContext(in_state);
        if (!payload || !finalContext) {
            return std::nullopt;
        }
        TaggedFieldWriter writer(
            kMaxRecordFields, kMaxRecordBytes - kRecordHeaderBytes,
            kMaxRecordBytes);
        const bool ok =
            writer.PutU16(kFieldContextVersion, kFieldFlagCritical,
                          kContextFormatVersion) &&
            writer.PutU16(kFieldMethod, kFieldFlagCritical,
                          static_cast<uint16_t>(in_method)) &&
            writer.PutU16(kFieldCredentialKind, kFieldFlagCritical,
                          static_cast<uint16_t>(in_state.kind)) &&
            writer.Put(kFieldFingerprint, kFieldFlagCritical,
                       in_fingerprint.data(), in_fingerprint.size()) &&
            writer.Put(kFieldWriteId, kFieldFlagCritical, in_writeId.data(),
                       in_writeId.size()) &&
            writer.PutI64(kFieldCreated, kFieldFlagCritical,
                          in_createdUtcMillis) &&
            writer.PutI64(kFieldExpiration, kFieldFlagCritical,
                          in_state.expirationUtcMillis) &&
            writer.Put(kFieldPayload, kFieldFlagCritical, payload->Data(),
                       payload->Size()) &&
            writer.Put(kFieldFinalContext, kFieldFlagCritical,
                       finalContext->Data(), finalContext->Size());
        std::optional<SecretBytes> fields = ok ? writer.Finish() : std::nullopt;
        if (!fields) {
            return std::nullopt;
        }
        SecretBytes record(kRecordHeaderBytes + fields->Size());
        std::memcpy(record.Data(), kRecordMagic.data(), kRecordMagic.size());
        WriteU16(record.Data() + kRecordMagic.size(), kRecordFormatVersion);
        std::memcpy(record.Data() + kRecordHeaderBytes, fields->Data(),
                    fields->Size());
        return std::optional<SecretBytes>(std::move(record));
    } catch (...) {
        return std::nullopt;
    }
}

RecordStatus DecodeRecord(const uint8_t *in_data, std::size_t in_size,
                          AuthMethod in_method, const Digest &in_fingerprint,
                          AuthState &out_state, WriteId &out_writeId) {
    if (in_data == nullptr || in_size < kRecordHeaderBytes ||
        in_size > kMaxRecordBytes ||
        std::memcmp(in_data, kRecordMagic.data(), kRecordMagic.size()) != 0) {
        return RecordStatus::Malformed;
    }
    const uint16_t version = ReadU16(in_data + kRecordMagic.size());
    if (version > kRecordFormatVersion) {
        return RecordStatus::Unsupported;
    }
    if (version != kRecordFormatVersion) {
        return RecordStatus::Malformed;
    }

    std::optional<std::vector<TaggedField>> fields = ParseTaggedFields(
        in_data + kRecordHeaderBytes, in_size - kRecordHeaderBytes,
        kMaxRecordFields, kMaxRecordBytes);
    FieldIndex index;
    if (!fields || !IndexFields(*fields, kFieldFinalContext, index)) {
        return RecordStatus::Malformed;
    }

    const TaggedField *contextVersion =
        Required(index, kFieldContextVersion, 2, 2);
    if (contextVersion == nullptr) {
        return RecordStatus::Malformed;
    }
    const uint16_t contextVersionValue = ReadU16(contextVersion->data);
    if (contextVersionValue > kContextFormatVersion) {
        return RecordStatus::Unsupported;
    }

    const TaggedField *method = Required(index, kFieldMethod, 2, 2);
    const TaggedField *kind = Required(index, kFieldCredentialKind, 2, 2);
    const TaggedField *fingerprint = Required(index, kFieldFingerprint, 32, 32);
    const TaggedField *writeId = Required(index, kFieldWriteId, 16, 16);
    const TaggedField *created = Required(index, kFieldCreated, 8, 8);
    const TaggedField *expiration = Required(index, kFieldExpiration, 8, 8);
    const TaggedField *payload =
        Required(index, kFieldPayload, kCountBytes, kMaxRecordBytes);
    const TaggedField *finalContext =
        Required(index, kFieldFinalContext, kCountBytes, kMaxRecordBytes);
    if (contextVersionValue != kContextFormatVersion || method == nullptr ||
        kind == nullptr || fingerprint == nullptr || writeId == nullptr ||
        created == nullptr || expiration == nullptr || payload == nullptr ||
        finalContext == nullptr) {
        return RecordStatus::Malformed;
    }

    // The expected kind is derived from the expected method, never trusted from
    // input.
    const std::optional<CredentialKind> expectedKind =
        ExpectedCredentialKind(in_method);
    if (!expectedKind ||
        ReadU16(method->data) != static_cast<uint16_t>(in_method) ||
        ReadU16(kind->data) != static_cast<uint16_t>(*expectedKind) ||
        std::memcmp(fingerprint->data, in_fingerprint.data(),
                    in_fingerprint.size()) != 0) {
        return RecordStatus::Malformed;
    }
    const int64_t createdValue = ReadI64(created->data);
    const int64_t expirationValue = ReadI64(expiration->data);
    if (createdValue <= 0 || expirationValue <= 0 ||
        createdValue > expirationValue) {
        return RecordStatus::Malformed;
    }

    AuthState state;
    state.kind = *expectedKind;
    state.expirationUtcMillis = expirationValue;
    if (!DecodePayload(*payload, state.kind, state) ||
        !DecodeFinalContext(*finalContext, state.kind, state) ||
        !IsValidAuthState(state, in_method)) {
        return RecordStatus::Malformed;
    }

    out_state = std::move(state);
    std::memcpy(out_writeId.data(), writeId->data, out_writeId.size());
    return RecordStatus::Ok;
}

// ---------------------------------------------------------------------------
// Credential Manager frame
// ---------------------------------------------------------------------------

namespace CredentialFrame {

namespace {

/** Byte offset of the frame version immediately after the magic. */
constexpr std::size_t kVersionOffset = kMagic.size();
/** Byte offset of the encoded fixed header length. */
constexpr std::size_t kHeaderSizeOffset = kVersionOffset + 2;
/** Byte offset of the complete ciphertext length. */
constexpr std::size_t kLengthOffset = kHeaderSizeOffset + 2;
/** Byte offset of the number of attribute-backed segments. */
constexpr std::size_t kSegmentCountOffset = kLengthOffset + 4;
/** Byte offset of the reserved zero field. */
constexpr std::size_t kReservedOffset = kSegmentCountOffset + 2;
/** Byte offset of the complete ciphertext SHA-256 digest. */
constexpr std::size_t kDigestOffset = kReservedOffset + 2;
static_assert(kDigestOffset + 32 == kHeaderSize,
              "frame header layout must fill the header");
static_assert(kAttributeLimit <= 1000, "segment index must fit three digits");

/** Unique valid segmentation derived from one ciphertext length. */
struct Layout final {
    /** Bytes carried in CredentialBlob after the frame header. */
    std::size_t firstSegment = 0;
    /** Number of additional Credential Manager attributes. */
    std::size_t attributeCount = 0;
    /** Bytes in the final attribute, or zero when there are none. */
    std::size_t lastAttributeSize = 0;
};

/** Computes the canonical segment layout for a bounded ciphertext length. */
bool LayoutFor(std::size_t in_length, Layout &out_layout) noexcept {
    if (in_length == 0 || in_length > kMaxCiphertextBytes) {
        return false;
    }
    out_layout.firstSegment = (std::min)(in_length, kFirstSegmentLimit);
    const std::size_t remaining = in_length - out_layout.firstSegment;
    out_layout.attributeCount =
        (remaining + kAttributeValueLimit - 1) / kAttributeValueLimit;
    out_layout.lastAttributeSize =
        out_layout.attributeCount == 0
            ? 0
            : remaining -
                  (out_layout.attributeCount - 1) * kAttributeValueLimit;
    return true;
}

/** Returns the canonical size of one attribute-backed segment. */
std::size_t AttributeSize(const Layout &in_layout,
                          std::size_t in_index) noexcept {
    return in_index + 1 == in_layout.attributeCount
               ? in_layout.lastAttributeSize
               : kAttributeValueLimit;
}

} // namespace

std::u16string SegmentKeyword(std::size_t in_index) {
    if (in_index >= kAttributeLimit) {
        return std::u16string();
    }
    std::u16string keyword(kKeywordLength, u'0');
    keyword[0] = u'p';
    keyword[1] = static_cast<char16_t>(u'0' + (in_index / 100) % 10);
    keyword[2] = static_cast<char16_t>(u'0' + (in_index / 10) % 10);
    keyword[3] = static_cast<char16_t>(u'0' + in_index % 10);
    return keyword;
}

std::optional<std::size_t> ParseSegmentKeyword(const char16_t *in_keyword,
                                               std::size_t in_length) noexcept {
    if (in_keyword == nullptr || in_length != kKeywordLength ||
        in_keyword[0] != u'p') {
        return std::nullopt;
    }
    std::size_t index = 0;
    for (std::size_t i = 1; i < kKeywordLength; ++i) {
        if (in_keyword[i] < u'0' || in_keyword[i] > u'9') {
            return std::nullopt;
        }
        index = index * 10 + static_cast<std::size_t>(in_keyword[i] - u'0');
    }
    if (index >= kAttributeLimit) {
        return std::nullopt;
    }
    return index;
}

ParseStatus ParseFrame(const FrameView &in_frame, SecretBytes &out_ciphertext) {
    // Identity first: a recognized magic with a newer version is preserved;
    // version 0 was never written and is corrupt.
    if (in_frame.blob == nullptr || in_frame.blobSize < kVersionOffset + 2 ||
        std::memcmp(in_frame.blob, kMagic.data(), kMagic.size()) != 0) {
        return ParseStatus::Malformed;
    }
    const uint16_t version = ReadU16(in_frame.blob + kVersionOffset);
    if (version > kStorageVersion) {
        return ParseStatus::Unsupported;
    }
    if (version != kStorageVersion || in_frame.blobSize < kHeaderSize ||
        in_frame.blobSize > kBlobLimit ||
        ReadU16(in_frame.blob + kHeaderSizeOffset) != kHeaderSize ||
        ReadU16(in_frame.blob + kReservedOffset) != 0) {
        return ParseStatus::Malformed;
    }

    // Declared totals must match the only layout the length allows.
    const uint32_t length = ReadU32(in_frame.blob + kLengthOffset);
    Layout layout;
    if (!LayoutFor(length, layout) ||
        ReadU16(in_frame.blob + kSegmentCountOffset) != layout.attributeCount ||
        in_frame.blobSize != kHeaderSize + layout.firstSegment ||
        in_frame.segmentCount != layout.attributeCount ||
        (layout.attributeCount > 0 && in_frame.segments == nullptr)) {
        return ParseStatus::Malformed;
    }

    std::array<const SegmentView *, kAttributeLimit> ordered{};
    for (std::size_t i = 0; i < layout.attributeCount; ++i) {
        const SegmentView &segment = in_frame.segments[i];
        const std::optional<std::size_t> index =
            ParseSegmentKeyword(segment.keyword, segment.keywordLength);
        if (segment.flags != 0 || !index || *index >= layout.attributeCount ||
            ordered[*index] != nullptr ||
            segment.valueSize != AttributeSize(layout, *index) ||
            segment.value == nullptr) {
            return ParseStatus::Malformed;
        }
        ordered[*index] = &segment;
    }

    // Checksum over the borrowed ciphertext in logical order before any copy.
    Sha256Hasher hasher;
    if (!hasher.Update(in_frame.blob + kHeaderSize, layout.firstSegment)) {
        return ParseStatus::Unavailable;
    }
    for (std::size_t i = 0; i < layout.attributeCount; ++i) {
        if (!hasher.Update(ordered[i]->value, ordered[i]->valueSize)) {
            return ParseStatus::Unavailable;
        }
    }
    const std::optional<Digest> digest = hasher.Finish();
    if (!digest) {
        return ParseStatus::Unavailable;
    }
    if (std::memcmp(digest->data(), in_frame.blob + kDigestOffset, 32) != 0) {
        return ParseStatus::Malformed;
    }

    SecretBytes ciphertext(length);
    uint8_t *cursor = ciphertext.Data();
    std::memcpy(cursor, in_frame.blob + kHeaderSize, layout.firstSegment);
    cursor += layout.firstSegment;
    for (std::size_t i = 0; i < layout.attributeCount; ++i) {
        std::memcpy(cursor, ordered[i]->value, ordered[i]->valueSize);
        cursor += ordered[i]->valueSize;
    }
    out_ciphertext = std::move(ciphertext);
    return ParseStatus::Ok;
}

bool BuildFrame(const uint8_t *in_ciphertext, std::size_t in_size,
                BuiltFrame &out_frame) {
    out_frame = BuiltFrame();
    Layout layout;
    if (in_ciphertext == nullptr || !LayoutFor(in_size, layout)) {
        return false;
    }
    const std::optional<Digest> digest = Sha256(in_ciphertext, in_size);
    if (!digest) {
        return false;
    }

    BuiltFrame frame;
    frame.blob = SecretBytes(kHeaderSize + layout.firstSegment);
    uint8_t *header = frame.blob.Data();
    std::memcpy(header, kMagic.data(), kMagic.size());
    WriteU16(header + kVersionOffset, kStorageVersion);
    WriteU16(header + kHeaderSizeOffset, static_cast<uint16_t>(kHeaderSize));
    WriteU32(header + kLengthOffset, static_cast<uint32_t>(in_size));
    WriteU16(header + kSegmentCountOffset,
             static_cast<uint16_t>(layout.attributeCount));
    WriteU16(header + kReservedOffset, 0);
    std::memcpy(header + kDigestOffset, digest->data(), digest->size());
    std::memcpy(header + kHeaderSize, in_ciphertext, layout.firstSegment);

    frame.keywords.reserve(layout.attributeCount);
    frame.values.reserve(layout.attributeCount);
    const uint8_t *cursor = in_ciphertext + layout.firstSegment;
    for (std::size_t i = 0; i < layout.attributeCount; ++i) {
        const std::size_t size = AttributeSize(layout, i);
        frame.keywords.push_back(SegmentKeyword(i));
        frame.values.emplace_back(cursor, size);
        cursor += size;
    }
    out_frame = std::move(frame);
    return true;
}

std::optional<Digest> RawFrameIdentity(const FrameView &in_frame,
                                       const uint8_t *in_metadata,
                                       std::size_t in_metadataSize) noexcept {
    // Only a generation whose every declared size is within native bounds and
    // whose every nonempty range is addressable is identified completely.
    if (in_frame.blobSize > kBlobLimit ||
        (in_frame.blobSize > 0 && in_frame.blob == nullptr) ||
        in_frame.segmentCount > kAttributeLimit ||
        (in_frame.segmentCount > 0 && in_frame.segments == nullptr) ||
        in_metadataSize > 0xFFFFu ||
        (in_metadataSize > 0 && in_metadata == nullptr)) {
        return std::nullopt;
    }
    Sha256Hasher hasher;
    hasher.UpdateU32(static_cast<uint32_t>(in_metadataSize));
    hasher.Update(in_metadata, in_metadataSize);
    hasher.UpdateU32(static_cast<uint32_t>(in_frame.blobSize));
    hasher.Update(in_frame.blob, in_frame.blobSize);
    hasher.UpdateU32(static_cast<uint32_t>(in_frame.segmentCount));
    for (std::size_t i = 0; i < in_frame.segmentCount; ++i) {
        const SegmentView &segment = in_frame.segments[i];
        if (segment.keyword == nullptr ||
            segment.keywordLength > kKeywordUnitLimit ||
            segment.valueSize > kAttributeValueLimit ||
            (segment.valueSize > 0 && segment.value == nullptr)) {
            return std::nullopt;
        }
        hasher.UpdateU32(static_cast<uint32_t>(segment.keywordLength));
        for (std::size_t unit = 0; unit < segment.keywordLength; ++unit) {
            const uint8_t bytes[2] = {
                static_cast<uint8_t>(segment.keyword[unit] >> 8),
                static_cast<uint8_t>(segment.keyword[unit])};
            hasher.Update(bytes, sizeof(bytes));
        }
        hasher.UpdateU32(segment.flags);
        hasher.UpdateU32(static_cast<uint32_t>(segment.valueSize));
        hasher.Update(segment.value, segment.valueSize);
    }
    return hasher.Finish();
}

} // namespace CredentialFrame

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift
