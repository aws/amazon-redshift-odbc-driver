/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#include "common.h"
#include "rsodbc_setup/rs_dsn_attributes.h"

namespace {

const char *EffectiveValue(const char *attributes, const char *stored) {
    const char *supplied =
        rs_dsn_find_attribute(attributes, "EnablePersistentCache");
    return supplied != nullptr ? supplied : stored;
}

} // namespace

TEST(ConfigDsnAttributeTest, ExplicitDisableOverridesStoredEnable) {
    const char attributes[] =
        "DSN=cache-test\0EnablePersistentCache=0\0";

    EXPECT_STREQ(EffectiveValue(attributes, "1"), "0");
}

TEST(ConfigDsnAttributeTest, ExplicitEnableOverridesStoredDisable) {
    const char attributes[] =
        "DSN=cache-test\0enablepersistentcache=1\0";

    EXPECT_STREQ(EffectiveValue(attributes, "0"), "1");
}

TEST(ConfigDsnAttributeTest, OmittedValuePreservesStoredSetting) {
    const char attributes[] = "DSN=cache-test\0Description=test\0";

    EXPECT_STREQ(EffectiveValue(attributes, "1"), "1");
    EXPECT_STREQ(EffectiveValue(attributes, "0"), "0");
}

TEST(ConfigDsnAttributeTest, ExplicitEmptyValueDisablesStoredEnable) {
    const char attributes[] =
        "DSN=cache-test\0EnablePersistentCache=\0";

    const char *effective = EffectiveValue(attributes, "1");
    ASSERT_NE(effective, nullptr);
    EXPECT_STREQ(effective, "");
    EXPECT_FALSE(rs_dsn_boolean_value_is_true(effective));
}

TEST(ConfigDsnAttributeTest, LastExplicitValueWins) {
    const char attributes[] =
        "EnablePersistentCache=1\0EnablePersistentCache=0\0";

    EXPECT_STREQ(EffectiveValue(attributes, "1"), "0");
}

TEST(ConfigDsnAttributeTest, PersistentCacheBooleanMatchesDriverParser) {
    EXPECT_TRUE(rs_dsn_boolean_value_is_true("1"));
    EXPECT_TRUE(rs_dsn_boolean_value_is_true("true"));
    EXPECT_TRUE(rs_dsn_boolean_value_is_true("TRUE"));
    EXPECT_FALSE(rs_dsn_boolean_value_is_true("0"));
    EXPECT_FALSE(rs_dsn_boolean_value_is_true("false"));
    EXPECT_FALSE(rs_dsn_boolean_value_is_true(""));
    EXPECT_FALSE(rs_dsn_boolean_value_is_true(nullptr));
}

TEST(ConfigDsnAttributeTest, PropertySheetWritesOnlyAfterApply) {
    EXPECT_FALSE(rs_dsn_property_sheet_was_applied(-1));
    EXPECT_FALSE(rs_dsn_property_sheet_was_applied(0));
    EXPECT_TRUE(rs_dsn_property_sheet_was_applied(1));
}
