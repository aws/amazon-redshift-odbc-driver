/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifdef _WIN32

#include "targetver.h"
#include "WindowsPersistentAuthCache.h"

#include "PersistentAuthCacheCodec.h"
#include "rs_secure_zero.h"
#include "rslog.h"

#include <windows.h>

#include <aclapi.h>
#include <bcrypt.h>
#include <namespaceapi.h>
#include <wincred.h>
#include <wincrypt.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {

// CredentialFrame uses char16_t to keep the codec platform-neutral.
// CREDENTIAL_ATTRIBUTEW exposes the same UTF-16 code units as wchar_t, so the
// backend requires equal unit sizes before using zero-copy borrowed views.
// If a future Windows ABI changes that contract, compilation fails rather than
// silently reinterpreting an incompatible keyword representation.
static_assert(sizeof(wchar_t) == sizeof(char16_t),
              "Windows wchar_t and char16_t must be UTF-16 units");
static_assert(
    CredentialFrame::kBlobLimit == CRED_MAX_CREDENTIAL_BLOB_SIZE,
    "Credential Manager blob limit");
static_assert(
    CredentialFrame::kAttributeLimit == CRED_MAX_ATTRIBUTES,
    "Credential Manager attribute limit");
static_assert(CredentialFrame::kAttributeValueLimit ==
                  CRED_MAX_VALUE_SIZE,
              "Credential Manager value limit");
static_assert(CredentialFrame::kKeywordUnitLimit ==
                  CRED_MAX_STRING_LENGTH,
              "Credential Manager keyword limit");

namespace {

/** Private-namespace alias visible only through its boundary descriptor. */
constexpr wchar_t kUserPrivateNamespaceAlias[] =
    L"Amazon.Redshift.ODBC.AuthCache.User.v1";
/** Stable name used to construct the private-namespace boundary descriptor. */
constexpr wchar_t kUserPrivateNamespaceBoundary[] =
    L"Amazon.Redshift.ODBC.AuthCache.UserBoundary.v1";
/** Versioned DPAPI entropy prefix; the UTF-16 target name follows it. */
constexpr char kEntropyPrefix[] = "Amazon.Redshift.ODBC.AuthCache.v1.dpapi.1";
/** Maximum accepted TokenUser query buffer, including bounded slack. */
constexpr DWORD kMaxTokenUserBytes =
    sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE + 64;
/** Maximum bytes passed to BCryptGenRandom in one call. */
constexpr std::size_t kRandomChunkBytes = 64 * 1024;

/** Owns one native resource and releases it once on scope exit. */
template <typename T, typename Release> struct Owned final {
    Owned() noexcept = default;
    Owned(const Owned &) = delete;
    Owned &operator=(const Owned &) = delete;
    ~Owned() noexcept {
        if (value != nullptr) {
            Release()(value);
        }
    }
    T value = nullptr;
};
struct CloseHandleFn {
    void operator()(HANDLE in_handle) const noexcept { CloseHandle(in_handle); }
};
struct LocalFreeFn {
    void operator()(HLOCAL in_memory) const noexcept { LocalFree(in_memory); }
};
struct CredFreeFn {
    void operator()(PCREDENTIALW in_credential) const noexcept {
        CredFree(in_credential);
    }
};
struct DeleteBoundaryDescriptorFn {
    void operator()(HANDLE in_descriptor) const noexcept {
        DeleteBoundaryDescriptor(in_descriptor);
    }
};
struct ClosePrivateNamespaceFn {
    void operator()(HANDLE in_namespace) const noexcept {
        ClosePrivateNamespace(in_namespace, 0);
    }
};
struct FreeSidFn {
    void operator()(PSID in_sid) const noexcept { FreeSid(in_sid); }
};
using HandleOwner = Owned<HANDLE, CloseHandleFn>;
using LocalOwner = Owned<HLOCAL, LocalFreeFn>;
using CredentialOwner = Owned<PCREDENTIALW, CredFreeFn>;
using BoundaryDescriptorOwner =
    Owned<HANDLE, DeleteBoundaryDescriptorFn>;
using PrivateNamespaceOwner = Owned<HANDLE, ClosePrivateNamespaceFn>;
using SidOwner = Owned<PSID, FreeSidFn>;

/** DPAPI output, cleared for its exact length and released once. */
class DpapiOutput final {
  public:
    DpapiOutput() noexcept = default;
    DpapiOutput(const DpapiOutput &) = delete;
    DpapiOutput &operator=(const DpapiOutput &) = delete;
    ~DpapiOutput() noexcept {
        if (blob.pbData != nullptr) {
            rs_secure_zero(blob.pbData, blob.cbData);
            LocalFree(blob.pbData);
        }
    }
    DATA_BLOB blob{};
};

/** Held mutex; ReleaseMutex is valid only on the acquiring thread. */
class HeldMutex final : public ICacheLock {
  public:
    ~HeldMutex() noexcept override {
        if (handle != nullptr) {
            if (GetCurrentThreadId() == ownerThreadId) {
                ReleaseMutex(handle);
            }
            CloseHandle(handle);
        }
    }
    HANDLE handle = nullptr;
    DWORD ownerThreadId = 0;
};

/**
 * Resolves the process user SID. A thread token means the thread
 * impersonates, so no single user can be promised for store, DPAPI, and
 * lock: the operation is unavailable.
 */
bool ResolveUserSid(std::vector<uint8_t> &out_sid) {
    {
        HandleOwner threadToken;
        if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE,
                            &threadToken.value)) {
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache identity unavailable: thread token present");
            return false;
        }
        const DWORD threadTokenError = GetLastError();
        if (threadTokenError != ERROR_NO_TOKEN) {
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache identity unavailable: thread token error=%lu",
                static_cast<unsigned long>(threadTokenError));
            return false;
        }
    }
    HandleOwner processToken;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY,
                          &processToken.value)) {
        const DWORD error = GetLastError();
        RS_LOG_DEBUG(
            "IAMCACHE",
            "Persistent cache identity unavailable: process token error=%lu",
            static_cast<unsigned long>(error));
        return false;
    }
    DWORD required = 0;
    const BOOL sizeQuerySucceeded =
        GetTokenInformation(processToken.value, TokenUser, nullptr, 0,
                            &required);
    const DWORD sizeQueryError = GetLastError();
    if (sizeQuerySucceeded || sizeQueryError != ERROR_INSUFFICIENT_BUFFER ||
        required == 0 || required > kMaxTokenUserBytes) {
        RS_LOG_DEBUG(
            "IAMCACHE",
            "Persistent cache identity unavailable: token size result=%d, "
            "error=%lu, bytes=%lu",
            sizeQuerySucceeded ? 1 : 0,
            static_cast<unsigned long>(sizeQueryError),
            static_cast<unsigned long>(required));
        return false;
    }
    std::vector<uint8_t> buffer(required);
    DWORD written = 0;
    if (!GetTokenInformation(processToken.value, TokenUser, buffer.data(),
                             required, &written) ||
        written > required) {
        const DWORD error = GetLastError();
        RS_LOG_DEBUG(
            "IAMCACHE",
            "Persistent cache identity unavailable: token read error=%lu, "
            "written=%lu, capacity=%lu",
            static_cast<unsigned long>(error),
            static_cast<unsigned long>(written),
            static_cast<unsigned long>(required));
        return false;
    }
    const TOKEN_USER *user =
        reinterpret_cast<const TOKEN_USER *>(buffer.data());
    const PSID sid = user->User.Sid;
    if (sid == nullptr || !IsValidSid(sid)) {
        RS_LOG_DEBUG("IAMCACHE",
                     "Persistent cache identity unavailable: invalid SID");
        return false;
    }
    const DWORD sidLength = GetLengthSid(sid);
    const uint8_t *sidStart = static_cast<const uint8_t *>(sid);
    if (sidLength == 0 || sidLength > SECURITY_MAX_SID_SIZE ||
        sidStart < buffer.data() ||
        sidStart + sidLength > buffer.data() + written) {
        RS_LOG_DEBUG(
            "IAMCACHE",
            "Persistent cache identity unavailable: SID bounds invalid, "
            "sid_bytes=%lu, token_bytes=%lu",
            static_cast<unsigned long>(sidLength),
            static_cast<unsigned long>(written));
        return false;
    }
    out_sid.assign(sidStart, sidStart + sidLength);
    return true;
}

/** Converts the cache's ASCII names to Windows UTF-16 text. */
std::wstring Widen(const std::string &in_ascii) {
    std::wstring wide;
    wide.reserve(in_ascii.size());
    for (char c : in_ascii) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return wide;
}

/** Treats null and an empty Windows string as absent metadata. */
bool IsEmptyText(const wchar_t *in_text) noexcept {
    return in_text == nullptr || in_text[0] == L'\0';
}

/** Appends one unsigned 32-bit value in big-endian order. */
void AppendU32(std::vector<uint8_t> &io_bytes, uint32_t in_value) {
    for (int i = 0; i < 4; ++i) {
        io_bytes.push_back(static_cast<uint8_t>(in_value >> (24 - 8 * i)));
    }
}

// Appends presence, unit count, and UTF-16 units; false when unterminated
// within the native limit.
bool AppendText(std::vector<uint8_t> &io_bytes, const wchar_t *in_text,
                std::size_t in_limit) {
    std::size_t length = 0;
    if (in_text != nullptr) {
        while (length <= in_limit && in_text[length] != L'\0') {
            ++length;
        }
        if (length > in_limit) {
            return false;
        }
    }
    io_bytes.push_back(in_text != nullptr ? 1 : 0);
    AppendU32(io_bytes, static_cast<uint32_t>(length));
    for (std::size_t i = 0; i < length; ++i) {
        io_bytes.push_back(static_cast<uint8_t>(in_text[i] >> 8));
        io_bytes.push_back(static_cast<uint8_t>(in_text[i]));
    }
    return true;
}

// Every metadata value the store writes, as bytes for the generation identity.
bool MetadataBytes(const CREDENTIALW &in_credential,
                   std::vector<uint8_t> &out_bytes) {
    out_bytes.clear();
    AppendU32(out_bytes, in_credential.Type);
    AppendU32(out_bytes, in_credential.Flags);
    AppendU32(out_bytes, in_credential.Persist);
    return AppendText(out_bytes, in_credential.UserName,
                      CRED_MAX_USERNAME_LENGTH) &&
           AppendText(out_bytes, in_credential.Comment,
                      CRED_MAX_STRING_LENGTH) &&
           AppendText(out_bytes, in_credential.TargetAlias,
                      CRED_MAX_STRING_LENGTH);
}

/** Checks all fixed Credential Manager metadata written by this backend. */
bool ExpectedMetadata(const CREDENTIALW &in_credential,
                      const std::wstring &in_target) noexcept {
    return in_credential.Type == CRED_TYPE_GENERIC &&
           in_credential.Flags == 0 &&
           in_credential.Persist == CRED_PERSIST_LOCAL_MACHINE &&
           in_credential.TargetName != nullptr &&
           CompareStringOrdinal(in_credential.TargetName, -1, in_target.c_str(),
                                -1, TRUE) == CSTR_EQUAL &&
           IsEmptyText(in_credential.UserName) &&
           IsEmptyText(in_credential.Comment) &&
           IsEmptyText(in_credential.TargetAlias);
}

// Bind DPAPI protection to the exact Credential Manager target name.
std::vector<uint8_t> EntropyFor(const std::wstring &in_target) {
    std::vector<uint8_t> entropy(kEntropyPrefix,
                                 kEntropyPrefix + sizeof(kEntropyPrefix) - 1);
    const uint8_t *name = reinterpret_cast<const uint8_t *>(in_target.data());
    entropy.insert(entropy.end(), name,
                   name + in_target.size() * sizeof(wchar_t));
    return entropy;
}

/** Adapts native credential fields to platform-neutral frame parser views. */
CredentialFrame::FrameView ViewOf(const CREDENTIALW &in_credential,
                     std::vector<CredentialFrame::SegmentView> &out_segments) {
    CredentialFrame::FrameView view;
    view.blob = in_credential.CredentialBlob;
    view.blobSize = in_credential.CredentialBlobSize;
    view.segmentCount = in_credential.AttributeCount;
    out_segments.clear();
    if (in_credential.AttributeCount == 0 ||
        in_credential.Attributes == nullptr ||
        in_credential.AttributeCount > CredentialFrame::kAttributeLimit) {
        return view;
    }
    out_segments.reserve(in_credential.AttributeCount);
    for (DWORD i = 0; i < in_credential.AttributeCount; ++i) {
        const CREDENTIAL_ATTRIBUTEW &attribute = in_credential.Attributes[i];
        CredentialFrame::SegmentView segment;
        segment.keyword = reinterpret_cast<const char16_t *>(attribute.Keyword);
        if (attribute.Keyword != nullptr) {
            while (segment.keywordLength <=
                       CredentialFrame::kKeywordUnitLimit &&
                   attribute.Keyword[segment.keywordLength] != L'\0') {
                ++segment.keywordLength;
            }
        }
        segment.flags = attribute.Flags;
        segment.value = attribute.Value;
        segment.valueSize = attribute.ValueSize;
        out_segments.push_back(segment);
    }
    view.segments = out_segments.data();
    return view;
}

// A corrupt generation is deletable only when it is identified completely.
StoreRead MalformedOrUnavailable(const CREDENTIALW &in_credential,
                                 const CredentialFrame::FrameView &in_view) {
    StoreRead result;
    std::vector<uint8_t> metadata;
    if (!MetadataBytes(in_credential, metadata)) {
        return result;
    }
    const std::optional<Digest> identity = CredentialFrame::RawFrameIdentity(
        in_view, metadata.data(), metadata.size());
    if (identity) {
        result.status = ReadStatus::Malformed;
        result.identity = *identity;
    }
    return result;
}

// These errors guarantee that CredWrite/CredDelete did not mutate the item.
bool IsClearRefusal(DWORD in_error) noexcept {
    return in_error == ERROR_ACCESS_DENIED ||
           in_error == ERROR_NO_SUCH_LOGON_SESSION ||
           in_error == ERROR_INVALID_PARAMETER ||
           in_error == ERROR_INVALID_FLAGS || in_error == ERROR_BAD_USERNAME;
}

/** Encodes a digest as lowercase hexadecimal Windows text. */
std::wstring HexOf(const Digest &in_digest) {
    static const wchar_t kHex[] = L"0123456789abcdef";
    std::wstring text;
    text.reserve(in_digest.size() * 2);
    for (uint8_t byte : in_digest) {
        text.push_back(kHex[byte >> 4]);
        text.push_back(kHex[byte & 0x0F]);
    }
    return text;
}

// Hash the SID so native object names do not expose it.
std::wstring ObjectNameForSid(const std::wstring &in_prefix,
                              const std::vector<uint8_t> &in_sid,
                              const EntryName &in_name) {
    const std::optional<Digest> sidHash = Sha256(in_sid.data(), in_sid.size());
    if (!sidHash) {
        return std::wstring();
    }
    return in_prefix + HexOf(*sidHash) + L"." +
           Widen(EntryNameSuffix(in_name));
}

// Owner is the user, and the DACL is exactly one allow ACE for the user with
// exactly the provider's rights.
bool DescriptorMatchesUser(PSID in_owner, PACL in_dacl, PSID in_user) noexcept {
    if (in_owner == nullptr || !IsValidSid(in_owner) ||
        !EqualSid(in_owner, in_user) || in_dacl == nullptr ||
        !IsValidAcl(in_dacl)) {
        return false;
    }
    ACL_SIZE_INFORMATION sizeInfo{};
    if (!GetAclInformation(in_dacl, &sizeInfo, sizeof(sizeInfo),
                           AclSizeInformation) ||
        sizeInfo.AceCount != 1) {
        return false;
    }
    LPVOID acePointer = nullptr;
    if (!GetAce(in_dacl, 0, &acePointer) || acePointer == nullptr) {
        return false;
    }
    const ACE_HEADER *header = static_cast<const ACE_HEADER *>(acePointer);
    if (header->AceType != ACCESS_ALLOWED_ACE_TYPE || header->AceFlags != 0) {
        return false;
    }
    ACCESS_ALLOWED_ACE *ace = static_cast<ACCESS_ALLOWED_ACE *>(acePointer);
    const PSID aceSid = reinterpret_cast<PSID>(&ace->SidStart);
    return ace->Mask == WindowsCacheLockProvider::kMutexRights &&
           IsValidSid(aceSid) && EqualSid(aceSid, in_user);
}

// Build a protected DACL containing one ACE with the exact requested rights.
bool BuildUserOnlyDescriptor(PSID in_user, DWORD in_rights,
                             std::vector<DWORD> &out_aclBuffer,
                             SECURITY_DESCRIPTOR &out_descriptor) {
    if (in_user == nullptr || !IsValidSid(in_user) || in_rights == 0) {
        return false;
    }
    const DWORD sidLength = GetLengthSid(in_user);
    if (sidLength == 0 || sidLength > SECURITY_MAX_SID_SIZE) {
        return false;
    }
    const DWORD aclSize =
        static_cast<DWORD>(sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) -
                           sizeof(DWORD) + sidLength);
    out_aclBuffer.assign((aclSize + sizeof(DWORD) - 1) / sizeof(DWORD), 0);
    PACL acl = reinterpret_cast<PACL>(out_aclBuffer.data());
    return InitializeAcl(acl, aclSize, ACL_REVISION) &&
           AddAccessAllowedAceEx(acl, ACL_REVISION, 0, in_rights, in_user) &&
           InitializeSecurityDescriptor(&out_descriptor,
                                        SECURITY_DESCRIPTOR_REVISION) &&
           SetSecurityDescriptorOwner(&out_descriptor, in_user, FALSE) &&
           SetSecurityDescriptorDacl(&out_descriptor, TRUE, acl, FALSE) &&
           SetSecurityDescriptorControl(&out_descriptor, SE_DACL_PROTECTED,
                                        SE_DACL_PROTECTED);
}

/** Returns the alias-qualified prefix required by private-namespace APIs. */
std::wstring UserPrivateNamespacePrefix() {
    return std::wstring(kUserPrivateNamespaceAlias) + L"\\";
}

bool AddMediumIntegrityBoundary(HANDLE *io_boundary, PSID in_integritySid) {
    // The package targets Vista headers. Resolve the Windows 7 API at runtime
    // and fail closed where integrity-bounded namespaces are unavailable.
    using AddIntegrityLabelFn = BOOL(WINAPI *)(HANDLE *, PSID);
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    if (kernel == nullptr) {
        return false;
    }
    const AddIntegrityLabelFn addIntegrityLabel =
        reinterpret_cast<AddIntegrityLabelFn>(GetProcAddress(
            kernel, "AddIntegrityLabelToBoundaryDescriptor"));
    return addIntegrityLabel != nullptr &&
           addIntegrityLabel(io_boundary, in_integritySid);
}

/** Validates that a prefix names one direct child of the product namespace. */
bool IsUserPrivateObjectPrefix(const std::wstring &in_prefix) noexcept {
    const std::size_t aliasLength =
        sizeof(kUserPrivateNamespaceAlias) / sizeof(wchar_t) - 1;
    return in_prefix.size() > aliasLength + 1 &&
           in_prefix.compare(0, aliasLength, kUserPrivateNamespaceAlias) == 0 &&
           in_prefix[aliasLength] == L'\\' &&
           in_prefix.find(L'\\', aliasLength + 1) == std::wstring::npos;
}

class UserPrivateNamespace final {
  public:
    /** Closes this process's private-namespace handle. */
    ~UserPrivateNamespace() noexcept {
        if (m_handle != nullptr) {
            ClosePrivateNamespace(m_handle, 0);
        }
    }

    /** Opens or creates the SID- and medium-integrity-bounded namespace. */
    bool Ensure(const std::vector<uint8_t> &in_sidBytes) noexcept {
        try {
            const std::optional<Digest> sidHash =
                Sha256(in_sidBytes.data(), in_sidBytes.size());
            if (!sidHash) {
                return false;
            }
            std::lock_guard<std::mutex> guard(m_mutex);
            if (m_handle != nullptr) {
                return m_sidHash == *sidHash;
            }

            const PSID sid =
                reinterpret_cast<PSID>(const_cast<uint8_t *>(
                    in_sidBytes.data()));
            BoundaryDescriptorOwner boundary;
            boundary.value = CreateBoundaryDescriptorW(
                kUserPrivateNamespaceBoundary, 0);
            if (boundary.value == nullptr ||
                !AddSIDToBoundaryDescriptor(&boundary.value, sid)) {
                return false;
            }
            SID_IDENTIFIER_AUTHORITY mandatoryAuthority =
                SECURITY_MANDATORY_LABEL_AUTHORITY;
            SidOwner mediumIntegrity;
            if (!AllocateAndInitializeSid(
                    &mandatoryAuthority, 1, SECURITY_MANDATORY_MEDIUM_RID, 0,
                    0, 0, 0, 0, 0, 0, &mediumIntegrity.value) ||
                !AddMediumIntegrityBoundary(&boundary.value,
                                            mediumIntegrity.value)) {
                return false;
            }

            std::vector<DWORD> aclBuffer;
            SECURITY_DESCRIPTOR descriptor{};
            if (!BuildUserOnlyDescriptor(sid, GENERIC_ALL, aclBuffer,
                                         descriptor)) {
                return false;
            }
            SECURITY_ATTRIBUTES attributes{};
            attributes.nLength = sizeof(attributes);
            attributes.lpSecurityDescriptor = &descriptor;
            attributes.bInheritHandle = FALSE;

            PrivateNamespaceOwner opened;
            for (int attempt = 0; attempt < 3 && opened.value == nullptr;
                 ++attempt) {
                opened.value = CreatePrivateNamespaceW(
                    &attributes, boundary.value, kUserPrivateNamespaceAlias);
                if (opened.value == nullptr) {
                    opened.value = OpenPrivateNamespaceW(
                        boundary.value, kUserPrivateNamespaceAlias);
                }
                if (opened.value == nullptr && attempt < 2) {
                    SwitchToThread();
                }
            }
            if (opened.value == nullptr) {
                return false;
            }

            m_sidHash = *sidHash;
            m_handle = opened.value;
            opened.value = nullptr;
            return true;
        } catch (...) {
            return false;
        }
    }

  private:
    /** Serializes lazy namespace initialization within this process. */
    std::mutex m_mutex;
    /** Process-held namespace handle after successful initialization. */
    HANDLE m_handle = nullptr;
    /** SID digest that owns m_handle; later users must match it. */
    Digest m_sidHash{};
};

/** Returns the process-lifetime private namespace owner. */
UserPrivateNamespace &ProcessUserPrivateNamespace() {
    static UserPrivateNamespace namespaceInstance;
    return namespaceInstance;
}

} // namespace

// ---------------------------------------------------------------------------
// WindowsCredentialStore
// ---------------------------------------------------------------------------

WindowsCredentialStore::WindowsCredentialStore(std::wstring in_targetPrefix)
    : m_targetPrefix(std::move(in_targetPrefix)) {}

std::wstring WindowsCredentialStore::ProductTargetPrefix() {
    return Widen(kCacheNamespacePrefix);
}

std::wstring
WindowsCredentialStore::TargetNameFor(const EntryName &in_name) const {
    return m_targetPrefix + Widen(EntryNameSuffix(in_name));
}

StoreRead WindowsCredentialStore::Read(const EntryName &in_name,
                                       std::size_t in_maxBytes) noexcept {
    try {
        StoreRead result;
        std::vector<uint8_t> sid;
        if (m_targetPrefix.empty() || !ResolveUserSid(sid)) {
            return result;
        }
        const std::wstring target = TargetNameFor(in_name);
        CredentialOwner owner;
        if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &owner.value)) {
            const DWORD error = GetLastError();
            if (error == ERROR_NOT_FOUND) {
                result.status = ReadStatus::Absent;
            } else {
                RS_LOG_DEBUG(
                    "IAMCACHE",
                    "Persistent cache Credential Manager read failed: error=%lu",
                    static_cast<unsigned long>(error));
            }
            return result;
        }
        const CREDENTIALW &credential = *owner.value;

        std::vector<CredentialFrame::SegmentView> segments;
        const CredentialFrame::FrameView view = ViewOf(credential, segments);
        SecretBytes ciphertext;
        const CredentialFrame::ParseStatus parsed =
            CredentialFrame::ParseFrame(view, ciphertext);
        if (parsed == CredentialFrame::ParseStatus::Unavailable) {
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache native frame validation unavailable");
            result.status = ReadStatus::Unavailable;
            return result;
        }
        if (parsed == CredentialFrame::ParseStatus::Unsupported) {
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache native frame unsupported");
            result.status = ReadStatus::Unsupported;
            return result;
        }
        const bool metadataValid = ExpectedMetadata(credential, target);
        if (parsed != CredentialFrame::ParseStatus::Ok || !metadataValid) {
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache native frame invalid: parse_status=%s, "
                "metadata_valid=%s",
                parsed == CredentialFrame::ParseStatus::Ok
                    ? "ok"
                    : "malformed",
                metadataValid ? "true" : "false");
            return MalformedOrUnavailable(credential, view);
        }

        std::vector<uint8_t> entropy = EntropyFor(target);
        DATA_BLOB input{static_cast<DWORD>(ciphertext.Size()),
                        ciphertext.Data()};
        DATA_BLOB entropyBlob{static_cast<DWORD>(entropy.size()),
                              entropy.data()};
        DpapiOutput plaintext;
        if (!CryptUnprotectData(&input, nullptr, &entropyBlob, nullptr, nullptr,
                                CRYPTPROTECT_UI_FORBIDDEN, &plaintext.blob)) {
            const DWORD error = GetLastError();
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache DPAPI unprotect failed: error=%lu",
                static_cast<unsigned long>(error));
            // The frame validated, so bad input data means the protected
            // bytes are corrupt or were moved from another target. Key-profile
            // failures remain unavailable and are preserved.
            if (error == ERROR_INVALID_DATA ||
                error == static_cast<DWORD>(NTE_BAD_DATA)) {
                return MalformedOrUnavailable(credential, view);
            }
            return result;
        }
        if (plaintext.blob.pbData == nullptr || plaintext.blob.cbData == 0) {
            return MalformedOrUnavailable(credential, view);
        }
        if (plaintext.blob.cbData > in_maxBytes) {
            result.status = ReadStatus::Oversized;
            return result;
        }
        result.bytes =
            SecretBytes(plaintext.blob.pbData, plaintext.blob.cbData);
        result.status = ReadStatus::Found;
        return result;
    } catch (...) {
        return StoreRead();
    }
}

MutationStatus WindowsCredentialStore::Replace(const EntryName &in_name,
                                               const uint8_t *in_data,
                                               std::size_t in_size) noexcept {
    try {
        std::vector<uint8_t> sid;
        if (m_targetPrefix.empty() || in_data == nullptr || in_size == 0 ||
            !ResolveUserSid(sid)) {
            return MutationStatus::Failed;
        }
        if (in_size > kMaxRecordBytes) {
            return MutationStatus::Oversized;
        }
        const std::wstring target = TargetNameFor(in_name);
        if (target.size() > CRED_MAX_GENERIC_TARGET_NAME_LENGTH) {
            return MutationStatus::Failed;
        }

        std::vector<uint8_t> entropy = EntropyFor(target);
        DATA_BLOB input{static_cast<DWORD>(in_size),
                        const_cast<BYTE *>(in_data)};
        DATA_BLOB entropyBlob{static_cast<DWORD>(entropy.size()),
                              entropy.data()};
        DpapiOutput ciphertext;
        if (!CryptProtectData(&input, nullptr, &entropyBlob, nullptr, nullptr,
                              CRYPTPROTECT_UI_FORBIDDEN, &ciphertext.blob)) {
            const DWORD error = GetLastError();
            RS_LOG_DEBUG("IAMCACHE",
                         "Persistent cache DPAPI protect failed: error=%lu",
                         static_cast<unsigned long>(error));
            return MutationStatus::Failed;
        }
        if (ciphertext.blob.pbData == nullptr ||
            ciphertext.blob.cbData == 0) {
            RS_LOG_DEBUG("IAMCACHE",
                         "Persistent cache DPAPI protect returned no data");
            return MutationStatus::Failed;
        }
        if (ciphertext.blob.cbData > CredentialFrame::kMaxCiphertextBytes) {
            return MutationStatus::Oversized;
        }

        CredentialFrame::BuiltFrame frame;
        if (!CredentialFrame::BuildFrame(
                ciphertext.blob.pbData, ciphertext.blob.cbData, frame)) {
            return MutationStatus::Failed;
        }
        if (frame.blob.Size() > CRED_MAX_CREDENTIAL_BLOB_SIZE ||
            frame.values.size() > CRED_MAX_ATTRIBUTES) {
            return MutationStatus::Oversized;
        }

        std::vector<CREDENTIAL_ATTRIBUTEW> attributes(frame.values.size());
        for (std::size_t i = 0; i < frame.values.size(); ++i) {
            attributes[i].Keyword = reinterpret_cast<LPWSTR>(
                const_cast<char16_t *>(frame.keywords[i].c_str()));
            attributes[i].Flags = 0;
            attributes[i].ValueSize =
                static_cast<DWORD>(frame.values[i].Size());
            attributes[i].Value = frame.values[i].Data();
        }

        CREDENTIALW credential{};
        credential.Flags = 0;
        credential.Type = CRED_TYPE_GENERIC;
        credential.TargetName = const_cast<LPWSTR>(target.c_str());
        credential.Comment = nullptr;
        credential.CredentialBlobSize = static_cast<DWORD>(frame.blob.Size());
        credential.CredentialBlob = frame.blob.Data();
        credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
        credential.AttributeCount = static_cast<DWORD>(attributes.size());
        credential.Attributes =
            attributes.empty() ? nullptr : attributes.data();
        credential.TargetAlias = nullptr;
        credential.UserName = nullptr;
        if (!CredWriteW(&credential, 0)) {
            const DWORD error = GetLastError();
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache Credential Manager write failed: error=%lu",
                static_cast<unsigned long>(error));
            return IsClearRefusal(error) ? MutationStatus::Failed
                                         : MutationStatus::Indeterminate;
        }
        return MutationStatus::Changed;
    } catch (...) {
        return MutationStatus::Failed;
    }
}

MutationStatus
WindowsCredentialStore::Delete(const EntryName &in_name) noexcept {
    try {
        std::vector<uint8_t> sid;
        if (m_targetPrefix.empty() || !ResolveUserSid(sid)) {
            return MutationStatus::Failed;
        }
        const std::wstring target = TargetNameFor(in_name);
        if (CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0)) {
            return MutationStatus::Changed;
        }
        const DWORD error = GetLastError();
        if (error == ERROR_NOT_FOUND) {
            return MutationStatus::Absent;
        }
        return IsClearRefusal(error) ? MutationStatus::Failed
                                     : MutationStatus::Indeterminate;
    } catch (...) {
        return MutationStatus::Failed;
    }
}

// ---------------------------------------------------------------------------
// WindowsCacheLockProvider
// ---------------------------------------------------------------------------

WindowsCacheLockProvider::WindowsCacheLockProvider(std::wstring in_objectPrefix)
    : m_objectPrefix(std::move(in_objectPrefix)) {}

std::wstring WindowsCacheLockProvider::ProductObjectPrefix() {
    return UserPrivateNamespacePrefix() + Widen(kCacheNamespacePrefix);
}

std::wstring
WindowsCacheLockProvider::ObjectNameFor(const EntryName &in_name) const {
    try {
        std::vector<uint8_t> sid;
        if (!IsUserPrivateObjectPrefix(m_objectPrefix) ||
            !ResolveUserSid(sid)) {
            return std::wstring();
        }
        return ObjectNameForSid(m_objectPrefix, sid, in_name);
    } catch (...) {
        return std::wstring();
    }
}

LockStatus WindowsCacheLockProvider::Acquire(
    const EntryName &in_name, SteadyTime in_deadline,
    std::unique_ptr<ICacheLock> &out_lock) noexcept {
    out_lock.reset();
    try {
        if (!IsUserPrivateObjectPrefix(m_objectPrefix)) {
            return LockStatus::Unavailable;
        }
        std::vector<uint8_t> sidBytes;
        if (!ResolveUserSid(sidBytes) ||
            !ProcessUserPrivateNamespace().Ensure(sidBytes)) {
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache private namespace unavailable");
            return LockStatus::Unavailable;
        }
        const PSID sid = reinterpret_cast<PSID>(sidBytes.data());
        const std::wstring objectName =
            ObjectNameForSid(m_objectPrefix, sidBytes, in_name);
        if (objectName.empty()) {
            return LockStatus::Unavailable;
        }

        // Owner is the user; the protected DACL is one allow ACE with exact
        // rights.
        std::vector<DWORD> aclBuffer;
        SECURITY_DESCRIPTOR descriptor{};
        if (!BuildUserOnlyDescriptor(sid, kMutexRights, aclBuffer,
                                     descriptor)) {
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache mutex security descriptor unavailable");
            return LockStatus::Unavailable;
        }
        SECURITY_ATTRIBUTES attributes{};
        attributes.nLength = sizeof(attributes);
        attributes.lpSecurityDescriptor = &descriptor;
        attributes.bInheritHandle = FALSE;

        // Allocated before waiting so ownership is never acquired without a
        // holder.
        std::unique_ptr<HeldMutex> held(new HeldMutex());
        HandleOwner mutex;
        mutex.value =
            CreateMutexExW(&attributes, objectName.c_str(), 0, kMutexRights);
        if (mutex.value == nullptr) {
            const DWORD error = GetLastError();
            RS_LOG_DEBUG(
                "IAMCACHE",
                "Persistent cache mutex creation failed: error=%lu",
                static_cast<unsigned long>(error));
            return LockStatus::Unavailable;
        }

        // A pre-existing object keeps its own security; verify what was opened.
        {
            PSID owner = nullptr;
            PACL dacl = nullptr;
            LocalOwner actual;
            PSECURITY_DESCRIPTOR actualDescriptor = nullptr;
            const DWORD rc = GetSecurityInfo(
                mutex.value, SE_KERNEL_OBJECT,
                OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner,
                nullptr, &dacl, nullptr, &actualDescriptor);
            actual.value = actualDescriptor;
            if (rc != ERROR_SUCCESS ||
                !DescriptorMatchesUser(owner, dacl, sid)) {
                RS_LOG_DEBUG(
                    "IAMCACHE",
                    "Persistent cache mutex security validation failed: error=%lu",
                    static_cast<unsigned long>(rc));
                return LockStatus::Unavailable;
            }
        }

        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            long long remaining =
                in_deadline > now
                    ? std::chrono::ceil<std::chrono::milliseconds>(in_deadline -
                                                                   now)
                          .count()
                    : 0;
            if (remaining > 0x7FFFFFFFLL) {
                remaining = 0x7FFFFFFFLL;
            }
            const DWORD waited =
                WaitForSingleObject(mutex.value, static_cast<DWORD>(remaining));
            if (waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED) {
                // Abandoned ownership is ownership; the coordinator rereads.
                held->handle = mutex.value;
                held->ownerThreadId = GetCurrentThreadId();
                mutex.value = nullptr;
                out_lock = std::move(held);
                return LockStatus::Acquired;
            }
            if (waited != WAIT_TIMEOUT) {
                return LockStatus::Unavailable;
            }
            if (std::chrono::steady_clock::now() >= in_deadline) {
                return LockStatus::TimedOut;
            }
        }
    } catch (...) {
        return LockStatus::Unavailable;
    }
}

// ---------------------------------------------------------------------------
// WindowsSecureRandom
// ---------------------------------------------------------------------------

bool WindowsSecureRandom::Fill(uint8_t *out_data,
                               std::size_t in_size) noexcept {
    if (in_size == 0) {
        return true;
    }
    if (out_data == nullptr) {
        return false;
    }
    for (std::size_t offset = 0; offset < in_size;) {
        const std::size_t chunk =
            (std::min)(in_size - offset, kRandomChunkBytes);
        if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out_data + offset,
                                            static_cast<ULONG>(chunk),
                                            BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
            rs_secure_zero(out_data, in_size);
            return false;
        }
        offset += chunk;
    }
    return true;
}

} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift
#endif // _WIN32
