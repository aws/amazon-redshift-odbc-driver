/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

/*
 * Native tests for the Windows persistent authentication cache backend:
 * DPAPI + Credential Manager store, SID-bound private-namespace mutex, and
 * BCrypt RNG.
 *
 * Strictly opt in: nothing runs unless RS_NATIVE_CACHE_TEST_LANE=1. On a
 * worker without an interactive logon session (error 1312) or while the
 * thread impersonates, the tests skip visibly unless
 * RS_REQUIRE_NATIVE_CACHE_TESTS=1, which turns that into a failure.
 *
 * Every item and object uses a per run nonce under a test namespace that is
 * distinct from the product namespace, and only that namespace is cleaned.
 */

#ifdef _WIN32

#include "common.h"

#include "PersistentAuthCacheCodec.h"
#include "WindowsPersistentAuthCache.h"

#include <windows.h>

#include <aclapi.h>
#include <wincred.h>
#include <wincrypt.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace Redshift::IamSupport::AuthCache;

namespace {

constexpr wchar_t kTestTargetRoot[] = L"Amazon.Redshift.ODBC.AuthCacheTest.";
constexpr wchar_t kTestLockRoot[] = L"Amazon.Redshift.ODBC.AuthCacheTest.";
constexpr wchar_t kChildPrefixVar[] = L"RS_NATIVE_CACHE_TEST_CHILD_PREFIX";
constexpr wchar_t kChildReadyVar[] = L"RS_NATIVE_CACHE_TEST_CHILD_READY";
constexpr wchar_t kChildReleaseVar[] = L"RS_NATIVE_CACHE_TEST_CHILD_RELEASE";

std::wstring UserNamespacePrefix() {
    const std::wstring product =
        WindowsCacheLockProvider::ProductObjectPrefix();
    const std::size_t separator = product.find(L'\\');
    return separator == std::wstring::npos
               ? std::wstring()
               : product.substr(0, separator + 1);
}

using Bytes = std::vector<uint8_t>;

bool EnvIs(const char *in_name, const char *in_value) {
    char buffer[16] = {0};
    const DWORD length =
        GetEnvironmentVariableA(in_name, buffer, sizeof(buffer));
    return length > 0 && length < sizeof(buffer) &&
           std::strcmp(buffer, in_value) == 0;
}

std::wstring EnvW(const wchar_t *in_name) {
    wchar_t buffer[512] = {0};
    const DWORD length = GetEnvironmentVariableW(in_name, buffer, 512);
    return length > 0 && length < 512 ? std::wstring(buffer, length)
                                      : std::wstring();
}

std::wstring HexW(const uint8_t *in_data, std::size_t in_size) {
    static const wchar_t kHex[] = L"0123456789abcdef";
    std::wstring out;
    for (std::size_t i = 0; i < in_size; ++i) {
        out.push_back(kHex[in_data[i] >> 4]);
        out.push_back(kHex[in_data[i] & 0xF]);
    }
    return out;
}

std::wstring Nonce() {
    uint8_t bytes[16] = {0};
    WindowsSecureRandom random;
    if (!random.Fill(bytes, sizeof(bytes))) {
        return std::wstring();
    }
    return HexW(bytes, sizeof(bytes)) + L"." +
           std::to_wstring(GetCurrentProcessId());
}

Bytes Pattern(std::size_t in_size, uint8_t in_seed) {
    Bytes bytes(in_size);
    for (std::size_t i = 0; i < in_size; ++i) {
        bytes[i] = static_cast<uint8_t>(in_seed + i * 13);
    }
    return bytes;
}

Bytes ToBytes(const SecretBytes &in_secret) {
    return Bytes(in_secret.Data(), in_secret.Data() + in_secret.Size());
}

EntryName Entry(uint8_t in_fill) {
    EntryName name;
    name.digest.fill(in_fill);
    return name;
}

std::vector<uint8_t> UserSid() {
    HANDLE token = nullptr;
    std::vector<uint8_t> sid;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return sid;
    }
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<uint8_t> buffer(size);
    if (size > 0 &&
        GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
        const PSID user =
            reinterpret_cast<TOKEN_USER *>(buffer.data())->User.Sid;
        const uint8_t *start = static_cast<const uint8_t *>(user);
        sid.assign(start, start + GetLengthSid(user));
    }
    CloseHandle(token);
    return sid;
}

class RevertImpersonation final {
  public:
    ~RevertImpersonation() { RevertToSelf(); }
};

class WinHandle final {
  public:
    explicit WinHandle(HANDLE in_handle = nullptr) : m_handle(in_handle) {}
    ~WinHandle() {
        if (m_handle != nullptr) {
            CloseHandle(m_handle);
        }
    }
    WinHandle(const WinHandle &) = delete;
    WinHandle &operator=(const WinHandle &) = delete;
    HANDLE Get() const noexcept { return m_handle; }

  private:
    HANDLE m_handle;
};

class LocalAllocation final {
  public:
    explicit LocalAllocation(HLOCAL in_value = nullptr) : m_value(in_value) {}
    ~LocalAllocation() {
        if (m_value != nullptr) {
            LocalFree(m_value);
        }
    }
    LocalAllocation(const LocalAllocation &) = delete;
    LocalAllocation &operator=(const LocalAllocation &) = delete;

  private:
    HLOCAL m_value;
};

class ChildProcess final {
  public:
    ~ChildProcess() {
        if (info.hProcess != nullptr) {
            TerminateProcess(info.hProcess, 3);
            WaitForSingleObject(info.hProcess, 10000);
            CloseHandle(info.hProcess);
        }
        if (info.hThread != nullptr) {
            CloseHandle(info.hThread);
        }
    }
    PROCESS_INFORMATION info{};
};

class ClearedEnvironment final {
  public:
    explicit ClearedEnvironment(const wchar_t *in_name) : m_name(in_name) {
        const DWORD required = GetEnvironmentVariableW(in_name, nullptr, 0);
        if (required > 0) {
            std::vector<wchar_t> value(required);
            const DWORD length =
                GetEnvironmentVariableW(in_name, value.data(), required);
            if (length > 0 && length < required) {
                m_present = true;
                m_value.assign(value.data(), length);
            }
        }
        SetEnvironmentVariableW(m_name.c_str(), nullptr);
    }
    ~ClearedEnvironment() {
        SetEnvironmentVariableW(m_name.c_str(),
                                m_present ? m_value.c_str() : nullptr);
    }
    ClearedEnvironment(const ClearedEnvironment &) = delete;
    ClearedEnvironment &operator=(const ClearedEnvironment &) = delete;

  private:
    std::wstring m_name;
    std::wstring m_value;
    bool m_present = false;
};

class RawCredential final {
  public:
    explicit RawCredential(const std::wstring &in_target) {
        if (!CredReadW(in_target.c_str(), CRED_TYPE_GENERIC, 0, &credential)) {
            credential = nullptr;
        }
    }
    ~RawCredential() {
        if (credential != nullptr) {
            CredFree(credential);
        }
    }
    RawCredential(const RawCredential &) = delete;
    RawCredential &operator=(const RawCredential &) = delete;
    PCREDENTIALW credential = nullptr;
};

bool WriteRaw(const std::wstring &in_target, const Bytes &in_blob,
              const wchar_t *in_userName = nullptr) {
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = const_cast<LPWSTR>(in_target.c_str());
    credential.CredentialBlobSize = static_cast<DWORD>(in_blob.size());
    credential.CredentialBlob = const_cast<LPBYTE>(in_blob.data());
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    credential.UserName = const_cast<LPWSTR>(in_userName);
    return CredWriteW(&credential, 0) == TRUE;
}

// Rewrites an existing item under in_target, optionally with other metadata.
bool CopyRaw(const CREDENTIALW &in_source, const std::wstring &in_target,
             const wchar_t *in_userName = nullptr,
             const wchar_t *in_comment = nullptr) {
    CREDENTIALW copy = in_source;
    copy.Flags = 0;
    copy.TargetName = const_cast<LPWSTR>(in_target.c_str());
    copy.UserName = const_cast<LPWSTR>(in_userName);
    copy.Comment = const_cast<LPWSTR>(in_comment);
    copy.TargetAlias = nullptr;
    return CredWriteW(&copy, 0) == TRUE;
}

DWORD CiphertextLength(std::size_t in_plaintext) {
    Bytes plaintext(in_plaintext, 0x11);
    DATA_BLOB input{static_cast<DWORD>(plaintext.size()), plaintext.data()};
    DATA_BLOB output{};
    if (!CryptProtectData(&input, nullptr, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &output)) {
        return 0;
    }
    const DWORD length = output.cbData;
    SecureZeroMemory(output.pbData, output.cbData);
    LocalFree(output.pbData);
    return length;
}

// Largest plaintext length whose ciphertext fits in_limit.
std::size_t LargestPlaintextFitting(std::size_t in_limit) {
    std::size_t low = 1;
    std::size_t high = in_limit;
    while (low < high) {
        const std::size_t mid = (low + high + 1) / 2;
        const DWORD ciphertextLength = CiphertextLength(mid);
        if (ciphertextLength != 0 && ciphertextLength <= in_limit) {
            low = mid;
        } else {
            high = mid - 1;
        }
    }
    return low;
}

struct Probe final {
    bool headless = false;
    std::string message;
};

bool IsHeadlessCredentialError(DWORD in_error) noexcept {
    return in_error == ERROR_NO_SUCH_LOGON_SESSION ||
           in_error == static_cast<DWORD>(NTE_BAD_KEY_STATE) ||
           in_error == static_cast<DWORD>(NTE_NO_KEY) ||
           in_error == static_cast<DWORD>(SEC_E_DELEGATION_REQUIRED);
}

// Decides whether this worker can use the per user native stores.
Probe ProbeNative(const std::wstring &in_probeTarget) {
    Probe probe;
    HANDLE threadToken = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &threadToken)) {
        CloseHandle(threadToken);
        probe.headless = true;
        probe.message = "the thread is impersonating";
        return probe;
    }
    const DWORD threadTokenError = GetLastError();
    if (threadTokenError != ERROR_NO_TOKEN) {
        probe.headless = true;
        probe.message = "OpenThreadToken failed with error " +
                        std::to_string(threadTokenError);
        return probe;
    }
    Bytes plaintext = {1, 2, 3, 4};
    DATA_BLOB input{static_cast<DWORD>(plaintext.size()), plaintext.data()};
    DATA_BLOB output{};
    if (!CryptProtectData(&input, nullptr, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &output)) {
        const DWORD error = GetLastError();
        probe.headless = IsHeadlessCredentialError(error);
        probe.message =
            "CryptProtectData failed with error " + std::to_string(error);
        return probe;
    }
    LocalFree(output.pbData);
    if (!WriteRaw(in_probeTarget, plaintext)) {
        const DWORD error = GetLastError();
        probe.headless = IsHeadlessCredentialError(error);
        probe.message = "CredWriteW failed with error " + std::to_string(error);
        return probe;
    }
    CredDeleteW(in_probeTarget.c_str(), CRED_TYPE_GENERIC, 0);
    return probe;
}

// Deletes only items under this run's test prefix.
void CleanupTestNamespace(const std::wstring &in_prefix) {
    if (in_prefix.rfind(kTestTargetRoot, 0) != 0) {
        return;
    }
    const std::wstring filter = in_prefix + L"*";
    DWORD count = 0;
    PCREDENTIALW *credentials = nullptr;
    if (!CredEnumerateW(filter.c_str(), 0, &count, &credentials)) {
        return;
    }
    for (DWORD i = 0; i < count; ++i) {
        const wchar_t *target = credentials[i]->TargetName;
        if (target != nullptr &&
            std::wstring(target).rfind(in_prefix, 0) == 0) {
            CredDeleteW(target, credentials[i]->Type, 0);
        }
    }
    CredFree(credentials);
}

class SystemClock final : public IClock {
  public:
    int64_t UtcMillis() const noexcept override {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }
    SteadyTime SteadyNow() const noexcept override {
        return std::chrono::steady_clock::now();
    }
};

SteadyTime In(std::chrono::milliseconds in_delay) {
    return std::chrono::steady_clock::now() + in_delay;
}

class WindowsPersistentAuthCacheNative : public ::testing::Test {
  protected:
    void SetUp() override {
        const bool required = EnvIs("RS_REQUIRE_NATIVE_CACHE_TESTS", "1");
        if (!EnvIs("RS_NATIVE_CACHE_TEST_LANE", "1")) {
            if (required) {
                FAIL() << "RS_REQUIRE_NATIVE_CACHE_TESTS=1 requires "
                          "RS_NATIVE_CACHE_TEST_LANE=1";
            }
            GTEST_SKIP() << "Native cache tests are opt in; set "
                            "RS_NATIVE_CACHE_TEST_LANE=1";
        }
        nonce = Nonce();
        ASSERT_FALSE(nonce.empty()) << "BCrypt nonce generation failed";
        targetPrefix = std::wstring(kTestTargetRoot) + nonce + L".";
        lockPrefix = UserNamespacePrefix() + kTestLockRoot + nonce + L".";
        ASSERT_NE(targetPrefix.rfind(
                      WindowsCredentialStore::ProductTargetPrefix(), 0),
                  0u);
        ASSERT_NE(lockPrefix.rfind(
                      WindowsCacheLockProvider::ProductObjectPrefix(), 0),
                  0u);

        const Probe probe = ProbeNative(targetPrefix + L"probe");
        if (probe.headless) {
            if (required) {
                FAIL() << "Native cache tests required but unavailable: "
                       << probe.message;
            }
            GTEST_SKIP()
                << "No interactive logon session for native cache tests ("
                << probe.message
                << "); set RS_REQUIRE_NATIVE_CACHE_TESTS=1 to fail";
        }
        ASSERT_TRUE(probe.message.empty()) << probe.message;
        store.reset(new WindowsCredentialStore(targetPrefix));
        locks.reset(new WindowsCacheLockProvider(lockPrefix));
        active = true;
    }

    void TearDown() override {
        if (active) {
            CleanupTestNamespace(targetPrefix);
        }
    }

    bool active = false;
    std::wstring nonce;
    std::wstring targetPrefix;
    std::wstring lockPrefix;
    std::unique_ptr<WindowsCredentialStore> store;
    std::unique_ptr<WindowsCacheLockProvider> locks;
};

} // namespace

// ---------------------------------------------------------------------------
// Credential store
// ---------------------------------------------------------------------------

TEST_F(WindowsPersistentAuthCacheNative, RoundTripWritesExpectedMetadata) {
    const EntryName name = Entry(0x11);
    const Bytes data = Pattern(4000, 3);
    ASSERT_EQ(store->Replace(name, data.data(), data.size()),
              MutationStatus::Changed);
    StoreRead read = store->Read(name, kMaxRecordBytes);
    ASSERT_EQ(read.status, ReadStatus::Found);
    EXPECT_EQ(ToBytes(read.bytes), data);

    const std::wstring target = store->TargetNameFor(name);
    EXPECT_EQ(target, targetPrefix + L"entry." +
                          HexW(name.digest.data(), name.digest.size()));
    RawCredential raw(target);
    ASSERT_NE(raw.credential, nullptr);
    EXPECT_EQ(raw.credential->Type, static_cast<DWORD>(CRED_TYPE_GENERIC));
    EXPECT_EQ(raw.credential->Persist,
              static_cast<DWORD>(CRED_PERSIST_LOCAL_MACHINE));
    EXPECT_EQ(raw.credential->Flags, 0u);
    EXPECT_TRUE(raw.credential->UserName == nullptr ||
                raw.credential->UserName[0] == L'\0');
    EXPECT_TRUE(raw.credential->Comment == nullptr ||
                raw.credential->Comment[0] == L'\0');
    EXPECT_TRUE(raw.credential->TargetAlias == nullptr ||
                raw.credential->TargetAlias[0] == L'\0');
    ASSERT_GE(raw.credential->CredentialBlobSize,
              CredentialFrame::kHeaderSize);
    EXPECT_EQ(std::memcmp(raw.credential->CredentialBlob,
                          CredentialFrame::kMagic.data(),
                          CredentialFrame::kMagic.size()),
              0);
    std::vector<std::wstring> actualKeywords;
    std::vector<std::wstring> expectedKeywords;
    for (DWORD i = 0; i < raw.credential->AttributeCount; ++i) {
        actualKeywords.emplace_back(raw.credential->Attributes[i].Keyword);
        expectedKeywords.emplace_back(reinterpret_cast<const wchar_t *>(
            CredentialFrame::SegmentKeyword(i).c_str()));
        EXPECT_EQ(raw.credential->Attributes[i].Flags, 0u);
    }
    std::sort(actualKeywords.begin(), actualKeywords.end());
    std::sort(expectedKeywords.begin(), expectedKeywords.end());
    EXPECT_EQ(actualKeywords, expectedKeywords);
    // No plaintext window is stored in the blob or any attribute segment.
    const auto containsPlaintext = [&](const uint8_t *in_begin,
                                       std::size_t in_size) {
        return std::search(in_begin, in_begin + in_size, data.begin(),
                           data.begin() + 32) != in_begin + in_size;
    };
    EXPECT_FALSE(containsPlaintext(raw.credential->CredentialBlob,
                                   raw.credential->CredentialBlobSize));
    for (DWORD i = 0; i < raw.credential->AttributeCount; ++i) {
        EXPECT_FALSE(
            containsPlaintext(raw.credential->Attributes[i].Value,
                              raw.credential->Attributes[i].ValueSize));
    }
}

TEST_F(WindowsPersistentAuthCacheNative, SegmentEdgesAndOversizeNeverTruncate) {
    const std::size_t firstOnly =
        LargestPlaintextFitting(CredentialFrame::kFirstSegmentLimit);
    const std::size_t largest =
        LargestPlaintextFitting(CredentialFrame::kMaxCiphertextBytes);
    ASSERT_GT(CiphertextLength(firstOnly + 1),
              CredentialFrame::kFirstSegmentLimit);
    ASSERT_GT(CiphertextLength(largest + 1),
              CredentialFrame::kMaxCiphertextBytes);

    const EntryName name = Entry(0x22);
    const std::wstring target = store->TargetNameFor(name);
    for (std::size_t size :
         {std::size_t(1), firstOnly, firstOnly + 1, largest}) {
        const Bytes data = Pattern(size, static_cast<uint8_t>(size));
        ASSERT_EQ(store->Replace(name, data.data(), data.size()),
                  MutationStatus::Changed)
            << size;
        StoreRead read = store->Read(name, kMaxRecordBytes);
        ASSERT_EQ(read.status, ReadStatus::Found) << size;
        EXPECT_EQ(ToBytes(read.bytes), data) << size;

        RawCredential raw(target);
        ASSERT_NE(raw.credential, nullptr);
        ASSERT_GE(raw.credential->CredentialBlobSize,
                  CredentialFrame::kHeaderSize);
        const uint8_t *header = raw.credential->CredentialBlob;
        const std::size_t ciphertext =
            (std::size_t(header[12]) << 24) | (std::size_t(header[13]) << 16) |
            (std::size_t(header[14]) << 8) | header[15];
        EXPECT_EQ(ciphertext, CiphertextLength(size)) << size;
        const std::size_t first =
            (std::min)(ciphertext, CredentialFrame::kFirstSegmentLimit);
        EXPECT_EQ(raw.credential->CredentialBlobSize,
                  CredentialFrame::kHeaderSize + first)
            << size;
        EXPECT_EQ(raw.credential->AttributeCount,
                  (ciphertext - first +
                   CredentialFrame::kAttributeValueLimit - 1) /
                      CredentialFrame::kAttributeValueLimit)
            << size;
        EXPECT_LE(raw.credential->AttributeCount,
                  static_cast<DWORD>(CRED_MAX_ATTRIBUTES));
        if (size == firstOnly) {
            EXPECT_EQ(raw.credential->AttributeCount, 0u)
                << "first segment only";
        } else if (size == firstOnly + 1) {
            EXPECT_GE(raw.credential->AttributeCount, 1u)
                << "first attribute segment";
        }
    }

    // One byte more than the capacity is rejected and the previous item
    // survives.
    const Bytes previous = Pattern(largest, 9);
    ASSERT_EQ(store->Replace(name, previous.data(), previous.size()),
              MutationStatus::Changed);
    const Bytes tooLarge = Pattern(largest + 1, 1);
    EXPECT_EQ(store->Replace(name, tooLarge.data(), tooLarge.size()),
              MutationStatus::Oversized);
    StoreRead read = store->Read(name, kMaxRecordBytes);
    ASSERT_EQ(read.status, ReadStatus::Found);
    EXPECT_EQ(ToBytes(read.bytes), previous);
}

TEST_F(WindowsPersistentAuthCacheNative, AbsentDeleteAndReadBound) {
    const EntryName name = Entry(0x33);
    EXPECT_EQ(store->Read(name, kMaxRecordBytes).status, ReadStatus::Absent);
    EXPECT_EQ(store->Delete(name), MutationStatus::Absent);
    const Bytes data = Pattern(100, 1);
    ASSERT_EQ(store->Replace(name, data.data(), data.size()),
              MutationStatus::Changed);
    EXPECT_EQ(store->Read(name, 99).status, ReadStatus::Oversized);
    EXPECT_EQ(store->Delete(name), MutationStatus::Changed);
    EXPECT_EQ(store->Read(name, kMaxRecordBytes).status, ReadStatus::Absent);
}

TEST_F(WindowsPersistentAuthCacheNative, CiphertextIsBoundToItsTargetName) {
    const EntryName source = Entry(0x44);
    const EntryName destination = Entry(0x45);
    const Bytes data = Pattern(500, 4);
    ASSERT_EQ(store->Replace(source, data.data(), data.size()),
              MutationStatus::Changed);
    RawCredential raw(store->TargetNameFor(source));
    ASSERT_NE(raw.credential, nullptr);
    ASSERT_TRUE(CopyRaw(*raw.credential, store->TargetNameFor(destination)));

    StoreRead moved = store->Read(destination, kMaxRecordBytes);
    EXPECT_EQ(moved.status, ReadStatus::Malformed);
    EXPECT_EQ(store->Read(source, kMaxRecordBytes).status, ReadStatus::Found);
}

TEST_F(WindowsPersistentAuthCacheNative, UnexpectedMetadataIsMalformed) {
    const EntryName name = Entry(0x55);
    const Bytes data = Pattern(300, 5);
    ASSERT_EQ(store->Replace(name, data.data(), data.size()),
              MutationStatus::Changed);
    const std::wstring target = store->TargetNameFor(name);
    Digest withUser{};
    {
        RawCredential raw(target);
        ASSERT_NE(raw.credential, nullptr);
        ASSERT_TRUE(CopyRaw(*raw.credential, target, L"someone"));
    }
    StoreRead read = store->Read(name, kMaxRecordBytes);
    ASSERT_EQ(read.status, ReadStatus::Malformed);
    withUser = read.identity;
    EXPECT_EQ(store->Read(name, kMaxRecordBytes).identity, withUser)
        << "stable identity";
    {
        RawCredential raw(target);
        ASSERT_NE(raw.credential, nullptr);
        ASSERT_TRUE(CopyRaw(*raw.credential, target, nullptr, L"comment"));
    }
    read = store->Read(name, kMaxRecordBytes);
    ASSERT_EQ(read.status, ReadStatus::Malformed);
    EXPECT_NE(read.identity, withUser)
        << "metadata is part of the generation identity";
    EXPECT_EQ(store->Delete(name), MutationStatus::Changed);
}

TEST_F(WindowsPersistentAuthCacheNative, ImpersonatingThreadIsRefused) {
    const EntryName name = Entry(0x5A);
    const Bytes data = Pattern(64, 7);
    ASSERT_TRUE(ImpersonateSelf(SecurityImpersonation));
    {
        RevertImpersonation revert;
        EXPECT_EQ(store->Read(name, kMaxRecordBytes).status,
                  ReadStatus::Unavailable);
        EXPECT_EQ(store->Replace(name, data.data(), data.size()),
                  MutationStatus::Failed);
        EXPECT_EQ(store->Delete(name), MutationStatus::Failed);
        EXPECT_TRUE(locks->ObjectNameFor(name).empty());
        std::unique_ptr<ICacheLock> held;
        EXPECT_EQ(
            locks->Acquire(name, In(std::chrono::milliseconds(100)), held),
            LockStatus::Unavailable);
        EXPECT_FALSE(held);
    }
    RawCredential raw(store->TargetNameFor(name));
    EXPECT_EQ(raw.credential, nullptr);
}

TEST_F(WindowsPersistentAuthCacheNative,
       CorruptFramesAreMalformedAndNewerArePreserved) {
    const EntryName name = Entry(0x66);
    const std::wstring target = store->TargetNameFor(name);
    ASSERT_TRUE(WriteRaw(target, Bytes{1, 2, 3}));
    EXPECT_EQ(store->Read(name, kMaxRecordBytes).status, ReadStatus::Malformed);

    Bytes newer(CredentialFrame::kMagic.begin(), CredentialFrame::kMagic.end());
    newer.push_back(0);
    newer.push_back(2);
    ASSERT_TRUE(WriteRaw(target, newer));
    EXPECT_EQ(store->Read(name, kMaxRecordBytes).status,
              ReadStatus::Unsupported);
}

// ---------------------------------------------------------------------------
// Lock provider
// ---------------------------------------------------------------------------

TEST_F(WindowsPersistentAuthCacheNative, MutexIsSidBoundAndUserOwned) {
    const EntryName name = Entry(0x77);
    const std::wstring objectName = locks->ObjectNameFor(name);
    const std::vector<uint8_t> sid = UserSid();
    ASSERT_FALSE(sid.empty());
    const Digest sidHash = Sha256(sid.data(), sid.size()).value();
    EXPECT_EQ(objectName, lockPrefix + HexW(sidHash.data(), sidHash.size()) +
                              L".entry." +
                              HexW(name.digest.data(), name.digest.size()));
    EXPECT_EQ(objectName.rfind(UserNamespacePrefix(), 0), 0u);

    std::unique_ptr<ICacheLock> held;
    ASSERT_EQ(locks->Acquire(name, In(std::chrono::seconds(5)), held),
              LockStatus::Acquired);
    WinHandle opened(OpenMutexW(READ_CONTROL, FALSE, objectName.c_str()));
    ASSERT_NE(opened.Get(), nullptr);
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD securityResult =
        GetSecurityInfo(opened.Get(), SE_KERNEL_OBJECT,
                        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                        &owner, nullptr, &dacl, nullptr, &descriptor);
    LocalAllocation descriptorOwner(descriptor);
    ASSERT_EQ(securityResult, static_cast<DWORD>(ERROR_SUCCESS));
    EXPECT_TRUE(EqualSid(owner, const_cast<uint8_t *>(sid.data())));
    ACL_SIZE_INFORMATION info{};
    ASSERT_TRUE(
        GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation));
    EXPECT_EQ(info.AceCount, 1u);
    LPVOID ace = nullptr;
    ASSERT_TRUE(GetAce(dacl, 0, &ace));
    EXPECT_EQ(static_cast<ACE_HEADER *>(ace)->AceType, ACCESS_ALLOWED_ACE_TYPE);
    ACCESS_ALLOWED_ACE *allowed = static_cast<ACCESS_ALLOWED_ACE *>(ace);
    EXPECT_EQ(allowed->Mask, WindowsCacheLockProvider::kMutexRights);
    EXPECT_TRUE(EqualSid(reinterpret_cast<PSID>(&allowed->SidStart),
                         const_cast<uint8_t *>(sid.data())));
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    ASSERT_TRUE(GetSecurityDescriptorControl(descriptor, &control, &revision));
    EXPECT_NE(control & SE_DACL_PROTECTED, 0);

    WinHandle extra(OpenMutexW(DELETE, FALSE, objectName.c_str()));
    EXPECT_EQ(extra.Get(), nullptr) << "no rights beyond the single ACE";
}

TEST_F(WindowsPersistentAuthCacheNative, ForeignSecuredMutexIsRefused) {
    // Keep the private namespace open while creating a malformed peer object.
    std::unique_ptr<ICacheLock> namespaceKeeper;
    ASSERT_EQ(
        locks->Acquire(Entry(0x7A), In(std::chrono::seconds(5)),
                       namespaceKeeper),
        LockStatus::Acquired);

    // Default security: more than one ACE.
    const EntryName squatted = Entry(0x78);
    WinHandle squatter(
        CreateMutexW(nullptr, FALSE, locks->ObjectNameFor(squatted).c_str()));
    ASSERT_NE(squatter.Get(), nullptr);
    std::unique_ptr<ICacheLock> held;
    EXPECT_EQ(
        locks->Acquire(squatted, In(std::chrono::milliseconds(200)), held),
        LockStatus::Unavailable);
    EXPECT_FALSE(held);

    // A prefix outside the user-private namespace is refused.
    WindowsCacheLockProvider global(
        L"Global\\Amazon.Redshift.ODBC.AuthCacheTest.invalid.");
    EXPECT_EQ(
        global.Acquire(Entry(0x79), In(std::chrono::milliseconds(200)), held),
        LockStatus::Unavailable);
}

TEST_F(WindowsPersistentAuthCacheNative,
       LegacyGlobalSaltSquatterCannotBlockPrivateNamespace) {
    const std::wstring userNamespace = UserNamespacePrefix();
    ASSERT_FALSE(userNamespace.empty());

    const std::vector<uint8_t> sid = UserSid();
    ASSERT_FALSE(sid.empty());
    const Digest sidHash = Sha256(sid.data(), sid.size()).value();
    const std::wstring legacyName =
        L"Global\\" + lockPrefix.substr(userNamespace.size()) +
        HexW(sidHash.data(), sidHash.size()) + L".salt";
    WinHandle squatter(CreateMutexW(nullptr, FALSE, legacyName.c_str()));
    ASSERT_NE(squatter.Get(), nullptr);

    std::unique_ptr<ICacheLock> held;
    EXPECT_EQ(locks->Acquire(EntryName::Salt(),
                             In(std::chrono::seconds(5)), held),
              LockStatus::Acquired);
    EXPECT_TRUE(held);
}

TEST_F(WindowsPersistentAuthCacheNative,
       ContentionTimesOutAndAbandonmentIsAcquired) {
    const EntryName name = Entry(0x88);
    WinHandle release(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    WinHandle ready(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ASSERT_NE(release.Get(), nullptr);
    ASSERT_NE(ready.Get(), nullptr);
    std::thread holder([&] {
        std::unique_ptr<ICacheLock> held;
        EXPECT_EQ(locks->Acquire(name, In(std::chrono::seconds(5)), held),
                  LockStatus::Acquired);
        SetEvent(ready.Get());
        WaitForSingleObject(release.Get(), 10000);
    });
    const DWORD readyResult = WaitForSingleObject(ready.Get(), 10000);
    if (readyResult != WAIT_OBJECT_0) {
        ADD_FAILURE() << "holder did not become ready: " << readyResult;
        SetEvent(release.Get());
        holder.join();
        return;
    }
    std::unique_ptr<ICacheLock> waiter;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(locks->Acquire(name, In(std::chrono::milliseconds(300)), waiter),
              LockStatus::TimedOut);
    EXPECT_GE(std::chrono::steady_clock::now() - start,
              std::chrono::milliseconds(250));
    SetEvent(release.Get());
    holder.join();
    EXPECT_EQ(locks->Acquire(name, In(std::chrono::seconds(5)), waiter),
              LockStatus::Acquired);
    waiter.reset();

    // A thread that exits while holding abandons the mutex; that is
    // acquisition.
    std::unique_ptr<ICacheLock> orphan;
    std::thread abandoner([&] {
        EXPECT_EQ(locks->Acquire(name, In(std::chrono::seconds(5)), orphan),
                  LockStatus::Acquired);
    });
    abandoner.join();
    EXPECT_EQ(locks->Acquire(name, In(std::chrono::seconds(5)), waiter),
              LockStatus::Acquired);
    waiter.reset();
    orphan.reset(); // Not the owning thread: closes without ReleaseMutex.
}

// Helper process body for the cross process test; skipped unless spawned.
TEST(WindowsPersistentAuthCacheNativeChild, HoldLock) {
    const std::wstring prefix = EnvW(kChildPrefixVar);
    if (prefix.empty()) {
        GTEST_SKIP() << "Only runs as the cross process lock holder";
    }
    WinHandle ready(
        OpenEventW(EVENT_MODIFY_STATE, FALSE, EnvW(kChildReadyVar).c_str()));
    WinHandle release(
        OpenEventW(SYNCHRONIZE, FALSE, EnvW(kChildReleaseVar).c_str()));
    ASSERT_NE(ready.Get(), nullptr);
    ASSERT_NE(release.Get(), nullptr);
    WindowsCacheLockProvider provider(prefix);
    std::unique_ptr<ICacheLock> held;
    ASSERT_EQ(provider.Acquire(Entry(0x99), In(std::chrono::seconds(10)), held),
              LockStatus::Acquired);
    SetEvent(ready.Get());
    WaitForSingleObject(release.Get(), 30000);
}

TEST_F(WindowsPersistentAuthCacheNative, CrossProcessContentionAndAbandonment) {
    const std::wstring readyName =
        L"Local\\RsAuthCacheTest." + nonce + L".ready";
    const std::wstring releaseName =
        L"Local\\RsAuthCacheTest." + nonce + L".release";
    WinHandle ready(CreateEventW(nullptr, TRUE, FALSE, readyName.c_str()));
    WinHandle release(CreateEventW(nullptr, TRUE, FALSE, releaseName.c_str()));
    ASSERT_NE(ready.Get(), nullptr);
    ASSERT_NE(release.Get(), nullptr);

    wchar_t exe[MAX_PATH] = {0};
    ASSERT_GT(GetModuleFileNameW(nullptr, exe, MAX_PATH), 0u);
    std::wstring command =
        L"\"" + std::wstring(exe) +
        L"\" --gtest_filter=WindowsPersistentAuthCacheNativeChild.HoldLock "
        L"--gtest_output= --gtest_repeat=1";
    std::vector<wchar_t> commandLine(command.begin(), command.end());
    commandLine.push_back(L'\0');

    ClearedEnvironment totalShards(L"GTEST_TOTAL_SHARDS");
    ClearedEnvironment shardIndex(L"GTEST_SHARD_INDEX");
    ClearedEnvironment shardStatus(L"GTEST_SHARD_STATUS_FILE");
    ClearedEnvironment output(L"GTEST_OUTPUT");
    SetEnvironmentVariableW(kChildPrefixVar, lockPrefix.c_str());
    SetEnvironmentVariableW(kChildReadyVar, readyName.c_str());
    SetEnvironmentVariableW(kChildReleaseVar, releaseName.c_str());
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    ChildProcess child;
    const BOOL started = CreateProcessW(
        nullptr, commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
        nullptr, nullptr, &startup, &child.info);
    const DWORD startError = started ? ERROR_SUCCESS : GetLastError();
    SetEnvironmentVariableW(kChildPrefixVar, nullptr);
    SetEnvironmentVariableW(kChildReadyVar, nullptr);
    SetEnvironmentVariableW(kChildReleaseVar, nullptr);
    ASSERT_TRUE(started) << startError;

    const HANDLE readyOrChild[] = {ready.Get(), child.info.hProcess};
    const DWORD readyResult =
        WaitForMultipleObjects(2, readyOrChild, FALSE, 30000);
    if (readyResult != WAIT_OBJECT_0) {
        ADD_FAILURE() << "child did not become ready: " << readyResult;
        return;
    }
    std::unique_ptr<ICacheLock> held;
    EXPECT_EQ(
        locks->Acquire(Entry(0x99), In(std::chrono::milliseconds(300)), held),
        LockStatus::TimedOut);

    // Killing the holder abandons the mutex in the kernel.
    ASSERT_TRUE(TerminateProcess(child.info.hProcess, 3));
    const DWORD childResult = WaitForSingleObject(child.info.hProcess, 10000);
    if (childResult != WAIT_OBJECT_0) {
        ADD_FAILURE() << "child did not terminate: " << childResult;
        return;
    }
    EXPECT_EQ(locks->Acquire(Entry(0x99), In(std::chrono::seconds(5)), held),
              LockStatus::Acquired);
}

// ---------------------------------------------------------------------------
// Random and coordinator over the native backend
// ---------------------------------------------------------------------------

TEST_F(WindowsPersistentAuthCacheNative, BCryptRandomFillsInBoundedChunks) {
    WindowsSecureRandom random;
    EXPECT_TRUE(random.Fill(nullptr, 0));
    EXPECT_FALSE(random.Fill(nullptr, 1));
    Bytes a(32, 0);
    Bytes b(32, 0);
    ASSERT_TRUE(random.Fill(a.data(), a.size()));
    ASSERT_TRUE(random.Fill(b.data(), b.size()));
    EXPECT_NE(a, b);
    Bytes large(200 * 1024, 0);
    ASSERT_TRUE(random.Fill(large.data(), large.size()));
    EXPECT_NE(std::count(large.end() - 4096, large.end(), uint8_t(0)), 4096);
}

TEST_F(WindowsPersistentAuthCacheNative,
       CoordinatorPersistsAndReusesInTestNamespace) {
    SystemClock clock;
    WindowsSecureRandom random;
    PersistentAuthCache cache(*store, *locks, clock, random);
    ContextEncoder encoder;
    ASSERT_TRUE(encoder.PutString(1, "native"));
    CacheRequest request;
    request.context = encoder.Finish().value();
    request.method = AuthMethod::BrowserIdc;
    request.idpResponseTimeoutSeconds = 30;
    int calls = 0;
    auto acquire = [&] {
        ++calls;
        AuthState state;
        state.kind = CredentialKind::IdentityCenterAccessToken;
        state.expirationUtcMillis = clock.UtcMillis() + 60 * 60 * 1000;
        state.accessToken = SecretBytes::FromString("native-token");
        return state;
    };
    CacheResult first = cache.GetOrAcquire(request, acquire);
    ASSERT_EQ(first.source, CacheSource::Fresh);
    EXPECT_TRUE(first.persisted);
    CacheResult second = cache.GetOrAcquire(request, acquire);
    ASSERT_EQ(second.source, CacheSource::Persistent);
    EXPECT_EQ(calls, 1);
    RawCredential salt(targetPrefix + L"salt");
    EXPECT_NE(salt.credential, nullptr);
}

#endif // _WIN32
