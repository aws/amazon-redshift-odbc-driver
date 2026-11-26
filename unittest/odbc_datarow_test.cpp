/*
 * Copyright Amazon.com, Inc. or its affiliates. All rights reserved.
 *
 * The driver's own statement path against a loopback server that sends a
 * DataRow whose lengths do not fit in the message. The driver reads results
 * as simple queries and, with a client-side cursor, on its own
 * thread, so this is the path where the failed row must not free a result
 * that another layer holds.
 */

#include "scripted_pg_server.hpp"

#include <sql.h>
#include <sqlext.h>

namespace {

// The tests link the driver directly, so the Driver keyword only has to be present.
const char *const kDriverClause = "Driver=Amazon Redshift ODBC Driver;";

// 1600 rows of 1024 bytes are about 1.6 MB, over the 1 MB that CscThreshold=1
// sets, so the cursor thread starts before the bad row arrives.
constexpr int kRowCount = 1600;
constexpr size_t kRowValueBytes = 1024;
// Rows of the second result in a batch, before its bad row.
constexpr int kRowsInSecondResult = 10;

class OdbcDataRowTest : public ::testing::Test {
protected:
    void SetUp() override {
#ifdef SQLDriverConnect
        GTEST_SKIP() << "this case calls the ANSI entry point directly";
#endif
        ASSERT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env));
        SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER) SQL_OV_ODBC3, 0);
        ASSERT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc));
    }

    void TearDown() override {
        if (stmt != SQL_NULL_HSTMT) SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        if (connected) SQLDisconnect(dbc);
        if (dbc != SQL_NULL_HDBC) SQLFreeHandle(SQL_HANDLE_DBC, dbc);
        if (env != SQL_NULL_HENV) SQLFreeHandle(SQL_HANDLE_ENV, env);
    }

    bool connect(const ScriptedServer &server, const std::string &extra) {
        const std::string connStr = std::string(kDriverClause) +
                                    "Server=127.0.0.1;Port=" + std::to_string(server.port()) +
                                    ";Database=d;UID=u;PWD=p;SSLMode=disable;" + extra;
        SQLCHAR out[1024] = {0};
        SQLSMALLINT outLen = 0;
        SQLRETURN rc = SQLDriverConnect(dbc, NULL, (SQLCHAR *) connStr.c_str(), SQL_NTS, out,
                                        sizeof(out), &outLen, SQL_DRIVER_NOPROMPT);
        connected = SQL_SUCCEEDED(rc);
        if (connected) {
            EXPECT_EQ(SQL_SUCCESS, SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt));
        }
        return connected;
    }

    std::string diagnostics() {
        std::string all;
        SQLCHAR state[6], text[512];
        SQLINTEGER native;
        SQLSMALLINT len;
        for (SQLSMALLINT i = 1;
             SQL_SUCCEEDED(SQLGetDiagRec(SQL_HANDLE_STMT, stmt, i, state, &native, text,
                                         sizeof(text), &len));
             i++) {
            all += std::string((char *) text) + "\n";
        }
        return all;
    }

    // Runs the query and fetches until the end or an error. Returns the last
    // return code and how many rows were fetched.
    SQLRETURN runToEnd(int *rows) {
        *rows = 0;
        SQLRETURN rc = SQLExecDirect(stmt, (SQLCHAR *) "SELECT 1", SQL_NTS);
        if (!SQL_SUCCEEDED(rc)) return rc;
        while (SQL_SUCCEEDED(rc = SQLFetch(stmt))) {
            (*rows)++;
        }
        return rc;
    }

    SQLHENV env = SQL_NULL_HENV;
    SQLHDBC dbc = SQL_NULL_HDBC;
    SQLHSTMT stmt = SQL_NULL_HSTMT;
    bool connected = false;
};

// The driver sends a plain "SELECT 1" as a simple query, which the server
// answers with RowDescription, rows, CommandComplete and ReadyForQuery.
Script queryScript(const std::string &rows) {
    Script script;
    script.afterQuery = rowDescription() + rows + commandComplete() + readyForQuery();
    return script;
}

}  // namespace

TEST_F(OdbcDataRowTest, WellFormedRowIsFetched) {
    ScriptedServer server(queryScript(dataRow(1, "7")));
    ASSERT_TRUE(server.started());
    ASSERT_TRUE(connect(server, ""));

    int rows = 0;
    EXPECT_EQ(SQL_NO_DATA, runToEnd(&rows)) << diagnostics();
    EXPECT_EQ(1, rows);
}

// A column longer than its message is an error the driver reports, not a
// crash or a hang, with and without the client-side cursor.
TEST_F(OdbcDataRowTest, MalformedRowIsAnErrorNotACrash) {
    for (const char *csc : {"CscEnable=0;", "CscEnable=1;"}) {
        SCOPED_TRACE(csc);
        Script script = queryScript(dataRow(kOversizedLength, "abcd"));
        script.finalHoldMillis = kSilentHoldMs;
        ScriptedServer server(script);
        ASSERT_TRUE(server.started());
        ASSERT_TRUE(connect(server, csc));

        int rows = 0;
        const auto start = std::chrono::steady_clock::now();
        EXPECT_EQ(SQL_ERROR, runToEnd(&rows));
        EXPECT_EQ(0, rows);
        EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                  kFailsAtOnceSeconds);
        EXPECT_NE(std::string::npos, diagnostics().find("malformed")) << diagnostics();

        SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        stmt = SQL_NULL_HSTMT;
        SQLDisconnect(dbc);
        connected = false;
    }
}

// With a client-side cursor whose threshold is crossed, the rows are read on
// a thread of their own and the result is already in the caller's hands when
// the bad row arrives. The failure must not free it under the caller: fetching
// on, closing the statement and disconnecting must all be safe.
TEST_F(OdbcDataRowTest, MalformedRowAfterTheCursorThreadStartedIsSafe) {
    std::string reply;
    const std::string value(kRowValueBytes, 'v');
    for (int i = 0; i < kRowCount; i++) {
        reply += dataRow(static_cast<int32_t>(value.size()), value);
    }
    reply += dataRow(kOversizedLength, "abcd");
    Script script = queryScript(reply);
    script.finalHoldMillis = kSilentHoldMs;
    ScriptedServer server(script);
    ASSERT_TRUE(server.started());
    ASSERT_TRUE(connect(server, "CscEnable=1;CscThreshold=1;"));

    int rows = 0;
    SQLRETURN rc = runToEnd(&rows);
    // Rows arrive before the error, and the error reaches the application.
    EXPECT_EQ(SQL_ERROR, rc);
    EXPECT_GT(rows, 0);
    EXPECT_LE(rows, kRowCount);
    EXPECT_NE(std::string::npos, diagnostics().find("malformed")) << diagnostics();
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    stmt = SQL_NULL_HSTMT;
    EXPECT_TRUE(SQL_SUCCEEDED(SQLDisconnect(dbc)));
    connected = false;
}

// Same, but the bad row belongs to the second result of a batch. The second
// result was never handed to the application, so the failure must free it
// and not leave it behind.
//
// This test only checks that fetching, freeing the statement and
// disconnecting are safe while the cursor thread fails. runToEnd fetches the
// first result and never calls SQLMoreResults, so the application does not
// reach the bad row; the cursor thread reads it. That is why the return code
// and the diagnostics are not checked here.
//
// A crash here is the known cursor-thread race (Redshift-454009): the
// statement can be freed while the cursor thread is still finishing. It
// crashed in about 1 in 7 to 1 in 14 rounds on an idle Windows host, so the
// test is skipped until that is fixed. This test and the one above run as
// their own ctest entry for the same reason.
TEST_F(OdbcDataRowTest, MalformedRowInSecondResultAfterCursorThreadStartedIsSafe) {
    // Some test runners (scripts/runtests.sh, do_ctests in custom-build, the
    // Windows runtests.ps1) run all_unit_tests in one process, where a crash
    // from this race would stop every later test. Remove this skip when
    // Redshift-454009 is fixed.
    GTEST_SKIP() << "Redshift-454009: the statement can be freed while the "
                    "cursor thread is still finishing, which crashes now and then";
    std::string reply;
    const std::string value(kRowValueBytes, 'v');
    for (int i = 0; i < kRowCount; i++) {
        reply += dataRow(static_cast<int32_t>(value.size()), value);
    }
    reply += commandComplete() + rowDescription();
    for (int i = 0; i < kRowsInSecondResult; i++) {
        reply += dataRow(static_cast<int32_t>(value.size()), value);
    }
    reply += dataRow(kOversizedLength, "abcd");
    Script script = queryScript(reply);
    script.finalHoldMillis = kSilentHoldMs;
    ScriptedServer server(script);
    ASSERT_TRUE(server.started());
    ASSERT_TRUE(connect(server, "CscEnable=1;CscThreshold=1;"));

    int rows = 0;
    runToEnd(&rows);
    EXPECT_GT(rows, 0);
    EXPECT_EQ(SQL_SUCCESS, SQLFreeHandle(SQL_HANDLE_STMT, stmt));
    stmt = SQL_NULL_HSTMT;
    EXPECT_TRUE(SQL_SUCCEEDED(SQLDisconnect(dbc)));
    connected = false;
}
