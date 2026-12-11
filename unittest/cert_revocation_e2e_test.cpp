/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * cert_revocation_e2e_test.cpp
 *
 * End-to-end tests for CheckCertRevocation (RedshiftDP-128063).
 *
 * Windows: a private CA chain whose certificates have CRL distribution points on a
 * loopback HTTP server in this process. Windows fetches the CRLs itself. No cluster,
 * no outbound network, and no change to any Windows certificate store.
 *
 * Failing cases assert on the exact error text, not just SQL_ERROR.
 * Checks against a real cluster are in ODBCAPITests/src/TestCertOptions.cpp.
 */

// Include first: it pulls in winsock2.h, which must precede windows.h on Windows.
#include "fake_redshift_endpoint.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include "pq_cert_revocation.h"
}
#ifdef WIN32
#include "pq_cert_revocation_win.h"
#endif

namespace
{

// Error and log texts the tests assert on.
const char *const REVOKED_TEXT = "server certificate chain contains a revoked certificate";
const char *const UNDETERMINED_TEXT =
    "could not determine the revocation status of the server certificate chain";
const char *const OUTBOUND_TEXT =
    "Revocation checking requires outbound access to the CRL or OCSP endpoint";
const char *const NO_ENDPOINT_TEXT = "The certificate names no CRL or OCSP endpoint.";
const char *const ON_LOG =
    "check_cert_revocation=on; the certificate chain will be checked for revocation. "
    "This requires outbound access to the CRL or OCSP endpoints named in the certificates.";
const char *const OFF_LOG = "check_cert_revocation=off";
const char *const NOT_ENFORCED_LOG = "check_cert_revocation is not enforced on this platform";
const char *const GOOD_LOG = "no certificate in the server chain is revoked";
const char *const NOTHING_LOG = "nothing to check, the verified chain is only its trust anchor";
const char *const NO_TLS_LOG =
    "check_cert_revocation=on is ignored: this connection does not use TLS";
const char *const UNVERIFIED_LOG =
    "check_cert_revocation=on is ignored: the server certificate was not verified (SSLMode require)";

/** @brief A tag that is unique per process, second and call. Used in subjects and CRL URLs. */
std::string uniqueTag()
{
    static int next = 0;
    return std::to_string((long)RS_GETPID()) + "_" + std::to_string((long)time(NULL)) + "_" +
           std::to_string(next++);
}

bool contains(const std::string &haystack, const std::string &needle)
{
    return haystack.find(needle) != std::string::npos;
}

int countOf(const std::string &haystack, const std::string &needle)
{
    int n = 0;
    for (size_t at = haystack.find(needle); at != std::string::npos;
         at = haystack.find(needle, at + needle.size()))
    {
        n++;
    }
    return n;
}

int connectReturns(const std::string &log)
{
    return countOf(log, "SQLDriverConnect() return SQL_") +
           countOf(log, "SQLDriverConnectW() return SQL_");
}

/*
 * One ODBC environment + connection handle with a TRACE log directory, so a
 * test can connect more than once on the same HDBC.
 */
class Session
{
public:
    explicit Session(int loginTimeoutSeconds = 0)
    {
        m_logDir = rsfake::uniquePath("rsodbc_rev_log_");
        if (RS_MKDIR(m_logDir.c_str()) != 0)
        {
            m_logDir.clear();
        }
        if (SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &m_env) != SQL_SUCCESS)
        {
            return;
        }
        SQLSetEnvAttr(m_env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)SQL_OV_ODBC3, 0);
        if (SQLAllocHandle(SQL_HANDLE_DBC, m_env, &m_dbc) != SQL_SUCCESS)
        {
            return;
        }
        if (loginTimeoutSeconds > 0)
        {
            SQLSetConnectAttr(m_dbc, SQL_ATTR_LOGIN_TIMEOUT,
                              (SQLPOINTER)(intptr_t)loginTimeoutSeconds, 0);
        }
    }

    ~Session()
    {
        if (m_dbc != SQL_NULL_HDBC)
        {
            SQLDisconnect(m_dbc);
            SQLFreeHandle(SQL_HANDLE_DBC, m_dbc);
        }
        if (m_env != SQL_NULL_HENV)
        {
            SQLFreeHandle(SQL_HANDLE_ENV, m_env);
        }
        if (!m_logDir.empty())
        {
            shutdownLogging();
            rsfake::removeDriverLog(m_logDir);
        }
    }

    bool ready() const { return m_dbc != SQL_NULL_HDBC && !m_logDir.empty(); }

    /**
     * @brief Connects with connStr plus TRACE logging; disconnects afterwards.
     * @return The SQLDriverConnect return code; diagnostics() and seconds() describe it.
     */
    SQLRETURN connect(const std::string &connStr)
    {
        const std::string full = connStr + ";LogLevel=6;LogPath=" + rsfake::connStrValue(m_logDir);
        SQLSMALLINT outLen = 0;
        SQLRETURN rc;
        const auto start = std::chrono::steady_clock::now();
        if (rsfake::ansiEntryPointIsRemapped())
        {
            // iODBC maps SQLDriverConnect to the wide call: pass wide strings and a
            // character count, as rsfake::connectTo does.
            std::vector<SQLWCHAR> wide(full.size() + 1, 0);
            for (size_t i = 0; i < full.size(); i++)
            {
                wide[i] = (SQLWCHAR)(unsigned char)full[i];
            }
            std::vector<SQLWCHAR> wideOut(1024, 0);
            rc = SQLDriverConnectW(m_dbc, NULL, wide.data(), SQL_NTS, wideOut.data(),
                                   (SQLSMALLINT)wideOut.size(), &outLen, SQL_DRIVER_NOPROMPT);
        }
        else
        {
            SQLCHAR out[1024] = {0};
            rc = SQLDriverConnect(m_dbc, NULL, (SQLCHAR *)full.c_str(), SQL_NTS, out,
                                  sizeof(out), &outLen, SQL_DRIVER_NOPROMPT);
        }
        m_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
                        .count();
        m_diagnostics.clear();
        SQLCHAR state[6];
        SQLCHAR message[SQL_MAX_MESSAGE_LENGTH];
        SQLINTEGER native = 0;
        SQLSMALLINT length = 0;
        for (SQLSMALLINT rec = 1; SQLGetDiagRec(SQL_HANDLE_DBC, m_dbc, rec, state, &native,
                                                message, sizeof(message), &length) == SQL_SUCCESS;
             rec++)
        {
            m_diagnostics += std::string((char *)state) + ": " + (char *)message + "\n";
        }
        m_connects++;
        SQLDisconnect(m_dbc);
        return rc;
    }

    const std::string &diagnostics() const { return m_diagnostics; }
    double seconds() const { return m_seconds; }

    /** @brief The log, once every connect so far has logged its return (10 s cap). */
    std::string log() const
    {
        const time_t deadline = time(NULL) + 10;
        std::string text = rsfake::readDriverLog(m_logDir);
        while (connectReturns(text) < m_connects && time(NULL) < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            text = rsfake::readDriverLog(m_logDir);
        }
        return text;
    }

private:
    SQLHENV m_env = SQL_NULL_HENV;
    SQLHDBC m_dbc = SQL_NULL_HDBC;
    std::string m_logDir;
    std::string m_diagnostics;
    double m_seconds = 0;
    int m_connects = 0;
};

/** @brief Connection string for a fake endpoint that trusts its anchor. */
std::string fakeConnStr(const rsfake::FakeEndpoint &endpoint, const std::string &extra)
{
    return std::string(rsfake::DIRECT_DRIVER_CLAUSE) + "Server=" + rsfake::GOOD_NAME +
           ";Port=" + std::to_string(endpoint.port()) + ";Database=dev;UID=victim;PWD=" +
           rsfake::PROBE_PASSWORD + ";CaFile=" + rsfake::connStrValue(endpoint.caFile()) +
           extra;
}

/*
 * Minimal private PKI: root -> intermediate -> leaves, each non-root
 * certificate carrying a CRL distribution point.
 */

long nextSerial()
{
    // Fresh per run so a cached CRL from an earlier run can never match.
    static long counter = 0;
    return ((long)(time(NULL) & 0x7fff) << 16) ^ ((long)RS_GETPID() << 4) ^ ++counter;
}

X509 *mintCert(EVP_PKEY *key, const std::string &commonName, X509 *issuer,
               EVP_PKEY *issuerKey, bool isCa, const std::string &crlUrl)
{
    X509 *cert = X509_new();
    if (cert == NULL)
    {
        return NULL;
    }
    X509_NAME *subject = X509_get_subject_name(cert);
    bool ok = X509_set_version(cert, 2) == 1 &&
              ASN1_INTEGER_set(X509_get_serialNumber(cert), nextSerial()) == 1 &&
              X509_gmtime_adj(X509_getm_notBefore(cert), -3600) != NULL &&
              X509_gmtime_adj(X509_getm_notAfter(cert), 2 * 24 * 3600) != NULL &&
              X509_set_pubkey(cert, key) == 1 &&
              X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                                         (const unsigned char *)commonName.c_str(), -1, -1,
                                         0) == 1 &&
              X509_set_issuer_name(cert, issuer != NULL ? X509_get_subject_name(issuer)
                                                        : subject) == 1;
    X509V3_CTX ctx;
    X509V3_set_ctx(&ctx, issuer != NULL ? issuer : cert, cert, NULL, NULL, 0);
    ok = ok && rsfake::addExtension(cert, &ctx, NID_subject_key_identifier, "hash") &&
         rsfake::addExtension(cert, &ctx, NID_authority_key_identifier, "keyid:always");
    if (isCa)
    {
        ok = ok && rsfake::addExtension(cert, &ctx, NID_basic_constraints, "critical,CA:TRUE") &&
             rsfake::addExtension(cert, &ctx, NID_key_usage, "critical,keyCertSign,cRLSign");
    }
    else
    {
        const std::string san = std::string("DNS:") + rsfake::GOOD_NAME + ",IP:127.0.0.1";
        ok = ok && rsfake::addExtension(cert, &ctx, NID_basic_constraints, "CA:FALSE") &&
             rsfake::addExtension(cert, &ctx, NID_key_usage,
                                  "critical,digitalSignature,keyEncipherment") &&
             rsfake::addExtension(cert, &ctx, NID_ext_key_usage, "serverAuth") &&
             rsfake::addExtension(cert, &ctx, NID_subject_alt_name, san.c_str());
    }
    if (!crlUrl.empty())
    {
        const std::string cdp = "URI:" + crlUrl;
        ok = ok && rsfake::addExtension(cert, &ctx, NID_crl_distribution_points, cdp.c_str());
    }
    if (!ok || X509_sign(cert, issuerKey != NULL ? issuerKey : key, EVP_sha256()) <= 0)
    {
        X509_free(cert);
        return NULL;
    }
    return cert;
}

/** @brief A DER CRL from issuer listing revoked; empty on failure. */
std::string mintCrl(X509 *issuer, EVP_PKEY *issuerKey, const std::vector<X509 *> &revoked)
{
    std::string der;
    X509_CRL *crl = X509_CRL_new();
    ASN1_TIME *last = ASN1_TIME_new();
    ASN1_TIME *next = ASN1_TIME_new();
    bool ok = crl != NULL && last != NULL && next != NULL &&
              X509_gmtime_adj(last, -3600) != NULL &&
              X509_gmtime_adj(next, 24 * 3600) != NULL && X509_CRL_set_version(crl, 1) == 1 &&
              X509_CRL_set_issuer_name(crl, X509_get_subject_name(issuer)) == 1 &&
              X509_CRL_set1_lastUpdate(crl, last) == 1 &&
              X509_CRL_set1_nextUpdate(crl, next) == 1;
    for (X509 *cert : revoked)
    {
        X509_REVOKED *entry = X509_REVOKED_new();
        ok = ok && entry != NULL &&
             X509_REVOKED_set_serialNumber(entry, X509_get_serialNumber(cert)) == 1 &&
             X509_REVOKED_set_revocationDate(entry, last) == 1 &&
             X509_CRL_add0_revoked(crl, entry) == 1;
        if (!ok && entry != NULL)
        {
            X509_REVOKED_free(entry);
        }
    }
    ok = ok && X509_CRL_sort(crl) == 1 && X509_CRL_sign(crl, issuerKey, EVP_sha256()) > 0;
    if (ok)
    {
        uint8_t *buf = NULL;
        int len = i2d_X509_CRL(crl, &buf);
        if (len > 0)
        {
            der.assign((const char *)buf, (size_t)len);
        }
        OPENSSL_free(buf);
    }
    ASN1_TIME_free(next);
    ASN1_TIME_free(last);
    X509_CRL_free(crl);
    return der;
}

/*
 * Loopback HTTP/1.0 server for CRLs. SERVE answers GETs from published bodies;
 * BLACKHOLE accepts and never answers. A refused endpoint needs no server: use
 * refusedPort().
 */
class CrlServer
{
public:
    enum Mode { SERVE, BLACKHOLE };

    CrlServer(const char *ip, Mode mode) : m_ip(ip), m_mode(mode)
    {
#ifdef WIN32
        if (!rsfake::winsockReady())
        {
            return;
        }
#endif
        m_listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_listener == RS_NO_SOCKET)
        {
            return;
        }
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        inet_pton(AF_INET, ip, &addr.sin_addr);
        socklen_t length = sizeof(addr);
        if (bind(m_listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
            listen(m_listener, 8) != 0 ||
            getsockname(m_listener, (struct sockaddr *)&addr, &length) != 0)
        {
            RS_CLOSE_SOCKET(m_listener);
            m_listener = RS_NO_SOCKET;
            return;
        }
        m_port = ntohs(addr.sin_port);
        m_thread = std::thread([this]() { run(); });
    }

    ~CrlServer()
    {
        m_stop = true;
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        for (RS_SOCKET s : m_held)
        {
            RS_CLOSE_SOCKET(s);
        }
        if (m_listener != RS_NO_SOCKET)
        {
            RS_CLOSE_SOCKET(m_listener);
        }
    }

    bool started() const { return m_thread.joinable(); }
    std::string url(const std::string &path) const
    {
        return "http://" + m_ip + ":" + std::to_string(m_port) + path;
    }
    void publish(const std::string &path, const std::string &body)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_bodies[path] = body;
    }
    int requests() const { return m_requests.load(); }

    /** @brief A port on ip that nothing listens on. */
    static int refusedPort(const char *ip)
    {
#ifdef WIN32
        if (!rsfake::winsockReady())
        {
            return 0;
        }
#endif
        RS_SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        inet_pton(AF_INET, ip, &addr.sin_addr);
        socklen_t length = sizeof(addr);
        int port = 0;
        if (s != RS_NO_SOCKET && bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
            getsockname(s, (struct sockaddr *)&addr, &length) == 0)
            port = ntohs(addr.sin_port);
        if (s != RS_NO_SOCKET)
        {
            RS_CLOSE_SOCKET(s);
        }
        return port;
    }

private:
    void run()
    {
        while (!m_stop)
        {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(m_listener, &readable);
            struct timeval tick = {0, 100 * 1000};
            if (select((int)m_listener + 1, &readable, NULL, NULL, &tick) <= 0)
            {
                continue;
            }
            RS_SOCKET client = accept(m_listener, NULL, NULL);
            if (client == RS_NO_SOCKET)
            {
                continue;
            }
            m_requests++;
            if (m_mode == BLACKHOLE)
            {
                m_held.push_back(client);
                continue;
            }
            serve(client);
            RS_CLOSE_SOCKET(client);
        }
    }

    void serve(RS_SOCKET client)
    {
        rsfake::setReceiveTimeout(client, 5);
        std::string request;
        char buf[1024];
        while (request.find("\r\n\r\n") == std::string::npos && request.size() < 16384)
        {
            int got = recv(client, buf, sizeof(buf), 0);
            if (got <= 0)
            {
                break;
            }
            request.append(buf, (size_t)got);
        }
        std::string path;
        if (request.compare(0, 4, "GET ") == 0)
        {
            size_t end = request.find(' ', 4);
            if (end != std::string::npos)
            {
                path = request.substr(4, end - 4);
            }
        }
        std::string body;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_bodies.find(path);
            if (it != m_bodies.end())
            {
                body = it->second;
                found = true;
            }
        }
        std::string response =
            found ? "HTTP/1.0 200 OK\r\nContent-Type: application/pkix-crl\r\nContent-Length: " +
                        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body
                  : std::string("HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n"
                                "Connection: close\r\n\r\n");
        send(client, response.data(), (int)response.size(), 0);
    }

    std::string m_ip;
    Mode m_mode;
    RS_SOCKET m_listener = RS_NO_SOCKET;
    int m_port = 0;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    std::atomic<int> m_requests{0};
    std::mutex m_mutex;
    std::map<std::string, std::string> m_bodies;
    std::vector<RS_SOCKET> m_held; // touched only by the server thread, then the destructor
};

/** @brief root -> intermediate -> {valid, revoked} leaves, with CRLs. */
struct Pki
{
    EVP_PKEY *rootKey = NULL, *intKey = NULL, *validKey = NULL, *revokedKey = NULL;
    X509 *root = NULL, *intermediate = NULL, *valid = NULL, *revoked = NULL;
    std::string rootCrl, intCrl;

    /**
     * @param rootCrlUrl CDP for the intermediate (the root's CRL).
     * @param intCrlUrl CDP for the leaves (the intermediate's CRL).
     * @param revokeIntermediate List the intermediate in the root's CRL.
     */
    bool build(const std::string &rootCrlUrl, const std::string &intCrlUrl,
               bool revokeIntermediate)
    {
        const std::string tag = uniqueTag();
        rootKey = rsfake::newKey();
        intKey = rsfake::newKey();
        validKey = rsfake::newKey();
        revokedKey = rsfake::newKey();
        if (!rootKey || !intKey || !validKey || !revokedKey)
        {
            return false;
        }
        // Unique subjects: libpq keeps every CA in one process-global store.
        root = mintCert(rootKey, "Revocation Test Root " + tag, NULL, NULL, true, "");
        intermediate = root ? mintCert(intKey, "Revocation Test Intermediate " + tag, root,
                                       rootKey, true, rootCrlUrl)
                            : NULL;
        valid = intermediate ? mintCert(validKey, rsfake::GOOD_NAME, intermediate, intKey,
                                        false, intCrlUrl)
                             : NULL;
        revoked = intermediate ? mintCert(revokedKey, rsfake::GOOD_NAME, intermediate, intKey,
                                          false, intCrlUrl)
                               : NULL;
        if (!valid || !revoked)
        {
            return false;
        }
        std::vector<X509 *> rootRevoked;
        if (revokeIntermediate)
        {
            rootRevoked.push_back(intermediate);
        }
        rootCrl = mintCrl(root, rootKey, rootRevoked);
        intCrl = mintCrl(intermediate, intKey, {revoked});
        return !rootCrl.empty() && !intCrl.empty();
    }

    ~Pki()
    {
        X509_free(revoked);
        X509_free(valid);
        X509_free(intermediate);
        X509_free(root);
        EVP_PKEY_free(revokedKey);
        EVP_PKEY_free(validKey);
        EVP_PKEY_free(intKey);
        EVP_PKEY_free(rootKey);
    }
};

} // namespace

#ifdef WIN32

/* CRL URLs are unique per test (see uniqueTag), so CryptoAPI's URL cache cannot serve an old CRL. */
class CertRevocationE2E : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_server.reset(new CrlServer("127.0.0.1", CrlServer::SERVE));
        ASSERT_TRUE(m_server->started()) << "could not start the loopback CRL server";
    }

    void TearDown() override
    {
        m_server.reset();
    }

    /** @brief Builds the PKI against the serving CRL server and publishes both CRLs. */
    void buildServedPki(bool revokeIntermediate = false)
    {
        const std::string base = "/" + uniqueTag();
        ASSERT_TRUE(m_pki.build(m_server->url(base + "/root.crl"),
                                m_server->url(base + "/int.crl"), revokeIntermediate))
            << rsfake::opensslError("could not mint the test PKI");
        m_server->publish(base + "/root.crl", m_pki.rootCrl);
        m_server->publish(base + "/int.crl", m_pki.intCrl);
    }

    std::unique_ptr<CrlServer> m_server;
    Pki m_pki;
};

TEST_F(CertRevocationE2E, revoked_rejected)
{
    buildServedPki();
    rsfake::FakeEndpoint endpoint(m_pki.revokedKey, m_pki.revoked, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";CheckCertRevocation=1"));
    const std::string log = session.log();

    EXPECT_FALSE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), "HY000")) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), REVOKED_TEXT)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), "at chain position 0")) << session.diagnostics();
    EXPECT_FALSE(contains(session.diagnostics(), UNDETERMINED_TEXT)) << session.diagnostics();
    EXPECT_TRUE(contains(log, ON_LOG));
    EXPECT_TRUE(contains(log, REVOKED_TEXT));
    EXPECT_FALSE(endpoint.passwordReceived()) << "the password went to a revoked server";
    EXPECT_GT(m_server->requests(), 0) << "Windows never fetched the CRL";
}

// A CA file verifies the chain in every mode, so the check runs for prefer too.
TEST_F(CertRevocationE2E, prefer_with_a_ca_file_still_checks_revocation)
{
    buildServedPki();
    rsfake::FakeEndpoint endpoint(m_pki.revokedKey, m_pki.revoked, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";SSLMode=prefer;CheckCertRevocation=1"));

    EXPECT_FALSE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), REVOKED_TEXT)) << session.diagnostics();
    EXPECT_FALSE(endpoint.passwordReceived()) << "the password went to a revoked server";
}

TEST_F(CertRevocationE2E, valid_accepted)
{
    buildServedPki();
    rsfake::FakeEndpoint endpoint(m_pki.validKey, m_pki.valid, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";CheckCertRevocation=1"));
    const std::string log = session.log();

    EXPECT_TRUE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(log, ON_LOG));
    EXPECT_TRUE(contains(log, GOOD_LOG));
    EXPECT_GT(m_server->requests(), 0) << "Windows never fetched the CRL";
}

// A pinned self-signed certificate is its own anchor, so there is nothing to check. The log says
// so and does not claim that the chain was checked.
TEST_F(CertRevocationE2E, a_pinned_self_signed_certificate_has_nothing_to_check)
{
    EVP_PKEY *key = rsfake::newKey();
    ASSERT_NE(nullptr, key);
    // Same shape as the self-signed fake endpoint certificate: SAN only, no keyUsage.
    const std::string san = std::string("DNS:") + rsfake::GOOD_NAME + ",IP:127.0.0.1";
    X509 *selfSigned = rsfake::newCert(key, rsfake::GOOD_NAME, NULL, NULL, san.c_str());
    ASSERT_NE(nullptr, selfSigned) << rsfake::opensslError("could not mint the certificate");
    {
        rsfake::FakeEndpoint endpoint(key, selfSigned, {}, selfSigned);
        ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
        Session session;
        ASSERT_TRUE(session.ready());

        SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";SSLMode=verify-ca;CheckCertRevocation=1"));
        const std::string log = session.log();

        EXPECT_TRUE(SQL_SUCCEEDED(rc)) << session.diagnostics();
        EXPECT_TRUE(contains(log, NOTHING_LOG)) << log;
        EXPECT_FALSE(contains(log, GOOD_LOG)) << log;
    }
    X509_free(selfSigned);
    EVP_PKEY_free(key);
}

TEST_F(CertRevocationE2E, revoked_accepted_when_off)
{
    buildServedPki();
    rsfake::FakeEndpoint endpoint(m_pki.revokedKey, m_pki.revoked, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ""));
    const std::string log = session.log();

    EXPECT_TRUE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(log, OFF_LOG));
    EXPECT_FALSE(contains(log, ON_LOG));
    EXPECT_EQ(0, m_server->requests()) << "the default path fetched a CRL";
}

TEST_F(CertRevocationE2E, revoked_accepted_when_explicitly_off)
{
    buildServedPki();
    rsfake::FakeEndpoint endpoint(m_pki.revokedKey, m_pki.revoked, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";CheckCertRevocation=0"));

    EXPECT_TRUE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.log(), OFF_LOG));
    EXPECT_EQ(0, m_server->requests());
}

TEST_F(CertRevocationE2E, typo_value_is_off_with_a_warning)
{
    buildServedPki();
    rsfake::FakeEndpoint endpoint(m_pki.revokedKey, m_pki.revoked, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";CheckCertRevocation=ture"));

    EXPECT_TRUE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.log(),
                         "check_cert_revocation=\"ture\" is not a recognised value; "
                         "revocation checking is off"));
    EXPECT_EQ(0, m_server->requests());
}

TEST_F(CertRevocationE2E, intermediate_revoked)
{
    buildServedPki(/*revokeIntermediate=*/true);
    rsfake::FakeEndpoint endpoint(m_pki.validKey, m_pki.valid, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";CheckCertRevocation=1"));

    EXPECT_FALSE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), REVOKED_TEXT)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), "at chain position 1")) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), "Revocation Test Intermediate"))
        << session.diagnostics();
}

// resetConnectProps() must clear the option so it can't leak into a later
// connection on the same HDBC.
TEST_F(CertRevocationE2E, option_does_not_survive_hdbc_reuse)
{
    buildServedPki();
    rsfake::FakeEndpoint first(m_pki.validKey, m_pki.valid, {m_pki.intermediate}, m_pki.root);
    rsfake::FakeEndpoint second(m_pki.revokedKey, m_pki.revoked, {m_pki.intermediate},
                                m_pki.root);
    ASSERT_TRUE(first.started()) << first.startupOutput();
    ASSERT_TRUE(second.started()) << second.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc1 = session.connect(fakeConnStr(first, ";CheckCertRevocation=1"));
    EXPECT_TRUE(SQL_SUCCEEDED(rc1)) << session.diagnostics();
    SQLRETURN rc2 = session.connect(fakeConnStr(second, ""));
    EXPECT_TRUE(SQL_SUCCEEDED(rc2))
        << "the option carried over to the reused HDBC: " << session.diagnostics();

    const std::string log = session.log();
    const size_t lastOn = log.rfind(ON_LOG);
    const size_t lastOff = log.rfind(OFF_LOG);
    ASSERT_NE(std::string::npos, lastOn);
    ASSERT_NE(std::string::npos, lastOff);
    EXPECT_GT(lastOff, lastOn) << "the second connection did not log check_cert_revocation=off";
}

// Failure-to-fetch cases last, on their own loopback addresses, so CryptoAPI's
// record of an unreachable server cannot affect the cases above.

TEST_F(CertRevocationE2E, crl_unreachable_fails_closed)
{
    const char *ip = "127.0.0.2";
    const int port = CrlServer::refusedPort(ip);
    ASSERT_NE(0, port) << "could not reserve a port on " << ip;
    const std::string base = "http://" + std::string(ip) + ":" + std::to_string(port) + "/" +
                             std::to_string((long)RS_GETPID());
    ASSERT_TRUE(m_pki.build(base + "/root.crl", base + "/int.crl", false));
    rsfake::FakeEndpoint endpoint(m_pki.validKey, m_pki.valid, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";CheckCertRevocation=1"));

    EXPECT_FALSE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), UNDETERMINED_TEXT)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), OUTBOUND_TEXT)) << session.diagnostics();
    EXPECT_FALSE(contains(session.diagnostics(), REVOKED_TEXT)) << session.diagnostics();
}

// A leaf with no CRL or OCSP URL has an unknown status. The error says no endpoint is named,
// not that outbound access is needed.
TEST_F(CertRevocationE2E, a_leaf_with_no_endpoint_says_none_is_named)
{
    // Step 1: the intermediate has a served CDP; the leaves have none.
    const std::string base = "/" + uniqueTag();
    ASSERT_TRUE(m_pki.build(m_server->url(base + "/root.crl"), "", false))
        << rsfake::opensslError("could not mint the test PKI");
    m_server->publish(base + "/root.crl", m_pki.rootCrl);
    rsfake::FakeEndpoint endpoint(m_pki.validKey, m_pki.valid, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    // Step 2: connect with the option on.
    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";CheckCertRevocation=1"));

    // Step 3: refused as undetermined at the leaf, with the no-endpoint reason.
    EXPECT_FALSE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), UNDETERMINED_TEXT)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), NO_ENDPOINT_TEXT)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), "at chain position 0")) << session.diagnostics();
    EXPECT_FALSE(contains(session.diagnostics(), OUTBOUND_TEXT)) << session.diagnostics();
    EXPECT_FALSE(endpoint.passwordReceived()) << "the password went to an unchecked server";
}

TEST_F(CertRevocationE2E, connect_latency_bounded_when_crl_endpoint_hangs)
{
    CrlServer blackhole("127.0.0.3", CrlServer::BLACKHOLE);
    ASSERT_TRUE(blackhole.started()) << "could not listen on 127.0.0.3";
    const std::string base = "/" + uniqueTag();
    ASSERT_TRUE(m_pki.build(blackhole.url(base + "/root.crl"), blackhole.url(base + "/int.crl"),
                            false));
    rsfake::FakeEndpoint endpoint(m_pki.validKey, m_pki.valid, {m_pki.intermediate},
                                  m_pki.root);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    // The revocation fetch gets only what is left of the 5 s login timeout.
    const int loginTimeoutSeconds = 5;
    const double slackSeconds = 7.0;  // room for a slow CI machine
    Session session(loginTimeoutSeconds);
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";CheckCertRevocation=1"));

    EXPECT_FALSE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.diagnostics(), UNDETERMINED_TEXT)) << session.diagnostics();
    EXPECT_GT(blackhole.requests(), 0) << "Windows never tried the black-holed endpoint";
    EXPECT_LT(session.seconds(), loginTimeoutSeconds + slackSeconds)
        << "the revocation fetch was not bounded by the login timeout";
}

// require without a CA file does not verify the certificate, so the option is skipped
// with a log line and the connection goes through.
TEST(CertRevocationSslMode, require_without_a_ca_file_ignores_the_option)
{
    rsfake::FakeEndpoint endpoint("matching");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(std::string(rsfake::DIRECT_DRIVER_CLAUSE) + "Server=" +
                                   rsfake::GOOD_NAME + ";Port=" + std::to_string(endpoint.port()) +
                                   ";Database=dev;UID=victim;PWD=" + rsfake::PROBE_PASSWORD +
                                   ";SSLMode=require;CheckCertRevocation=1");
    if (!SQL_SUCCEEDED(rc) && contains(session.diagnostics(), "CERTIFICATE_VERIFY_FAILED"))
    {
        GTEST_SKIP() << "the host supplies a default CA file, so require validates: "
                     << session.diagnostics();
    }
    ASSERT_TRUE(SQL_SUCCEEDED(rc)) << session.diagnostics();

    EXPECT_TRUE(contains(session.log(), UNVERIFIED_LOG)) << session.log();
    EXPECT_FALSE(contains(session.log(), GOOD_LOG));
}

/** @brief DER of cert; empty on failure. */
static std::string certDer(X509 *cert)
{
    std::string der;
    uint8_t *buf = NULL;
    int len = i2d_X509(cert, &buf);
    if (len > 0)
    {
        der.assign((const char *)buf, (size_t)len);
    }
    OPENSSL_free(buf);
    return der;
}

// A CRL Windows cannot read is skipped and counted, and the chain then cannot pass.
TEST(CertRevocationWin, a_crl_windows_rejects_fails_the_check)
{
    // Step 1: a chain with no CDPs, so nothing is downloaded.
    Pki pki;
    ASSERT_TRUE(pki.build("", "", false)) << rsfake::opensslError("could not mint the test PKI");
    const std::string leaf = certDer(pki.valid);
    const std::string inter = certDer(pki.intermediate);
    const std::string root = certDer(pki.root);
    ASSERT_FALSE(leaf.empty() || inter.empty() || root.empty());
    const pq_der_cert certs[] = {
        {(const unsigned char *)leaf.data(), leaf.size()},
        {(const unsigned char *)inter.data(), inter.size()},
        {(const unsigned char *)root.data(), root.size()},
    };

    // Step 2: with both real CRLs, nothing is revoked.
    const std::string junk = "not a CRL";
    const pq_der_cert good[] = {
        {(const unsigned char *)pki.intCrl.data(), pki.intCrl.size()},
        {(const unsigned char *)pki.rootCrl.data(), pki.rootCrl.size()},
    };
    pq_revocation_result result;
    pq_win_check_chain_revocation(certs, 3, good, 2, 5000, &result);
    ASSERT_EQ(result.verdict, PQ_REVOCATION_GOOD)
        << (result.failed_call ? result.failed_call : "(no call)") << " " << result.win_error
        << " element " << result.element_index << " 0x" << std::hex << result.element_error;

    // Step 3: add a CRL that is not DER at all.
    const pq_der_cert withJunk[] = {
        {(const unsigned char *)junk.data(), junk.size()},
        good[0],
        good[1],
    };
    pq_win_check_chain_revocation(certs, 3, withJunk, 3, 5000, &result);

    // Step 4: the junk CRL was skipped, and the check fails instead of passing.
    EXPECT_EQ(result.skipped_crls, 1);
    EXPECT_EQ(result.verdict, PQ_REVOCATION_CHECK_FAILED);
    ASSERT_NE(result.failed_call, nullptr);
    EXPECT_STREQ(result.failed_call, "CertAddEncodedCRLToStore");
}

#else // !WIN32

TEST(CertRevocationE2E, not_enforced_off_windows)
{
    rsfake::FakeEndpoint endpoint("matching");
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";CheckCertRevocation=1"));

    EXPECT_TRUE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.log(), NOT_ENFORCED_LOG));
}

#endif // WIN32

// An sslcrl file adds only its CRLs to the store, never its certificates, so it cannot
// add a trusted root.
TEST(CertRevocationSslCrl, only_the_crls_in_the_file_are_loaded)
{
    // Step 1: a PEM file with the root certificate and the intermediate's CRL.
    Pki pki;
    ASSERT_TRUE(pki.build("", "", false)) << rsfake::opensslError("could not mint the test PKI");
    const unsigned char *crlDer = (const unsigned char *)pki.intCrl.data();
    X509_CRL *crl = d2i_X509_CRL(NULL, &crlDer, (long)pki.intCrl.size());
    ASSERT_NE(crl, nullptr);
    const std::string path = rsfake::uniquePath("rsodbc_sslcrl_") + ".pem";
    BIO *out = BIO_new_file(path.c_str(), "w");
    ASSERT_NE(out, nullptr);
    const bool written = PEM_write_bio_X509(out, pki.root) == 1 && PEM_write_bio_X509_CRL(out, crl) == 1;
    BIO_free(out);
    X509_CRL_free(crl);
    ASSERT_TRUE(written);

    // Step 2: load it into an empty store.
    X509_STORE *store = X509_STORE_new();
    ASSERT_NE(store, nullptr);
    int certsIgnored = -1;
    const int added = pq_load_sslcrl_crls(store, path.c_str(), &certsIgnored);

    // Step 3: one CRL added, the certificate counted as ignored and not in the store.
    EXPECT_EQ(added, 1);
    EXPECT_EQ(certsIgnored, 1);
    int certs = 0;
    int crls = 0;
    STACK_OF(X509_OBJECT) *objects = X509_STORE_get0_objects(store);
    for (size_t i = 0; objects != NULL && i < sk_X509_OBJECT_num(objects); i++)
    {
        const int type = X509_OBJECT_get_type(sk_X509_OBJECT_value(objects, i));
        certs += type == X509_LU_X509;
        crls += type == X509_LU_CRL;
    }
    EXPECT_EQ(certs, 0);
    EXPECT_EQ(crls, 1);
    X509_STORE_free(store);
    remove(path.c_str());
}

// A file that cannot be read is reported, and nothing is added.
TEST(CertRevocationSslCrl, a_missing_file_is_reported)
{
    X509_STORE *store = X509_STORE_new();
    ASSERT_NE(store, nullptr);
    int certsIgnored = -1;
    const std::string path = rsfake::uniquePath("rsodbc_no_such_crl_") + ".pem";

    EXPECT_EQ(pq_load_sslcrl_crls(store, path.c_str(), &certsIgnored), -1);
    EXPECT_EQ(certsIgnored, 0);
    X509_STORE_free(store);
}

// The server declines TLS and prefer falls back to plain. No TLS, so nothing to check:
// the option is ignored and says so.
TEST(CertRevocationSslMode, a_plain_connection_ignores_the_option)
{
    rsfake::FakeEndpoint endpoint("matching", /*acceptPlaintextAfterTlsRejection=*/false,
                                  /*declineTls=*/true);
    ASSERT_TRUE(endpoint.started()) << endpoint.startupOutput();
    Session session;
    ASSERT_TRUE(session.ready());

    SQLRETURN rc = session.connect(fakeConnStr(endpoint, ";SSLMode=prefer;CheckCertRevocation=1"));

    EXPECT_TRUE(SQL_SUCCEEDED(rc)) << session.diagnostics();
    EXPECT_TRUE(contains(session.log(), NO_TLS_LOG)) << session.log();
}
