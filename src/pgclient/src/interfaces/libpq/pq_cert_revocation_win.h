/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * pq_cert_revocation_win.h
 *
 * Plain-C interface to the Windows CryptoAPI revocation check. No OpenSSL, postgres
 * or Windows headers, so that:
 *   - the .c file can set its own _WIN32_WINNT (libpq uses 0x0501; the .c needs
 *     0x0600 for GetTickCount64);
 *   - wincrypt.h never meets openssl/x509.h (both define X509_NAME).
 *
 * Windows only. The *win*.c filter in libpq/CMakeLists.txt skips the .c elsewhere.
 */

#ifndef PQ_CERT_REVOCATION_WIN_H
#define PQ_CERT_REVOCATION_WIN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Outcome of a revocation check. */
typedef enum
{
    PQ_REVOCATION_GOOD = 0,       /* none revoked; status known for all */
    PQ_REVOCATION_REVOKED,        /* a checked certificate is revoked */
    PQ_REVOCATION_UNDETERMINED,   /* status unknown, offline, or out of time */
    PQ_REVOCATION_CHECK_FAILED    /* a CryptoAPI call failed before a verdict */
} pq_revocation_verdict;

/** @brief One DER-encoded certificate or CRL. */
typedef struct
{
    const unsigned char *der;
    size_t               len;
} pq_der_cert;

/** Size of the subject buffer, including the NUL. */
#define PQ_SUBJECT_MAX 256

/** @brief Detail for the log and the error message. */
typedef struct
{
    pq_revocation_verdict verdict;
    int           element_index;    /* offending certificate, 0 = server certificate; -1 if none */
    unsigned long element_error;    /* CERT_REVOCATION_STATUS.dwError for that certificate */
    int           skipped_crls;     /* sslcrl CRLs Windows could not add, skipped */
    unsigned long skipped_crl_error; /* GetLastError() of the first skipped CRL */
    char          element_subject[PQ_SUBJECT_MAX];
    const char   *failed_call;      /* CryptoAPI function that failed (CHECK_FAILED) */
    unsigned long win_error;        /* GetLastError() of that call */
} pq_revocation_result;

/**
 * @brief Ask Windows whether any certificate in the verified chain, except the anchor,
 *        is revoked.
 *
 * No chain is built: each certificate is checked with the next one as its issuer, so
 * Windows judges exactly this chain. Trust is already decided by the TLS library.
 *
 * @param certs           Verified chain, server certificate first, anchor last.
 * @param count           Entries in certs; at least 2.
 * @param crls            DER CRLs to use as well (from sslcrl). May be NULL.
 * @param crl_count       Entries in crls.
 * @param timeout_ms      Bound on all CRL/OCSP retrieval for the whole chain.
 * @param out             Filled in on every return.
 * @return out->verdict. CHECK_FAILED instead of GOOD when a CRL was skipped.
 */
pq_revocation_verdict pq_win_check_chain_revocation(const pq_der_cert *certs,
                                                    int count,
                                                    const pq_der_cert *crls,
                                                    int crl_count,
                                                    unsigned long timeout_ms,
                                                    pq_revocation_result *out);

#ifdef __cplusplus
}
#endif

#endif /* PQ_CERT_REVOCATION_WIN_H */
