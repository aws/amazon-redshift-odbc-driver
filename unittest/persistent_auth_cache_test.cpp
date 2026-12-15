/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

/*
 * Unit tests for the persistent authentication cache coordinator, using
 * compact in-memory fakes for the store, lock provider, clock, and random
 * source. Runs on every platform.
 */

#include "common.h"

#include "PersistentAuthCacheCodec.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace Redshift::IamSupport::AuthCache;

namespace {

using Bytes = std::vector<uint8_t>;

std::string ToText(const SecretBytes &in_secret) {
    return std::string(reinterpret_cast<const char *>(in_secret.Data()),
                       in_secret.Size());
}

// ---------------------------------------------------------------------------
// Fakes
// ---------------------------------------------------------------------------

/** Thread safe map store with per item status overrides and hooks. */
class FakeStore final : public ICacheStore {
  public:
    struct Item {
        ReadStatus status = ReadStatus::Found;
        Bytes bytes;
        Digest identity{};
    };

    StoreRead Read(const EntryName &in_name,
                   std::size_t in_maxBytes) noexcept override {
        std::function<void(const EntryName &, int)> hook;
        int index = 0;
        {
            std::lock_guard<std::mutex> guard(m_mutex);
            index = ++reads[EntryNameSuffix(in_name)];
            hook = onRead;
        }
        if (hook) {
            hook(in_name, index);
        }
        std::lock_guard<std::mutex> guard(m_mutex);
        StoreRead result;
        auto it = items.find(EntryNameSuffix(in_name));
        if (it == items.end()) {
            result.status = ReadStatus::Absent;
            return result;
        }
        result.status = it->second.status;
        result.identity = it->second.identity;
        if (result.status == ReadStatus::Found) {
            if (it->second.bytes.size() > in_maxBytes &&
                !returnOversizedBytes) {
                result.status = ReadStatus::Oversized;
            } else {
                result.bytes = SecretBytes(it->second.bytes.data(),
                                           it->second.bytes.size());
            }
        }
        return result;
    }

    MutationStatus Replace(const EntryName &in_name, const uint8_t *in_data,
                           std::size_t in_size) noexcept override {
        if (onMutation) {
            onMutation(in_name);
        }
        std::function<void(const EntryName &)> hook;
        {
            std::lock_guard<std::mutex> guard(m_mutex);
            ++replaces[EntryNameSuffix(in_name)];
            if (replaceResult != MutationStatus::Changed) {
                return replaceResult;
            }
            Item item;
            item.bytes.assign(in_data, in_data + in_size);
            items[EntryNameSuffix(in_name)] = item;
            hook = afterReplace;
        }
        if (hook) {
            hook(in_name);
        }
        return MutationStatus::Changed;
    }

    MutationStatus Delete(const EntryName &in_name) noexcept override {
        if (onMutation) {
            onMutation(in_name);
        }
        std::lock_guard<std::mutex> guard(m_mutex);
        ++deletes[EntryNameSuffix(in_name)];
        if (deleteResult != MutationStatus::Changed) {
            return deleteResult;
        }
        return items.erase(EntryNameSuffix(in_name)) > 0
                   ? MutationStatus::Changed
                   : MutationStatus::Absent;
    }

    void Put(const std::string &in_key, Item in_item) {
        std::lock_guard<std::mutex> guard(m_mutex);
        items[in_key] = std::move(in_item);
    }

    void PutBytes(const std::string &in_key, const Bytes &in_bytes) {
        Item item;
        item.bytes = in_bytes;
        Put(in_key, item);
    }

    std::optional<Bytes> Get(const std::string &in_key) {
        std::lock_guard<std::mutex> guard(m_mutex);
        auto it = items.find(in_key);
        if (it == items.end()) {
            return std::nullopt;
        }
        return it->second.bytes;
    }

    int TotalMutations() {
        std::lock_guard<std::mutex> guard(m_mutex);
        int total = 0;
        for (const auto &r : replaces)
            total += r.second;
        for (const auto &d : deletes)
            total += d.second;
        return total;
    }

    std::mutex m_mutex;
    std::map<std::string, Item> items;
    std::map<std::string, int> reads;
    std::map<std::string, int> replaces;
    std::map<std::string, int> deletes;
    MutationStatus replaceResult = MutationStatus::Changed;
    MutationStatus deleteResult = MutationStatus::Changed;
    bool returnOversizedBytes = false;
    std::function<void(const EntryName &, int)> onRead;
    std::function<void(const EntryName &)> onMutation;
    std::function<void(const EntryName &)> afterReplace;
};

/** Per name mutex with deadline waits, and forced outcomes. */
class FakeLocks final : public ICacheLockProvider {
  public:
    class Held final : public ICacheLock {
      public:
        Held(FakeLocks &in_owner, std::string in_key)
            : m_owner(in_owner), m_key(std::move(in_key)) {}
        ~Held() override { m_owner.Release(m_key); }

      private:
        FakeLocks &m_owner;
        std::string m_key;
    };

    LockStatus
    Acquire(const EntryName &in_name, SteadyTime in_deadline,
            std::unique_ptr<ICacheLock> &out_lock) noexcept override {
        const std::string key = EntryNameSuffix(in_name);
        std::unique_lock<std::mutex> guard(m_mutex);
        deadlines.push_back(in_deadline);
        ++acquires[key];
        if (forced != LockStatus::Acquired) {
            return forced;
        }
        // Fake clocks never advance the real steady clock, so wait for a
        // bounded real time instead of the requested deadline.
        if (!m_released.wait_for(guard, std::chrono::seconds(10),
                                 [&] { return m_held.count(key) == 0; })) {
            return LockStatus::TimedOut;
        }
        m_held.insert(key);
        out_lock.reset(new Held(*this, key));
        return LockStatus::Acquired;
    }

    bool IsHeld(const std::string &in_key) {
        std::lock_guard<std::mutex> guard(m_mutex);
        return m_held.count(in_key) > 0;
    }

    std::size_t HeldCount() {
        std::lock_guard<std::mutex> guard(m_mutex);
        return m_held.size();
    }

    std::vector<SteadyTime> deadlines;
    std::map<std::string, int> acquires;
    LockStatus forced = LockStatus::Acquired;

  private:
    void Release(const std::string &in_key) {
        {
            std::lock_guard<std::mutex> guard(m_mutex);
            m_held.erase(in_key);
        }
        m_released.notify_all();
    }

    std::mutex m_mutex;
    std::condition_variable m_released;
    std::set<std::string> m_held;
};

class FakeClock final : public IClock {
  public:
    int64_t UtcMillis() const noexcept override { return utc.load(); }
    SteadyTime SteadyNow() const noexcept override { return steady; }

    std::atomic<int64_t> utc{1000};
    SteadyTime steady = SteadyTime() + std::chrono::hours(1);
};

class FakeRandom final : public ISecureRandom {
  public:
    bool Fill(uint8_t *out_data, std::size_t in_size) noexcept override {
        if (failAfter >= 0 && calls.load() >= failAfter) {
            return false;
        }
        const int call = ++calls;
        for (std::size_t i = 0; i < in_size; ++i) {
            out_data[i] = static_cast<uint8_t>(call * 37 + i);
        }
        return true;
    }

    std::atomic<int> calls{0};
    int failAfter = -1;
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

std::vector<uint8_t> Context(const std::string &in_user) {
    ContextEncoder encoder;
    EXPECT_TRUE(encoder.PutString(1, in_user));
    EXPECT_TRUE(encoder.PutU16(2, 1));
    return encoder.Finish().value();
}

AuthState RoleState(int64_t in_expiration,
                    const std::string &in_keyId = "AKIDFRESH") {
    AuthState state;
    state.kind = CredentialKind::AwsRoleSession;
    state.expirationUtcMillis = in_expiration;
    state.accessKeyId = SecretBytes::FromString(in_keyId);
    state.secretAccessKey = SecretBytes::FromString("secret");
    state.sessionToken = SecretBytes::FromString("token");
    state.dbUser = "user";
    state.roleArn = "arn:aws:iam::123456789012:role/R";
    state.principalArn = "arn:aws:iam::123456789012:saml-provider/P";
    return state;
}

class PersistentAuthCacheTest : public ::testing::Test {
  protected:
    FakeStore store;
    FakeLocks locks;
    FakeClock clock;
    FakeRandom random;
    PersistentAuthCache cache{store, locks, clock, random};

    CacheRequest Request(const std::string &in_user = "alice") {
        CacheRequest request;
        request.context = Context(in_user);
        request.method = AuthMethod::BrowserSaml;
        request.idpResponseTimeoutSeconds = 120;
        return request;
    }

    // Initializes the salt and returns the entry key for the request.
    std::string EntryKey(const CacheRequest &in_request) {
        if (!store.Get("salt")) {
            Bytes salt(kSaltLength, 0x42);
            store.PutBytes("salt", salt);
        }
        const Bytes saltBytes = *store.Get("salt");
        SecretBytes salt(saltBytes.data(), saltBytes.size());
        return EntryNameSuffix(
            DeriveEntryName(salt, in_request.method, in_request.context)
                .value());
    }

    Bytes Record(const CacheRequest &in_request, int64_t in_expiration,
                 const std::string &in_keyId = "AKIDSTORED",
                 uint8_t in_writeId = 9) {
        WriteId writeId{};
        writeId.fill(in_writeId);
        std::optional<SecretBytes> record = EncodeRecord(
            RoleState(in_expiration, in_keyId), in_request.method,
            ContextFingerprint(in_request.context).value(), writeId, 5);
        EXPECT_TRUE(record.has_value());
        return record ? Bytes(record->Data(), record->Data() + record->Size())
                      : Bytes();
    }

    CacheResult Run(const CacheRequest &in_request, int &io_calls,
                    const std::string &in_keyId = "AKIDFRESH",
                    int64_t in_expiration = 9000) {
        return cache.GetOrAcquire(in_request, [&] {
            ++io_calls;
            return RoleState(in_expiration, in_keyId);
        });
    }
};

FakeStore::Item Status(ReadStatus in_status, uint8_t in_identity = 0) {
    FakeStore::Item item;
    item.status = in_status;
    item.identity.fill(in_identity);
    return item;
}

} // namespace

// ---------------------------------------------------------------------------
// Hit, miss, persistence
// ---------------------------------------------------------------------------

TEST_F(PersistentAuthCacheTest, MissPersistsThenHitsWithoutCallback) {
    const CacheRequest request = Request();
    int calls = 0;
    CacheResult first = Run(request, calls);
    ASSERT_EQ(first.source, CacheSource::Fresh);
    EXPECT_TRUE(first.persisted);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(locks.HeldCount(), 0u);

    CacheResult second = Run(request, calls, "AKIDOTHER");
    ASSERT_EQ(second.source, CacheSource::Persistent);
    ASSERT_TRUE(second.state.has_value());
    EXPECT_EQ(ToText(second.state->accessKeyId), "AKIDFRESH");
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(locks.acquires[EntryKey(request)], 1) << "a hit takes no lock";
}

TEST_F(PersistentAuthCacheTest,
       SameContextDifferentMethodsUseDifferentEntries) {
    CacheRequest saml = Request();
    CacheRequest idc = saml;
    idc.method = AuthMethod::BrowserIdc;
    const std::string samlKey = EntryKey(saml);
    const std::string idcKey = EntryKey(idc);
    ASSERT_NE(samlKey, idcKey);

    int samlCalls = 0;
    ASSERT_EQ(Run(saml, samlCalls).source, CacheSource::Fresh);
    int idcCalls = 0;
    auto acquireIdc = [&] {
        ++idcCalls;
        AuthState state;
        state.kind = CredentialKind::IdentityCenterAccessToken;
        state.expirationUtcMillis = 9000;
        state.accessToken = SecretBytes::FromString("idc-token");
        return state;
    };
    ASSERT_EQ(cache.GetOrAcquire(idc, acquireIdc).source, CacheSource::Fresh);
    EXPECT_TRUE(store.Get(samlKey).has_value());
    EXPECT_TRUE(store.Get(idcKey).has_value());
    EXPECT_EQ(store.deletes[samlKey], 0);
    EXPECT_EQ(store.deletes[idcKey], 0);

    EXPECT_EQ(Run(saml, samlCalls).source, CacheSource::Persistent);
    EXPECT_EQ(cache.GetOrAcquire(idc, acquireIdc).source,
              CacheSource::Persistent);
    EXPECT_EQ(samlCalls, 1);
    EXPECT_EQ(idcCalls, 1);
}

TEST_F(PersistentAuthCacheTest, ExpiryEqualityIsExpiredWithNoMargin) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    store.PutBytes(key, Record(request, 5000));
    int calls = 0;

    clock.utc = 4999;
    CacheResult hit = Run(request, calls);
    EXPECT_EQ(hit.source, CacheSource::Persistent);
    EXPECT_EQ(calls, 0);

    clock.utc = 5000;
    CacheResult expired = Run(request, calls);
    EXPECT_EQ(expired.source, CacheSource::Fresh);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(store.deletes[key], 0);
}

TEST_F(PersistentAuthCacheTest,
       MinimumRemainingLifetimeAppliesToReuseAndPersistence) {
    CacheRequest request = Request();
    request.minimumRemainingLifetimeMillis = 5000;
    const std::string key = EntryKey(request);
    store.PutBytes(key, Record(request, 10000));
    int calls = 0;

    clock.utc = 4999;
    CacheResult hit = Run(request, calls);
    EXPECT_EQ(hit.source, CacheSource::Persistent);
    EXPECT_EQ(calls, 0);

    clock.utc = 5000;
    CacheResult boundary = Run(request, calls);
    EXPECT_EQ(boundary.source, CacheSource::Persistent);
    EXPECT_EQ(calls, 0);

    clock.utc = 5001;
    CacheResult refreshed = Run(request, calls, "AKIDREFRESHED", 20000);
    EXPECT_EQ(refreshed.source, CacheSource::Fresh);
    EXPECT_TRUE(refreshed.persisted);
    EXPECT_EQ(calls, 1);

    CacheRequest shortLived = Request("short-lived");
    shortLived.minimumRemainingLifetimeMillis = 5000;
    CacheResult rejected =
        Run(shortLived, calls, "AKIDSHORTLIVED", 10000);
    EXPECT_EQ(rejected.source, CacheSource::Fresh);
    EXPECT_FALSE(rejected.persisted);
    EXPECT_FALSE(store.Get(EntryKey(shortLived)).has_value());
    EXPECT_EQ(calls, 2);
}

TEST_F(PersistentAuthCacheTest, LockedRereadUsesStateWrittenByAnotherProcess) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    const Bytes other = Record(request, 9000, "AKIDOTHERPROCESS");
    store.onRead = [&](const EntryName &in_name, int in_index) {
        if (EntryNameSuffix(in_name) == key && in_index == 2) {
            store.PutBytes(key, other);
        }
    };
    int calls = 0;
    CacheResult result = Run(request, calls);
    ASSERT_EQ(result.source, CacheSource::Persistent);
    EXPECT_EQ(ToText(result.state->accessKeyId), "AKIDOTHERPROCESS");
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(store.reads[key], 2);
}

TEST_F(PersistentAuthCacheTest, MutationsHoldTheCorrespondingLock) {
    const CacheRequest request = Request();
    store.onMutation = [&](const EntryName &in_name) {
        EXPECT_TRUE(locks.IsHeld(EntryNameSuffix(in_name)));
    };
    int calls = 0;
    ASSERT_EQ(Run(request, calls).source, CacheSource::Fresh);
    const std::string key = EntryKey(request);
    clock.utc = 9000;
    ASSERT_EQ(Run(request, calls, "AKIDNEW", 20000).source, CacheSource::Fresh);
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(store.replaces["salt"], 1);
    EXPECT_EQ(store.replaces[key], 2);
    EXPECT_EQ(store.deletes[key], 0);
}

TEST_F(PersistentAuthCacheTest,
       CallbackRunsUnderEntryLockAndLockIsReleasedAfter) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    bool heldDuringCallback = false;
    CacheResult result = cache.GetOrAcquire(request, [&] {
        heldDuringCallback = locks.IsHeld(key);
        EXPECT_FALSE(locks.IsHeld("salt")) << "salt lock released first";
        return RoleState(9000);
    });
    EXPECT_TRUE(heldDuringCallback);
    EXPECT_EQ(result.source, CacheSource::Fresh);
    EXPECT_EQ(locks.HeldCount(), 0u);
}

TEST_F(PersistentAuthCacheTest,
       CallbackExceptionPropagatesUnchangedAfterLockRelease) {
    struct ProviderError final : std::runtime_error {
        ProviderError() : std::runtime_error("idp failed") {}
    };
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    try {
        (void)cache.GetOrAcquire(request,
                                 []() -> AuthState { throw ProviderError(); });
        FAIL() << "expected the callback exception";
    } catch (const ProviderError &error) {
        EXPECT_STREQ(error.what(), "idp failed");
        EXPECT_FALSE(locks.IsHeld(key));
    }
    EXPECT_FALSE(store.Get(key).has_value());
    EXPECT_EQ(store.replaces[key], 0);
}

TEST_F(PersistentAuthCacheTest, PersistenceFailuresReturnFreshState) {
    const MutationStatus failures[] = {MutationStatus::Failed,
                                       MutationStatus::Indeterminate,
                                       MutationStatus::Oversized};
    for (MutationStatus failure : failures) {
        const CacheRequest request =
            Request("persist" + std::to_string(int(failure)));
        const std::string key = EntryKey(request);
        store.replaceResult = failure;
        int calls = 0;
        CacheResult result = Run(request, calls);
        ASSERT_EQ(result.source, CacheSource::Fresh) << int(failure);
        EXPECT_FALSE(result.persisted);
        ASSERT_TRUE(result.state.has_value());
        EXPECT_EQ(ToText(result.state->accessKeyId), "AKIDFRESH");
        EXPECT_FALSE(store.Get(key).has_value());
    }
}

TEST_F(PersistentAuthCacheTest, WriteIdRandomFailureReturnsFreshState) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    random.failAfter = 0;
    int calls = 0;
    CacheResult result = Run(request, calls);
    EXPECT_EQ(result.source, CacheSource::Fresh);
    EXPECT_FALSE(result.persisted);
    EXPECT_EQ(store.replaces[key], 0);
}

TEST_F(PersistentAuthCacheTest, ReadbackMustShowTheSameWriteId) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    const Bytes competitor = Record(request, 9000, "AKIDCOMPETITOR", 0x77);
    store.afterReplace = [&](const EntryName &in_name) {
        if (EntryNameSuffix(in_name) == key) {
            store.PutBytes(key, competitor);
        }
    };
    int calls = 0;
    CacheResult result = Run(request, calls);
    EXPECT_EQ(result.source, CacheSource::Fresh);
    EXPECT_FALSE(result.persisted);
    EXPECT_EQ(ToText(result.state->accessKeyId), "AKIDFRESH");
}

TEST_F(PersistentAuthCacheTest,
       InvalidOrExpiredFreshStateIsReturnedButNotPersisted) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    CacheResult wrongKind = cache.GetOrAcquire(request, [] {
        AuthState token;
        token.kind = CredentialKind::IdentityCenterAccessToken;
        token.expirationUtcMillis = 9000;
        token.accessToken = SecretBytes::FromString("t");
        return token;
    });
    EXPECT_EQ(wrongKind.source, CacheSource::Fresh);
    EXPECT_FALSE(wrongKind.persisted);
    int calls = 0;
    CacheResult expired = Run(request, calls, "AKIDFRESH", clock.utc.load());
    EXPECT_EQ(expired.source, CacheSource::Fresh);
    EXPECT_FALSE(expired.persisted);
    EXPECT_EQ(store.replaces[key], 0);
}

// ---------------------------------------------------------------------------
// Salt
// ---------------------------------------------------------------------------

TEST_F(PersistentAuthCacheTest, SaltIsGeneratedUnderLockAndReadbackIsAdopted) {
    const CacheRequest request = Request();
    const Bytes winner(kSaltLength, 0xAB);
    // Another process replaces the salt right after this one writes it.
    store.afterReplace = [&](const EntryName &in_name) {
        if (in_name.isSalt) {
            store.PutBytes("salt", winner);
        }
    };
    int calls = 0;
    ASSERT_EQ(Run(request, calls).source, CacheSource::Fresh);
    store.afterReplace = nullptr;
    EXPECT_EQ(store.reads["salt"], 3) << "read, locked reread, readback";
    EXPECT_EQ(store.replaces["salt"], 1);
    EXPECT_EQ(locks.acquires["salt"], 1);
    EXPECT_EQ(*store.Get("salt"), winner);

    SecretBytes adopted(winner.data(), winner.size());
    const std::string expectedKey = EntryNameSuffix(
        DeriveEntryName(adopted, request.method, request.context).value());
    EXPECT_TRUE(store.Get(expectedKey).has_value())
        << "entry named with the readback salt";
}

TEST_F(PersistentAuthCacheTest, SaltWrittenConcurrentlyIsFoundOnLockedReread) {
    const Bytes other(kSaltLength, 0xCD);
    store.onRead = [&](const EntryName &in_name, int in_index) {
        if (in_name.isSalt && in_index == 2) {
            store.PutBytes("salt", other);
        }
    };
    int calls = 0;
    ASSERT_EQ(Run(Request(), calls).source, CacheSource::Fresh);
    EXPECT_EQ(store.replaces["salt"], 0);
    EXPECT_EQ(*store.Get("salt"), other);
}

TEST_F(PersistentAuthCacheTest, ShortSaltIsReplacedUnderLock) {
    FakeStore::Item shortSalt;
    shortSalt.bytes = Bytes(kSaltLength - 1, 1);
    store.Put("salt", shortSalt);

    int calls = 0;
    const CacheResult result = Run(Request(), calls);

    EXPECT_EQ(result.source, CacheSource::Fresh);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(store.reads["salt"], 4)
        << "initial, locked, confirmation, and readback";
    EXPECT_EQ(store.replaces["salt"], 1);
    EXPECT_EQ(locks.acquires["salt"], 1);
    ASSERT_TRUE(store.Get("salt").has_value());
    EXPECT_EQ(store.Get("salt")->size(), kSaltLength);
}

TEST_F(PersistentAuthCacheTest, MalformedSaltIsReplacedUnderLock) {
    store.Put("salt", Status(ReadStatus::Malformed, 3));

    int calls = 0;
    const CacheResult result = Run(Request(), calls);

    EXPECT_EQ(result.source, CacheSource::Fresh);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(store.reads["salt"], 4)
        << "initial, locked, confirmation, and readback";
    EXPECT_EQ(store.replaces["salt"], 1);
    EXPECT_EQ(locks.acquires["salt"], 1);
    ASSERT_TRUE(store.Get("salt").has_value());
    EXPECT_EQ(store.Get("salt")->size(), kSaltLength);
}

TEST_F(PersistentAuthCacheTest, LongCurrentSaltIsReplacedUnderLock) {
    for (std::size_t size : {kSaltLength + 1, std::size_t(4096)}) {
        store.items.clear();
        store.reads.clear();
        store.replaces.clear();
        store.PutBytes("salt", Bytes(size, 1));

        int calls = 0;
        const CacheResult result =
            Run(Request("long-salt-" + std::to_string(size)), calls);

        EXPECT_EQ(result.source, CacheSource::Fresh) << size;
        EXPECT_EQ(calls, 1) << size;
        EXPECT_EQ(store.reads["salt"], 4)
            << "initial, locked, confirmation, and readback";
        EXPECT_EQ(store.replaces["salt"], 1) << size;
        ASSERT_TRUE(store.Get("salt").has_value());
        EXPECT_EQ(store.Get("salt")->size(), kSaltLength);
    }
}

TEST_F(PersistentAuthCacheTest,
       UnsupportedUnavailableAndIrretrievableOversizedSaltArePreserved) {
    struct Case {
        FakeStore::Item item;
        const char *what;
    };
    const std::vector<Case> cases = {
        {Status(ReadStatus::Unsupported), "unsupported"},
        {Status(ReadStatus::Unavailable), "unavailable"},
        {Status(ReadStatus::Oversized), "irretrievable oversized"},
    };
    for (const Case &testCase : cases) {
        store.Put("salt", testCase.item);
        int calls = 0;
        const CacheResult result = Run(Request(), calls);
        EXPECT_EQ(result.source, CacheSource::Bypass) << testCase.what;
        EXPECT_EQ(result.reason, BypassReason::Unavailable) << testCase.what;
        EXPECT_EQ(calls, 0) << testCase.what;
    }
    EXPECT_EQ(store.TotalMutations(), 0);
}

TEST_F(PersistentAuthCacheTest, ChangingMalformedSaltIsPreserved) {
    store.Put("salt", Status(ReadStatus::Malformed, 3));
    store.onRead = [&](const EntryName &in_name, int in_index) {
        if (in_name.isSalt && in_index == 3) {
            store.Put("salt", Status(ReadStatus::Malformed, 4));
        }
    };

    int calls = 0;
    const CacheResult result = Run(Request(), calls);

    EXPECT_EQ(result.source, CacheSource::Bypass);
    EXPECT_EQ(result.reason, BypassReason::Unavailable);
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(store.replaces["salt"], 0);
    EXPECT_EQ(store.deletes["salt"], 0);
}

TEST_F(PersistentAuthCacheTest, ChangingLongSaltIsPreserved) {
    store.PutBytes("salt", Bytes(kSaltLength + 1, 1));
    store.onRead = [&](const EntryName &in_name, int in_index) {
        if (in_name.isSalt && in_index == 3) {
            store.PutBytes("salt", Bytes(kSaltLength + 1, 2));
        }
    };

    int calls = 0;
    const CacheResult result = Run(Request(), calls);

    EXPECT_EQ(result.source, CacheSource::Bypass);
    EXPECT_EQ(result.reason, BypassReason::Unavailable);
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(store.replaces["salt"], 0);
    ASSERT_TRUE(store.Get("salt").has_value());
    EXPECT_EQ((*store.Get("salt"))[0], 2);
}

TEST_F(PersistentAuthCacheTest, SaltFailuresBypassBeforeCallback) {
    {
        random.failAfter = 0;
        int calls = 0;
        CacheResult result = Run(Request(), calls);
        EXPECT_EQ(result.reason, BypassReason::Unavailable);
        EXPECT_EQ(calls, 0);
        random.failAfter = -1;
    }
    {
        store.replaceResult = MutationStatus::Indeterminate;
        int calls = 0;
        EXPECT_EQ(Run(Request(), calls).reason, BypassReason::Unavailable);
        EXPECT_EQ(calls, 0);
        store.replaceResult = MutationStatus::Changed;
    }
    {
        locks.forced = LockStatus::TimedOut;
        int calls = 0;
        EXPECT_EQ(Run(Request(), calls).reason, BypassReason::LockTimeout);
        EXPECT_EQ(calls, 0);
    }
}

// ---------------------------------------------------------------------------
// Preservation and stale generations
// ---------------------------------------------------------------------------

TEST_F(PersistentAuthCacheTest,
       UnsupportedOversizedAndUnavailableArePreserved) {
    struct Case {
        FakeStore::Item item;
        BypassReason reason;
        const char *what;
    };
    const CacheRequest request = Request();
    std::vector<Case> cases;
    cases.push_back({Status(ReadStatus::Unsupported), BypassReason::Unsupported,
                     "store newer"});
    cases.push_back({Status(ReadStatus::Oversized), BypassReason::Oversized,
                     "store oversized"});
    cases.push_back({Status(ReadStatus::Unavailable), BypassReason::Unavailable,
                     "unavailable"});
    FakeStore::Item newerRecord;
    newerRecord.bytes = Record(request, 9000);
    newerRecord.bytes[5] = 2;
    cases.push_back({newerRecord, BypassReason::Unsupported, "newer record"});
    FakeStore::Item newerContext;
    {
        Bytes record = Record(request, 9000);
        // The context version is the first top level field value.
        record[6 + 2 + 7 + 1] = 2;
        newerContext.bytes = record;
    }
    cases.push_back({newerContext, BypassReason::Unsupported, "newer context"});
    FakeStore::Item huge;
    huge.bytes = Bytes(kMaxRecordBytes + 1, 0);
    cases.push_back({huge, BypassReason::Oversized, "oversized bytes"});
    FakeStore::Item hugeNewer;
    hugeNewer.bytes = Bytes(kMaxRecordBytes + 1, 0);
    std::memcpy(hugeNewer.bytes.data(), "RSAC\x00\x02", 6);
    cases.push_back({hugeNewer, BypassReason::Unsupported, "oversized newer"});

    const std::string key = EntryKey(request);
    store.returnOversizedBytes = true;
    for (const Case &c : cases) {
        store.Put(key, c.item);
        int calls = 0;
        CacheResult result = Run(request, calls);
        EXPECT_EQ(result.source, CacheSource::Bypass) << c.what;
        EXPECT_EQ(result.reason, c.reason) << c.what;
        EXPECT_EQ(calls, 0) << c.what;
        EXPECT_EQ(store.deletes[key], 0) << c.what;
        EXPECT_EQ(store.replaces[key], 0) << c.what;
        EXPECT_EQ(store.Get(key), c.item.bytes) << c.what;
    }
}

TEST_F(PersistentAuthCacheTest, LockedRereadPreservesTerminalStates) {
    const std::pair<ReadStatus, BypassReason> cases[] = {
        {ReadStatus::Unsupported, BypassReason::Unsupported},
        {ReadStatus::Oversized, BypassReason::Oversized},
        {ReadStatus::Unavailable, BypassReason::Unavailable},
    };
    for (const auto &testCase : cases) {
        CacheRequest request =
            Request("locked-" + std::to_string(int(testCase.first)));
        const std::string key = EntryKey(request);
        store.onRead = [&](const EntryName &in_name, int in_index) {
            if (EntryNameSuffix(in_name) == key && in_index == 2) {
                store.Put(key, Status(testCase.first));
            }
        };
        int calls = 0;
        CacheResult result = Run(request, calls);
        EXPECT_EQ(result.source, CacheSource::Bypass);
        EXPECT_EQ(result.reason, testCase.second);
        EXPECT_EQ(calls, 0);
        EXPECT_EQ(store.deletes[key], 0);
        EXPECT_EQ(store.replaces[key], 0);
    }
}

TEST_F(PersistentAuthCacheTest, InitialReadNeverMutates) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    store.PutBytes(key, Record(request, 10));
    locks.forced = LockStatus::TimedOut;
    int calls = 0;
    CacheResult result = Run(request, calls);
    EXPECT_EQ(result.reason, BypassReason::LockTimeout);
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(store.TotalMutations(), 0);
    EXPECT_TRUE(store.Get(key).has_value());

    locks.forced = LockStatus::Unavailable;
    EXPECT_EQ(Run(request, calls).reason, BypassReason::Unavailable);
    EXPECT_EQ(store.TotalMutations(), 0);
}

TEST_F(PersistentAuthCacheTest,
       ExpiredIsReplacedWhileMalformedStateIsDeleted) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    const Bytes malformed = {'R', 'S', 'A', 'C', 0, 1, 0xFF};
    struct Case final {
        Bytes bytes;
        const char *what;
        int expectedDeletes;
    };
    const std::vector<Case> cases = {
        {Record(request, 10), "expired", 0},
        {malformed, "malformed", 1},
        {Record(Request("mallory"), 9000), "context substitution", 1},
    };
    for (const Case &testCase : cases) {
        store.PutBytes(key, testCase.bytes);
        store.deletes[key] = 0;
        store.reads[key] = 0;
        int calls = 0;
        CacheResult result = Run(request, calls);
        EXPECT_EQ(result.source, CacheSource::Fresh) << testCase.what;
        EXPECT_TRUE(result.persisted) << testCase.what;
        EXPECT_EQ(ToText(result.state->accessKeyId), "AKIDFRESH")
            << testCase.what;
        EXPECT_EQ(store.deletes[key], testCase.expectedDeletes)
            << testCase.what;
        EXPECT_EQ(store.reads[key], 3)
            << testCase.what << ": initial, locked, readback";
        store.items.erase(key);
    }
}

TEST_F(PersistentAuthCacheTest, StoreMalformedIdentityIsHonored) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    store.Put(key, Status(ReadStatus::Malformed, 5));
    int calls = 0;
    EXPECT_EQ(Run(request, calls).source, CacheSource::Fresh);
    EXPECT_EQ(store.deletes[key], 1);
}

TEST_F(PersistentAuthCacheTest, ChangedGenerationNeedsOneConfirmingReread) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);

    // Initial and locked identities differ; the confirming reread matches the
    // locked one, so the locked generation is deleted.
    store.Put(key, Status(ReadStatus::Malformed, 1));
    store.onRead = [&](const EntryName &in_name, int in_index) {
        if (EntryNameSuffix(in_name) == key && in_index == 2) {
            store.Put(key, Status(ReadStatus::Malformed, 2));
        }
    };
    int calls = 0;
    EXPECT_EQ(Run(request, calls).source, CacheSource::Fresh);
    EXPECT_EQ(store.reads[key], 4) << "initial, locked, confirm, readback";
    EXPECT_EQ(store.deletes[key], 1);

    // The confirming reread differs again: preserve and bypass.
    store.items.erase(key);
    store.reads[key] = 0;
    store.deletes[key] = 0;
    store.Put(key, Status(ReadStatus::Malformed, 1));
    store.onRead = [&](const EntryName &in_name, int in_index) {
        if (EntryNameSuffix(in_name) == key && in_index >= 2) {
            store.Put(key, Status(ReadStatus::Malformed,
                                  static_cast<uint8_t>(10 + in_index)));
        }
    };
    calls = 0;
    CacheResult result = Run(request, calls);
    EXPECT_EQ(result.reason, BypassReason::Unavailable);
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(store.deletes[key], 0);
    EXPECT_EQ(store.reads[key], 3);
}

TEST_F(PersistentAuthCacheTest, StaleKindChangeIsNotTheSameGeneration) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    // Initially absent; an expired record appears before the locked reread.
    // The coordinator can replace it directly without a confirming reread.
    store.onRead = [&](const EntryName &in_name, int in_index) {
        if (EntryNameSuffix(in_name) == key && in_index == 2) {
            store.PutBytes(key, Record(request, 10));
        }
    };
    int calls = 0;
    EXPECT_EQ(Run(request, calls).source, CacheSource::Fresh);
    EXPECT_EQ(store.reads[key], 3)
        << "initial, locked, and replacement readback";
    EXPECT_EQ(store.deletes[key], 0);
}

TEST_F(PersistentAuthCacheTest, ConfirmingRereadMayFindValidOrAbsent) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    const Bytes valid = Record(request, 9000, "AKIDCONFIRM");
    store.Put(key, Status(ReadStatus::Malformed, 1));
    store.onRead = [&](const EntryName &in_name, int in_index) {
        if (EntryNameSuffix(in_name) != key) {
            return;
        }
        if (in_index == 2) {
            store.Put(key, Status(ReadStatus::Malformed, 2));
        } else if (in_index == 3) {
            store.PutBytes(key, valid);
        }
    };
    int calls = 0;
    CacheResult result = Run(request, calls);
    ASSERT_EQ(result.source, CacheSource::Persistent);
    EXPECT_EQ(ToText(result.state->accessKeyId), "AKIDCONFIRM");
    EXPECT_EQ(store.deletes[key], 0);

    store.items.erase(key);
    store.reads[key] = 0;
    store.deletes[key] = 0;
    store.Put(key, Status(ReadStatus::Malformed, 1));
    store.onRead = [&](const EntryName &in_name, int in_index) {
        if (EntryNameSuffix(in_name) != key) {
            return;
        }
        if (in_index == 2) {
            store.Put(key, Status(ReadStatus::Malformed, 2));
        } else if (in_index == 3) {
            std::lock_guard<std::mutex> guard(store.m_mutex);
            store.items.erase(key);
        }
    };
    calls = 0;
    result = Run(request, calls);
    EXPECT_EQ(result.source, CacheSource::Fresh);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(store.deletes[key], 0);
}

TEST_F(PersistentAuthCacheTest, ConfirmingRereadPreservesTerminalStates) {
    const std::pair<ReadStatus, BypassReason> cases[] = {
        {ReadStatus::Unsupported, BypassReason::Unsupported},
        {ReadStatus::Oversized, BypassReason::Oversized},
        {ReadStatus::Unavailable, BypassReason::Unavailable},
    };
    for (const auto &testCase : cases) {
        CacheRequest request =
            Request("confirm-" + std::to_string(int(testCase.first)));
        const std::string key = EntryKey(request);
        store.Put(key, Status(ReadStatus::Malformed, 1));
        store.onRead = [&](const EntryName &in_name, int in_index) {
            if (EntryNameSuffix(in_name) != key) {
                return;
            }
            if (in_index == 2) {
                store.Put(key, Status(ReadStatus::Malformed, 2));
            } else if (in_index == 3) {
                store.Put(key, Status(testCase.first));
            }
        };
        int calls = 0;
        CacheResult result = Run(request, calls);
        EXPECT_EQ(result.source, CacheSource::Bypass);
        EXPECT_EQ(result.reason, testCase.second);
        EXPECT_EQ(calls, 0);
        EXPECT_EQ(store.deletes[key], 0);
        EXPECT_EQ(store.replaces[key], 0);
    }
}

TEST_F(PersistentAuthCacheTest, ExpiredStateDoesNotDependOnDelete) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    for (MutationStatus failure :
         {MutationStatus::Failed, MutationStatus::Indeterminate}) {
        store.PutBytes(key, Record(request, 10));
        store.deleteResult = failure;
        int calls = 0;
        CacheResult result = Run(request, calls);
        EXPECT_EQ(result.source, CacheSource::Fresh);
        EXPECT_TRUE(result.persisted);
        EXPECT_EQ(calls, 1);
        EXPECT_EQ(store.deletes[key], 0);
    }
}

TEST_F(PersistentAuthCacheTest, MalformedDeleteFailureBypasses) {
    const CacheRequest request = Request();
    const std::string key = EntryKey(request);
    const Bytes malformed = {'R', 'S', 'A', 'C', 0, 1, 0xFF};
    for (MutationStatus failure :
         {MutationStatus::Failed, MutationStatus::Indeterminate}) {
        store.PutBytes(key, malformed);
        store.deleteResult = failure;
        int calls = 0;
        CacheResult result = Run(request, calls);
        EXPECT_EQ(result.reason, BypassReason::Unavailable);
        EXPECT_EQ(calls, 0);
    }
}

TEST_F(PersistentAuthCacheTest,
       LockDeadlineIsBoundedByIdpTimeoutAndOuterDeadline) {
    CacheRequest request = Request();
    EntryKey(request);
    int calls = 0;
    ASSERT_EQ(Run(request, calls).source, CacheSource::Fresh);
    ASSERT_EQ(locks.deadlines.size(), 1u);
    EXPECT_EQ(locks.deadlines.back(), clock.steady + std::chrono::seconds(120));

    request = Request("outer");
    request.outerDeadline = clock.steady + std::chrono::seconds(5);
    ASSERT_EQ(Run(request, calls).source, CacheSource::Fresh);
    EXPECT_EQ(locks.deadlines.back(), clock.steady + std::chrono::seconds(5));

    request = Request("later");
    request.outerDeadline = clock.steady + std::chrono::seconds(500);
    ASSERT_EQ(Run(request, calls).source, CacheSource::Fresh);
    EXPECT_EQ(locks.deadlines.back(), clock.steady + std::chrono::seconds(120));
}

TEST_F(PersistentAuthCacheTest, InvalidRequestsBypassWithoutStoreAccess) {
    int calls = 0;
    CacheRequest zeroTimeout = Request();
    zeroTimeout.idpResponseTimeoutSeconds = 0;
    EXPECT_EQ(Run(zeroTimeout, calls).reason, BypassReason::InvalidRequest);
    CacheRequest emptyContext = Request();
    emptyContext.context.clear();
    EXPECT_EQ(Run(emptyContext, calls).reason, BypassReason::InvalidRequest);
    CacheRequest badMethod = Request();
    badMethod.method = static_cast<AuthMethod>(42);
    EXPECT_EQ(Run(badMethod, calls).reason, BypassReason::InvalidRequest);
    EXPECT_EQ(cache.GetOrAcquire(Request(), AuthCallback()).reason,
              BypassReason::InvalidRequest);
    EXPECT_EQ(calls, 0);
    EXPECT_TRUE(store.reads.empty());
}

// ---------------------------------------------------------------------------
// Concurrency
// ---------------------------------------------------------------------------

TEST_F(PersistentAuthCacheTest, SameContextThreadsAreSerializedToOneCallback) {
    const CacheRequest request = Request();
    std::atomic<int> calls{0};
    std::atomic<int> concurrent{0};
    std::atomic<int> maxConcurrent{0};
    std::vector<CacheSource> sources(8, CacheSource::Bypass);
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        threads.emplace_back([&, i] {
            CacheResult result = cache.GetOrAcquire(request, [&] {
                const int now = ++concurrent;
                int seen = maxConcurrent.load();
                while (now > seen &&
                       !maxConcurrent.compare_exchange_weak(seen, now)) {
                }
                ++calls;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                --concurrent;
                return RoleState(9000);
            });
            sources[i] = result.source;
        });
    }
    for (std::thread &thread : threads) {
        thread.join();
    }
    EXPECT_EQ(calls.load(), 1);
    EXPECT_EQ(maxConcurrent.load(), 1);
    EXPECT_EQ(std::count(sources.begin(), sources.end(), CacheSource::Fresh),
              1);
    EXPECT_EQ(
        std::count(sources.begin(), sources.end(), CacheSource::Persistent), 7);
    EXPECT_EQ(store.replaces["salt"], 1) << "one salt for all threads";
}
