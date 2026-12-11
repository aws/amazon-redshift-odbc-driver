/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * cert_revocation_test.cpp
 *
 * Unit tests for the check_cert_revocation parser in pq_cert_revocation.h.
 * Platform neutral: the parser has no OpenSSL or CryptoAPI dependency.
 */

#include <gtest/gtest.h>

extern "C" {
#include "pq_cert_revocation.h"
}

/*
 * Default: the option is off unless explicitly turned on.
 */

TEST(CertRevocationParse, NullIsOff) {
    EXPECT_EQ(PQ_CERT_REVOCATION_OFF, pq_parse_cert_revocation(nullptr));
}

TEST(CertRevocationParse, EmptyIsOff) {
    EXPECT_EQ(PQ_CERT_REVOCATION_OFF, pq_parse_cert_revocation(""));
}

/*
 * On values.
 */

TEST(CertRevocationParse, OneIsOn) {
    EXPECT_EQ(PQ_CERT_REVOCATION_ON, pq_parse_cert_revocation("1"));
}

TEST(CertRevocationParse, TrueAnyCasingIsOn) {
    for (const char *v : {"true", "True", "TRUE", "tRuE"}) {
        EXPECT_EQ(PQ_CERT_REVOCATION_ON, pq_parse_cert_revocation(v)) << v;
    }
}

TEST(CertRevocationParse, OnAnyCasingIsOn) {
    for (const char *v : {"on", "On", "ON"}) {
        EXPECT_EQ(PQ_CERT_REVOCATION_ON, pq_parse_cert_revocation(v)) << v;
    }
}

/*
 * Explicit off values.
 */

TEST(CertRevocationParse, ZeroIsOff) {
    EXPECT_EQ(PQ_CERT_REVOCATION_OFF, pq_parse_cert_revocation("0"));
}

TEST(CertRevocationParse, FalseAnyCasingIsOff) {
    for (const char *v : {"false", "False", "FALSE"}) {
        EXPECT_EQ(PQ_CERT_REVOCATION_OFF, pq_parse_cert_revocation(v)) << v;
    }
}

TEST(CertRevocationParse, OffAnyCasingIsOff) {
    for (const char *v : {"off", "Off", "OFF"}) {
        EXPECT_EQ(PQ_CERT_REVOCATION_OFF, pq_parse_cert_revocation(v)) << v;
    }
}

/*
 * Unrecognised values are reported distinctly (so the caller can WARN) but
 * never enable the check.
 */

TEST(CertRevocationParse, TypoIsUnrecognisedAndOff) {
    for (const char *v : {"ture", "yes", "2", "enabled", "tru", "truee"}) {
        EXPECT_EQ(PQ_CERT_REVOCATION_UNRECOGNISED, pq_parse_cert_revocation(v))
            << v;
    }
}

TEST(CertRevocationParse, SurroundingWhitespaceIsUnrecognised) {
    // Values are matched exactly. Padding is not accepted as on, so it can
    // only ever leave the option off and draw the unrecognised-value WARN.
    for (const char *v : {" 1", "1 ", " true"}) {
        EXPECT_EQ(PQ_CERT_REVOCATION_UNRECOGNISED, pq_parse_cert_revocation(v))
            << "'" << v << "'";
    }
}

TEST(CertRevocationParse, PrefixOfOnValueIsUnrecognised) {
    EXPECT_EQ(PQ_CERT_REVOCATION_UNRECOGNISED, pq_parse_cert_revocation("o"));
    EXPECT_EQ(PQ_CERT_REVOCATION_UNRECOGNISED, pq_parse_cert_revocation("t"));
    EXPECT_EQ(PQ_CERT_REVOCATION_UNRECOGNISED, pq_parse_cert_revocation("10"));
}

TEST(CertRevocationParse, NonAsciiDoesNotCrash) {
    const char v[] = {'\xC3', '\xA9', '\0'};
    EXPECT_EQ(PQ_CERT_REVOCATION_UNRECOGNISED, pq_parse_cert_revocation(v));
}
