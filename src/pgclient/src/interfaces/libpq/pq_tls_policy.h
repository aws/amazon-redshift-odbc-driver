/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * pq_tls_policy.h
 *
 * TLS handshake policy helpers used by the bundled libpq.
 *
 * Defined as static inline so they are unit-testable from a C++ gtest
 * translation unit without exposing new symbols from libpq.
 */

#ifndef PQ_TLS_POLICY_H
#define PQ_TLS_POLICY_H

#include <string.h>

#include "libpq-fe.h"

/**
 * @brief Returns whether the driver should advertise post-quantum hybrid
 *        key-exchange groups in the TLS 1.3 ClientHello.
 *
 * @param user_value  Value of the prefer_pq connection property.
 *                    NULL or empty string → default (on).
 *                    "0", "false", "False", "FALSE" → off.
 *                    Any other value (including typos) → on,
 *                    biasing toward PQ.
 * @return 1 if PQ groups should be advertised, 0 otherwise.
 */
static inline int
pq_should_prefer_pq(const char *user_value)
{
    if (user_value == NULL || user_value[0] == '\0')
        return 1;
    if (strcmp(user_value, "0") == 0 ||
        strcmp(user_value, "false") == 0 ||
        strcmp(user_value, "False") == 0 ||
        strcmp(user_value, "FALSE") == 0)
        return 0;
    return 1;
}

/**
 * @brief Returns whether the ClientHello should carry SNI.
 * @param user_value Value of the sslsni connection property.
 * @param host Final database endpoint hostname.
 * @return 1 when SNI should be sent, 0 otherwise.
 */
static inline int
pq_should_send_sni(const char *user_value, const char *host)
{
    /* Keep IP-like targets out of SNI using upstream libpq's heuristic. */
    return user_value != NULL && user_value[0] == '1' && host != NULL &&
           host[0] != '\0' &&
           !(strspn(host, "0123456789.") == strlen(host) ||
             strchr(host, ':') != NULL);
}

/** @brief How a use_system_trust_store value was read. */
typedef enum
{
    PQ_SYSTEM_TRUST_STORE_DEFAULT = 0,  /* unset or empty: on */
    PQ_SYSTEM_TRUST_STORE_ON,           /* on */
    PQ_SYSTEM_TRUST_STORE_OFF,          /* off */
    PQ_SYSTEM_TRUST_STORE_UNRECOGNISED  /* anything else; off */
} pq_system_trust_store_setting;

/* True when value equals one of the lowercase literals in list, ignoring ASCII case. */
static inline int
pq_trust_store_in_list(const char *value, const char *const *list, size_t count)
{
    size_t i;

    for (i = 0; i < count; i++)
    {
        const char *v = value;
        const char *lit = list[i];

        while (*v != '\0' && *lit != '\0' &&
               ((*v >= 'A' && *v <= 'Z') ? (char) (*v - 'A' + 'a') : *v) == *lit)
        {
            v++;
            lit++;
        }
        if (*v == '\0' && *lit == '\0')
            return 1;
    }
    return 0;
}

/**
 * @brief Classify a value. "1", "true", "on" (any casing) are on; "0", "false",
 *        "off" are off; NULL and "" are the default (on); anything else is
 *        unrecognised (treated as off).
 */
static inline pq_system_trust_store_setting
pq_parse_system_trust_store(const char *user_value)
{
    static const char *const on_values[] = {"1", "true", "on"};
    static const char *const off_values[] = {"0", "false", "off"};

    if (user_value == NULL || user_value[0] == '\0')
        return PQ_SYSTEM_TRUST_STORE_DEFAULT;
    if (pq_trust_store_in_list(user_value, on_values, sizeof(on_values) / sizeof(on_values[0])))
        return PQ_SYSTEM_TRUST_STORE_ON;
    if (pq_trust_store_in_list(user_value, off_values, sizeof(off_values) / sizeof(off_values[0])))
        return PQ_SYSTEM_TRUST_STORE_OFF;
    return PQ_SYSTEM_TRUST_STORE_UNRECOGNISED;
}

/** @brief How an allow_self_signed_cert value was read. */
typedef enum
{
    PQ_SELF_SIGNED_OFF = 0,      /* unset, empty or off */
    PQ_SELF_SIGNED_ON,           /* on */
    PQ_SELF_SIGNED_UNRECOGNISED  /* anything else; off */
} pq_self_signed_setting;

/* True when value equals one of the lowercase literals, ignoring ASCII case. */
static inline int
pq_self_signed_in_list(const char *value, const char *const *list, size_t count)
{
    size_t i;

    for (i = 0; i < count; i++)
    {
        const char *v = value;
        const char *lit = list[i];

        while (*v != '\0' && *lit != '\0' &&
               ((*v >= 'A' && *v <= 'Z') ? (char) (*v - 'A' + 'a') : *v) == *lit)
        {
            v++;
            lit++;
        }
        if (*v == '\0' && *lit == '\0')
            return 1;
    }
    return 0;
}

/**
 * @brief Classify a value. "1", "true", "on" (any casing) are on; "0", "false",
 *        "off", NULL and "" are off; anything else is unrecognised (treated as off).
 */
static inline pq_self_signed_setting
pq_parse_allow_self_signed(const char *user_value)
{
    static const char *const on_values[] = {"1", "true", "on"};
    static const char *const off_values[] = {"0", "false", "off"};

    if (user_value == NULL || user_value[0] == '\0')
        return PQ_SELF_SIGNED_OFF;
    if (pq_self_signed_in_list(user_value, on_values, sizeof(on_values) / sizeof(on_values[0])))
        return PQ_SELF_SIGNED_ON;
    if (pq_self_signed_in_list(user_value, off_values, sizeof(off_values) / sizeof(off_values[0])))
        return PQ_SELF_SIGNED_OFF;
    return PQ_SELF_SIGNED_UNRECOGNISED;
}

/** @brief 1 only for an explicit on value. */
static inline int
pq_should_allow_self_signed(const char *user_value)
{
    return pq_parse_allow_self_signed(user_value) == PQ_SELF_SIGNED_ON;
}

/**
 * @brief Minimum TLS protocol version the driver should negotiate.
 *
 * Kept independent of the crypto library's TLS1_x_VERSION constants so
 * this header stays openssl-free and unit-testable. The caller maps
 * these to the library's protocol constants.
 */
typedef enum
{
    RS_MIN_TLS_1_1,
    RS_MIN_TLS_1_2,
    RS_MIN_TLS_1_3
} rs_min_tls_version;

/**
 * @brief Resolve the effective minimum TLS version from the min_tls
 *        connection property.
 *
 * @param user_value  Value of the min_tls connection property.
 *                    NULL → default (1.2).
 *                    "1.1" / "1.2" / "1.3" → the matching version.
 *                    Any other value (invalid input) → 1.2, failing
 *                    secure rather than weakening the floor.
 * @return the resolved rs_min_tls_version.
 */
static inline rs_min_tls_version
pq_resolve_min_tls(const char *user_value)
{
    if (user_value == NULL)
        return RS_MIN_TLS_1_2;
    if (strcmp(user_value, "1.3") == 0)
        return RS_MIN_TLS_1_3;
    if (strcmp(user_value, "1.2") == 0)
        return RS_MIN_TLS_1_2;
    if (strcmp(user_value, "1.1") == 0)
        return RS_MIN_TLS_1_1;
    /* Invalid value: fail secure to TLS 1.2. */
    return RS_MIN_TLS_1_2;
}

/*
 * TLS 1.3 named-groups string offered in the ClientHello when
 * prefer_pq is on. Format is the colon-separated string accepted by
 * SSL_set1_groups_list (AWS-LC / OpenSSL 3.0+).
 *
 * PQ hybrid groups first (X25519MLKEM768 is the industry-default
 * hybrid -- same group Chrome, Cloudflare, and AWS-LC settled on),
 * classical fallback second for peers that do not support PQ groups.
 */
#define PQ_HYBRID_GROUPS_LIST \
    "X25519MLKEM768:SecP256r1MLKEM768:X25519:P-256:P-384"

#define PQ_CLASSICAL_GROUPS_LIST \
    "X25519:P-256:P-384"

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief Whether a certificate that does not name the host is allowed with a warning.
 *        Kept out of libpq-fe.h so only the driver, not an application, can ask for it.
 */
typedef enum
{
    PQ_SSL_MISMATCH_STRICT = 0,
    PQ_SSL_MISMATCH_ALLOW_TEMPORARILY
} PQSslMismatchPolicy;

/**
 * @brief PQconnectdbParams with a host-name mismatch policy. Every other entry
 *        point gets PQ_SSL_MISMATCH_STRICT, since makeEmptyPGconn zeroes the struct.
 * @param keywords NULL-terminated connection option names.
 * @param values Values for keywords.
 * @param expand_dbname Nonzero to expand dbname as a connection string.
 * @param policy What to do when the certificate does not name the host.
 * @return The connection, as PQconnectdbParams returns it.
 */
extern PGconn *pqConnectdbParamsWithSslPolicy(const char **keywords,
                                              const char **values, int expand_dbname,
                                              PQSslMismatchPolicy policy);

#ifdef __cplusplus
}
#endif

#endif /* PQ_TLS_POLICY_H */
