/*-------------------------------------------------------------------------
 *
 * Unit tests for RS_CONN_INFO::parseConnectString() (rsconnect.cpp).
 *
 * Current coverage is password handling; the fixture is intended to be reused
 * for future connection-string parsing cases.
 *
 * A password supplied via the connection-string PWD/Password keyword must be
 * stored whole, however long it is. IAM temporary passwords run to roughly 1900
 * characters, well past the MAX_IDEN_LEN (1025) sizing used for ordinary
 * identifiers, which is why the szPassword buffer is sized
 * PADB_MAX_PARAMETERS (32767); parseConnectString() copies up to the full
 * buffer, matching the SQLConnect path. A password that does not survive
 * parsing intact is rejected by the backend with
 * "28000 FATAL: IAM authentication failed".
 *
 * Runs entirely offline (no database connection required).
 *
 *-------------------------------------------------------------------------
 */

#include "common.h"
#include <rsodbc.h>
#include <rsutil.h>
#include <string>
#include "pq_tls_policy.h"

/*
 * Fixture that builds a minimal RS_CONN_INFO with allocated connection
 * property/attribute structs, enough for parseConnectString() to run.
 */
class ParseConnectStringTest : public ::testing::Test {
  protected:
    RS_ENV_INFO env;
    RS_CONN_INFO *conn = nullptr;

    void CreateConnection() {
        conn = new RS_CONN_INFO(&env);
        conn->pConnectProps = new RS_CONNECT_PROPS_INFO();
        conn->pConnAttr = new RS_CONN_ATTR_INFO();
    }

    void DestroyConnection() {
        if (conn == nullptr) {
            return;
        }
        // parseConnectString() heap-allocates these sub-structs on demand;
        // RS_CONNECT_PROPS_INFO has no destructor, so free them here to match
        // the disconnect cleanup path and keep the test leak-free under ASAN.
        // RsFree (not rs_free) is used so the allocation is released by the
        // driver DLL's own CRT, matching the other unit tests.
        RS_CONNECT_PROPS_INFO *props = conn->pConnectProps;
        RsFree(props->pConnectStr);
        props->pConnectStr = NULL;
        RsFree(props->pInitializationString);
        props->pInitializationString = NULL;
        if (props->pIamProps) {
            RsFree(props->pIamProps->pszJwt);
            props->pIamProps->pszJwt = NULL;
            RsFree(props->pIamProps);
            props->pIamProps = NULL;
        }
        RsFree(props->pHttpsProps);
        props->pHttpsProps = NULL;
        RsFree(props->pTcpProxyProps);
        props->pTcpProxyProps = NULL;

        delete conn->pConnAttr;
        delete conn->pConnectProps;
        delete conn;
        conn = nullptr;
    }

    void SetUp() override {
        CreateConnection();
    }

    void TearDown() override {
        DestroyConnection();

        // RS_ENV_INFO allocates pEnvAttr with new in its constructor and has no
        // destructor, so the fixture's env member would leak it. Free it the
        // way the driver does (delete, see RS_SQLFreeEnv) rather than RsFree,
        // which is only for the buffers parseConnectString() allocates.
        delete env.pEnvAttr;
        env.pEnvAttr = NULL;
    }
};

// A long IAM-style password must be stored in full, not truncated.
TEST_F(ParseConnectStringTest, LongPasswordNotTruncated) {
    const size_t pwdLen = 1900; // representative IAM temp-password length
    std::string longPwd(pwdLen, 'A');
    std::string connStr = "PWD=" + longPwd;

    conn->parseConnectString(const_cast<char *>(connStr.c_str()), SQL_NTS,
                             /*append*/ FALSE, /*onlyDSN*/ FALSE);

    EXPECT_EQ(strlen(conn->pConnectProps->szPassword), pwdLen);
    EXPECT_STREQ(conn->pConnectProps->szPassword, longPwd.c_str());
}

// The "Password" long-form keyword must behave identically.
TEST_F(ParseConnectStringTest, LongPasswordLongKeywordNotTruncated) {
    const size_t pwdLen = 1900;
    std::string longPwd(pwdLen, 'B');
    std::string connStr = "Password=" + longPwd;

    conn->parseConnectString(const_cast<char *>(connStr.c_str()), SQL_NTS,
                             FALSE, FALSE);

    EXPECT_EQ(strlen(conn->pConnectProps->szPassword), pwdLen);
    EXPECT_STREQ(conn->pConnectProps->szPassword, longPwd.c_str());
}

// Boundary case: a password at the MAX_IDEN_LEN identifier sizing, which is
// unrelated to how much password the buffer holds, must not be clipped.
TEST_F(ParseConnectStringTest, PasswordAtIdentifierLengthBoundary) {
    const size_t pwdLen = MAX_IDEN_LEN; // 1025
    std::string pwd(pwdLen, 'C');
    std::string connStr = "PWD=" + pwd;

    conn->parseConnectString(const_cast<char *>(connStr.c_str()), SQL_NTS,
                             FALSE, FALSE);

    EXPECT_EQ(strlen(conn->pConnectProps->szPassword), pwdLen);
    EXPECT_STREQ(conn->pConnectProps->szPassword, pwd.c_str());
}

// An ordinary short password must be stored correctly too.
TEST_F(ParseConnectStringTest, ShortPasswordPreserved) {
    const char *shortPwd = "Testing1234";
    std::string connStr = std::string("PWD=") + shortPwd;

    conn->parseConnectString(const_cast<char *>(connStr.c_str()), SQL_NTS,
                             FALSE, FALSE);

    EXPECT_STREQ(conn->pConnectProps->szPassword, shortPwd);
}

// Guard at the type level: the destination buffer must be large enough to hold
// long passwords in the first place.
TEST_F(ParseConnectStringTest, PasswordBufferSizedForLongPasswords) {
    EXPECT_EQ(sizeof(conn->pConnectProps->szPassword),
              (size_t)PADB_MAX_PARAMETERS);
    EXPECT_GT(sizeof(conn->pConnectProps->szPassword), (size_t)MAX_IDEN_LEN);
}

// Only a known mode is ever copied into szSslMode, so an over-long value can't
// overflow it. It falls back to verify-full but, being unreadable, stays strict.
TEST_F(ParseConnectStringTest, SslModeAtIdentifierLengthBoundaryNamesNoMode) {
    std::string sslMode(MAX_IDEN_LEN, 'D');
    std::string connStr = "SSLMode=" + sslMode;

    conn->parseConnectString(const_cast<char *>(connStr.c_str()), SQL_NTS,
                             FALSE, FALSE);
    RS_CONN_INFO::resolveSslPolicy(conn->pConnectProps);

    ASSERT_TRUE(conn->pConnectProps->connSslMode.has_value());
    EXPECT_EQ(conn->pConnectProps->connSslMode->size(), sslMode.size())
        << "The raw value is kept whole, not truncated into the fixed buffer";
    EXPECT_STREQ(conn->pConnectProps->szSslMode, "verify-full");
    EXPECT_EQ(conn->pConnectProps->iSslMismatchPolicy, PQ_SSL_MISMATCH_STRICT);
}

// A connection-string LogPath too long for the log file name is ignored, so a
// LogPath already read from the DSN stays; the longest one that fits is used.
TEST_F(ParseConnectStringTest, OverlongLogPathKeepsTheDsnLogPath) {
    size_t const longest{RS_MAX_TRACE_FILE_LEN - 1 - strlen(PATH_SEPARATOR) -
                         strlen(TRACE_FILE_NAME)};
    snprintf(conn->pConnectProps->szLogPath, MAX_LOG_PATH_LEN, "%s", "/dsn");
    std::string tooLong{"LogPath=" + std::string(longest + 1, 'a')};
    conn->parseConnectString(const_cast<char *>(tooLong.c_str()), SQL_NTS,
                             FALSE /* append */, FALSE /* onlyDSN */);
    EXPECT_STREQ(conn->pConnectProps->szLogPath, "/dsn");

    std::string const path(longest, 'b');
    std::string fits{"LogPath=" + path};
    conn->parseConnectString(const_cast<char *>(fits.c_str()), SQL_NTS,
                             FALSE /* append */, FALSE /* onlyDSN */);
    EXPECT_STREQ(conn->pConnectProps->szLogPath, path.c_str());
}

// A valid connection-string LogLevel replaces a different LogLevel already
// read from the DSN.
TEST_F(ParseConnectStringTest, ValidLogLevelOverridesTheDsnLogLevel) {
    conn->pConnectProps->iLogLevel = 1;
    std::string connStr{"LogLevel=6"};
    conn->parseConnectString(const_cast<char *>(connStr.c_str()), SQL_NTS,
                             FALSE /* append */, FALSE /* onlyDSN */);
    EXPECT_EQ(conn->pConnectProps->iLogLevel, 6)
        << "the connection-string LogLevel did not replace the DSN's";
}

// An invalid connection-string LogLevel is ignored, so the LogLevel already
// read from the DSN stays.
TEST_F(ParseConnectStringTest, InvalidLogLevelKeepsTheDsnLogLevel) {
    for (char const *value : {"abc", "100", "-1", "6x", ""}) {
        SCOPED_TRACE(value);
        conn->pConnectProps->iLogLevel = 4;
        std::string connStr{std::string("LogLevel=") + value};
        conn->parseConnectString(const_cast<char *>(connStr.c_str()), SQL_NTS,
                                 FALSE /* append */, FALSE /* onlyDSN */);
        EXPECT_EQ(conn->pConnectProps->iLogLevel, 4)
            << "LogLevel=" << value << " replaced the DSN's LogLevel";
    }
}

// EnablePersistentCache is an opt-in IAM boolean that defaults to false.
TEST_F(ParseConnectStringTest, EnablePersistentCacheDefaultsToFalse) {
    std::string connStr = "IAM=1;plugin_name=BrowserSAML";
    conn->parseConnectString(const_cast<char *>(connStr.c_str()), SQL_NTS,
                             FALSE, FALSE);
    ASSERT_NE(conn->pConnectProps->pIamProps, nullptr);
    EXPECT_FALSE(conn->pConnectProps->pIamProps->isEnablePersistentCache);
}

TEST_F(ParseConnectStringTest, EnablePersistentCacheDoesNotSurviveHandleReset) {
    std::string enabled = "IAM=1;plugin_name=BrowserSAML;EnablePersistentCache=1";
    conn->parseConnectString(const_cast<char *>(enabled.c_str()), SQL_NTS,
                             FALSE, FALSE);
    ASSERT_NE(conn->pConnectProps->pIamProps, nullptr);
    ASSERT_TRUE(conn->pConnectProps->pIamProps->isEnablePersistentCache);

    conn->resetConnectProps();

    std::string nextConnection = "IAM=1;plugin_name=BrowserSAML";
    conn->parseConnectString(const_cast<char *>(nextConnection.c_str()),
                             SQL_NTS, FALSE, FALSE);
    ASSERT_NE(conn->pConnectProps->pIamProps, nullptr);
    EXPECT_FALSE(conn->pConnectProps->pIamProps->isEnablePersistentCache);
}

TEST_F(ParseConnectStringTest, EnablePersistentCacheParsesTrueAndFalse) {
    const struct {
        const char *connStr;
        bool expected;
    } cases[] = {
        {"IAM=1;EnablePersistentCache=1", true},
        {"IAM=1;EnablePersistentCache=true", true},
        {"IAM=1;enablepersistentcache=TRUE", true},
        {"IAM=1;EnablePersistentCache=0", false},
        {"IAM=1;EnablePersistentCache=false", false},
        {"IAM=1;DisableCache=1", false},
    };
    for (const auto &testCase : cases) {
        DestroyConnection();
        CreateConnection();
        ASSERT_NE(env.pEnvAttr, nullptr);
        std::string connStr = testCase.connStr;
        conn->parseConnectString(const_cast<char *>(connStr.c_str()), SQL_NTS,
                                 FALSE, FALSE);
        ASSERT_NE(conn->pConnectProps->pIamProps, nullptr) << testCase.connStr;
        EXPECT_EQ(conn->pConnectProps->pIamProps->isEnablePersistentCache,
                  testCase.expected)
            << testCase.connStr;
    }
    EXPECT_STREQ(RS_ENABLE_PERSISTENT_CACHE, "EnablePersistentCache");
}
