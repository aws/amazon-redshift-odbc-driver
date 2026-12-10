// cache_key_encoder_test.cpp
//
// Unit tests for CacheKeyEncoder, which builds the keys used by the driver's
// credential caches. The properties under test are the ones the caches depend on:
//
//   - the same components always produce the same key, because a key that is merely
//     unique would make every connection authenticate again,
//   - different components always produce different keys, in particular when the only
//     difference is where one component ends and the next begins,
//   - a component with no value does not encode the same as an empty one.
#include "common.h"
#include "iam/core/CacheKeyEncoder.h"

#include <set>
#include <string>
#include <vector>

using namespace Redshift::IamSupport;

namespace {
    rs_string EncodeTwo(const rs_string &first, const rs_string &second) {
        CacheKeyEncoder encoder;
        encoder.Add(first).Add(second);

        return encoder.Encode();
    }
}

TEST(CACHE_KEY_ENCODER_TEST_SUITE, same_components_produce_the_same_key) {
    EXPECT_EQ(EncodeTwo("user", "secret"), EncodeTwo("user", "secret"));
}

TEST(CACHE_KEY_ENCODER_TEST_SUITE, key_is_fixed_length_lowercase_hex) {
    CacheKeyEncoder encoder;
    encoder.Add(rs_string(4096, 'x')).Add("short");

    const rs_string key = encoder.Encode();

    EXPECT_EQ(key.size(), 64u);
    EXPECT_EQ(key.find_first_not_of("0123456789abcdef"), rs_string::npos);
}

// The encoding is pinned, so a later change to the component format cannot silently
// alter every key. "a" and "b" encode as 1:a1:b.
TEST(CACHE_KEY_ENCODER_TEST_SUITE, encoding_format_is_length_prefixed_and_sha256) {
    EXPECT_EQ(
        EncodeTwo("a", "b"),
        "facdde7abf1eac5b301273ab2e282f79bab0100f058833a7b8bdf9f80741e149");
}

// ("ab", "c") and ("a", "bc") hold the same characters in the same order. Without a
// length prefix they encode identically, which lets one connection's value be read as
// another's.
TEST(CACHE_KEY_ENCODER_TEST_SUITE, component_boundary_cannot_be_shifted) {
    EXPECT_NE(EncodeTwo("ab", "c"), EncodeTwo("a", "bc"));
}

// The length rather than the content delimits a component, so a component holding the
// ':' used in the encoding cannot be made to look like two components.
TEST(CACHE_KEY_ENCODER_TEST_SUITE, separator_in_a_value_cannot_forge_a_boundary) {
    CacheKeyEncoder single;
    single.Add("1:x");

    CacheKeyEncoder pair;
    pair.Add("x");

    EXPECT_NE(single.Encode(), pair.Encode());

    EXPECT_NE(EncodeTwo("a:b", "c"), EncodeTwo("a", "b:c"));
    EXPECT_NE(EncodeTwo("3:abc", ""), EncodeTwo("abc", ""));
}

TEST(CACHE_KEY_ENCODER_TEST_SUITE, absent_differs_from_empty_and_from_values) {
    CacheKeyEncoder absent;
    absent.AddAbsent().Add("tail");

    CacheKeyEncoder empty;
    empty.Add("").Add("tail");

    CacheKeyEncoder zero;
    zero.AddNumber(0).Add("tail");

    CacheKeyEncoder minusOne;
    minusOne.AddNumber(-1).Add("tail");

    std::set<rs_string> keys;
    keys.insert(absent.Encode());
    keys.insert(empty.Encode());
    keys.insert(zero.Encode());
    keys.insert(minusOne.Encode());

    EXPECT_EQ(keys.size(), 4u);
}

TEST(CACHE_KEY_ENCODER_TEST_SUITE, component_order_and_count_matter) {
    EXPECT_NE(EncodeTwo("a", "b"), EncodeTwo("b", "a"));

    CacheKeyEncoder one;
    one.Add("a");

    CacheKeyEncoder two;
    two.Add("a").Add("");

    EXPECT_NE(one.Encode(), two.Encode());
    EXPECT_EQ(one.GetComponentCount(), 1u);
    EXPECT_EQ(two.GetComponentCount(), 2u);
}

TEST(CACHE_KEY_ENCODER_TEST_SUITE, no_components_encodes_to_the_empty_digest) {
    CacheKeyEncoder encoder;

    EXPECT_EQ(encoder.GetComponentCount(), 0u);
    EXPECT_EQ(
        encoder.Encode(),
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST(CACHE_KEY_ENCODER_TEST_SUITE, numbers_and_booleans_are_distinguished) {
    CacheKeyEncoder numberOne;
    numberOne.AddNumber(1);

    CacheKeyEncoder numberTwo;
    numberTwo.AddNumber(2);

    CacheKeyEncoder boolTrue;
    boolTrue.AddBool(true);

    CacheKeyEncoder boolFalse;
    boolFalse.AddBool(false);

    EXPECT_NE(numberOne.Encode(), numberTwo.Encode());
    EXPECT_NE(boolTrue.Encode(), boolFalse.Encode());

    // A number is encoded as its decimal representation, so 1 and the string "1" are
    // the same component. The position of a component in the key is fixed, so values
    // of different types never share a position.
    CacheKeyEncoder stringOne;
    stringOne.Add("1");
    EXPECT_EQ(numberOne.Encode(), stringOne.Encode());

    /* A number is carried at the full width of the long long the encoder accepts, so a
       narrowing conversion inside it would fold distinct values onto one component.
       Compared against the decimal text of the same value, which is what the encoder is
       specified to produce, and against a value differing only above the 32nd bit. */
    CacheKeyEncoder wideNumber;
    wideNumber.AddNumber(-9223372036854775807LL);

    CacheKeyEncoder wideNumberText;
    wideNumberText.Add("-9223372036854775807");
    EXPECT_EQ(wideNumber.Encode(), wideNumberText.Encode());

    CacheKeyEncoder lowBitsOnly;
    lowBitsOnly.AddNumber(1LL);

    CacheKeyEncoder highBitsDiffer;
    highBitsDiffer.AddNumber((1LL << 32) + 1LL);
    EXPECT_NE(lowBitsOnly.Encode(), highBitsDiffer.Encode());
}

// A component reaches the encoder as bytes, so the length that delimits it is a count of
// bytes rather than of characters. Wide values arrive as their own raw bytes through
// AddWideCacheKeyComponent, never through a UTF-8 conversion.
TEST(CACHE_KEY_ENCODER_TEST_SUITE, multibyte_values_are_delimited_by_their_byte_length) {
    CacheKeyEncoder multibyte;
    multibyte.Add("\xC3\xA9").Add("x");

    CacheKeyEncoder singleByte;
    singleByte.Add("e").Add("x");

    EXPECT_NE(multibyte.Encode(), singleByte.Encode());

    CacheKeyEncoder shifted;
    shifted.Add("\xC3").Add("\xA9x");

    EXPECT_NE(multibyte.Encode(), shifted.Encode());
}

// Repeating the same component is not the same as supplying it once, so a repeated
// value cannot absorb its neighbour.
TEST(CACHE_KEY_ENCODER_TEST_SUITE, every_distinct_component_list_gives_a_distinct_key) {
    std::vector<std::vector<rs_string> > componentLists;
    componentLists.push_back({"a"});
    componentLists.push_back({"a", "a"});
    componentLists.push_back({"aa"});
    componentLists.push_back({"a", ""});
    componentLists.push_back({"", "a"});
    componentLists.push_back({"", ""});
    componentLists.push_back({"1", "1"});
    componentLists.push_back({"11"});

    std::set<rs_string> keys;
    for (const auto &components : componentLists) {
        CacheKeyEncoder encoder;
        for (const auto &component : components) {
            encoder.Add(component);
        }
        keys.insert(encoder.Encode());
    }

    EXPECT_EQ(keys.size(), componentLists.size());
}

// The absent marker itself is pinned. Every other case that uses AddAbsent follows it
// with a value, so the four encodings there stay distinct even if the marker appends
// nothing at all, which would let "not set" collide with the component that follows it.
TEST(CACHE_KEY_ENCODER_TEST_SUITE, absent_marker_is_pinned) {
    CacheKeyEncoder absent;
    absent.AddAbsent();

    EXPECT_EQ(
        absent.Encode(),
        "45c04e339740c73c7e0959c8a5fa41ffcd9a166b343a2e7393e92c8964af0c36");

    // The marker is a component, not just bytes. Without this the component count is
    // unpinned and dropping its increment fails nothing.
    EXPECT_EQ(absent.GetComponentCount(), 1u);
}

// An absent component in the first position is not the same key as one in the second.
// Without the length marker both encode as the same bytes.
TEST(CACHE_KEY_ENCODER_TEST_SUITE, absent_component_position_matters) {
    CacheKeyEncoder absentFirst;
    absentFirst.AddAbsent().Add("x");

    CacheKeyEncoder absentSecond;
    absentSecond.Add("x").AddAbsent();

    EXPECT_NE(absentFirst.Encode(), absentSecond.Encode());
}

// An encoding past the initial buffer capacity takes the growth path, which copies what
// has been accumulated into the larger buffer. A key carrying a session token, a JWT or
// an IdC token is this long. Dropping that copy would silently discard every component
// appended before the growth, so two connections differing only in an early component -
// DbUser, say, behind a shared multi-kilobyte token - would compute one key. Pinning the
// digest here is what fails if the copy goes.
TEST(CACHE_KEY_ENCODER_TEST_SUITE, encoding_past_initial_capacity_is_pinned) {
    CacheKeyEncoder grown;
    grown.Add(rs_string(CacheKeyEncoder::INITIAL_CAPACITY * 2, 'x')).Add("tail");

    EXPECT_EQ(
        grown.Encode(),
        "0c80dc6c19df42cc66f38ac932800f850134672475a50bdb55ac17243a0cd170");
}
