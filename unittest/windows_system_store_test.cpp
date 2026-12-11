/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * windows_system_store_test.cpp
 *
 * pq_win_verify_chain, the CryptoAPI check behind UseSystemTrustStore. Most tests give
 * it an in-memory root store, so the result does not depend on the host. Windows only.
 * No OpenSSL here: it clashes with wincrypt.h.
 */

#ifdef WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>

#include <gtest/gtest.h>

#include <cstring>

#include "pq_system_trust_store_win.h"
#include "system_trust_store_test_certs.h"

namespace {

// An in-memory store, closed at the end of the test.
class MemoryStore
{
public:
    MemoryStore() : m_store(CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr)) {}
    ~MemoryStore() { if (m_store) CertCloseStore(m_store, 0); }
    MemoryStore(const MemoryStore &) = delete;
    MemoryStore &operator=(const MemoryStore &) = delete;

    void add(const unsigned char *der, size_t len)
    {
        CertAddEncodedCertificateToStore(m_store, X509_ASN_ENCODING, der, (DWORD)len,
                                         CERT_STORE_ADD_ALWAYS, nullptr);
    }
    void *handle() const { return m_store; }

private:
    HCERTSTORE m_store;
};

// A trusted root and an empty Disallowed store, for pq_win_verify_chain.
struct TestStores
{
    MemoryStore roots;
    MemoryStore disallowed;
    pq_sts_test_stores stores;

    TestStores(const unsigned char *root, size_t len)
    {
        roots.add(root, len);
        stores.roots = roots.handle();
        stores.disallowed = disallowed.handle();
    }
};


#define CERT(name) pq_sts_cert{name, sizeof(name)}

const unsigned long FIVE_SECONDS = 5000;

} // namespace

// A leaf for server authentication, issued by the trusted root, is trusted.
TEST(WindowsSystemStore, a_chain_to_a_trusted_root_is_trusted)
{
    TestStores t(kTestCert_chain_root, sizeof(kTestCert_chain_root));
    const pq_sts_cert chain[] = {CERT(kTestCert_chain_leaf)};
    pq_sts_result r;

    EXPECT_EQ(1, pq_win_verify_chain(chain, 1, &t.stores, FIVE_SECONDS, &r));
    EXPECT_EQ(1, r.trusted);
    EXPECT_EQ(0UL, r.chain_status);
    EXPECT_EQ(0UL, r.policy_error);
    EXPECT_EQ(-1, r.disallowed_position);
    EXPECT_EQ(0, r.distrusted);
    EXPECT_EQ(nullptr, r.failed_call);
    pq_win_free_chain(&r);
}

// A trusted chain comes back as Windows built it, root included, for the revocation check.
TEST(WindowsSystemStore, a_trusted_chain_is_returned_with_its_root)
{
    // Step 1: the server sends only its leaf; the root is in the trusted store.
    TestStores t(kTestCert_chain_root, sizeof(kTestCert_chain_root));
    const pq_sts_cert sent[] = {CERT(kTestCert_chain_leaf)};
    pq_sts_result r;

    ASSERT_EQ(1, pq_win_verify_chain(sent, 1, &t.stores, FIVE_SECONDS, &r));

    // Step 2: the chain is the leaf, then the root.
    ASSERT_EQ(2, r.chain_count);
    ASSERT_EQ(sizeof(kTestCert_chain_leaf), r.chain[0].len);
    EXPECT_EQ(0, memcmp(r.chain[0].der, kTestCert_chain_leaf, r.chain[0].len));
    ASSERT_EQ(sizeof(kTestCert_chain_root), r.chain[1].len);
    EXPECT_EQ(0, memcmp(r.chain[1].der, kTestCert_chain_root, r.chain[1].len));

    // Step 3: freeing it clears the result.
    pq_win_free_chain(&r);
    EXPECT_EQ(nullptr, r.chain);
    EXPECT_EQ(0, r.chain_count);
}

// An untrusted chain comes back with no chain.
TEST(WindowsSystemStore, an_untrusted_chain_is_not_returned)
{
    TestStores t(kTestCert_chain_root, sizeof(kTestCert_chain_root));
    t.disallowed.add(kTestCert_chain_leaf, sizeof(kTestCert_chain_leaf));
    const pq_sts_cert sent[] = {CERT(kTestCert_chain_leaf)};
    pq_sts_result r;

    EXPECT_EQ(0, pq_win_verify_chain(sent, 1, &t.stores, FIVE_SECONDS, &r));
    EXPECT_EQ(nullptr, r.chain);
    EXPECT_EQ(0, r.chain_count);
}

// A trusted chain is refused when its leaf is in the Disallowed store.
TEST(WindowsSystemStore, a_disallowed_leaf_is_not_trusted)
{
    TestStores t(kTestCert_chain_root, sizeof(kTestCert_chain_root));
    t.disallowed.add(kTestCert_chain_leaf, sizeof(kTestCert_chain_leaf));
    const pq_sts_cert chain[] = {CERT(kTestCert_chain_leaf)};
    pq_sts_result r;

    EXPECT_EQ(0, pq_win_verify_chain(chain, 1, &t.stores, FIVE_SECONDS, &r));
    EXPECT_EQ(0, r.disallowed_position);
    EXPECT_EQ(1, r.distrusted);
    EXPECT_EQ(nullptr, r.failed_call);
}

// The root is checked too: it is the last position in the chain.
TEST(WindowsSystemStore, a_disallowed_root_is_not_trusted)
{
    TestStores t(kTestCert_chain_root, sizeof(kTestCert_chain_root));
    t.disallowed.add(kTestCert_chain_root, sizeof(kTestCert_chain_root));
    const pq_sts_cert chain[] = {CERT(kTestCert_chain_leaf)};
    pq_sts_result r;

    EXPECT_EQ(0, pq_win_verify_chain(chain, 1, &t.stores, FIVE_SECONDS, &r));
    EXPECT_EQ(1, r.disallowed_position);
    EXPECT_EQ(1, r.distrusted);
}

// The root may also come from the server: only the trusted store decides.
TEST(WindowsSystemStore, a_root_sent_by_the_server_is_not_trusted_by_itself)
{
    TestStores t(kTestCert_chain_other_root, sizeof(kTestCert_chain_other_root));
    const pq_sts_cert chain[] = {CERT(kTestCert_chain_leaf), CERT(kTestCert_chain_root)};
    pq_sts_result r;

    EXPECT_EQ(0, pq_win_verify_chain(chain, 2, &t.stores, FIVE_SECONDS, &r));
    EXPECT_NE(0UL, r.chain_status);
    EXPECT_EQ(nullptr, r.failed_call);
}

// A leaf from a root that is not trusted is refused.
TEST(WindowsSystemStore, a_chain_to_another_root_is_not_trusted)
{
    TestStores t(kTestCert_chain_other_root, sizeof(kTestCert_chain_other_root));
    const pq_sts_cert chain[] = {CERT(kTestCert_chain_leaf)};
    pq_sts_result r;

    EXPECT_EQ(0, pq_win_verify_chain(chain, 1, &t.stores, FIVE_SECONDS, &r));
    EXPECT_NE(0UL, r.chain_status);
}

// A leaf only for code signing is refused: the chain must allow server authentication.
TEST(WindowsSystemStore, a_leaf_not_for_server_authentication_is_not_trusted)
{
    TestStores t(kTestCert_chain_root, sizeof(kTestCert_chain_root));
    const pq_sts_cert chain[] = {CERT(kTestCert_chain_codesign_leaf)};
    pq_sts_result r;

    EXPECT_EQ(0, pq_win_verify_chain(chain, 1, &t.stores, FIVE_SECONDS, &r));
    EXPECT_NE(0UL, r.chain_status & CERT_TRUST_IS_NOT_VALID_FOR_USAGE) << std::hex << r.chain_status;
}

// An expired leaf is refused.
TEST(WindowsSystemStore, an_expired_leaf_is_not_trusted)
{
    TestStores t(kTestCert_chain_root, sizeof(kTestCert_chain_root));
    const pq_sts_cert chain[] = {CERT(kTestCert_chain_expired_leaf)};
    pq_sts_result r;

    EXPECT_EQ(0, pq_win_verify_chain(chain, 1, &t.stores, FIVE_SECONDS, &r));
    EXPECT_NE(0UL, r.chain_status & CERT_TRUST_IS_NOT_TIME_VALID) << std::hex << r.chain_status;
}

// Bytes that are not a certificate are refused, and the failing call is named.
TEST(WindowsSystemStore, a_certificate_that_cannot_be_parsed_is_not_trusted)
{
    static const unsigned char garbage[] = {0x30, 0x03, 0x02, 0x01, 0x00};
    const pq_sts_cert chain[] = {CERT(garbage)};
    pq_sts_result r;

    EXPECT_EQ(0, pq_win_verify_chain(chain, 1, nullptr, FIVE_SECONDS, &r));
    EXPECT_STREQ("CertAddEncodedCertificateToStore", r.failed_call);
}

// With the machine engine (what the driver uses), the test root is in no machine store,
// so the chain is not trusted.
TEST(WindowsSystemStore, the_machine_stores_do_not_trust_the_test_root)
{
    const pq_sts_cert chain[] = {CERT(kTestCert_chain_leaf), CERT(kTestCert_chain_root)};
    pq_sts_result r;

    EXPECT_EQ(0, pq_win_verify_chain(chain, 2, nullptr, FIVE_SECONDS, &r));
    EXPECT_NE(0UL, r.chain_status & CERT_TRUST_IS_UNTRUSTED_ROOT) << std::hex << r.chain_status;
    EXPECT_EQ(nullptr, r.failed_call);
}

// The driver's engine reads only the machine stores, and its timeout is the one passed in,
// so it bounds every download the engine makes.
TEST(WindowsSystemStore, the_driver_engine_uses_machine_stores_and_the_timeout)
{
    const pq_sts_cert chain[] = {CERT(kTestCert_chain_leaf), CERT(kTestCert_chain_root)};
    pq_sts_result r;

    pq_win_verify_chain(chain, 2, nullptr, FIVE_SECONDS, &r);

    EXPECT_EQ(nullptr, r.failed_call);
    EXPECT_NE(0UL, r.engine_flags & CERT_CHAIN_USE_LOCAL_MACHINE_STORE) << std::hex << r.engine_flags;
    EXPECT_EQ((unsigned long)FIVE_SECONDS, r.engine_timeout_ms);
}

#endif // WIN32
