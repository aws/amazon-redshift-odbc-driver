/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * allow_self_signed_server_cert_test.cpp
 *
 * AllowSelfSignedServerCert: value parsing, and connections against a fake endpoint
 * that serves a self-signed certificate.
 */

// Include first: it pulls in winsock2.h, which must precede windows.h on Windows.
#include "fake_redshift_endpoint.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#ifdef _WIN32
#include <shlobj.h>
#else
#include <pwd.h>
#include <unistd.h>
#endif

#include <rsodbc.h>

#include "pq_tls_policy.h"

namespace {

bool contains(const std::string &text, const char *needle)
{
    return text.find(needle) != std::string::npos;
}

const char *const ACCEPTING_LOG = "accepting a self-signed server certificate";
const char *const REFUSING_LOG = "allow_self_signed_cert=on: not accepting the server certificate";

// The log line that contains needle, or "" when there is none.
std::string lineWith(const std::string &text, const char *needle)
{
    const size_t at = text.find(needle);
    if (at == std::string::npos)
        return "";
    const size_t start = text.rfind('\n', at);
    const size_t end = text.find('\n', at);
    return text.substr(start == std::string::npos ? 0 : start + 1,
                       end == std::string::npos ? std::string::npos : end - start - 1);
}

// The OpenSSL error text in "accepting a self-signed server certificate (<text>)", or "".
std::string waivedError(const std::string &text)
{
    const std::string line = lineWith(text, ACCEPTING_LOG);
    const size_t open = line.find('(', line.find(ACCEPTING_LOG));
    const size_t close = line.find(')', open);
    if (open == std::string::npos || close == std::string::npos)
        return "";
    return line.substr(open + 1, close - open - 1);
}

// The AWS-LC error text for error 18, the only error the option waives.
const char *const ERROR_18 = "self signed certificate";

int countOf(const std::string &text, const char *needle)
{
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
        ++n;
    return n;
}

// The default CA file libpq loads when the connection names none, or "" if there is no home.
// Same lookup as pqGetHomeDirectory() plus ROOT_CERT_FILE.
std::string defaultRootCertPath()
{
#ifdef _WIN32
    char appdata[MAX_PATH] = {0};
    return SHGetFolderPathA(NULL, CSIDL_APPDATA, NULL, 0, appdata) == S_OK
               ? std::string(appdata) + "/redshift/root.crt"
               : std::string();
#else
    struct passwd *pw = getpwuid(geteuid());
    return (pw != NULL && pw->pw_dir != NULL) ? std::string(pw->pw_dir) + "/.redshift/root.crt"
                                              : std::string();
#endif
}

// A host with a default CA file validates every mode, so cases that need "no CA file" skip there.
#define SKIP_WHEN_THE_HOST_HAS_A_DEFAULT_CA_FILE()                                       \
    do {                                                                                 \
        const std::string path = defaultRootCertPath();                                  \
        if (!path.empty() && std::ifstream(path.c_str()).good()) {                       \
            GTEST_SKIP() << "this host has a default CA file, so the mode validates: " << path; \
        }                                                                                \
    } while (0)

// AllowSelfSignedServerCert takes effect on Windows only; elsewhere it is logged and ignored.
#ifdef _WIN32
const bool OPTION_TAKES_EFFECT = true;
#else
const bool OPTION_TAKES_EFFECT = false;
#endif
const char *const NOT_USED_LOG = "allow_self_signed_cert is not used on this platform";

// An untrusted self-signed certificate with the option on: accepted on Windows, refused elsewhere.
void expectAcceptedOnWindowsOnly(const rsfake::Attempt &attempt, rsfake::FakeEndpoint &endpoint,
                                 const std::string &label)
{
    if (OPTION_TAKES_EFFECT)
    {
        EXPECT_TRUE(SQL_SUCCEEDED(attempt.rc)) << label << ": " << attempt.diagnostics;
        EXPECT_TRUE(endpoint.passwordReceived()) << label;
    }
    else
    {
        EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << label << ": " << attempt.diagnostics;
        EXPECT_TRUE(contains(attempt.diagnostics, rsfake::CHAIN_REJECTED_ERROR)) << attempt.diagnostics;
        EXPECT_FALSE(endpoint.passwordReceived()) << label;
        EXPECT_TRUE(contains(attempt.logText, NOT_USED_LOG)) << attempt.logText;
        EXPECT_FALSE(contains(attempt.logText, ACCEPTING_LOG)) << attempt.logText;
    }
}

// A self-signed server certificate, no CaFile. The host name matches the fake certificate.
rsfake::Attempt connectUntrusted(const rsfake::FakeEndpoint &endpoint, const std::string &extra)
{
    return rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "localhost", endpoint, extra,
                             rsfake::ENTRY_POINT_NATIVE, /*supplyCaFile=*/false);
}

// Sets an environment variable while it lives, then restores the old value.
class ScopedEnv
{
public:
    ScopedEnv(const char *name, const std::string &value) : m_name(name)
    {
        const char *old = getenv(name);
        m_hadOld = old != NULL;
        if (m_hadOld)
            m_old = old;
        set(value.c_str());
    }
    ~ScopedEnv()
    {
        if (m_hadOld)
            set(m_old.c_str());
        else
            unset();
    }
    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;

private:
    void set(const char *value)
    {
#ifdef _WIN32
        _putenv_s(m_name, value);
#else
        setenv(m_name, value, 1);
#endif
    }
    void unset()
    {
#ifdef _WIN32
        _putenv_s(m_name, "");
#else
        unsetenv(m_name);
#endif
    }

    const char *m_name;
    bool m_hadOld;
    std::string m_old;
};

// Removes a file when it goes out of scope.
struct ScopedFile
{
    explicit ScopedFile(const std::string &p) : path(p) {}
    ~ScopedFile() { remove(path.c_str()); }
    std::string path;
};

} // namespace

TEST(AllowSelfSignedParse, null_and_empty_are_off)
{
    EXPECT_EQ(PQ_SELF_SIGNED_OFF, pq_parse_allow_self_signed(nullptr));
    EXPECT_EQ(PQ_SELF_SIGNED_OFF, pq_parse_allow_self_signed(""));
}

TEST(AllowSelfSignedParse, on_values_in_any_casing_are_on)
{
    for (const char *v : {"1", "true", "TRUE", "True", "tRuE", "on", "ON", "On"})
        EXPECT_EQ(PQ_SELF_SIGNED_ON, pq_parse_allow_self_signed(v)) << v;
}

TEST(AllowSelfSignedParse, off_values_in_any_casing_are_off)
{
    for (const char *v : {"0", "false", "FALSE", "False", "off", "OFF", "Off"})
        EXPECT_EQ(PQ_SELF_SIGNED_OFF, pq_parse_allow_self_signed(v)) << v;
}

TEST(AllowSelfSignedParse, anything_else_is_unrecognised_and_not_allowed)
{
    for (const char *v : {"yes", "no", "2", "-1", " 1", "1 ", "tru", "truee", "onn", "o", "\xC3\xA9"})
    {
        EXPECT_EQ(PQ_SELF_SIGNED_UNRECOGNISED, pq_parse_allow_self_signed(v)) << v;
        EXPECT_EQ(0, pq_should_allow_self_signed(v)) << v;
    }
}

// Default: an untrusted self-signed certificate is rejected and no password is sent.
TEST(AllowSelfSignedConnect, an_untrusted_self_signed_certificate_is_rejected_by_default)
{
    rsfake::FakeEndpoint endpoint("selfsigned");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.diagnostics, rsfake::CHAIN_REJECTED_ERROR)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
    EXPECT_FALSE(contains(attempt.logText, ACCEPTING_LOG)) << attempt.logText;
}

TEST(AllowSelfSignedConnect, an_explicit_off_value_rejects_it_too)
{
    rsfake::FakeEndpoint endpoint("selfsigned");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca;AllowSelfSignedServerCert=0");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
}

// Option on: on Windows connected, warning logged once, password sent. Elsewhere refused.
TEST(AllowSelfSignedConnect, an_untrusted_self_signed_certificate_is_accepted_when_on_windows)
{
    for (const char *on : {"1", "true", "ON"})
    {
        rsfake::FakeEndpoint endpoint("selfsigned");
        ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

        rsfake::Attempt attempt = connectUntrusted(
            endpoint, std::string(";SSLMode=verify-ca;AllowSelfSignedServerCert=") + on);

        expectAcceptedOnWindowsOnly(attempt, endpoint, on);
        if (OPTION_TAKES_EFFECT)
        {
            EXPECT_EQ(1, countOf(attempt.logText, ACCEPTING_LOG)) << attempt.logText;
            // A CA:FALSE self-signed leaf is waived as error 18.
            EXPECT_EQ(std::string(ERROR_18), waivedError(attempt.logText)) << attempt.logText;
        }
    }
}

// A reused connection handle does not keep the option from its previous connection.
TEST(AllowSelfSignedConnect, the_option_does_not_survive_hdbc_reuse)
{
    // Step 1: one connection handle for both connections.
    SQLHENV env = SQL_NULL_HENV;
    SQLHDBC dbc = SQL_NULL_HDBC;
    ASSERT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env));
    SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)SQL_OV_ODBC3, 0);
    ASSERT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc));

    // Step 2: the first connection turns the option on.
    rsfake::FakeEndpoint first("selfsigned");
    ASSERT_TRUE(first.started()) << first.startupOutput();
    rsfake::Attempt on = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "localhost", first,
                                           ";SSLMode=verify-ca;AllowSelfSignedServerCert=1",
                                           rsfake::ENTRY_POINT_NATIVE, /*supplyCaFile=*/false, dbc);
    expectAcceptedOnWindowsOnly(on, first, "first connection");

    // Step 3: the second connection on the same handle leaves it out, so it is off.
    rsfake::FakeEndpoint second("selfsigned");
    ASSERT_TRUE(second.started()) << second.startupOutput();
    rsfake::Attempt off = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "localhost", second,
                                            ";SSLMode=verify-ca",
                                            rsfake::ENTRY_POINT_NATIVE, /*supplyCaFile=*/false, dbc);
    EXPECT_FALSE(SQL_SUCCEEDED(off.rc)) << off.diagnostics;
    EXPECT_FALSE(second.passwordReceived());
    EXPECT_FALSE(contains(off.logText, ACCEPTING_LOG)) << off.logText;

    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
}

// libpq fills unset options from a service file, so the driver always passes the keyword
// (empty when unset). A service file that turns the option on must have no effect.
TEST(AllowSelfSignedConnect, a_service_file_cannot_turn_the_option_on)
{
    ScopedFile serviceFile(rsfake::uniquePath("rsodbc_service_") + ".conf");
    {
        std::ofstream out(serviceFile.path.c_str());
        out << "[rsfake]\nallow_self_signed_cert=1\n";
        ASSERT_TRUE(out.good());
    }
    ScopedEnv file("PGSERVICEFILE", serviceFile.path);
    ScopedEnv service("PGSERVICE", "rsfake");
    rsfake::FakeEndpoint endpoint("selfsigned");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
    EXPECT_FALSE(contains(attempt.logText, ACCEPTING_LOG)) << attempt.logText;
}

// A typo must not weaken checking.
TEST(AllowSelfSignedConnect, a_typo_is_off_and_logged)
{
    rsfake::FakeEndpoint endpoint("selfsigned");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca;AllowSelfSignedServerCert=bogusvalue");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    const std::string warning = lineWith(attempt.logText, "the allow_self_signed_cert setting is not a recognised value");
    EXPECT_FALSE(warning.empty()) << attempt.logText;
    EXPECT_FALSE(contains(warning, "bogusvalue")) << "the warning must not repeat the raw value: " << warning;
    EXPECT_FALSE(endpoint.passwordReceived());
}

// Only a self-signed leaf is accepted. A leaf signed by an unknown CA is still rejected.
TEST(AllowSelfSignedConnect, a_certificate_from_an_unknown_ca_is_rejected_even_when_on)
{
    rsfake::FakeEndpoint endpoint("untrusted");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca;AllowSelfSignedServerCert=1");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.diagnostics, rsfake::CHAIN_REJECTED_ERROR)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
}

// A leaf sent with its own self-signed CA (error 19, at depth 1) is refused even when on.
TEST(AllowSelfSignedConnect, a_leaf_with_its_own_private_ca_is_rejected_even_when_on)
{
    rsfake::FakeEndpoint endpoint("untrusted_with_ca");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca;AllowSelfSignedServerCert=1");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.diagnostics, rsfake::CHAIN_REJECTED_ERROR)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
    EXPECT_FALSE(contains(attempt.logText, ACCEPTING_LOG)) << attempt.logText;
}

// The option relaxes the chain check only. verify-full still checks the host name.
TEST(AllowSelfSignedConnect, verify_full_still_rejects_a_wrong_name_when_on)
{
    rsfake::FakeEndpoint endpoint("selfsigned_mismatched");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-full;AllowSelfSignedServerCert=1");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    // Off Windows the option is ignored, so the chain is refused before the name is checked.
    EXPECT_TRUE(contains(attempt.diagnostics,
                         OPTION_TAKES_EFFECT ? "does not match host name" : rsfake::CHAIN_REJECTED_ERROR))
        << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
}

TEST(AllowSelfSignedConnect, verify_full_accepts_a_matching_name_when_on_windows)
{
    rsfake::FakeEndpoint endpoint("selfsigned");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-full;AllowSelfSignedServerCert=1");

    expectAcceptedOnWindowsOnly(attempt, endpoint, "verify-full");
}

// A self-signed certificate the caller pins as the CA file connects with no option set.
TEST(AllowSelfSignedConnect, a_pinned_self_signed_certificate_connects_without_the_option)
{
    rsfake::FakeEndpoint endpoint("selfsigned");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "localhost", endpoint,
                                                ";SSLMode=verify-ca");

    EXPECT_TRUE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_FALSE(contains(attempt.logText, ACCEPTING_LOG)) << attempt.logText;
}

// require does not validate the chain here, so the option has nothing to relax.
TEST(AllowSelfSignedConnect, require_without_a_ca_file_does_not_need_the_option)
{
    rsfake::FakeEndpoint endpoint("selfsigned");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    SKIP_WHEN_THE_HOST_HAS_A_DEFAULT_CA_FILE();
    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=require");

    EXPECT_TRUE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_FALSE(contains(attempt.logText, ACCEPTING_LOG)) << attempt.logText;
}

// The core risk: an attacker's own certificate with the expected host name connects
// under verify-full only when the option is on, and only on Windows.
TEST(AllowSelfSignedRisk, an_attacker_certificate_with_the_right_hostname_connects_only_with_the_option)
{
    {
        rsfake::FakeEndpoint attacker("selfsigned");
        ASSERT_TRUE(attacker.started()) << attacker.startupOutput();

        rsfake::Attempt attempt = connectUntrusted(attacker, ";SSLMode=verify-full");

        EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
        EXPECT_FALSE(attacker.passwordReceived()) << "the password must not reach the attacker";
    }
    {
        rsfake::FakeEndpoint attacker("selfsigned");
        ASSERT_TRUE(attacker.started()) << attacker.startupOutput();

        rsfake::Attempt attempt = connectUntrusted(attacker, ";SSLMode=verify-full;AllowSelfSignedServerCert=1");

        expectAcceptedOnWindowsOnly(attempt, attacker, "attacker with the option on");
    }
}

// Both kinds of self-signed leaf are accepted on Windows, CA:FALSE and CA:TRUE. AWS-LC reports error 18 for both.
TEST(AllowSelfSignedConnect, a_ca_shaped_self_signed_certificate_is_rejected_by_default_and_accepted_when_on_windows)
{
    {
        rsfake::FakeEndpoint endpoint("selfsigned_ca");
        ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
        rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca");
        EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
        EXPECT_FALSE(endpoint.passwordReceived());
    }
    {
        rsfake::FakeEndpoint endpoint("selfsigned_ca");
        ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
        rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca;AllowSelfSignedServerCert=1");
        expectAcceptedOnWindowsOnly(attempt, endpoint, "CA:TRUE");
        if (OPTION_TAKES_EFFECT)
        {
            // A CA:TRUE self-signed leaf is waived as error 18.
            EXPECT_EQ(std::string(ERROR_18), waivedError(attempt.logText)) << attempt.logText;
        }
    }
}

// The option does not accept a certificate that is invalid in any other way.
TEST(AllowSelfSignedLimits, an_expired_self_signed_certificate_is_rejected_even_when_on)
{
    rsfake::FakeEndpoint endpoint("selfsigned_expired");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca;AllowSelfSignedServerCert=1");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.diagnostics, rsfake::CHAIN_REJECTED_ERROR)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
}

// A self-signed leaf whose keyUsage lacks keyCertSign cannot sign itself, so AWS-LC reports
// error 20 (unable to get local issuer), not 18, and the option does not accept it.
TEST(AllowSelfSignedLimits, a_self_signed_leaf_without_keyCertSign_is_rejected_even_when_on)
{
    rsfake::FakeEndpoint endpoint("selfsigned_nocertsign");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca;AllowSelfSignedServerCert=1");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(contains(attempt.diagnostics, rsfake::CHAIN_REJECTED_ERROR)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
    EXPECT_FALSE(contains(attempt.logText, ACCEPTING_LOG)) << attempt.logText;
    if (OPTION_TAKES_EFFECT)
    {
        // The refusal is logged with the error the option does not waive.
        const std::string line = lineWith(attempt.logText, REFUSING_LOG);
        EXPECT_TRUE(contains(line, "unable to get local issuer certificate")) << attempt.logText;
    }
}

TEST(AllowSelfSignedLimits, a_self_signed_certificate_with_a_corrupted_signature_is_rejected_even_when_on)
{
    rsfake::FakeEndpoint endpoint("selfsigned_badsig");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca;AllowSelfSignedServerCert=1");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
}

TEST(AllowSelfSignedLimits, a_malformed_tls_handshake_is_rejected_even_when_on)
{
    rsfake::FakeEndpoint endpoint("selfsigned", /*acceptPlaintextAfterTlsRejection=*/true,
                                  /*declineTls=*/false, /*sendInvalidTlsData=*/true);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();

    rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=verify-ca;AllowSelfSignedServerCert=1");

    EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_FALSE(endpoint.passwordReceived());
    EXPECT_FALSE(endpoint.plaintextPasswordReceived());
}

// SSL modes and the option. With a named CA file the chain is validated, so the option
// decides. With no CA file nothing is validated and the option changes nothing.
class AllowSelfSignedModes : public ::testing::TestWithParam<const char *>
{
};

TEST_P(AllowSelfSignedModes, a_named_ca_file_makes_the_mode_validate_so_the_option_decides)
{
    const std::string mode = GetParam();
    rsfake::UnrelatedCa unrelated;
    ASSERT_TRUE(unrelated.ok());
    const std::string caClause = ";CaFile=" + rsfake::connStrValue(unrelated.path());
    {
        rsfake::FakeEndpoint endpoint("selfsigned");
        ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
        rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=" + mode + caClause);
        EXPECT_FALSE(SQL_SUCCEEDED(attempt.rc)) << mode << ": " << attempt.diagnostics;
        EXPECT_FALSE(endpoint.passwordReceived()) << mode;
    }
    {
        rsfake::FakeEndpoint endpoint("selfsigned");
        ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
        rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=" + mode + caClause +
                                                                 ";AllowSelfSignedServerCert=1");
        expectAcceptedOnWindowsOnly(attempt, endpoint, mode);
    }
}

TEST_P(AllowSelfSignedModes, with_no_ca_file_the_mode_does_not_validate_and_the_option_changes_nothing)
{
    const std::string mode = GetParam();
    for (const char *extra : {"", ";AllowSelfSignedServerCert=1"})
    {
        rsfake::FakeEndpoint endpoint("selfsigned");
        ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
        SKIP_WHEN_THE_HOST_HAS_A_DEFAULT_CA_FILE();
        rsfake::Attempt attempt = connectUntrusted(endpoint, ";SSLMode=" + mode + extra);
        EXPECT_TRUE(SQL_SUCCEEDED(attempt.rc)) << mode << extra << ": " << attempt.diagnostics;
    }
}

INSTANTIATE_TEST_SUITE_P(Modes, AllowSelfSignedModes, ::testing::Values("allow", "prefer", "require"),
                         [](const ::testing::TestParamInfo<const char *> &info) {
                             return std::string(info.param);
                         });
