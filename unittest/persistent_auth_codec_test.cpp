/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

/*
 * Unit tests for persistent-cache byte formats: tagged fields, acquisition
 * contexts, entry naming, RSAC records, and Credential Manager frames.
 * Pure logic; runs on every platform without any store.
 */

#include "common.h"

#include "PersistentAuthCacheCodec.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using namespace Redshift::IamSupport::AuthCache;

namespace {

using Bytes = std::vector<uint8_t>;

Bytes ToBytes(const SecretBytes &in_secret) {
    return Bytes(in_secret.Data(), in_secret.Data() + in_secret.Size());
}

std::string ToText(const SecretBytes &in_secret) {
    return std::string(reinterpret_cast<const char *>(in_secret.Data()),
                       in_secret.Size());
}

std::string Hex(const Digest &in_digest) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    for (uint8_t b : in_digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0xF]);
    }
    return out;
}

void PutU16(Bytes &io, uint16_t v) {
    io.push_back(static_cast<uint8_t>(v >> 8));
    io.push_back(static_cast<uint8_t>(v));
}

void PutU32(Bytes &io, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        io.push_back(static_cast<uint8_t>(v >> (24 - 8 * i)));
    }
}

// Raw tagged field, written without any writer validation.
void RawField(Bytes &io, uint16_t id, uint8_t flags, const Bytes &value) {
    PutU16(io, id);
    io.push_back(flags);
    PutU32(io, static_cast<uint32_t>(value.size()));
    io.insert(io.end(), value.begin(), value.end());
}

std::vector<uint8_t> TestContext(const std::string &in_value) {
    ContextEncoder encoder;
    EXPECT_TRUE(encoder.PutString(1, in_value));
    EXPECT_TRUE(encoder.PutU16(2, 7));
    std::optional<std::vector<uint8_t>> context = encoder.Finish();
    EXPECT_TRUE(context.has_value());
    return context.value_or(std::vector<uint8_t>());
}

AuthState RoleState(int64_t in_expiration) {
    AuthState state;
    state.kind = CredentialKind::AwsRoleSession;
    state.expirationUtcMillis = in_expiration;
    state.accessKeyId = SecretBytes::FromString("ASIAEXAMPLE");
    state.secretAccessKey = SecretBytes::FromString("secret-key");
    state.sessionToken = SecretBytes::FromString("session-token");
    state.dbUser = "dbuser";
    state.dbGroups = {"analysts", "readers"};
    state.forceLowercase = true;
    state.autoCreate = true;
    state.roleArn = "arn:aws:iam::123456789012:role/Example";
    state.principalArn = "arn:aws:iam::123456789012:saml-provider/Example";
    return state;
}

AuthState TokenState(CredentialKind in_kind, int64_t in_expiration) {
    AuthState state;
    state.kind = in_kind;
    state.expirationUtcMillis = in_expiration;
    state.accessToken = SecretBytes::FromString("access-token");
    return state;
}

const WriteId kWriteId = {
    {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}};

Digest FingerprintOf(const std::vector<uint8_t> &in_context) {
    return ContextFingerprint(in_context).value();
}

Bytes EncodeRole(const Digest &in_fingerprint, int64_t in_created = 1000,
                 int64_t in_expiration = 5000) {
    std::optional<SecretBytes> record =
        EncodeRecord(RoleState(in_expiration), AuthMethod::BrowserSaml,
                     in_fingerprint, kWriteId, in_created);
    EXPECT_TRUE(record.has_value());
    return record ? ToBytes(*record) : Bytes();
}

RecordStatus Decode(const Bytes &in_record, const Digest &in_fingerprint,
                    AuthMethod in_method = AuthMethod::BrowserSaml) {
    AuthState state;
    WriteId writeId{};
    return DecodeRecord(in_record.data(), in_record.size(), in_method,
                        in_fingerprint, state, writeId);
}

// Builds a record envelope around caller supplied raw top level fields.
Bytes Envelope(uint16_t in_version,
               const std::vector<std::pair<uint16_t, std::pair<uint8_t, Bytes>>>
                   &in_fields) {
    Bytes out = {'R', 'S', 'A', 'C'};
    PutU16(out, in_version);
    PutU16(out, static_cast<uint16_t>(in_fields.size()));
    for (const auto &field : in_fields) {
        RawField(out, field.first, field.second.first, field.second.second);
    }
    return out;
}

// Parses an encoded record into owned (id, flags, value) triples for rewriting.
std::vector<std::pair<uint16_t, std::pair<uint8_t, Bytes>>>
TopFields(const Bytes &in_record) {
    std::optional<std::vector<TaggedField>> fields = ParseTaggedFields(
        in_record.data() + 6, in_record.size() - 6, 64, kMaxRecordBytes);
    EXPECT_TRUE(fields.has_value());
    std::vector<std::pair<uint16_t, std::pair<uint8_t, Bytes>>> out;
    for (const TaggedField &f : fields.value_or(std::vector<TaggedField>())) {
        out.push_back({f.id, {f.flags, Bytes(f.data, f.data + f.size)}});
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// SHA-256 and secret bytes
// ---------------------------------------------------------------------------

TEST(PersistentAuthCodecTest, Sha256MatchesKnownVector) {
    const std::string abc = "abc";
    std::optional<Digest> digest =
        Sha256(reinterpret_cast<const uint8_t *>(abc.data()), abc.size());
    ASSERT_TRUE(digest.has_value());
    EXPECT_EQ(
        Hex(*digest),
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_FALSE(Sha256(nullptr, 1).has_value());
    EXPECT_TRUE(Sha256(nullptr, 0).has_value());
}

TEST(PersistentAuthCodecTest, SecretBytesIsMoveOnlyAndClears) {
    static_assert(!std::is_copy_constructible<SecretBytes>::value, "move only");
    static_assert(std::is_nothrow_move_constructible<SecretBytes>::value,
                  "noexcept move");
    SecretBytes a = SecretBytes::FromString("secret");
    SecretBytes b = std::move(a);
    EXPECT_TRUE(a.Empty());
    EXPECT_EQ(ToText(b), "secret");
    b.Clear();
    EXPECT_TRUE(b.Empty());
    EXPECT_EQ(b.Data(), nullptr);
    EXPECT_THROW(SecretBytes(nullptr, 3), std::invalid_argument);
    EXPECT_TRUE(SecretBytes(nullptr, 0).Empty());
}

// ---------------------------------------------------------------------------
// Tagged fields
// ---------------------------------------------------------------------------

TEST(PersistentAuthCodecTest, TaggedFieldWriterEmitsSortedBigEndianFraming) {
    TaggedFieldWriter writer(8, 1024, 1024);
    ASSERT_TRUE(writer.PutU16(2, kFieldFlagCritical, 0x0102));
    ASSERT_TRUE(writer.PutString(1, 0, "A"));
    std::optional<SecretBytes> out = writer.Finish();
    ASSERT_TRUE(out.has_value());
    const Bytes expected = {0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x00,
                            0x00, 0x01, 'A',  0x00, 0x02, 0x01, 0x00,
                            0x00, 0x00, 0x02, 0x01, 0x02};
    EXPECT_EQ(ToBytes(*out), expected);
    // Single use.
    EXPECT_FALSE(writer.PutBool(3, 0, true));
    EXPECT_FALSE(writer.Finish().has_value());
}

TEST(PersistentAuthCodecTest,
     TaggedFieldWriterRejectsInvalidInputsAndStaysFailed) {
    {
        TaggedFieldWriter writer(8, 1024, 1024);
        ASSERT_TRUE(writer.PutBool(1, 0, true));
        ASSERT_TRUE(writer.PutBool(1, 0, false));
        EXPECT_FALSE(writer.Finish().has_value()) << "duplicate id";
    }
    {
        TaggedFieldWriter writer(8, 1024, 1024);
        EXPECT_FALSE(writer.PutBool(1, 0x04, true)) << "unknown flag";
        EXPECT_FALSE(writer.PutBool(2, 0, true)) << "failure is sticky";
        EXPECT_FALSE(writer.Finish().has_value());
    }
    {
        TaggedFieldWriter writer(8, 1024, 1024);
        const uint8_t one = 1;
        EXPECT_FALSE(writer.Put(1, kFieldFlagAbsent, &one, 1))
            << "absent with a value";
    }
    {
        TaggedFieldWriter writer(8, 1024, 1024);
        EXPECT_FALSE(writer.Put(1, 0, nullptr, 1)) << "null data";
    }
    {
        TaggedFieldWriter writer(1, 1024, 1024);
        ASSERT_TRUE(writer.PutBool(1, 0, true));
        EXPECT_FALSE(writer.PutBool(2, 0, true)) << "field count bound";
    }
    {
        TaggedFieldWriter writer(8, 1024, 4);
        EXPECT_FALSE(writer.PutString(1, 0, "12345")) << "field bound";
    }
    {
        TaggedFieldWriter writer(8, 2 + 7 + 3, 1024);
        ASSERT_TRUE(writer.PutString(1, 0, "123"));
        EXPECT_FALSE(writer.PutAbsent(2, 0)) << "aggregate bound";
    }
    {
        TaggedFieldWriter writer(0x10000, 1024, 1024);
        EXPECT_FALSE(writer.PutBool(1, 0, true)) << "count above u16";
    }
    {
        TaggedFieldWriter writer(8, 1024, 1024);
        ASSERT_TRUE(writer.PutAbsent(1, kFieldFlagCritical));
        std::optional<SecretBytes> out = writer.Finish();
        ASSERT_TRUE(out.has_value());
        const Bytes expected = {0x00, 0x01, 0x00, 0x01, 0x03,
                                0x00, 0x00, 0x00, 0x00};
        EXPECT_EQ(ToBytes(*out), expected);
    }
}

TEST(PersistentAuthCodecTest,
     ParseTaggedFieldsRoundTripsAndRejectsEveryTruncation) {
    TaggedFieldWriter writer(8, 1024, 1024);
    ASSERT_TRUE(writer.PutString(3, kFieldFlagCritical, "value"));
    ASSERT_TRUE(writer.PutI64(1, 0, -2));
    ASSERT_TRUE(writer.PutAbsent(2, 0));
    const Bytes encoded = ToBytes(writer.Finish().value());

    std::optional<std::vector<TaggedField>> fields =
        ParseTaggedFields(encoded.data(), encoded.size(), 8, 1024);
    ASSERT_TRUE(fields.has_value());
    ASSERT_EQ(fields->size(), 3u);
    EXPECT_EQ((*fields)[0].id, 1);
    EXPECT_EQ((*fields)[0].size, 8u);
    EXPECT_EQ((*fields)[1].flags, kFieldFlagAbsent);
    EXPECT_EQ((*fields)[2].flags, kFieldFlagCritical);
    EXPECT_EQ(std::string(reinterpret_cast<const char *>((*fields)[2].data),
                          (*fields)[2].size),
              "value");

    for (std::size_t length = 0; length < encoded.size(); ++length) {
        EXPECT_FALSE(
            ParseTaggedFields(encoded.data(), length, 8, 1024).has_value())
            << length;
    }
    Bytes trailing = encoded;
    trailing.push_back(0);
    EXPECT_FALSE(ParseTaggedFields(trailing.data(), trailing.size(), 8, 1024)
                     .has_value());
    EXPECT_FALSE(ParseTaggedFields(encoded.data(), encoded.size(), 2, 1024)
                     .has_value())
        << "count bound";
    EXPECT_FALSE(ParseTaggedFields(encoded.data(), encoded.size(), 8, 7)
                     .has_value())
        << "field bound";
    EXPECT_FALSE(ParseTaggedFields(nullptr, 0, 8, 1024).has_value());
}

TEST(PersistentAuthCodecTest,
     ParseTaggedFieldsRejectsOrderingFlagsAndOverflow) {
    auto parse = [](const Bytes &b) {
        return ParseTaggedFields(b.data(), b.size(), 8, 0xFFFFFFFFu);
    };
    Bytes unsorted;
    PutU16(unsorted, 2);
    RawField(unsorted, 2, 0, {1});
    RawField(unsorted, 1, 0, {1});
    EXPECT_FALSE(parse(unsorted).has_value());

    Bytes duplicate;
    PutU16(duplicate, 2);
    RawField(duplicate, 1, 0, {1});
    RawField(duplicate, 1, 0, {1});
    EXPECT_FALSE(parse(duplicate).has_value());

    for (uint8_t flags : {uint8_t(0x04), uint8_t(0x80), uint8_t(0xFF)}) {
        Bytes bad;
        PutU16(bad, 1);
        RawField(bad, 1, flags, {});
        EXPECT_FALSE(parse(bad).has_value()) << int(flags);
    }

    Bytes absentWithValue;
    PutU16(absentWithValue, 1);
    RawField(absentWithValue, 1, kFieldFlagAbsent, {1});
    EXPECT_FALSE(parse(absentWithValue).has_value());

    Bytes bothFlags;
    PutU16(bothFlags, 1);
    RawField(bothFlags, 1, kFieldFlagCritical | kFieldFlagAbsent, {});
    EXPECT_TRUE(parse(bothFlags).has_value());

    // A declared length near the size_t limit must not wrap.
    Bytes huge;
    PutU16(huge, 1);
    PutU16(huge, 1);
    huge.push_back(0);
    PutU32(huge, 0xFFFFFFFFu);
    huge.push_back(0);
    EXPECT_FALSE(parse(huge).has_value());
}

TEST(PersistentAuthCodecTest, StringListRoundTripsAndIsStrict) {
    TaggedFieldWriter writer(8, 1024, 1024);
    ASSERT_TRUE(writer.PutStringList(1, 0, {"a", "", "bc"}));
    const Bytes encoded = ToBytes(writer.Finish().value());
    std::optional<std::vector<TaggedField>> fields =
        ParseTaggedFields(encoded.data(), encoded.size(), 8, 1024);
    ASSERT_TRUE(fields.has_value());
    const TaggedField &list = (*fields)[0];
    std::optional<std::vector<std::string>> values =
        ParseStringList(list.data, list.size, 8, 16);
    ASSERT_TRUE(values.has_value());
    EXPECT_EQ(*values, (std::vector<std::string>{"a", "", "bc"}));
    for (std::size_t length = 0; length < list.size; ++length) {
        EXPECT_FALSE(ParseStringList(list.data, length, 8, 16).has_value())
            << length;
    }
    EXPECT_FALSE(ParseStringList(list.data, list.size, 2, 16).has_value());
    EXPECT_FALSE(ParseStringList(list.data, list.size, 8, 1).has_value());
}

// ---------------------------------------------------------------------------
// Acquisition context and naming
// ---------------------------------------------------------------------------

TEST(PersistentAuthCodecTest, ContextIsCanonicalAndDeterministic) {
    ContextEncoder first;
    ASSERT_TRUE(first.PutBool(3, true));
    ASSERT_TRUE(first.PutAbsent(1));
    ContextEncoder second;
    ASSERT_TRUE(second.PutAbsent(1));
    ASSERT_TRUE(second.PutBool(3, true));
    const std::vector<uint8_t> a = first.Finish().value();
    const std::vector<uint8_t> b = second.Finish().value();
    const std::vector<uint8_t> expected = {
        0x00, 0x01, 0x00, 0x02, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01};
    EXPECT_EQ(a, expected);
    EXPECT_EQ(a, b);
    EXPECT_TRUE(IsValidContext(a));
    EXPECT_EQ(FingerprintOf(a), FingerprintOf(b));
    EXPECT_NE(FingerprintOf(a), FingerprintOf(TestContext("x")));
}

TEST(PersistentAuthCodecTest, ContextEnforcesBounds) {
    {
        ContextEncoder encoder;
        for (uint16_t id = 1; id <= kMaxContextFields; ++id) {
            ASSERT_TRUE(encoder.PutBool(id, true));
        }
        EXPECT_FALSE(encoder.PutBool(65, true)) << "65th field";
    }
    {
        ContextEncoder encoder;
        EXPECT_TRUE(
            encoder.PutString(1, std::string(kMaxContextFieldBytes, 'a')));
        EXPECT_FALSE(
            encoder.PutString(2, std::string(kMaxContextFieldBytes + 1, 'a')));
    }
    {
        ContextEncoder encoder;
        std::vector<std::string> big(2000, "aa");
        EXPECT_FALSE(encoder.PutStringList(1, big))
            << "encoded list beyond the field bound";
    }
    {
        // 16 fields of 4 KiB plus framing exceed the 64 KiB aggregate.
        ContextEncoder encoder;
        for (uint16_t id = 1; id <= 15; ++id) {
            ASSERT_TRUE(
                encoder.PutString(
                    id, std::string(kMaxContextFieldBytes, 'a')))
                << id;
        }
        EXPECT_FALSE(
            encoder.PutString(
                16, std::string(kMaxContextFieldBytes, 'a')));
        EXPECT_FALSE(encoder.Finish().has_value())
            << "aggregate overflow makes failure sticky";
    }
    {
        ContextEncoder encoder;
        ASSERT_TRUE(encoder.PutBool(1, true));
        ASSERT_TRUE(encoder.PutBool(1, false));
        EXPECT_FALSE(encoder.Finish().has_value()) << "duplicate id";
    }
    std::vector<uint8_t> context = TestContext("v");
    std::vector<uint8_t> wrongVersion = context;
    wrongVersion[1] = 2;
    EXPECT_FALSE(IsValidContext(wrongVersion));
    std::vector<uint8_t> truncated(context.begin(), context.end() - 1);
    EXPECT_FALSE(IsValidContext(truncated));
    EXPECT_FALSE(IsValidContext(std::vector<uint8_t>()));
    EXPECT_FALSE(IsValidContext(std::vector<uint8_t>(kMaxContextBytes + 1, 0)));
}

TEST(PersistentAuthCodecTest, EntryNameIsSaltedHashOfCanonicalContext) {
    const std::vector<uint8_t> context = TestContext("user@example.com");
    SecretBytes salt(kSaltLength);
    for (std::size_t i = 0; i < kSaltLength; ++i) {
        salt.Data()[i] = static_cast<uint8_t>(i);
    }
    std::optional<EntryName> name =
        DeriveEntryName(salt, AuthMethod::BrowserSaml, context);
    ASSERT_TRUE(name.has_value());
    EXPECT_FALSE(name->isSalt);

    Bytes input(salt.Data(), salt.Data() + salt.Size());
    input.push_back(0);
    input.push_back(static_cast<uint8_t>(AuthMethod::BrowserSaml));
    input.insert(input.end(), context.begin(), context.end());
    EXPECT_EQ(name->digest, Sha256(input.data(), input.size()).value());

    EXPECT_EQ(DeriveEntryName(salt, AuthMethod::BrowserSaml, context)->digest,
              name->digest)
        << "deterministic";
    SecretBytes otherSalt(kSaltLength);
    EXPECT_NE(
        DeriveEntryName(otherSalt, AuthMethod::BrowserSaml, context)->digest,
        name->digest);
    EXPECT_NE(
        DeriveEntryName(salt, AuthMethod::BrowserSaml, TestContext("other"))
            ->digest,
        name->digest);
    EXPECT_NE(DeriveEntryName(salt, AuthMethod::BrowserIdc, context)->digest,
              name->digest);
    EXPECT_FALSE(
        DeriveEntryName(SecretBytes(31), AuthMethod::BrowserSaml, context)
            .has_value());

    const std::string suffix = EntryNameSuffix(*name);
    EXPECT_EQ(suffix, "entry." + Hex(name->digest));
    EXPECT_EQ(suffix.find("user"), std::string::npos)
        << "no context data in names";
    EXPECT_EQ(EntryNameSuffix(EntryName::Salt()), "salt");
    EXPECT_STREQ(kCacheNamespacePrefix, "Amazon.Redshift.ODBC.AuthCache.v1.");
}

// ---------------------------------------------------------------------------
// Record
// ---------------------------------------------------------------------------

TEST(PersistentAuthCodecTest, RecordRoundTripsEveryMethod) {
    const Digest fingerprint = FingerprintOf(TestContext("rt"));
    struct Case {
        AuthMethod method;
        AuthState state;
    };
    std::vector<Case> cases;
    cases.push_back({AuthMethod::BrowserSaml, RoleState(9000)});
    cases.push_back({AuthMethod::BrowserAzureAd, RoleState(9000)});
    cases.push_back({AuthMethod::BrowserAzureAdOAuth2,
                     TokenState(CredentialKind::ExternalIdpAccessToken, 9000)});
    cases.push_back(
        {AuthMethod::BrowserIdc,
         TokenState(CredentialKind::IdentityCenterAccessToken, 9000)});
    for (Case &c : cases) {
        std::optional<SecretBytes> record =
            EncodeRecord(c.state, c.method, fingerprint, kWriteId, 100);
        ASSERT_TRUE(record.has_value()) << int(c.method);
        const Bytes bytes = ToBytes(*record);
        EXPECT_EQ(Bytes(bytes.begin(), bytes.begin() + 6),
                  (Bytes{'R', 'S', 'A', 'C', 0, 1}));
        AuthState decoded;
        WriteId writeId{};
        ASSERT_EQ(DecodeRecord(bytes.data(), bytes.size(), c.method,
                               fingerprint, decoded, writeId),
                  RecordStatus::Ok);
        EXPECT_EQ(writeId, kWriteId);
        EXPECT_EQ(decoded.kind, c.state.kind);
        EXPECT_EQ(decoded.expirationUtcMillis, 9000);
        EXPECT_EQ(ToText(decoded.accessKeyId), ToText(c.state.accessKeyId));
        EXPECT_EQ(ToText(decoded.secretAccessKey),
                  ToText(c.state.secretAccessKey));
        EXPECT_EQ(ToText(decoded.sessionToken), ToText(c.state.sessionToken));
        EXPECT_EQ(ToText(decoded.accessToken), ToText(c.state.accessToken));
        EXPECT_EQ(decoded.dbUser, c.state.dbUser);
        EXPECT_EQ(decoded.dbGroups, c.state.dbGroups);
        EXPECT_EQ(decoded.forceLowercase, c.state.forceLowercase);
        EXPECT_EQ(decoded.autoCreate, c.state.autoCreate);
        EXPECT_EQ(decoded.roleArn, c.state.roleArn);
        EXPECT_EQ(decoded.principalArn, c.state.principalArn);
    }
}

TEST(PersistentAuthCodecTest, RecordEncodeRejectsInvalidState) {
    const Digest fp = FingerprintOf(TestContext("enc"));
    EXPECT_FALSE(
        EncodeRecord(RoleState(5000), AuthMethod::BrowserIdc, fp, kWriteId, 1));
    EXPECT_FALSE(EncodeRecord(RoleState(5000), AuthMethod::BrowserSaml, fp,
                              kWriteId, 0));
    EXPECT_FALSE(EncodeRecord(RoleState(5000), AuthMethod::BrowserSaml, fp,
                              kWriteId, 5001));
    EXPECT_TRUE(EncodeRecord(RoleState(5000), AuthMethod::BrowserSaml, fp,
                             kWriteId, 5000));
    EXPECT_FALSE(
        EncodeRecord(RoleState(0), AuthMethod::BrowserSaml, fp, kWriteId, 1));

    AuthState missingArn = RoleState(5000);
    missingArn.roleArn.clear();
    EXPECT_FALSE(
        EncodeRecord(missingArn, AuthMethod::BrowserSaml, fp, kWriteId, 1));

    AuthState mixed =
        TokenState(CredentialKind::IdentityCenterAccessToken, 5000);
    mixed.sessionToken = SecretBytes::FromString("x");
    EXPECT_FALSE(EncodeRecord(mixed, AuthMethod::BrowserIdc, fp, kWriteId, 1));

    AuthState mixedRole = RoleState(5000);
    mixedRole.accessToken = SecretBytes::FromString("x");
    EXPECT_FALSE(
        EncodeRecord(mixedRole, AuthMethod::BrowserSaml, fp, kWriteId, 1));
    AuthState tooManyGroups = RoleState(5000);
    tooManyGroups.dbGroups.assign(kMaxFinalContextGroups + 1, "g");
    EXPECT_FALSE(
        EncodeRecord(tooManyGroups, AuthMethod::BrowserSaml, fp, kWriteId, 1));
    AuthState longText = RoleState(5000);
    longText.dbUser.assign(kMaxFinalContextTextBytes + 1, 'x');
    EXPECT_FALSE(
        EncodeRecord(longText, AuthMethod::BrowserSaml, fp, kWriteId, 1));

    AuthState largest =
        TokenState(CredentialKind::IdentityCenterAccessToken, 5000);
    largest.accessToken = SecretBytes(kMaxSecretFieldBytes);
    std::optional<SecretBytes> record =
        EncodeRecord(largest, AuthMethod::BrowserIdc, fp, kWriteId, 1);
    ASSERT_TRUE(record.has_value()) << "48 KiB secret fits";
    EXPECT_LE(record->Size(), kMaxRecordBytes);
    largest.accessToken = SecretBytes(kMaxSecretFieldBytes + 1);
    EXPECT_FALSE(
        EncodeRecord(largest, AuthMethod::BrowserIdc, fp, kWriteId, 1));

    // Three 20 KiB secrets each fit but the record exceeds 64 KiB.
    AuthState aggregate = RoleState(5000);
    aggregate.accessKeyId = SecretBytes(20 * 1024);
    aggregate.secretAccessKey = SecretBytes(20 * 1024);
    aggregate.sessionToken = SecretBytes(30 * 1024);
    EXPECT_FALSE(
        EncodeRecord(aggregate, AuthMethod::BrowserSaml, fp, kWriteId, 1));
}

TEST(PersistentAuthCodecTest, RecordDecodeClassifiesEnvelope) {
    const Digest fp = FingerprintOf(TestContext("env"));
    const Bytes record = EncodeRole(fp);
    ASSERT_EQ(Decode(record, fp), RecordStatus::Ok);

    Bytes newer = record;
    newer[5] = 2;
    EXPECT_EQ(Decode(newer, fp), RecordStatus::Unsupported);
    Bytes newerGarbage = {'R', 'S', 'A', 'C', 0x01, 0x00, 0xFF};
    EXPECT_EQ(Decode(newerGarbage, fp), RecordStatus::Unsupported);
    Bytes zero = record;
    zero[5] = 0;
    EXPECT_EQ(Decode(zero, fp), RecordStatus::Malformed);
    Bytes magic = record;
    magic[0] = 'X';
    EXPECT_EQ(Decode(magic, fp), RecordStatus::Malformed);
    for (std::size_t length = 0; length < record.size(); ++length) {
        EXPECT_EQ(Decode(Bytes(record.begin(), record.begin() + length), fp),
                  RecordStatus::Malformed)
            << length;
    }
    Bytes trailing = record;
    trailing.push_back(0);
    EXPECT_EQ(Decode(trailing, fp), RecordStatus::Malformed);
    EXPECT_EQ(Decode(Bytes(kMaxRecordBytes + 1, 0), fp),
              RecordStatus::Malformed);
}

TEST(PersistentAuthCodecTest, RecordDecodeRejectsSubstitutionAndMismatches) {
    const Digest fp = FingerprintOf(TestContext("a"));
    const Digest other = FingerprintOf(TestContext("b"));
    const Bytes record = EncodeRole(fp);
    EXPECT_EQ(Decode(record, other), RecordStatus::Malformed)
        << "context substitution";
    EXPECT_EQ(Decode(record, fp, AuthMethod::BrowserAzureAd),
              RecordStatus::Malformed)
        << "method mismatch";
    EXPECT_EQ(Decode(record, fp, AuthMethod::BrowserIdc),
              RecordStatus::Malformed);
    EXPECT_EQ(Decode(record, fp, static_cast<AuthMethod>(99)),
              RecordStatus::Malformed);
}

TEST(PersistentAuthCodecTest, RecordDecodeEnforcesRequiredAndCriticalFields) {
    const Digest fp = FingerprintOf(TestContext("fields"));
    const auto fields = TopFields(EncodeRole(fp));
    ASSERT_EQ(fields.size(), 9u);
    EXPECT_EQ(Decode(Envelope(1, fields), fp), RecordStatus::Ok);

    for (std::size_t drop = 0; drop < fields.size(); ++drop) {
        auto missing = fields;
        missing.erase(missing.begin() + static_cast<std::ptrdiff_t>(drop));
        EXPECT_EQ(Decode(Envelope(1, missing), fp), RecordStatus::Malformed)
            << drop;

        auto noncritical = fields;
        noncritical[drop].second.first = 0;
        EXPECT_EQ(Decode(Envelope(1, noncritical), fp), RecordStatus::Malformed)
            << drop;

        auto absent = fields;
        absent[drop].second = {kFieldFlagCritical | kFieldFlagAbsent, Bytes()};
        EXPECT_EQ(Decode(Envelope(1, absent), fp), RecordStatus::Malformed)
            << drop;
    }

    auto unknownCritical = fields;
    unknownCritical.push_back({200, {kFieldFlagCritical, Bytes{1}}});
    EXPECT_EQ(Decode(Envelope(1, unknownCritical), fp),
              RecordStatus::Malformed);

    auto unknownOptional = fields;
    unknownOptional.push_back({200, {0, Bytes{1}}});
    EXPECT_EQ(Decode(Envelope(1, unknownOptional), fp), RecordStatus::Ok);

    auto newerContext = fields;
    newerContext[0].second.second = Bytes{0, 2};
    EXPECT_EQ(Decode(Envelope(1, newerContext), fp), RecordStatus::Unsupported);
    auto zeroContext = fields;
    zeroContext[0].second.second = Bytes{0, 0};
    EXPECT_EQ(Decode(Envelope(1, zeroContext), fp), RecordStatus::Malformed);

    auto wrongLength = fields;
    wrongLength[3].second.second.pop_back();
    EXPECT_EQ(Decode(Envelope(1, wrongLength), fp), RecordStatus::Malformed);

    auto wrongKind = fields;
    wrongKind[2].second.second = Bytes{0, 3};
    EXPECT_EQ(Decode(Envelope(1, wrongKind), fp), RecordStatus::Malformed);
}

TEST(PersistentAuthCodecTest, RecordDecodeRejectsImpossibleTimestamps) {
    const Digest fp = FingerprintOf(TestContext("time"));
    auto fields = TopFields(EncodeRole(fp));
    auto rewrite = [&](std::size_t index, int64_t value) {
        auto copy = fields;
        Bytes v;
        for (int i = 0; i < 8; ++i) {
            v.push_back(static_cast<uint8_t>(static_cast<uint64_t>(value) >>
                                             (56 - 8 * i)));
        }
        copy[index].second.second = v;
        return Decode(Envelope(1, copy), fp);
    };
    EXPECT_EQ(rewrite(5, 0), RecordStatus::Malformed) << "created zero";
    EXPECT_EQ(rewrite(5, -1), RecordStatus::Malformed);
    EXPECT_EQ(rewrite(5, 6000), RecordStatus::Malformed)
        << "created after expiration";
    EXPECT_EQ(rewrite(6, 0), RecordStatus::Malformed) << "expiration zero";
    EXPECT_EQ(rewrite(5, 5000), RecordStatus::Ok)
        << "created equal to expiration";
}

TEST(PersistentAuthCodecTest, RecordDecodeLeavesOutputsUntouchedOnFailure) {
    const Digest fp = FingerprintOf(TestContext("partial"));
    Bytes record = EncodeRole(fp);
    const std::size_t total = record.size();
    for (std::size_t i = 0; i < total; ++i) {
        Bytes mutated = record;
        mutated[i] ^= 0x5A;
        AuthState out =
            TokenState(CredentialKind::IdentityCenterAccessToken, 42);
        WriteId writeId{};
        writeId.fill(0xEE);
        const RecordStatus status =
            DecodeRecord(mutated.data(), mutated.size(),
                         AuthMethod::BrowserSaml, fp, out, writeId);
        if (status != RecordStatus::Ok) {
            EXPECT_EQ(out.kind, CredentialKind::IdentityCenterAccessToken) << i;
            EXPECT_EQ(out.expirationUtcMillis, 42) << i;
            EXPECT_EQ(ToText(out.accessToken), "access-token") << i;
            EXPECT_EQ(writeId[0], 0xEE) << i;
        } else {
            // Only value bytes of an unauthenticated field may change silently.
            EXPECT_EQ(out.kind, CredentialKind::AwsRoleSession) << i;
        }
    }
}

TEST(PersistentAuthCodecTest, RecordDecodeValidatesNestedPayloadAndContext) {
    const Digest fp = FingerprintOf(TestContext("nested"));
    auto fields = TopFields(EncodeRole(fp));
    // Payload with a token field next to role session fields.
    TaggedFieldWriter payload(8, 4096, 4096);
    ASSERT_TRUE(payload.PutString(1, kFieldFlagCritical, "a"));
    ASSERT_TRUE(payload.PutString(2, kFieldFlagCritical, "b"));
    ASSERT_TRUE(payload.PutString(3, kFieldFlagCritical, "c"));
    ASSERT_TRUE(payload.PutString(5, kFieldFlagCritical, "t"));
    auto mixed = fields;
    mixed[7].second.second = ToBytes(payload.Finish().value());
    EXPECT_EQ(Decode(Envelope(1, mixed), fp), RecordStatus::Malformed);

    // Final context with an out of range boolean.
    TaggedFieldWriter context(8, 4096, 4096);
    ASSERT_TRUE(context.PutU16(1, kFieldFlagCritical, 1));
    ASSERT_TRUE(context.PutString(2, kFieldFlagCritical, "u"));
    ASSERT_TRUE(context.PutStringList(3, kFieldFlagCritical, {}));
    const uint8_t two = 2;
    ASSERT_TRUE(context.Put(4, kFieldFlagCritical, &two, 1));
    ASSERT_TRUE(context.PutBool(5, kFieldFlagCritical, false));
    ASSERT_TRUE(context.PutString(6, kFieldFlagCritical, "r"));
    ASSERT_TRUE(context.PutString(7, kFieldFlagCritical, "p"));
    auto badBool = fields;
    badBool[8].second.second = ToBytes(context.Finish().value());
    EXPECT_EQ(Decode(Envelope(1, badBool), fp), RecordStatus::Malformed);

    TaggedFieldWriter autoCreate(8, 4096, 4096);
    ASSERT_TRUE(autoCreate.PutU16(1, kFieldFlagCritical, 1));
    ASSERT_TRUE(autoCreate.PutString(2, kFieldFlagCritical, "u"));
    ASSERT_TRUE(autoCreate.PutStringList(3, kFieldFlagCritical, {}));
    ASSERT_TRUE(autoCreate.PutBool(4, kFieldFlagCritical, true));
    ASSERT_TRUE(autoCreate.Put(5, kFieldFlagCritical, &two, 1));
    ASSERT_TRUE(autoCreate.PutString(6, kFieldFlagCritical, "r"));
    ASSERT_TRUE(autoCreate.PutString(7, kFieldFlagCritical, "p"));
    badBool = fields;
    badBool[8].second.second = ToBytes(autoCreate.Finish().value());
    EXPECT_EQ(Decode(Envelope(1, badBool), fp), RecordStatus::Malformed);

    // Native final context paired with a role session.
    TaggedFieldWriter native(8, 4096, 4096);
    ASSERT_TRUE(native.PutU16(1, kFieldFlagCritical, 2));
    auto wrongPair = fields;
    wrongPair[8].second.second = ToBytes(native.Finish().value());
    EXPECT_EQ(Decode(Envelope(1, wrongPair), fp), RecordStatus::Malformed);
}

// ---------------------------------------------------------------------------
// Credential Manager frame
// ---------------------------------------------------------------------------

namespace {

struct OwnedFrame final {
    CredentialFrame::BuiltFrame built;
    std::vector<CredentialFrame::SegmentView> segments;
    CredentialFrame::FrameView view;
};

void ViewFrame(OwnedFrame &io) {
    io.segments.clear();
    for (std::size_t i = 0; i < io.built.values.size(); ++i) {
        CredentialFrame::SegmentView s;
        s.keyword = io.built.keywords[i].c_str();
        s.keywordLength = io.built.keywords[i].size();
        s.value = io.built.values[i].Data();
        s.valueSize = io.built.values[i].Size();
        io.segments.push_back(s);
    }
    io.view.blob = io.built.blob.Data();
    io.view.blobSize = io.built.blob.Size();
    io.view.segments = io.segments.empty() ? nullptr : io.segments.data();
    io.view.segmentCount = io.segments.size();
}

Bytes Ciphertext(std::size_t in_size) {
    Bytes bytes(in_size);
    for (std::size_t i = 0; i < in_size; ++i) {
        bytes[i] = static_cast<uint8_t>(i * 31 + 7);
    }
    return bytes;
}

} // namespace

TEST(PersistentAuthCodecTest, CredentialFrameSegmentsAtEveryEdge) {
    struct Case {
        std::size_t size;
        std::size_t blob;
        std::size_t attributes;
        std::size_t last;
    };
    const Case cases[] = {
        {1, 53, 0, 0},
        {2508, 2560, 0, 0},
        {2509, 2560, 1, 1},
        {2508 + 256, 2560, 1, 256},
        {2508 + 257, 2560, 2, 1},
        {18892 - 1, 2560, 64, 255},
        {18892, 2560, 64, 256},
    };
    for (const Case &c : cases) {
        const Bytes ciphertext = Ciphertext(c.size);
        OwnedFrame frame;
        ASSERT_TRUE(CredentialFrame::BuildFrame(
            ciphertext.data(), ciphertext.size(), frame.built))
            << c.size;
        ViewFrame(frame);
        EXPECT_EQ(frame.built.blob.Size(), c.blob) << c.size;
        ASSERT_EQ(frame.built.values.size(), c.attributes) << c.size;
        if (c.attributes > 0) {
            EXPECT_EQ(frame.built.values.back().Size(), c.last) << c.size;
            EXPECT_EQ(frame.built.keywords.front(), u"p000");
            EXPECT_EQ(frame.built.keywords.back(),
                      CredentialFrame::SegmentKeyword(c.attributes - 1));
        }
        EXPECT_LE(frame.built.blob.Size(), CredentialFrame::kBlobLimit);
        SecretBytes parsed;
        ASSERT_EQ(
            CredentialFrame::ParseFrame(frame.view, parsed),
            CredentialFrame::ParseStatus::Ok)
            << c.size;
        EXPECT_EQ(ToBytes(parsed), ciphertext) << c.size;
    }
    CredentialFrame::BuiltFrame tooLarge;
    const Bytes over = Ciphertext(18893);
    EXPECT_FALSE(
        CredentialFrame::BuildFrame(over.data(), over.size(), tooLarge))
        << "never truncated";
    EXPECT_TRUE(tooLarge.blob.Empty());
    EXPECT_FALSE(CredentialFrame::BuildFrame(over.data(), 0, tooLarge));
    EXPECT_FALSE(CredentialFrame::BuildFrame(nullptr, 10, tooLarge));
}

TEST(PersistentAuthCodecTest, CredentialFrameKeywordsAreExact) {
    EXPECT_EQ(CredentialFrame::SegmentKeyword(0), u"p000");
    EXPECT_EQ(CredentialFrame::SegmentKeyword(63), u"p063");
    EXPECT_TRUE(CredentialFrame::SegmentKeyword(64).empty());
    const std::u16string good = u"p042";
    EXPECT_EQ(CredentialFrame::ParseSegmentKeyword(good.c_str(), good.size()),
              std::optional<std::size_t>(42));
    for (const std::u16string bad :
         {u"p064", u"q000", u"p00", u"p0000", u"p0a0", u"P000"}) {
        EXPECT_FALSE(CredentialFrame::ParseSegmentKeyword(
                         bad.c_str(), bad.size())
                         .has_value());
    }
    EXPECT_FALSE(CredentialFrame::ParseSegmentKeyword(nullptr, 4).has_value());
}

TEST(PersistentAuthCodecTest, CredentialFrameParseAcceptsAnyAttributeOrder) {
    const Bytes ciphertext = Ciphertext(3000);
    OwnedFrame frame;
    ASSERT_TRUE(CredentialFrame::BuildFrame(
        ciphertext.data(), ciphertext.size(), frame.built));
    ViewFrame(frame);
    std::reverse(frame.segments.begin(), frame.segments.end());
    SecretBytes parsed;
    ASSERT_EQ(CredentialFrame::ParseFrame(frame.view, parsed),
              CredentialFrame::ParseStatus::Ok);
    EXPECT_EQ(ToBytes(parsed), ciphertext);
}

TEST(PersistentAuthCodecTest, CredentialFrameParseRejectsCorruption) {
    const Bytes ciphertext = Ciphertext(3100);
    auto check = [&](const std::function<void(OwnedFrame &)> &mutate,
                     CredentialFrame::ParseStatus expected, const char *what) {
        OwnedFrame frame;
        ASSERT_TRUE(CredentialFrame::BuildFrame(
            ciphertext.data(), ciphertext.size(), frame.built));
        ViewFrame(frame);
        mutate(frame);
        SecretBytes parsed = SecretBytes::FromString("untouched");
        EXPECT_EQ(CredentialFrame::ParseFrame(frame.view, parsed), expected)
            << what;
        if (expected != CredentialFrame::ParseStatus::Ok) {
            EXPECT_EQ(ToText(parsed), "untouched") << what;
        }
    };
    check([](OwnedFrame &) {}, CredentialFrame::ParseStatus::Ok, "baseline");
    check([](OwnedFrame &f) { f.built.blob.Data()[0] ^= 1; },
          CredentialFrame::ParseStatus::Malformed, "magic");
    check([](OwnedFrame &f) { f.built.blob.Data()[9] = 2; },
          CredentialFrame::ParseStatus::Unsupported, "newer version");
    check([](OwnedFrame &f) { f.built.blob.Data()[9] = 0; },
          CredentialFrame::ParseStatus::Malformed, "version zero");
    check([](OwnedFrame &f) { f.built.blob.Data()[11] = 53; },
          CredentialFrame::ParseStatus::Malformed, "header size");
    check([](OwnedFrame &f) { f.built.blob.Data()[15] += 1; },
          CredentialFrame::ParseStatus::Malformed, "declared length");
    check([](OwnedFrame &f) { f.built.blob.Data()[17] += 1; },
          CredentialFrame::ParseStatus::Malformed, "segment count");
    check([](OwnedFrame &f) { f.built.blob.Data()[19] = 1; },
          CredentialFrame::ParseStatus::Malformed, "reserved");
    check([](OwnedFrame &f) { f.built.blob.Data()[30] ^= 1; },
          CredentialFrame::ParseStatus::Malformed, "checksum");
    check([](OwnedFrame &f) { f.built.blob.Data()[100] ^= 1; },
          CredentialFrame::ParseStatus::Malformed, "first segment byte");
    check([](OwnedFrame &f) { f.built.values[1].Data()[0] ^= 1; },
          CredentialFrame::ParseStatus::Malformed, "attribute byte");
    check([](OwnedFrame &f) { f.segments[0].flags = 1; },
          CredentialFrame::ParseStatus::Malformed, "flags");
    check([](OwnedFrame &f) { f.segments[1].keyword = f.segments[0].keyword; },
          CredentialFrame::ParseStatus::Malformed, "duplicate keyword");
    check([](OwnedFrame &f) { f.segments[1].valueSize -= 1; },
          CredentialFrame::ParseStatus::Malformed, "short attribute");
    check([](OwnedFrame &f) { f.view.segmentCount -= 1; },
          CredentialFrame::ParseStatus::Malformed, "missing attribute");
    check([](OwnedFrame &f) { f.view.segments = nullptr; },
          CredentialFrame::ParseStatus::Malformed, "null attributes");
    check([](OwnedFrame &f) { f.view.blobSize -= 1; },
          CredentialFrame::ParseStatus::Malformed, "short blob");
    check([](OwnedFrame &f) { f.view.blobSize = 9; },
          CredentialFrame::ParseStatus::Malformed, "tiny blob");
    check([](OwnedFrame &f) { f.view.blob = nullptr; },
          CredentialFrame::ParseStatus::Malformed, "null blob");
}

TEST(PersistentAuthCodecTest,
     CredentialFrameRawIdentityCoversGenerationAndBounds) {
    const Bytes ciphertext = Ciphertext(2700);
    OwnedFrame frame;
    ASSERT_TRUE(CredentialFrame::BuildFrame(
        ciphertext.data(), ciphertext.size(), frame.built));
    ViewFrame(frame);
    const Bytes metadata = {1, 2, 3};
    const std::optional<Digest> base = CredentialFrame::RawFrameIdentity(
        frame.view, metadata.data(), metadata.size());
    ASSERT_TRUE(base.has_value());
    EXPECT_EQ(CredentialFrame::RawFrameIdentity(
                  frame.view, metadata.data(), metadata.size()),
              base);

    const Bytes otherMetadata = {1, 2, 4};
    EXPECT_NE(CredentialFrame::RawFrameIdentity(
                  frame.view, otherMetadata.data(), otherMetadata.size()),
              base);
    frame.built.values[0].Data()[0] ^= 1;
    EXPECT_NE(CredentialFrame::RawFrameIdentity(
                  frame.view, metadata.data(), metadata.size()),
              base);
    frame.built.values[0].Data()[0] ^= 1;
    frame.segments[0].flags = 7;
    EXPECT_NE(CredentialFrame::RawFrameIdentity(
                  frame.view, metadata.data(), metadata.size()),
              base);
    frame.segments[0].flags = 0;

    CredentialFrame::FrameView oversized = frame.view;
    oversized.blobSize = CredentialFrame::kBlobLimit + 1;
    EXPECT_FALSE(
        CredentialFrame::RawFrameIdentity(oversized, nullptr, 0).has_value());
    oversized = frame.view;
    oversized.segmentCount = CredentialFrame::kAttributeLimit + 1;
    EXPECT_FALSE(
        CredentialFrame::RawFrameIdentity(oversized, nullptr, 0).has_value());
    frame.segments[0].keywordLength = CredentialFrame::kKeywordUnitLimit + 1;
    EXPECT_FALSE(CredentialFrame::RawFrameIdentity(frame.view, nullptr, 0)
                     .has_value())
        << "unterminated";
    frame.segments[0].keywordLength = 4;
    frame.segments[0].valueSize = CredentialFrame::kAttributeValueLimit + 1;
    EXPECT_FALSE(CredentialFrame::RawFrameIdentity(frame.view, nullptr, 0)
                     .has_value());
    frame.segments[0].valueSize = 256;
    frame.segments[0].value = nullptr;
    EXPECT_FALSE(CredentialFrame::RawFrameIdentity(frame.view, nullptr, 0)
                     .has_value());
    EXPECT_FALSE(CredentialFrame::RawFrameIdentity(
                     CredentialFrame::FrameView(), nullptr, 1)
                     .has_value());
}
