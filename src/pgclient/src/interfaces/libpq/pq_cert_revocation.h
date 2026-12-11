/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * pq_cert_revocation.h
 *
 * Parser for the check_cert_revocation property (CheckCertRevocation).
 *
 * static inline, so a C++ test can use it on every platform. Keep this header free
 * of OpenSSL and wincrypt.h; the CryptoAPI check is in pq_cert_revocation_win.c.
 */

#ifndef PQ_CERT_REVOCATION_H
#define PQ_CERT_REVOCATION_H

#include <ctype.h>
#include <stddef.h>

/** @brief How a check_cert_revocation value was read. */
typedef enum
{
    PQ_CERT_REVOCATION_OFF = 0,     /* unset, empty or off */
    PQ_CERT_REVOCATION_ON,          /* on */
    PQ_CERT_REVOCATION_UNRECOGNISED /* anything else; off */
} pq_cert_revocation_setting;

/** @brief ASCII case-insensitive equality (avoids strcasecmp vs _stricmp). */
static inline int
pq_cert_revocation_ieq(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
    {
        return 0;
    }
    while (*a != '\0' && *b != '\0')
    {
        if (tolower((unsigned char) *a) != tolower((unsigned char) *b))
        {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/**
 * @brief Classify a value. NULL and "" are off. "1", "true", "on" (any casing) are on.
 *        "0", "false", "off" are off. Anything else is unrecognised (treated as off).
 */
static inline pq_cert_revocation_setting
pq_parse_cert_revocation(const char *user_value)
{
    if (user_value == NULL || user_value[0] == '\0')
    {
        return PQ_CERT_REVOCATION_OFF;
    }
    if (pq_cert_revocation_ieq(user_value, "1") ||
        pq_cert_revocation_ieq(user_value, "true") ||
        pq_cert_revocation_ieq(user_value, "on"))
    {
        return PQ_CERT_REVOCATION_ON;
    }
    if (pq_cert_revocation_ieq(user_value, "0") ||
        pq_cert_revocation_ieq(user_value, "false") ||
        pq_cert_revocation_ieq(user_value, "off"))
    {
        return PQ_CERT_REVOCATION_OFF;
    }
    return PQ_CERT_REVOCATION_UNRECOGNISED;
}

/* Upper bound in ms on CRL/OCSP retrieval for one connection. */
#define PQ_CERT_REVOCATION_TIMEOUT_MS 15000UL

struct pg_conn;

/**
 * @brief Revocation check. Called from open_client_SSL() after the TLS handshake and
 *        the host name check. Logs the policy on every call.
 *
 * Off or unrecognised: returns 1. On, on Windows, with a verified chain: asks CryptoAPI
 * for the revocation status of every certificate except the root. A revoked certificate,
 * or a status that cannot be determined, fails the connection. On elsewhere: logs "not
 * enforced" and returns 1.
 *
 * Not checked, and not refused: when the server certificate was not verified (for
 * example SSLMode require with no CA file), the option is ignored with a warning in the
 * log and the function returns 1.
 *
 * @param conn Connection with a completed TLS handshake.
 * @return 1 to continue, 0 to fail (conn->errorMessage set).
 */
#ifdef __cplusplus
extern "C"
{
#endif
extern int pq_check_peer_revocation(struct pg_conn *conn);
/* Log that the option is ignored on a connection that does not use TLS. */
extern void pq_log_revocation_without_tls(struct pg_conn *conn);

struct x509_store_st;

/**
 * @brief Adds only the CRLs in the PEM file at path to store. Certificates in the file
 *        are ignored, so the file cannot add a trusted root.
 * @param certs_ignored Set to the number of certificates ignored. May be NULL.
 * @return CRLs added, or -1 if the file cannot be read.
 */
extern int pq_load_sslcrl_crls(struct x509_store_st *store, const char *path,
                               int *certs_ignored);
#ifdef __cplusplus
}
#endif

#endif /* PQ_CERT_REVOCATION_H */
