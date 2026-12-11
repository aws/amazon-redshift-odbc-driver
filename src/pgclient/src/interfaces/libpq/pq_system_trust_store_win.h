/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * pq_system_trust_store_win.h
 *
 * UseSystemTrustStore on Windows: asks CryptoAPI whether it trusts a server certificate
 * chain that AWS-LC did not. Windows only.
 * No OpenSSL or Windows types: wincrypt.h and OpenSSL both define X509_NAME, and the .c
 * file sets its own _WIN32_WINNT. Certificates cross as DER.
 */

#ifndef PQ_SYSTEM_TRUST_STORE_WIN_H
#define PQ_SYSTEM_TRUST_STORE_WIN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief One DER-encoded certificate. */
typedef struct
{
    const unsigned char *der;
    size_t               len;
} pq_sts_cert;

/** @brief Windows' answer for one chain. */
typedef struct
{
    int           trusted;        /* 1 when Windows trusts the chain for server authentication */
    unsigned long chain_status;   /* CERT_CHAIN_CONTEXT TrustStatus.dwErrorStatus */
    unsigned long policy_error;   /* CERT_CHAIN_POLICY_STATUS.dwError, 0 if not reached */
    int           disallowed_position; /* chain position found in the user's Disallowed store, else -1 */
    int           distrusted;     /* Windows or the user's Disallowed store distrusts a chain certificate */
    unsigned long engine_flags;   /* CERT_CHAIN_ENGINE_CONFIG.dwFlags used */
    unsigned long engine_timeout_ms; /* CERT_CHAIN_ENGINE_CONFIG.dwUrlRetrievalTimeout used */
    const char   *failed_call;    /* CryptoAPI function that failed, or NULL */
    unsigned long win_error;      /* GetLastError() of that call */
    pq_sts_cert  *chain;          /* when trusted: the chain Windows built, server certificate
                                     first, root last; free with pq_win_free_chain */
    int           chain_count;    /* entries in chain */
} pq_sts_result;

/** @brief Stores tests use instead of the real ones (HCERTSTORE as void *). */
typedef struct
{
    void *roots;        /* the only trusted roots */
    void *disallowed;   /* the Disallowed store to check */
} pq_sts_test_stores;

/**
 * @brief Ask Windows whether it trusts the chain for server authentication.
 *
 * Windows builds the chain from the server certificate, the other certificates the
 * server sent, and the machine stores only (an engine with
 * CERT_CHAIN_USE_LOCAL_MACHINE_STORE), so a root
 * a user added to their own store is not trusted. Windows applies its own rules: expiry,
 * the Disallowed store, Microsoft's distrust list, usage limits on roots, automatic root
 * update and fetching a missing intermediate. It may use the network for the last two;
 * the engine bounds each URL it fetches, such as a missing intermediate, by timeout_ms.
 * When Windows trusts the chain, every
 * certificate in it is also looked up in the current user's Disallowed store (which also
 * shows the machine one), so a user can distrust a certificate for their own connections.
 * Revocation is not checked here (that is CheckCertRevocation).
 * The host name is not checked here (libpq does that afterwards).
 *
 * @param certs           Server certificate first, then the others the server sent.
 * @param count           Entries in certs; at least 1.
 * @param test_stores     NULL in the driver. Tests pass in-memory stores.
 * @param timeout_ms      The engine's bound on each URL it fetches while building
 *                        the chain.
 * @param out             Filled in on every return.
 * @return out->trusted.
 */
int pq_win_verify_chain(const pq_sts_cert *certs, int count,
                        const pq_sts_test_stores *test_stores, unsigned long timeout_ms,
                        pq_sts_result *out);

/** @brief Free out->chain. Safe to call on any result. */
void pq_win_free_chain(pq_sts_result *out);

#ifdef __cplusplus
}
#endif

#endif /* PQ_SYSTEM_TRUST_STORE_WIN_H */
