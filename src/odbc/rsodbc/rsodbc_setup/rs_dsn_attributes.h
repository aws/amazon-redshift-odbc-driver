/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef RS_DSN_ATTRIBUTES_H
#define RS_DSN_ATTRIBUTES_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * Pure ConfigDSN and PropertySheet helpers shared by the Windows setup module
 * and its unit tests. Keeping them header-only avoids linking the setup UI and
 * registry-writing code into the driver test executable.
 */

/**
 * Returns the last value explicitly named in a NUL-separated ConfigDSN
 * attribute list. Attribute names use ASCII case-insensitive comparison.
 */
static const char *rs_dsn_find_attribute(const char *attribute_list,
                                         const char *attribute_name)
{
    const char *entry;
    const char *found = NULL;
    size_t name_length;

    if (attribute_list == NULL || attribute_name == NULL ||
        attribute_name[0] == '\0')
        return NULL;

    name_length = strlen(attribute_name);
    for (entry = attribute_list; *entry; entry += strlen(entry) + 1)
    {
        const char *equals = strchr(entry, '=');
        size_t i;

        if (equals == NULL || (size_t)(equals - entry) != name_length)
            continue;

        for (i = 0; i < name_length; ++i)
        {
            unsigned char left = (unsigned char)entry[i];
            unsigned char right = (unsigned char)attribute_name[i];

            if (left >= 'A' && left <= 'Z')
                left = (unsigned char)(left + ('a' - 'A'));
            if (right >= 'A' && right <= 'Z')
                right = (unsigned char)(right + ('a' - 'A'));
            if (left != right)
                break;
        }
        if (i == name_length)
            found = equals + 1;
    }
    return found;
}

/** Matches the driver's accepted true values: 1 or case-insensitive true. */
static int rs_dsn_boolean_value_is_true(const char *value)
{
    return value != NULL &&
           (strcmp(value, "1") == 0 ||
            ((value[0] == 't' || value[0] == 'T') &&
             (value[1] == 'r' || value[1] == 'R') &&
             (value[2] == 'u' || value[2] == 'U') &&
             (value[3] == 'e' || value[3] == 'E') && value[4] == '\0'));
}

/** Returns true only when PropertySheet reports Apply or OK. */
static int rs_dsn_property_sheet_was_applied(intptr_t result)
{
    return result > 0;
}

#endif /* RS_DSN_ATTRIBUTES_H */
