#ifndef _CACHE_KEY_ENCODER_H_
#define _CACHE_KEY_ENCODER_H_

#include "rs_string.h"

#include <openssl/sha.h>

#include <string>

namespace Redshift
{
namespace IamSupport
{
    /// @brief Builds the keys used by the driver's credential caches.
    ///
    /// A cache key has to identify the complete set of connection parameters that decide
    /// which credentials a connection receives. Two requirements follow from that:
    ///
    /// - The encoding has to be unambiguous. Appending values one after another lets the
    ///   boundary between two adjacent components move, so ("ab", "c") and ("a", "bc")
    ///   produce the same key. Every component is therefore length-prefixed as
    ///   "<byte length>:<bytes>", and the length rather than the content delimits the
    ///   component. An absent component is encoded as "-1:" so that "not set" never
    ///   encodes the same as "set to the empty string".
    ///
    /// - Components may hold passwords, client secrets and tokens. The encoded form is
    ///   hashed with SHA-256, so those values are not held as map keys for the life of the
    ///   loaded driver, and the key stays a fixed size however large the components are.
    ///   The encoder clears its buffer before releasing it, both when it grows and when
    ///   the encoder goes out of scope, so what it accumulated is not left behind in
    ///   released memory either.
    ///
    /// This encoder takes bytes, so that it stays free of dependencies and can be used
    /// from anywhere the caches are. A wide value must reach it as its own raw bytes, through
    /// AddWideCacheKeyComponent in CredentialCacheKey.h, and must not be converted first:
    /// IAMUtils::convertToUTF8 returns the empty string for every input it cannot represent,
    /// which would put "not set", "converts to nothing" and each distinct value whose
    /// conversion fails onto one component.
    ///
    /// Usage:
    /// @code
    ///     CacheKeyEncoder encoder;
    ///     encoder.Add(host).Add(user).AddNumber(port);
    ///     rs_string key = encoder.Encode();
    /// @endcode
    class CacheKeyEncoder
    {
    public:
        /// @brief Constructor.
        CacheKeyEncoder()
        {
            /* Enough for a connection that supplies no tokens, so that the common case
               accumulates into one buffer. */
            m_encoded.reserve(INITIAL_CAPACITY);
        }

        /// @brief Destructor. Clears the accumulated components.
        ~CacheKeyEncoder()
        {
            Clear(m_encoded);
        }

        /// @brief Append a UTF-8 component.
        ///
        /// @param in_value     The component value.
        ///
        /// @return This encoder, to allow chaining.
        CacheKeyEncoder& Add(const rs_string& in_value)
        {
            const rs_string length = std::to_string(in_value.size());

            Append(length.data(), length.size());
            Append(":", 1);
            Append(in_value.data(), in_value.size());
            ++m_componentCount;

            return *this;
        }

        /// @brief Append a numeric component, encoded as its decimal representation.
        ///
        /// @param in_value     The component value.
        ///
        /// @return This encoder, to allow chaining.
        CacheKeyEncoder& AddNumber(long long in_value)
        {
            return Add(std::to_string(in_value));
        }

        /// @brief Append a boolean component.
        ///
        /// @param in_value     The component value.
        ///
        /// @return This encoder, to allow chaining.
        CacheKeyEncoder& AddBool(bool in_value)
        {
            return Add(in_value ? rs_string("1") : rs_string("0"));
        }

        /// @brief Append a component that has no value.
        ///
        /// Encodes distinctly from any value, including the empty string.
        ///
        /// @return This encoder, to allow chaining.
        CacheKeyEncoder& AddAbsent()
        {
            /* No value still encodes a length, so it cannot collide with the encoding of
               any value, including the empty string. */
            Append("-1:", 3);
            ++m_componentCount;

            return *this;
        }

        /// @brief Hash the components appended so far.
        ///
        /// @return A fixed length, lower-case hexadecimal key.
        rs_string Encode() const
        {
            static const char HEX_DIGITS[] = "0123456789abcdef";

            unsigned char digest[SHA256_DIGEST_LENGTH];
            SHA256(
                reinterpret_cast<const unsigned char*>(m_encoded.data()),
                m_encoded.size(),
                digest);

            rs_string key;
            key.reserve(SHA256_DIGEST_LENGTH * 2);

            for (size_t i = 0; i < SHA256_DIGEST_LENGTH; ++i)
            {
                key += HEX_DIGITS[(digest[i] >> 4) & 0x0F];
                key += HEX_DIGITS[digest[i] & 0x0F];
            }

            return key;
        }

        /// @brief The number of components appended so far.
        ///
        /// @return The component count.
        size_t GetComponentCount() const
        {
            return m_componentCount;
        }

        /// Capacity reserved up front. Public so that a test exercising the growth path can
        /// size its input from it rather than from a literal that silently stops exceeding
        /// the buffer if this is raised.
        static constexpr size_t INITIAL_CAPACITY = 1024;

    private:

        /// @brief Append raw bytes, growing the buffer by hand.
        ///
        /// Grown by hand so that a buffer being left behind is cleared before it is
        /// released: what has been accumulated holds the values the key is built from,
        /// some of which are passwords and tokens.
        ///
        /// @param in_data      The bytes to append.
        /// @param in_length    The number of bytes to append.
        void Append(const char* in_data, size_t in_length)
        {
            if (m_encoded.size() + in_length > m_encoded.capacity())
            {
                rs_string grown;
                grown.reserve((m_encoded.size() + in_length) * 2);
                grown.append(m_encoded);

                Clear(m_encoded);

                /* After the swap the encoder holds the new buffer and the cleared one is
                   released with grown. */
                m_encoded.swap(grown);
            }

            m_encoded.append(in_data, in_length);
        }

        /// @brief Overwrite the contents of the given string.
        ///
        /// Written through a volatile pointer so that the loop is not optimized away.
        ///
        /// @param io_text      The string to overwrite.
        static void Clear(rs_string& io_text)
        {
            volatile char* buffer = io_text.empty() ? NULL : &io_text[0];
            for (size_t i = 0; i < io_text.size(); ++i)
            {
                buffer[i] = '\0';
            }
        }

        /// The length-prefixed encoding of the components appended so far. Hashed by
        /// Encode() and never used as a key itself.
        rs_string m_encoded;

        /// The number of components appended so far.
        size_t m_componentCount = 0;
    };
}
}

#endif
