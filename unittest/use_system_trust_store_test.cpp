/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * use_system_trust_store_test.cpp
 *
 * UseSystemTrustStore: value parsing, and connections against a fake endpoint.
 * The Windows store readers are tested in windows_system_store_test.cpp.
 */

// Include first: it pulls in winsock2.h, which must precede windows.h on Windows.
#include "fake_redshift_endpoint.hpp"

#include <gtest/gtest.h>

#include <string>

#include <rsodbc.h>

#include "pq_tls_policy.h"

namespace {

bool contains(const std::string &text, const char *needle)
{
    return text.find(needle) != std::string::npos;
}

#ifdef WIN32
// Logged on Windows when the option is on.
const char *const STORE_USED_LOG =
    "use_system_trust_store=on; a server chain that root.crt and the CA file do not trust "
    "is checked by Windows against the machine root stores";
// Logged on Windows when Windows was asked and said no.
const char *const WINDOWS_REFUSED_LOG =
    "use_system_trust_store: Windows does not trust the server certificate chain";
#else
const char *const STORE_USED_LOG = "use_system_trust_store is not used on this platform";
#endif

} // namespace

TEST(UseSystemTrustStoreParse, null_and_empty_are_the_default)
{
    EXPECT_EQ(PQ_SYSTEM_TRUST_STORE_DEFAULT, pq_parse_system_trust_store(nullptr));
    EXPECT_EQ(PQ_SYSTEM_TRUST_STORE_DEFAULT, pq_parse_system_trust_store(""));
}

TEST(UseSystemTrustStoreParse, on_values_in_any_casing_are_on)
{
    for (const char *v : {"1", "true", "TRUE", "True", "tRuE", "on", "ON", "On"})
        EXPECT_EQ(PQ_SYSTEM_TRUST_STORE_ON, pq_parse_system_trust_store(v)) << v;
}

TEST(UseSystemTrustStoreParse, off_values_in_any_casing_are_off)
{
    for (const char *v : {"0", "false", "FALSE", "False", "off", "OFF", "Off"})
        EXPECT_EQ(PQ_SYSTEM_TRUST_STORE_OFF, pq_parse_system_trust_store(v)) << v;
}

TEST(UseSystemTrustStoreParse, anything_else_is_unrecognised)
{
    for (const char *v : {"yes", "no", "2", "-1", " 1", "1 ", "tru", "truee", "onn", "o", "\xC3\xA9"})
        EXPECT_EQ(PQ_SYSTEM_TRUST_STORE_UNRECOGNISED, pq_parse_system_trust_store(v)) << v;
}

// An untrusted chain is still rejected and no password is sent. On Windows, Windows was asked.
TEST(UseSystemTrustStoreConnect, an_untrusted_chain_is_still_rejected)
{
    rsfake::FakeEndpoint endpoint("untrusted");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "127.0.0.1",
                                                endpoint, ";SSLMode=verify-ca;UseSystemTrustStore=1",
                                                rsfake::ENTRY_POINT_NATIVE, /*supplyCaFile=*/false);

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.diagnostics, rsfake::CHAIN_REJECTED_ERROR)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
    EXPECT_TRUE(contains(attempt.logText, STORE_USED_LOG)) << attempt.logText;
#ifdef WIN32
    EXPECT_TRUE(contains(attempt.logText, WINDOWS_REFUSED_LOG)) << attempt.logText;
#endif
}

// On by default, and a named CA file does not turn it off. The CA file trusts the chain,
// so Windows is not asked.
TEST(UseSystemTrustStoreConnect, the_default_stays_on_when_a_ca_file_is_named)
{
    rsfake::FakeEndpoint endpoint("matching");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "127.0.0.1",
                                                endpoint, ";SSLMode=verify-ca");

    EXPECT_TRUE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.logText, STORE_USED_LOG)) << attempt.logText;
    EXPECT_FALSE(contains(attempt.logText, "use_system_trust_store: Windows")) << attempt.logText;
}

// An explicit on gives the same result, and the named CA file stays trusted.
TEST(UseSystemTrustStoreConnect, an_explicit_on_stays_on_when_a_ca_file_is_named)
{
    rsfake::FakeEndpoint endpoint("matching");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "127.0.0.1",
                                                endpoint, ";SSLMode=verify-ca;UseSystemTrustStore=1");

    EXPECT_TRUE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.logText, STORE_USED_LOG)) << attempt.logText;
}

// With no CA file named, the default uses the system store (or logs that the platform has none).
TEST(UseSystemTrustStoreConnect, the_default_uses_the_system_store_when_no_ca_file_is_named)
{
    rsfake::FakeEndpoint endpoint("untrusted");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "127.0.0.1",
                                                endpoint, ";SSLMode=verify-ca",
                                                rsfake::ENTRY_POINT_NATIVE, /*supplyCaFile=*/false);

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.logText, STORE_USED_LOG)) << attempt.logText;
}

// Off with 0: Windows is not asked.
TEST(UseSystemTrustStoreConnect, an_explicit_off_does_not_add_the_system_store)
{
    rsfake::FakeEndpoint endpoint("untrusted");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "127.0.0.1",
                                                endpoint, ";SSLMode=verify-ca;UseSystemTrustStore=0",
                                                rsfake::ENTRY_POINT_NATIVE, /*supplyCaFile=*/false);

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.logText, "use_system_trust_store=off")) << attempt.logText;
    EXPECT_FALSE(contains(attempt.logText, STORE_USED_LOG)) << attempt.logText;
}

// Off with 0 and a named CA file: the CA file alone is used and the connection succeeds.
TEST(UseSystemTrustStoreConnect, an_explicit_off_still_uses_a_named_ca_file)
{
    rsfake::FakeEndpoint endpoint("matching");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "127.0.0.1",
                                                endpoint, ";SSLMode=verify-ca;UseSystemTrustStore=0");

    EXPECT_TRUE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.logText, "use_system_trust_store=off")) << attempt.logText;
    EXPECT_FALSE(contains(attempt.logText, STORE_USED_LOG)) << attempt.logText;
}

// A typo is off and logged, without the value.
TEST(UseSystemTrustStoreConnect, a_typo_is_off_and_logged)
{
    rsfake::FakeEndpoint endpoint("untrusted");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "127.0.0.1",
                                                endpoint, ";SSLMode=verify-ca;UseSystemTrustStore=bogusvalue",
                                                rsfake::ENTRY_POINT_NATIVE, /*supplyCaFile=*/false);

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.logText, "the use_system_trust_store setting is not a recognised value"))
        << attempt.logText;
    EXPECT_FALSE(contains(attempt.logText, "use_system_trust_store=\"bogusvalue\""))
        << "the warning must not repeat the raw value";
    EXPECT_FALSE(contains(attempt.logText, STORE_USED_LOG)) << attempt.logText;
}
