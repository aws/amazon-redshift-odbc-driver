/*
 * Copyright Amazon.com, Inc. or its affiliates. All rights reserved.
 *
 * libpq against a loopback server that sends a DataRow whose lengths do not
 * fit in the message, or a valid message that arrives in two pieces.
 */

#include "scripted_pg_server.hpp"


TEST_F(LibpqMalformedServerTest, WellFormedRowIsReturned) {
    Script script;
    script.afterQuery = validRow("abc");
    Outcome out;
    ASSERT_TRUE(run(script, "off", &out));

    EXPECT_EQ(PGRES_TUPLES_OK, out.status) << out.error;
    EXPECT_EQ(1, out.rows);
    EXPECT_EQ("abc", out.firstValue);
}

TEST_F(LibpqMalformedServerTest, NullColumnIsReturnedAsNull) {
    Script script;
    script.afterQuery = rowDescription() + dataRow(-1, "") + commandComplete() + readyForQuery();
    Outcome out;
    ASSERT_TRUE(run(script, "off", &out));

    EXPECT_EQ(PGRES_TUPLES_OK, out.status) << out.error;
    EXPECT_EQ(1, out.rows);
    // A length of -1 is NULL, not an empty string.
    EXPECT_TRUE(out.firstIsNull);
    EXPECT_EQ("", out.firstValue);
}

// The column declares kOversizedLength bytes but the message holds four. The client
// must refuse the row at once, with the server still connected and silent,
// and the connection stays usable because the message length still frames the
// stream. Before, it waited for bytes that never came, at full CPU.
TEST_F(LibpqMalformedServerTest, ColumnLongerThanItsMessageFailsAtOnce) {
    for (const char *compression : {"off"}) {
        SCOPED_TRACE(compression);
        Script script;
        script.offerCompression = true;
        script.afterQuery = rowDescription() + dataRow(kOversizedLength, "abcd") + commandComplete() +
                            readyForQuery();
        script.finalHoldMillis = kSilentHoldMs;
        Outcome out;
        ASSERT_TRUE(run(script, compression, &out));

        EXPECT_EQ(PGRES_FATAL_ERROR, out.status);
        EXPECT_NE(std::string::npos, out.error.find("malformed")) << out.error;
        EXPECT_EQ(CONNECTION_OK, out.connStatus);
        EXPECT_TRUE(out.drained);
        EXPECT_LT(out.wallSeconds, kFailsAtOnceSeconds);
    }
}

// A column exactly as long as the rest of the message is fine; one byte more is not.
TEST_F(LibpqMalformedServerTest, ColumnLengthAtTheEdgeOfTheMessage) {
    for (int extra : {0, 1}) {
        SCOPED_TRACE(extra);
        Script script;
        script.afterQuery = rowDescription() + dataRow(4 + extra, "abcd") + commandComplete() +
                            readyForQuery();
        Outcome out;
        ASSERT_TRUE(run(script, "off", &out));

        EXPECT_EQ(extra == 0 ? PGRES_TUPLES_OK : PGRES_FATAL_ERROR, out.status) << out.error;
    }
}

// -1 means NULL; every other negative length is malformed.
TEST_F(LibpqMalformedServerTest, NegativeColumnLengthsOtherThanNullAreRefused) {
    for (int32_t length : {-2, -1000, INT32_MIN}) {
        SCOPED_TRACE(length);
        Script script;
        script.afterQuery = rowDescription() + dataRow(length, "abcd") + commandComplete() +
                            readyForQuery();
        Outcome out;
        ASSERT_TRUE(run(script, "off", &out));

        EXPECT_EQ(PGRES_FATAL_ERROR, out.status);
        EXPECT_NE(std::string::npos, out.error.find("malformed")) << out.error;
        EXPECT_EQ(CONNECTION_OK, out.connStatus);
    }
}

// The row has no room for its field length: field count 1, then two bytes.
TEST_F(LibpqMalformedServerTest, RowWithoutRoomForItsFieldLengthIsRefused) {
    std::string body;
    be16(body, 1);
    body += "xy";
    Script script;
    script.afterQuery = rowDescription() + message('D', body) + commandComplete() + readyForQuery();
    Outcome out;
    ASSERT_TRUE(run(script, "off", &out));

    EXPECT_EQ(PGRES_FATAL_ERROR, out.status);
    EXPECT_NE(std::string::npos, out.error.find("malformed")) << out.error;
    EXPECT_EQ(CONNECTION_OK, out.connStatus);
}

TEST_F(LibpqMalformedServerTest, RowWithoutRoomForItsFieldCountIsRefused) {
    Script script;
    script.afterQuery = rowDescription() + message('D', "x") + commandComplete() + readyForQuery();
    Outcome out;
    ASSERT_TRUE(run(script, "off", &out));

    EXPECT_EQ(PGRES_FATAL_ERROR, out.status);
    EXPECT_NE(std::string::npos, out.error.find("malformed")) << out.error;
    EXPECT_EQ(CONNECTION_OK, out.connStatus);
}

// A valid message that arrives in two pieces, 1.5 s apart. The client waits
// on the socket for the second piece; it must not poll in a loop meanwhile.
// CPU time is wall time on Windows, so the check only runs elsewhere.
TEST_F(LibpqMalformedServerTest, WaitsForTheRestOfAMessageWithoutSpinning) {
#ifdef WIN32
    GTEST_SKIP() << "std::clock measures wall time on Windows";
#endif
    // Large enough that the message cannot arrive in one read.
    constexpr size_t kLargeValueBytes = 400000;
    // Only part of the header and the first column arrive in the first piece.
    constexpr size_t kFirstPieceBytes = 1000;
    const std::string value(kLargeValueBytes, 'v');
    const std::string row = rowDescription() + dataRow(static_cast<int32_t>(value.size()), value) +
                            commandComplete() + readyForQuery();
    const size_t firstPiece = kFirstPieceBytes;
    for (const char *compression : {"off"}) {
        SCOPED_TRACE(compression);
        Script script;
        script.offerCompression = true;
        script.afterQuery = row.substr(0, firstPiece);
        script.holdMillis = kSplitGapMs;
        script.afterHold = row.substr(firstPiece);
        Outcome out;
        ASSERT_TRUE(run(script, compression, &out));

        EXPECT_EQ(PGRES_TUPLES_OK, out.status) << out.error;
        EXPECT_EQ(1, out.rows);
        EXPECT_EQ(value.size(), out.firstValue.size());
        EXPECT_GE(out.wallSeconds, kMinWaitSeconds);
        EXPECT_LT(out.cpuSeconds, kMaxIdleCpuSeconds) << "spent " << out.cpuSeconds << " s of CPU in "
                                       << out.wallSeconds << " s";
    }
}

// A portal batch that ends in PortalSuspended after a refused row must still
// report the error: the 's' message used to relabel any result as suspended.
TEST_F(LibpqMalformedServerTest, RefusedRowBeforePortalSuspendedStaysAnError) {
    Script script;
    script.afterQuery = rowDescription() + dataRow(kOversizedLength, "abcd") + dataRow(1, "x") +
                        message('s', "") + readyForQuery();
    Outcome out;
    ASSERT_TRUE(run(script, "off", &out));

    EXPECT_EQ(PGRES_FATAL_ERROR, out.status) << out.error;
    EXPECT_NE(std::string::npos, out.error.find("malformed")) << out.error;
}

// The parser can stop with complete messages still buffered when the caller
// limits the result size. PQgetResult must go on reading them, not wait on a
// socket the server has nothing more to send on.
TEST_F(LibpqMalformedServerTest, ResultLimitedByOutputNbytesStillCompletes) {
    Script script;
    script.afterQuery = rowDescription() + dataRow(3, "one") + dataRow(3, "two") +
                        commandComplete() + readyForQuery();
    // The server then stays connected and silent for 8 s before it hangs up.
    // A client that waits on it instead of reading what it has buffered takes
    // the whole 8 s, which the wall-time check below catches; the 10 s run
    // limit stops a client that never returns at all. One byte limits the
    // result to one row per read.
    constexpr int kLongSilentHoldMs = 8000;
    constexpr std::chrono::seconds kRunLimit(10);
    script.finalHoldMillis = kLongSilentHoldMs;
    Outcome out;
    ASSERT_TRUE(run(script, "off", &out, kRunLimit, /*outputNbytes=*/1));

    EXPECT_EQ(PGRES_TUPLES_OK, out.status) << out.error;
    EXPECT_EQ(2, out.rows);
    EXPECT_LT(out.wallSeconds, kFailsAtOnceSeconds);
}

// A message whose header says it is whole, but whose body the parser still
// needs: a ReadyForQuery with no body, and a RowDescription that promises two
// fields and holds none. The parser cannot finish either and no more bytes
// will come, so the client has to wait for the server to end the connection.
// It must not poll the socket meanwhile.
TEST_F(LibpqMalformedServerTest, WholeMessageTheParserCannotFinishDoesNotSpin) {
#ifdef WIN32
    GTEST_SKIP() << "std::clock measures wall time on Windows";
#endif
    struct Case {
        const char *name;
        std::string reply;
    };
    std::string fieldCountOnly;
    be16(fieldCountOnly, 2);
    const Case cases[] = {
        {"ReadyForQuery without a body",
         rowDescription() + dataRow(3, "abc") + commandComplete() + message('Z', "")},
        {"RowDescription promising two fields", message('T', fieldCountOnly)},
        {"RowDescription promising two fields, with two stray bytes",
         message('T', fieldCountOnly + "xx")},
        {"CommandComplete without its NUL", message('C', "abc")},
        {"ParameterStatus without its NUL", message('S', "abc")},
    };
    // Long enough to measure a spin against kMaxIdleCpuSeconds and to stay
    // clear of kMinWaitSeconds, short enough to keep five cases quick.
    constexpr int kShortHoldMs = 1500;
    for (const Case &c : cases) {
        SCOPED_TRACE(c.name);
        Script script;
        script.afterQuery = c.reply;
        script.finalHoldMillis = kShortHoldMs;
        Outcome out;
        ASSERT_TRUE(run(script, "off", &out));

        EXPECT_EQ(PGRES_FATAL_ERROR, out.status) << out.error;
        EXPECT_GE(out.wallSeconds, kMinWaitSeconds);
        EXPECT_LT(out.cpuSeconds, kMaxIdleCpuSeconds) << "spent " << out.cpuSeconds
                                                      << " s of CPU in " << out.wallSeconds << " s";
    }
}
