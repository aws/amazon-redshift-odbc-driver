/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _AUTHCACHENORMALIZE_H_
#define _AUTHCACHENORMALIZE_H_

#include "AuthCacheAscii.h"
#include "PersistentAuthCacheCodec.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace Redshift {
namespace IamSupport {
namespace AuthCache {
namespace Normalize {

/** Deliberately trims only ASCII spaces and tabs. */
inline std::string_view TrimAscii(std::string_view in_value) noexcept {
    std::size_t begin = 0;
    std::size_t end = in_value.size();
    while (begin < end &&
           (in_value[begin] == ' ' || in_value[begin] == '\t')) {
        ++begin;
    }
    while (end > begin &&
           (in_value[end - 1] == ' ' || in_value[end - 1] == '\t')) {
        --end;
    }
    return in_value.substr(begin, end - begin);
}

/**
 * Trims the same whitespace set the acquisition path trims, carriage return
 * and line feed included. Values that reach the driver from a file or an
 * environment variable often carry a trailing line ending, and a field that
 * authenticates after trimming must stay eligible for the cache.
 */
inline std::string_view TrimAsciiWhitespace(std::string_view in_value) noexcept {
    std::size_t begin = 0;
    std::size_t end = in_value.size();
    const auto isSpace = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (begin < end && isSpace(in_value[begin])) {
        ++begin;
    }
    while (end > begin && isSpace(in_value[end - 1])) {
        --end;
    }
    return in_value.substr(begin, end - begin);
}

/** Control characters would make printable identifiers ambiguous. */
inline bool ContainsAsciiControl(std::string_view in_value) noexcept {
    return std::any_of(in_value.begin(), in_value.end(), [](unsigned char c) {
        return c <= 0x1F || c == 0x7F;
    });
}

/** Rejects a field that cannot be encoded inside one tagged field. */
inline bool IsBounded(std::string_view in_value) noexcept {
    return in_value.size() <= kMaxContextFieldBytes;
}

/** Only ASCII letters are folded; all other bytes remain exact. */
inline std::string LowerAscii(std::string_view in_value) {
    std::string result(in_value);
    std::transform(result.begin(), result.end(), result.begin(),
                   AsciiCase::LowercaseCharacter);
    return result;
}

/** Compares a prefix without allocating and without locale dependence. */
inline bool StartsWithIgnoreCase(std::string_view in_value,
                                 std::string_view in_prefix) noexcept {
    if (in_value.size() < in_prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < in_prefix.size(); ++i) {
        if (AsciiCase::LowercaseCharacter(
                static_cast<unsigned char>(in_value[i])) !=
            AsciiCase::LowercaseCharacter(
                static_cast<unsigned char>(in_prefix[i]))) {
            return false;
        }
    }
    return true;
}

/**
 * A host must be a bare DNS name: path, query, fragment, user-information and
 * space delimiters all mean the caller passed something wider than a host.
 */
constexpr std::string_view kForbiddenHostChars = "/?#@ ";

/** Trims, validates, and lowercases one DNS-style endpoint host. */
inline std::optional<std::string> NormalizeHost(std::string_view in_value) {
    const std::string_view value = TrimAscii(in_value);
    if (value.empty() || !IsBounded(value) || ContainsAsciiControl(value) ||
        value.find_first_of(kForbiddenHostChars) !=
            std::string_view::npos) {
        return std::nullopt;
    }
    return LowerAscii(value);
}

} // namespace Normalize
} // namespace AuthCache
} // namespace IamSupport
} // namespace Redshift

#endif
