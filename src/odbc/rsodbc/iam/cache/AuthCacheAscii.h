/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _AUTHCACHEASCII_H_
#define _AUTHCACHEASCII_H_

namespace Redshift {
namespace IamSupport {
namespace AuthCache {
namespace AsciiCase {

/** Lowercases ASCII A-Z while preserving every other byte. */
inline char LowercaseCharacter(unsigned char in_value) noexcept {
    return static_cast<char>(in_value >= 'A' && in_value <= 'Z'
                                 ? in_value + ('a' - 'A')
                                 : in_value);
}

} // namespace AsciiCase
} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift

#endif
