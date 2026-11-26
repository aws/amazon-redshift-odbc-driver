/*
 * Copyright Amazon.com, Inc. or its affiliates. All rights reserved.
 *
 * libpq against a loopback server that sends compression control messages
 * the client cannot honor, compressed rows, and startup compression settings
 * that are too long or lack a terminator.
 */

#include "scripted_pg_server.hpp"

#include <zstd.h>

namespace {

// A CompressedData message holding the given plain bytes.
std::string compressed(const std::string &plain) {
    std::string packed(ZSTD_compressBound(plain.size()), '\0');
    size_t n = ZSTD_compress(&packed[0], packed.size(), plain.data(), plain.size(), 1);
    EXPECT_FALSE(ZSTD_isError(n));
    packed.resize(ZSTD_isError(n) ? 0 : n);
    return message('m', packed);
}

// Its own test suite name: libpq_datarow_test.cpp uses the base fixture for its own.
class LibpqCompressionTest : public LibpqMalformedServerTest {};

}  // namespace

// A SetCompressionMethod that names an algorithm the client did not offer
// fails the statement and drops the connection, with a message that says why.
TEST_F(LibpqCompressionTest, RefusedCompressionControlMessageDropsTheConnection) {
    Script script;
    script.offerCompression = true;
    script.afterQuery = message('k', std::string(1, '\x09')) + validRow("abc");
    script.finalHoldMillis = 1000;
    Outcome out;
    ASSERT_TRUE(run(script, "zstd", &out));

    EXPECT_EQ(PGRES_FATAL_ERROR, out.status);
    EXPECT_EQ(CONNECTION_BAD, out.connStatus);
    EXPECT_NE(std::string::npos, out.error.find("compression")) << out.error;
    EXPECT_TRUE(out.drained);
}

// A CompressedData message before any SetCompressionMethod is refused too.
TEST_F(LibpqCompressionTest, CompressedDataBeforeAnySwitchDropsTheConnection) {
    Script script;
    script.offerCompression = true;
    script.afterQuery = message('m', "wxyz") + validRow("abc");
    script.finalHoldMillis = 1000;
    Outcome out;
    ASSERT_TRUE(run(script, "zstd", &out));

    EXPECT_EQ(PGRES_FATAL_ERROR, out.status);
    EXPECT_EQ(CONNECTION_BAD, out.connStatus);
}

// A SetCompressionMethod, then a compressed DataRow, CommandComplete and
// ReadyForQuery, read through libpq.
TEST_F(LibpqCompressionTest, CompressedRowIsReadThroughLibpq) {
    Script script;
    script.offerCompression = true;
    script.afterQuery = rowDescription() + message('k', std::string(1, '\0')) +
                        compressed(dataRow(5, "hello") + commandComplete() + readyForQuery());
    Outcome out;
    ASSERT_TRUE(run(script, "zstd", &out));

    EXPECT_EQ(PGRES_TUPLES_OK, out.status) << out.error;
    EXPECT_EQ("hello", out.firstValue);
}

// The startup compression setting comes from the server too: a long one is
// refused before the client buffers it, and a short one without a terminator
// is still read as a string.
TEST_F(LibpqCompressionTest, OversizedStartupCompressionSettingIsRefused) {
    Script script;
    script.offerCompression = true;
    script.startupCompression = std::string(2000, 'a');
    Outcome out;
    ASSERT_TRUE(run(script, "zstd", &out));

    EXPECT_NE(std::string::npos, out.error.find("compression setting")) << out.error;
    EXPECT_NE(CONNECTION_OK, out.connStatus);
}

TEST_F(LibpqCompressionTest, StartupCompressionSettingWithoutTerminatorIsRead) {
    Script script;
    script.offerCompression = true;
    script.startupCompression = "zstd";  // no NUL
    script.afterQuery = rowDescription() + message('k', std::string(1, '\0')) +
                        compressed(dataRow(3, "abc") + commandComplete() + readyForQuery());
    Outcome out;
    ASSERT_TRUE(run(script, "zstd", &out));

    // The setting was read as "zstd": the stream is on and carries the row.
    EXPECT_EQ(PGRES_TUPLES_OK, out.status) << out.error;
    EXPECT_EQ("abc", out.firstValue);
    EXPECT_NE(std::string::npos, out.compression.find("zstd")) << out.compression;
}

// The server finishes a statement and, in the same burst, sends a control
// message the client refuses. The finished statement is delivered; the
// connection is then lost. Before, the client threw away what it had decoded
// and reported the statement as failed after the server had committed it.
TEST_F(LibpqCompressionTest, FinishedResultBeforeARefusedControlMessageIsDelivered) {
    Script script;
    script.offerCompression = true;
    script.afterQuery = validRow("abc") + message('z', std::string(5000, 'a'));
    script.finalHoldMillis = 1000;
    Outcome out;
    ASSERT_TRUE(run(script, "zstd", &out));

    EXPECT_EQ(PGRES_TUPLES_OK, out.status) << out.error;
    EXPECT_EQ("abc", out.firstValue);
    EXPECT_EQ(CONNECTION_BAD, out.connStatus);
}

// The same, with a result over 32 KB. libpq reads a long message in a loop, so
// the refused control message is met on a later read of the same call, after
// the rest of the result is already in the buffer. That read must still
// deliver the result instead of failing the call.
TEST_F(LibpqCompressionTest, LongFinishedResultBeforeARefusedControlMessageIsDelivered) {
    const std::string value(40000, 'v');
    Script script;
    script.offerCompression = true;
    script.afterQuery = validRow(value) + message('z', std::string(5000, 'a'));
    script.finalHoldMillis = 1000;
    Outcome out;
    ASSERT_TRUE(run(script, "zstd", &out));

    EXPECT_EQ(PGRES_TUPLES_OK, out.status) << out.error;
    EXPECT_EQ(value.size(), out.firstValue.size());
    EXPECT_TRUE(value == out.firstValue);
    EXPECT_EQ(CONNECTION_BAD, out.connStatus);
}

// A startup compression setting that declares 64 MB is refused when its header
// arrives, not after the client has grown its input buffer and waited for the
// body, which the server never sends.
TEST_F(LibpqCompressionTest, HugeStartupCompressionSettingIsRefusedAtOnce) {
    Script script;
    script.beforeAuthentication = std::string("z") + std::string("\x04\x00\x00\x00", 4) + "abcd";
    script.finalHoldMillis = 8000;
    Outcome out;
    ASSERT_TRUE(run(script, "zstd", &out));

    EXPECT_NE(std::string::npos, out.error.find("compression setting")) << out.error;
    EXPECT_NE(CONNECTION_OK, out.connStatus);
}

// After a stream failed, a reset must connect with a fresh stream: the failed
// stream, its unread bytes and its sticky error belong to the old socket.
TEST_F(LibpqCompressionTest, ResetAfterAFailedStreamReadsWithAFreshStream) {
    Script bad;
    bad.offerCompression = true;
    bad.afterQuery = message('k', std::string(1, '\x09'));
    bad.finalHoldMillis = 500;
    Script good;  // sends no compression setting, so the client must not keep a stream
    good.afterQuery = validRow("fresh");
    ScriptedServer server(bad, {good});
    ASSERT_TRUE(server.started());

    const std::string conninfo = "host=127.0.0.1 port=" + std::to_string(server.port()) +
                                 " dbname=d user=u sslmode=disable connect_timeout=10"
                                 " compression=zstd";
    PGconn *conn = PQconnectdb(conninfo.c_str());
    ASSERT_EQ(CONNECTION_OK, PQstatus(conn)) << PQerrorMessage(conn);
    PGresult *res = PQexec(conn, "SELECT 1");
    EXPECT_EQ(PGRES_FATAL_ERROR, PQresultStatus(res));
    PQclear(res);
    EXPECT_EQ(CONNECTION_BAD, PQstatus(conn));

    PQreset(conn);
    ASSERT_EQ(CONNECTION_OK, PQstatus(conn)) << PQerrorMessage(conn);
    res = PQexec(conn, "SELECT 1");
    EXPECT_EQ(PGRES_TUPLES_OK, PQresultStatus(res)) << PQerrorMessage(conn);
    if (PQresultStatus(res) == PGRES_TUPLES_OK) {
        EXPECT_STREQ("fresh", PQgetvalue(res, 0, 0));
    }
    PQclear(res);
    PQfinish(conn);
}
