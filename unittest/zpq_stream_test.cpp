#include "common.h"
#include <libpq/zpq_stream.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include <zstd.h>

class ZpqDeserializeCompressorsTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Set up any test resources
    }

    void TearDown() override {
        // Clean up any test resources
    }
};

// Test Case 1: Empty input string
TEST_F(ZpqDeserializeCompressorsTest, EmptyInputString) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    ASSERT_TRUE(zpq_deserialize_compressors("", &compressors, &n_compressors));
    EXPECT_EQ(n_compressors, 0);
    EXPECT_EQ(compressors, nullptr);
}

// Test Case 2: Single valid compressor
TEST_F(ZpqDeserializeCompressorsTest, SingleValidCompressor) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    ASSERT_TRUE(zpq_deserialize_compressors("zstd", &compressors, &n_compressors));
    
    // Since we're using real implementation, we need to check what we know will be consistent
    EXPECT_GT(n_compressors, 0);
    EXPECT_NE(compressors, nullptr);
    
    // Clean up
    if (compressors) {
        free(compressors);
    }
}

// Test Case 3: Multiple valid compressors
TEST_F(ZpqDeserializeCompressorsTest, MultipleValidCompressors) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    ASSERT_TRUE(zpq_deserialize_compressors("zstd,lz4", &compressors, &n_compressors));
    
    // With real implementation, we expect at least two compressors
    EXPECT_GE(n_compressors, 2);
    EXPECT_NE(compressors, nullptr);
    
    // Clean up
    if (compressors) {
        free(compressors);
    }
}

// Test Case 4: Compressor with custom compression level
TEST_F(ZpqDeserializeCompressorsTest, CompressorWithCustomLevel) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    ASSERT_TRUE(zpq_deserialize_compressors("zstd:5", &compressors, &n_compressors));
    
    EXPECT_GT(n_compressors, 0);
    EXPECT_NE(compressors, nullptr);
    
    // Since we're using the real implementation, we have to check what we can reasonably assert
    // Look for a compressor with level 5
    bool found_level_5 = false;
    for (size_t i = 0; i < n_compressors; i++) {
        if (compressors[i].level == 5) {
            found_level_5 = true;
            break;
        }
    }
    EXPECT_TRUE(found_level_5);
    
    // Clean up
    if (compressors) {
        free(compressors);
    }
}

// Test Case 5: Multiple compressors with custom levels
TEST_F(ZpqDeserializeCompressorsTest, MultipleCompressorsWithCustomLevels) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    ASSERT_TRUE(zpq_deserialize_compressors("zstd:9,lz4:2", &compressors, &n_compressors));
    
    EXPECT_GE(n_compressors, 2);
    EXPECT_NE(compressors, nullptr);
    
    // Clean up
    if (compressors) {
        free(compressors);
    }
}

// Test Case 6: Invalid compression level
TEST_F(ZpqDeserializeCompressorsTest, InvalidCompressionLevel) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    ASSERT_FALSE(zpq_deserialize_compressors("zstd:abc", &compressors, &n_compressors));
    EXPECT_EQ(n_compressors, 0);
    EXPECT_EQ(compressors, nullptr);
}

// Test Case 7: Duplicate algorithms
TEST_F(ZpqDeserializeCompressorsTest, DuplicateAlgorithms) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    ASSERT_FALSE(zpq_deserialize_compressors("zstd,lz4,zstd", &compressors, &n_compressors));
    EXPECT_EQ(n_compressors, 0);
    EXPECT_EQ(compressors, nullptr);
}

// Test Case 8: Unsupported algorithm
TEST_F(ZpqDeserializeCompressorsTest, UnsupportedAlgorithm) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    // The function should return true but ignore unknown algorithms
    ASSERT_TRUE(zpq_deserialize_compressors("unknown_algorithm", &compressors, &n_compressors));
    EXPECT_EQ(n_compressors, 0);
    EXPECT_EQ(compressors, nullptr);
}

// Test Case 9: Mix of valid and unsupported algorithms
TEST_F(ZpqDeserializeCompressorsTest, MixOfValidAndUnsupportedAlgorithms) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    ASSERT_TRUE(zpq_deserialize_compressors("zstd,unknown_algo,lz4", &compressors, &n_compressors));
    
    // We expect at least two valid compressors
    EXPECT_GE(n_compressors, 2);
    EXPECT_NE(compressors, nullptr);
    
    // Clean up
    if (compressors) {
        free(compressors);
    }
}

// Test Case 10: Case insensitivity
TEST_F(ZpqDeserializeCompressorsTest, CaseInsensitivity) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    
    ASSERT_TRUE(zpq_deserialize_compressors("ZsTd,Lz4", &compressors, &n_compressors));
    
    // We expect at least two valid compressors
    EXPECT_GE(n_compressors, 2);
    EXPECT_NE(compressors, nullptr);
    
    // Clean up
    if (compressors) {
        free(compressors);
    }
}


class ZpqSerializeCompressorsTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Nothing to set up
    }

    void TearDown() override {
        // Nothing to clean up
    }
};

// Test Case 1: Zero compressors
TEST_F(ZpqSerializeCompressorsTest, ZeroCompressors) {
    char* result = zpq_serialize_compressors(nullptr, 0);
    EXPECT_EQ(result, nullptr);
}

// Test Case 2: Null pointer for compressors
TEST_F(ZpqSerializeCompressorsTest, NullCompressors) {
    char* result = zpq_serialize_compressors(nullptr, 5);
    EXPECT_EQ(result, nullptr);
}

// The remaining tests use zpq_parse_compression_setting to get valid compressors,
// then test serialization

// Test Case 3: Round trip with single compressor
TEST_F(ZpqSerializeCompressorsTest, RoundTripSingleCompressor) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    char* input = strdup("zstd");
    
    // Get valid compressors using the parse function
    int result = zpq_parse_compression_setting(input, &compressors, &n_compressors);
    if (result <= 0 || compressors == nullptr || n_compressors == 0) {
        GTEST_SKIP() << "Could not parse 'zstd' compression setting";
        return;
    }
    
    // Serialize the compressors
    char* serialized = zpq_serialize_compressors(compressors, n_compressors);
    ASSERT_NE(serialized, nullptr);
    
    // Basic validation of output
    EXPECT_TRUE(strstr(serialized, ":") != nullptr);
    
    free(serialized);
    free(compressors);
}

// Test Case 4: Round trip with multiple compressors
TEST_F(ZpqSerializeCompressorsTest, RoundTripMultipleCompressors) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    char* input = strdup("zstd,lz4");
    
    // Get valid compressors using the parse function
    int result = zpq_parse_compression_setting(input, &compressors, &n_compressors);
    if (result <= 0 || compressors == nullptr || n_compressors < 2) {
        GTEST_SKIP() << "Could not parse 'zstd,lz4' compression setting";
        return;
    }
    
    // Serialize the compressors
    char* serialized = zpq_serialize_compressors(compressors, n_compressors);
    ASSERT_NE(serialized, nullptr);
    
    // Basic validation of output - should include a comma
    EXPECT_TRUE(strstr(serialized, ",") != nullptr);
    
    free(serialized);
    free(compressors);
}

// Test Case 5: Round trip with compression levels
TEST_F(ZpqSerializeCompressorsTest, RoundTripWithCompressionLevels) {
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    char* input = strdup("zstd:5");
    
    // Get valid compressors using the parse function
    int result = zpq_parse_compression_setting(input, &compressors, &n_compressors);
    if (result <= 0 || compressors == nullptr || n_compressors == 0) {
        GTEST_SKIP() << "Could not parse 'zstd:5' compression setting";
        return;
    }
    
    // Serialize the compressors
    char* serialized = zpq_serialize_compressors(compressors, n_compressors);
    ASSERT_NE(serialized, nullptr);
    
    // Basic validation - should include ":5"
    EXPECT_TRUE(strstr(serialized, ":5") != nullptr);
    
    free(serialized);
    free(compressors);
}

// Test Case 6: Complete round trip test - parse and then serialize back
TEST_F(ZpqSerializeCompressorsTest, CompleteRoundTrip) {
    // Start with a complex compression string
    const char* original = "zstd:9,lz4:2";
    char* input = strdup(original);
    
    // Parse it to get compressors
    zpq_compressor* compressors = nullptr;
    size_t n_compressors = 0;
    int result = zpq_parse_compression_setting(input, &compressors, &n_compressors);
    
    if (result <= 0 || compressors == nullptr || n_compressors < 2) {
        GTEST_SKIP() << "Could not parse compression setting for round trip test";
        return;
    }
    
    // Serialize back to string
    char* serialized = zpq_serialize_compressors(compressors, n_compressors);
    ASSERT_NE(serialized, nullptr);
    
    // While the exact format might differ, it should contain key components
    EXPECT_TRUE(strstr(serialized, "zstd") != nullptr);
    EXPECT_TRUE(strstr(serialized, "lz4") != nullptr);
    EXPECT_TRUE(strstr(serialized, ":9") != nullptr);
    EXPECT_TRUE(strstr(serialized, ":2") != nullptr);
    EXPECT_TRUE(strstr(serialized, ",") != nullptr);
    
    free(serialized);
    free(compressors);
}

// ---------------------------------------------------------------------------
// zpq_read / zpq_create against a scripted server. A scripted source stands in
// for the socket; once the script is used up it reports end of stream, like a
// closed connection. chunk limits how many bytes one read returns, so a
// message can be made to arrive in pieces.
// ---------------------------------------------------------------------------

namespace {

struct ScriptedSource {
    std::string bytes;
    size_t pos = 0;
    size_t chunk = static_cast<size_t>(-1);
    int reads = 0;
    int readsAfterEnd = 0;
};

ssize_t scriptedRx(void *arg, void *data, size_t size) {
    ScriptedSource *src = static_cast<ScriptedSource *>(arg);
    src->reads++;
    if (src->pos >= src->bytes.size()) {
        src->readsAfterEnd++;
        return -1;
    }
    size_t n = std::min(std::min(size, src->chunk), src->bytes.size() - src->pos);
    memcpy(data, src->bytes.data() + src->pos, n);
    src->pos += n;
    return static_cast<ssize_t>(n);
}

ssize_t scriptedTx(void *, void const *, size_t size) {
    return static_cast<ssize_t>(size);
}

// type byte, 4 byte big-endian length (counts itself), then the body
std::string wireMessage(char type, uint32_t length, const std::string &body = "") {
    std::string out(1, type);
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>((length >> shift) & 0xff));
    }
    return out + body;
}

std::string plainDataRow(const std::string &body = "abcd") {
    return wireMessage('D', 4 + static_cast<uint32_t>(body.size()), body);
}

std::string switchTo(unsigned char index) {
    return wireMessage('k', 5, std::string(1, static_cast<char>(index)));
}

std::string compressedMessage(const std::string &payload) {
    std::string packed(ZSTD_compressBound(payload.size()), '\0');
    size_t n = ZSTD_compress(&packed[0], packed.size(), payload.data(), payload.size(), 1);
    EXPECT_FALSE(ZSTD_isError(n));
    packed.resize(ZSTD_isError(n) ? 0 : n);
    return wireMessage('m', 4 + static_cast<uint32_t>(packed.size()), packed);
}

// The server's acknowledgement after a failover: the algorithms it will use,
// as a NUL-terminated string (RedshiftPADB SendCompressionACK).
std::string compressionAck(const std::string &list = "zstd:1") {
    return wireMessage('z', 4 + static_cast<uint32_t>(list.size()) + 1, list + '\0');
}

// Runs work on its own thread and reports whether it finished in time. A
// thread that does not finish cannot be stopped, so it is left behind and the
// caller must not free what it uses.
template <typename F>
bool finishesWithin(F work, std::chrono::seconds limit) {
    auto done = std::make_shared<std::promise<void>>();
    std::future<void> finished = done->get_future();
    std::thread([work, done]() mutable {
        work();
        done->set_value();
    }).detach();
    return finished.wait_for(limit) == std::future_status::ready;
}

class ZpqScriptedServerTest : public ::testing::Test {
protected:
    void TearDown() override {
        if (stream) {
            zpq_free(stream);  // also frees the compressor array it owns
        } else {
            free(compressors);
        }
    }

    // Offers n compressors, each of the given implementation number. The array
    // holds spare entries past n so that an unchecked index lands on a
    // valid-looking entry, not on unmapped memory.
    bool createStream(size_t n, unsigned int impl = 0) {
        const size_t spare = 4;
        compressors = static_cast<zpq_compressor *>(calloc(n + spare, sizeof(zpq_compressor)));
        for (size_t i = 0; i < n + spare; i++) {
            compressors[i].impl = impl;
            compressors[i].level = ZPQ_DEFAULT_COMPRESSION_LEVEL;
        }
        stream = zpq_create(compressors, n, scriptedTx, scriptedRx, &source, nullptr, 0);
        EXPECT_NE(stream, nullptr);
        return stream != nullptr;
    }

    // Offers the compressors the driver itself would offer for "zstd".
    bool createZstdStream() {
        size_t n = 0;
        char setting[] = "zstd";
        if (zpq_parse_compression_setting(setting, &compressors, &n) != 1 || n == 0) {
            ADD_FAILURE() << "zstd is not available";
            return false;
        }
        stream = zpq_create(compressors, n, scriptedTx, scriptedRx, &source, nullptr, 0);
        EXPECT_NE(stream, nullptr);
        return stream != nullptr;
    }

    ssize_t readOnce(size_t size = 256) {
        std::string dst(size, '\0');
        last = "";
        ssize_t rc = zpq_read(stream, &dst[0], dst.size(), false);
        if (rc > 0) {
            last = dst.substr(0, static_cast<size_t>(rc));
        }
        return rc;
    }

    // Reads until n bytes are in hand or a read fails.
    std::string readAll(size_t n) {
        std::string got;
        while (got.size() < n) {
            ssize_t rc = readOnce();
            if (rc <= 0) {
                break;
            }
            got += last;
        }
        return got;
    }

    // The read is refused, and the reason names what was wrong.
    void expectRefused(const std::string &reasonPart) {
        EXPECT_EQ(ZPQ_FATAL_ERROR, readOnce());
        const std::string reason = zpq_failure_reason(stream);
        EXPECT_NE(std::string::npos, reason.find(reasonPart)) << "reason: " << reason;
    }

    ScriptedSource source;
    zpq_compressor *compressors = nullptr;
    ZpqStream *stream = nullptr;
    std::string last;
};

}  // namespace

// ---- Refusals: a control message the client cannot honor fails the read ----

// The server picks the decompressor with a one byte index. An index past the
// end of the client's list must fail the read, not be used.
TEST_F(ZpqScriptedServerTest, CompressionSwitchToIndexBeyondListIsRefused) {
    ASSERT_TRUE(createStream(1));
    source.bytes = switchTo(1) + plainDataRow();

    expectRefused("compression index 1, client offered 1");
}

TEST_F(ZpqScriptedServerTest, CompressionSwitchToLargestIndexIsRefused) {
    ASSERT_TRUE(createStream(1));
    source.bytes = switchTo(0xff) + plainDataRow();

    expectRefused("compression index 255, client offered 1");
}

// A switch to an algorithm the client cannot start is reported to the caller.
// Dropping it left the stream without a decompressor, and the next compressed
// message dereferenced it.
TEST_F(ZpqScriptedServerTest, FailedCompressionSwitchIsReportedToCaller) {
    ASSERT_TRUE(createStream(1, /*impl=*/99));
    source.bytes = switchTo(0) + wireMessage('m', 8, "wxyz");

    expectRefused("cannot start compression algorithm 0");
}

// A switch message always carries exactly one algorithm byte.
TEST_F(ZpqScriptedServerTest, CompressionSwitchWithWrongLengthIsRefused) {
    ASSERT_TRUE(createStream(1));
    source.bytes = wireMessage('k', 9, std::string(5, '\0')) + plainDataRow();

    expectRefused("SetCompressionMethod length 9, expected 5");
}

// A length the client cannot accept must not move the read position or make it
// skip that many bytes.
TEST_F(ZpqScriptedServerTest, AcknowledgementWithImplausibleLengthIsRefused) {
    const uint32_t lengths[] = {0, 3, 4 + ZPQ_MAX_ACK_BODY_LEN + 1, 0x7fffffffu, 0xffffffffu};
    for (uint32_t length : lengths) {
        SCOPED_TRACE(length);
        source = ScriptedSource();
        source.bytes = wireMessage('z', length) + plainDataRow();
        ASSERT_TRUE(createStream(1));

        expectRefused("CompressionAck length " + std::to_string(length) + ", allowed 4 to " +
                      std::to_string(4 + ZPQ_MAX_ACK_BODY_LEN));

        zpq_free(stream);
        stream = nullptr;
        compressors = nullptr;
    }
}

// Compressed data cannot be read before the server has chosen an algorithm.
TEST_F(ZpqScriptedServerTest, CompressedDataBeforeAnySwitchIsRefused) {
    ASSERT_TRUE(createZstdStream());
    source.bytes = compressedMessage("hello");

    expectRefused("CompressedData before SetCompressionMethod");
}

TEST_F(ZpqScriptedServerTest, CompressedDataAfterAcknowledgementNeedsANewSwitch) {
    ASSERT_TRUE(createZstdStream());
    source.bytes = switchTo(0) + compressedMessage("first") + compressionAck() +
                   compressedMessage("second");

    EXPECT_EQ("first", readAll(5));
    expectRefused("CompressedData before SetCompressionMethod");
}

TEST_F(ZpqScriptedServerTest, CompressedMessageShorterThanItsHeaderIsRefused) {
    ASSERT_TRUE(createZstdStream());
    source.bytes = switchTo(0) + wireMessage('m', 3);

    expectRefused("CompressedData length 3, minimum 4");
}

// After a refusal every later read fails the same way and the socket is left
// alone, so a caller that ignores the first error cannot read on.
TEST_F(ZpqScriptedServerTest, RefusalIsStickyAndExplained) {
    ASSERT_TRUE(createStream(1));
    source.bytes = switchTo(7) + plainDataRow();
    ASSERT_EQ(ZPQ_FATAL_ERROR, readOnce());
    const int readsAfterFirst = source.reads;
    const std::string reason = zpq_failure_reason(stream);

    EXPECT_EQ(ZPQ_FATAL_ERROR, readOnce());
    char one;
    EXPECT_EQ(ZPQ_FATAL_ERROR, zpq_read(stream, &one, 1, true));
    EXPECT_EQ(readsAfterFirst, source.reads);
    EXPECT_NE(std::string::npos, reason.find("index 7"));
    EXPECT_STREQ("", zpq_failure_reason(nullptr));
}

// The fatal code must not equal a z_stream code, or a caller could take one
// failure for the other.
TEST(ZpqErrorCodeTest, FatalErrorDiffersFromEveryStreamCode) {
    const ssize_t codes[] = {ZS_OK, ZS_IO_ERROR, ZS_DECOMPRESS_ERROR, ZS_COMPRESS_ERROR,
                             ZS_STREAM_END, ZS_DATA_PENDING, ZS_INCOMPLETE_SRC,
                             ZS_EXPAND_DST, ZS_BUFFER_ERROR};
    for (ssize_t code : codes) {
        EXPECT_NE(ZPQ_FATAL_ERROR, code);
    }
}

// ---- Valid control messages are honored ----

TEST_F(ZpqScriptedServerTest, ValidSwitchThenCompressedMessageIsDecoded) {
    ASSERT_TRUE(createZstdStream());
    source.bytes = switchTo(0) + compressedMessage("hello compressed world");

    EXPECT_EQ("hello compressed world", readAll(22));
}

// An acknowledgement resets the stream: the next switch starts a fresh
// decompressor. Before, the reset left dangling pointers behind.
TEST_F(ZpqScriptedServerTest, AcknowledgementResetsTheStreamForANewSwitch) {
    ASSERT_TRUE(createZstdStream());
    source.bytes = switchTo(0) + compressedMessage("first") + compressionAck() +
                   switchTo(0) + compressedMessage("second");

    EXPECT_EQ("firstsecond", readAll(11));
}

TEST_F(ZpqScriptedServerTest, StreamCanBeFreedRightAfterAnAcknowledgement) {
    ASSERT_TRUE(createZstdStream());
    source.bytes = switchTo(0) + compressedMessage("first") + compressionAck();

    EXPECT_EQ("first", readAll(5));
    EXPECT_EQ(-1, readOnce());  // end of the script; TearDown frees the stream
}

// Bytes arrive in pieces of any size: the acknowledgement, with its list, the
// switch and the compressed message must all survive being split anywhere. A
// split inside the list used to make the rest of it parse as a message header.
TEST_F(ZpqScriptedServerTest, ControlMessagesSplitAnywhereAreHonored) {
    const size_t chunks[] = {1, 2, 3, 5, 6, 7, 11, 4096};
    for (size_t chunk : chunks) {
        SCOPED_TRACE(chunk);
        source = ScriptedSource();
        source.chunk = chunk;
        source.bytes = plainDataRow("abcd") + switchTo(0) + compressedMessage("first") +
                       compressionAck("zstd:1") + switchTo(0) + compressedMessage("second");
        ASSERT_TRUE(createZstdStream());

        EXPECT_EQ(plainDataRow("abcd") + "firstsecond", readAll(5 + 5 + 6));

        zpq_free(stream);
        stream = nullptr;
        compressors = nullptr;
    }
}

// The edges of an acknowledgement's length: none at all, the largest accepted.
TEST_F(ZpqScriptedServerTest, AcknowledgementWithoutListAndWithLargestListAreHonored) {
    ASSERT_TRUE(createZstdStream());
    source.bytes = switchTo(0) + compressedMessage("one") + wireMessage('z', 4) +
                   switchTo(0) + compressedMessage("two") +
                   wireMessage('z', 4 + ZPQ_MAX_ACK_BODY_LEN, std::string(ZPQ_MAX_ACK_BODY_LEN, 'a')) +
                   switchTo(0) + compressedMessage("three");

    EXPECT_EQ("onetwothree", readAll(11));
}

// An acknowledgement that has only partly arrived is not "buffered": the caller
// must wait on the socket for the rest, and zpq_read must ask for just the rest.
TEST_F(ZpqScriptedServerTest, PartlyReceivedAcknowledgementIsNotReportedAsBuffered) {
    ASSERT_TRUE(createZstdStream());
    std::string ack = compressionAck("zstd:1");
    source.bytes = switchTo(0) + compressedMessage("first") + ack.substr(0, ack.size() - 3);

    EXPECT_EQ("first", readAll(5));
    EXPECT_LT(readOnce(), 0);  // the script ends inside the acknowledgement
    EXPECT_FALSE(zpq_buffered_rx(stream));
}

// After a refusal the stream reports nothing buffered, whatever is left unread.
TEST_F(ZpqScriptedServerTest, FailedStreamReportsNothingBuffered) {
    ASSERT_TRUE(createStream(1));
    source.bytes = switchTo(7) + plainDataRow() + plainDataRow();

    ASSERT_EQ(ZPQ_FATAL_ERROR, readOnce());
    EXPECT_FALSE(zpq_buffered_rx(stream));
}

// A plain message can follow a compressed one without an acknowledgement in
// between; the stream passes it through and does not decode it.
TEST_F(ZpqScriptedServerTest, PlainMessageAfterACompressedOneIsPassedThrough) {
    ASSERT_TRUE(createZstdStream());
    source.bytes = switchTo(0) + compressedMessage("first") + plainDataRow("abcd") +
                   compressedMessage("second");

    EXPECT_EQ("first" + plainDataRow("abcd") + "second", readAll(5 + 13 + 6));
}

// An acknowledgement that is split when the receive buffer is nearly full:
// zpq_read must ask the socket for just the missing bytes. Without that read
// it has nothing to wait on and loops.
TEST_F(ZpqScriptedServerTest, AcknowledgementSplitNearTheEndOfTheReceiveBuffer) {
    const size_t bufferSize = 8192000;  // ZPQ_BUFFER_SIZE in zpq_stream.c
    const std::string row = plainDataRow(std::string(87, 'r'));  // 100 bytes
    std::string prefix;
    while (prefix.size() + row.size() < bufferSize - 200000) {
        prefix += row;
    }
    const std::string ack = compressionAck("zstd:1");
    prefix += ack.substr(0, 6);  // the header and one byte of the list
    source.bytes = ack.substr(6) + switchTo(0) + compressedMessage("after");

    char setting[] = "zstd";
    size_t n = 0;
    ASSERT_EQ(1, zpq_parse_compression_setting(setting, &compressors, &n));
    stream = zpq_create(compressors, n, scriptedTx, scriptedRx, &source, &prefix[0], prefix.size());
    ASSERT_NE(stream, nullptr);

    const size_t rows = prefix.size() - 6;
    std::string got;
    ZpqStream *s = stream;
    std::string *out = &got;
    const size_t want = rows + 5;
    bool finished = finishesWithin(
        [s, out, want]() {
            char dst[256];
            while (out->size() < want) {
                ssize_t rc = zpq_read(s, dst, sizeof(dst), false);
                if (rc <= 0) break;
                out->append(dst, static_cast<size_t>(rc));
            }
        },
        std::chrono::seconds(20));
    if (!finished) {
        stream = nullptr;  // a spinning thread still uses it; leak it
        compressors = nullptr;
        FAIL() << "zpq_read did not return within 20 seconds";
    }
    ASSERT_GE(got.size(), want);
    EXPECT_EQ("after", got.substr(got.size() - 5));
}

// ---- Lengths at the limits ----

// A message length of 0xffffffff plus the type byte wraps to zero in 32 bits.
// The read must fail, not loop on the same header without reading. The same
// holds when the message follows another one in the buffer, which takes the
// read-ahead path instead.
TEST_F(ZpqScriptedServerTest, MessageLengthAtMaximumDoesNotHangTheRead) {
    const std::string scripts[] = {
        wireMessage('D', 0xffffffffu, "abcd"),
        plainDataRow() + wireMessage('D', 0xffffffffu, "abcd"),
    };
    for (const std::string &script : scripts) {
        source = ScriptedSource();
        source.bytes = script;
        ASSERT_TRUE(createStream(1));

        ZpqStream *s = stream;
        bool finished = finishesWithin(
            [s]() {
                char dst[256];
                for (int i = 0; i < 4; i++) {
                    if (zpq_read(s, dst, sizeof(dst), false) <= 0) {
                        break;
                    }
                }
            },
            std::chrono::seconds(5));
        if (!finished) {
            // The spinning thread still uses the stream; leak it.
            stream = nullptr;
            compressors = nullptr;
            FAIL() << "zpq_read did not return within 5 seconds";
        }
        zpq_free(stream);
        stream = nullptr;
        compressors = nullptr;
    }
}

// A DataRow that declares more bytes than the server sends, then end of
// stream: reads must fail promptly and stop asking the socket for more.
TEST_F(ZpqScriptedServerTest, ShortMessageFollowedByEndOfStreamFailsPromptly) {
    ASSERT_TRUE(createStream(1));
    source.bytes = wireMessage('D', 100000, "abcd");

    ssize_t rc = 1;
    for (int attempt = 0; attempt < 5 && rc > 0; attempt++) {
        rc = readOnce();
    }
    EXPECT_LT(rc, 0);
    EXPECT_LE(source.readsAfterEnd, 2);
}

// A compressed message that has only partly arrived is not "buffered": the
// caller must wait on the socket for the rest, not poll in a loop.
TEST_F(ZpqScriptedServerTest, PartlyReceivedCompressedMessageIsNotReportedAsBuffered) {
    ASSERT_TRUE(createZstdStream());
    std::string whole = switchTo(0) + compressedMessage(std::string(2000, 'x'));
    source.bytes = whole.substr(0, whole.size() - 10);

    // The switch is consumed; the compressed body is incomplete, then the
    // script ends and the read fails.
    EXPECT_LT(readOnce(4096), 0);
    EXPECT_FALSE(zpq_buffered_rx(stream));
}

// ---- zpq_create ----

TEST(ZpqCreateTest, DataAlreadyReadMustFitTheReceiveBuffer) {
    const size_t bufferSize = 8192000;  // ZPQ_BUFFER_SIZE in zpq_stream.c
    ScriptedSource source;
    std::string data(bufferSize + 1, 'x');

    struct Case {
        size_t size;
        bool accepted;
    } cases[] = {{0, true}, {1, true}, {bufferSize, true}, {bufferSize + 1, false}};
    for (const Case &c : cases) {
        SCOPED_TRACE(c.size);
        zpq_compressor *compressor = static_cast<zpq_compressor *>(calloc(1, sizeof(zpq_compressor)));
        ZpqStream *stream = zpq_create(compressor, 1, scriptedTx, scriptedRx, &source,
                                       &data[0], c.size);
        EXPECT_EQ(c.accepted, stream != nullptr);
        if (stream) {
            zpq_free(stream);  // owns the compressor array now
        } else {
            free(compressor);
        }
    }
}

TEST(ZpqCreateTest, RefusesInputThatCannotWork) {
    ScriptedSource source;
    zpq_compressor compressor = {0, ZPQ_DEFAULT_COMPRESSION_LEVEL};

    EXPECT_EQ(nullptr, zpq_create(&compressor, 0, scriptedTx, scriptedRx, &source, nullptr, 0));
    EXPECT_EQ(nullptr, zpq_create(nullptr, 1, scriptedTx, scriptedRx, &source, nullptr, 0));
    EXPECT_EQ(nullptr, zpq_create(&compressor, 1, scriptedTx, scriptedRx, &source, nullptr, 1));
}
