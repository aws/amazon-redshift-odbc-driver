// credential_cache_test.cpp
//
// Unit tests for CredentialCache, the store behind the driver's credential caches.
// The caches live for as long as the driver is loaded and are shared by every
// connection, so the behaviour under test is the bound, the order entries are dropped
// in, the removal of entries whose expiration has passed, and concurrent use.
#include "common.h"
#include "iam/core/CredentialCache.h"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

using namespace Redshift::IamSupport;

namespace {
    long long NowMillis() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    // Far enough ahead that the entry cannot expire while the test runs.
    long long Live() { return NowMillis() + 60LL * 60LL * 1000LL; }

    long long Expired() { return NowMillis() - 1000LL; }

    /* An entry stored live and then waited out. The margin is wide enough that the
       statements between storing it and reading it cannot be delayed past it. */
    const long long EXPIRES_SHORTLY_MILLIS = 1000LL;
    const long WAIT_FOR_EXPIRY_MILLIS = 1500L;
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, lookup_of_an_absent_key_misses) {
    CredentialCache<std::string> cache;
    std::string value = "untouched";

    EXPECT_FALSE(cache.Get("absent", value));
    EXPECT_EQ(value, "untouched");
    EXPECT_EQ(cache.Size(), 0u);
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, stored_entry_is_returned) {
    CredentialCache<std::string> cache;
    cache.Put("k", "v", Live());

    std::string value;
    ASSERT_TRUE(cache.Get("k", value));
    EXPECT_EQ(value, "v");
    EXPECT_TRUE(cache.Contains("k"));
    EXPECT_EQ(cache.Size(), 1u);
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, storing_the_same_key_replaces_the_entry) {
    CredentialCache<std::string> cache;
    cache.Put("k", "first", Live());
    cache.Put("k", "second", Live());

    std::string value;
    ASSERT_TRUE(cache.Get("k", value));
    EXPECT_EQ(value, "second");
    EXPECT_EQ(cache.Size(), 1u);
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, default_bound_is_applied) {
    CredentialCache<std::string> cache;

    EXPECT_EQ(cache.GetMaxEntries(), 256u);
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, bound_is_never_exceeded) {
    CredentialCache<std::string> cache(8);

    for (int i = 0; i < 1000; ++i) {
        cache.Put("key" + std::to_string(i), "value", Live());
        EXPECT_LE(cache.Size(), 8u);
    }

    EXPECT_EQ(cache.Size(), 8u);
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, a_bound_below_one_is_raised_to_one) {
    CredentialCache<std::string> cache(0);
    cache.Put("k1", "v1", Live());
    cache.Put("k2", "v2", Live());

    EXPECT_EQ(cache.GetMaxEntries(), 1u);
    EXPECT_EQ(cache.Size(), 1u);
    EXPECT_TRUE(cache.Contains("k2"));
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, the_oldest_entry_is_dropped_first) {
    CredentialCache<std::string> cache(3);
    cache.Put("k1", "v1", Live());
    cache.Put("k2", "v2", Live());
    cache.Put("k3", "v3", Live());
    cache.Put("k4", "v4", Live());

    EXPECT_FALSE(cache.Contains("k1"));
    EXPECT_TRUE(cache.Contains("k2"));
    EXPECT_TRUE(cache.Contains("k3"));
    EXPECT_TRUE(cache.Contains("k4"));
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, a_read_makes_an_entry_the_last_to_be_dropped) {
    CredentialCache<std::string> cache(3);
    cache.Put("k1", "v1", Live());
    cache.Put("k2", "v2", Live());
    cache.Put("k3", "v3", Live());

    std::string value;
    ASSERT_TRUE(cache.Get("k1", value));

    cache.Put("k4", "v4", Live());

    EXPECT_TRUE(cache.Contains("k1"));
    EXPECT_FALSE(cache.Contains("k2"));
    EXPECT_TRUE(cache.Contains("k3"));
    EXPECT_TRUE(cache.Contains("k4"));

    // Contains() must not itself change the order, so the next entry to go is k3.
    EXPECT_TRUE(cache.Contains("k3"));
    cache.Put("k5", "v5", Live());
    EXPECT_FALSE(cache.Contains("k3"));
    EXPECT_TRUE(cache.Contains("k1"));
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, storing_the_same_key_again_refreshes_its_position) {
    CredentialCache<std::string> cache(2);
    cache.Put("k1", "v1", Live());
    cache.Put("k2", "v2", Live());
    cache.Put("k1", "v1b", Live());
    cache.Put("k3", "v3", Live());

    EXPECT_TRUE(cache.Contains("k1"));
    EXPECT_FALSE(cache.Contains("k2"));
    EXPECT_TRUE(cache.Contains("k3"));
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, an_expired_entry_is_not_served_and_is_removed) {
    CredentialCache<std::string> cache;
    cache.Put("k", "v", NowMillis() + EXPIRES_SHORTLY_MILLIS);
    ASSERT_TRUE(cache.Contains("k"));

    std::this_thread::sleep_for(std::chrono::milliseconds(WAIT_FOR_EXPIRY_MILLIS));

    EXPECT_FALSE(cache.Contains("k"));

    std::string value = "untouched";
    EXPECT_FALSE(cache.Get("k", value));
    EXPECT_EQ(value, "untouched");
    EXPECT_EQ(cache.Size(), 0u);
}

// A value that has already expired cannot be served, so storing it must neither keep it
// nor displace an entry that can be served.
TEST(CREDENTIAL_CACHE_TEST_SUITE, a_value_that_has_already_expired_is_not_stored) {
    CredentialCache<std::string> cache(2);
    cache.Put("live1", "v1", Live());
    cache.Put("live2", "v2", Live());

    cache.Put("expired", "v3", Expired());

    EXPECT_FALSE(cache.Contains("expired"));
    EXPECT_TRUE(cache.Contains("live1"));
    EXPECT_TRUE(cache.Contains("live2"));
    EXPECT_EQ(cache.Size(), 2u);

    // And what is held for its own key is left alone: the value being offered says
    // nothing about it, and a later connection can still use it.
    cache.Put("live1", "v4", Expired());

    std::string value;
    ASSERT_TRUE(cache.Get("live1", value));
    EXPECT_EQ(value, "v1");
    EXPECT_EQ(cache.Size(), 2u);
}

// An expiration of zero is what the driver carries for credentials whose expiration it
// never learned, and such an entry must never be handed out.
TEST(CREDENTIAL_CACHE_TEST_SUITE, an_entry_with_no_expiration_is_not_served) {
    CredentialCache<std::string> cache;
    cache.Put("k", "v", 0);

    std::string value;
    EXPECT_FALSE(cache.Get("k", value));
    EXPECT_EQ(cache.Size(), 0u);
}

// An entry nobody looks up again would otherwise sit there until the bound evicted it,
// holding a slot that a live entry could use.
TEST(CREDENTIAL_CACHE_TEST_SUITE, expired_entries_are_discarded_as_new_ones_are_stored) {
    CredentialCache<std::string> cache(64);
    cache.Put("live1", "v", Live());

    // Entries stored while they were still live, which then expire and are never read.
    const long long soon = NowMillis() + EXPIRES_SHORTLY_MILLIS;
    cache.Put("soon1", "v", soon);
    cache.Put("soon2", "v", soon);
    EXPECT_EQ(cache.Size(), 3u);

    std::this_thread::sleep_for(std::chrono::milliseconds(WAIT_FOR_EXPIRY_MILLIS));

    cache.Put("live2", "v", Live());

    EXPECT_EQ(cache.Size(), 2u);
    EXPECT_TRUE(cache.Contains("live1"));
    EXPECT_TRUE(cache.Contains("live2"));
    EXPECT_FALSE(cache.Contains("soon1"));
    EXPECT_FALSE(cache.Contains("soon2"));
}

// Storing a key whose entry has expired must replace it, not drop the new value along
// with the old one.
TEST(CREDENTIAL_CACHE_TEST_SUITE, storing_over_an_expired_entry_keeps_the_new_value) {
    CredentialCache<std::string> cache;
    cache.Put("k", "stale", NowMillis() + EXPIRES_SHORTLY_MILLIS);
    std::this_thread::sleep_for(std::chrono::milliseconds(WAIT_FOR_EXPIRY_MILLIS));
    cache.Put("k", "fresh", Live());

    std::string value;
    ASSERT_TRUE(cache.Get("k", value));
    EXPECT_EQ(value, "fresh");
    EXPECT_EQ(cache.Size(), 1u);
}

TEST(CREDENTIAL_CACHE_TEST_SUITE, erase_and_clear_remove_entries) {
    CredentialCache<std::string> cache;
    cache.Put("k1", "v1", Live());
    cache.Put("k2", "v2", Live());

    cache.Erase("k1");
    EXPECT_FALSE(cache.Contains("k1"));
    EXPECT_TRUE(cache.Contains("k2"));
    EXPECT_EQ(cache.Size(), 1u);

    cache.Erase("absent");
    EXPECT_EQ(cache.Size(), 1u);

    cache.Clear();
    EXPECT_EQ(cache.Size(), 0u);
    EXPECT_FALSE(cache.Contains("k2"));

    // The cache stays usable after being emptied, and the bound still holds.
    for (int i = 0; i < 400; ++i) {
        cache.Put("key" + std::to_string(i), "v", Live());
    }
    EXPECT_EQ(cache.Size(), 256u);
}

// The cache is reached from every connection in the process. This drives several
// threads through it at once; the cache must stay consistent and within its bound.
TEST(CREDENTIAL_CACHE_TEST_SUITE, concurrent_readers_and_writers_are_safe) {
    CredentialCache<std::string> cache(32);
    std::atomic<int> hits(0);
    std::vector<std::thread> threads;

    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&cache, &hits, t]() {
            for (int i = 0; i < 500; ++i) {
                const std::string key =
                    "thread" + std::to_string(t) + "-key" + std::to_string(i % 16);
                cache.Put(key, "value" + std::to_string(i), Live());

                std::string value;
                if (cache.Get(key, value)) {
                    ++hits;
                }

                if (i % 50 == 0) {
                    cache.Erase(key);
                }
            }
        });
    }

    for (auto &thread : threads) {
        thread.join();
    }

    EXPECT_GT(hits.load(), 0);
    EXPECT_LE(cache.Size(), 32u);
}
