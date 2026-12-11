/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * pq_system_trust_store_win.c
 *
 * UseSystemTrustStore on Windows: CryptoAPI chain verification. No OpenSSL or postgres
 * headers (see the .h).
 */

#ifdef WIN32

/* CERT_CHAIN_ENGINE_CONFIG.hExclusiveRoot (tests) needs Windows 7 or later. */
#ifdef _WIN32_WINNT
#undef _WIN32_WINNT
#endif
#define _WIN32_WINNT 0x0601
#ifdef NTDDI_VERSION
#undef NTDDI_VERSION
#endif
#define NTDDI_VERSION 0x06010000

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>
#include <stdlib.h>
#include <string.h>

#include "pq_system_trust_store_win.h"

#define PQ_CERT_ENCODING (X509_ASN_ENCODING | PKCS_7_ASN_ENCODING)

/* Windows 8 and later; the value is fixed. */
#ifndef CERT_TRUST_IS_EXPLICIT_DISTRUST
#define CERT_TRUST_IS_EXPLICIT_DISTRUST 0x04000000
#endif

static void
pq_sts_fail(pq_sts_result *out, const char *call, DWORD win_error)
{
    out->trusted = 0;
    out->failed_call = call;
    out->win_error = win_error;
}

/* Looks each chain certificate up in the Disallowed store. Returns the position, or -1. */
static int
pq_sts_find_disallowed(HCERTSTORE disallowed, PCCERT_CHAIN_CONTEXT chain)
{
    const CERT_SIMPLE_CHAIN *simple = chain->rgpChain[0];
    DWORD                    i;

    for (i = 0; i < simple->cElement; i++)
    {
        PCCERT_CONTEXT hit = CertFindCertificateInStore(disallowed, PQ_CERT_ENCODING, 0,
                                                        CERT_FIND_EXISTING,
                                                        simple->rgpElement[i]->pCertContext, NULL);

        if (hit != NULL)
        {
            CertFreeCertificateContext(hit);
            return (int) i;
        }
    }
    return -1;
}

/* Copies the chain Windows built, so the revocation check can use it. 1 on success. */
static int
pq_sts_copy_chain(const CERT_SIMPLE_CHAIN *simple, pq_sts_result *out)
{
    DWORD i;

    out->chain = (pq_sts_cert *) calloc(simple->cElement, sizeof(*out->chain));
    if (out->chain == NULL)
    {
        return 0;
    }
    for (i = 0; i < simple->cElement; i++)
    {
        PCCERT_CONTEXT cert = simple->rgpElement[i]->pCertContext;
        unsigned char *der = (unsigned char *) malloc(cert->cbCertEncoded);

        if (der == NULL)
        {
            pq_win_free_chain(out);
            return 0;
        }
        memcpy(der, cert->pbCertEncoded, cert->cbCertEncoded);
        out->chain[i].der = der;
        out->chain[i].len = cert->cbCertEncoded;
        out->chain_count++;
    }
    return 1;
}

void
pq_win_free_chain(pq_sts_result *out)
{
    int i;

    for (i = 0; out->chain != NULL && i < out->chain_count; i++)
    {
        free((void *) out->chain[i].der);
    }
    free(out->chain);
    out->chain = NULL;
    out->chain_count = 0;
}

int
pq_win_verify_chain(const pq_sts_cert *certs, int count, const pq_sts_test_stores *test_stores,
                    unsigned long timeout_ms, pq_sts_result *out)
{
    HCERTSTORE                         extra = NULL;
    HCERTSTORE                         disallowed = NULL;
    HCERTCHAINENGINE                   engine = NULL;
    CERT_CHAIN_ENGINE_CONFIG           cfg;
    PCCERT_CONTEXT                     leaf = NULL;
    PCCERT_CHAIN_CONTEXT               chain = NULL;
    CERT_CHAIN_PARA                    para;
    LPSTR                              server_auth = szOID_PKIX_KP_SERVER_AUTH;
    CERT_CHAIN_POLICY_PARA             policy;
    CERT_CHAIN_POLICY_STATUS           status;
    int                                i;

    memset(out, 0, sizeof(*out));
    out->disallowed_position = -1;
    if (certs == NULL || count < 1)
    {
        pq_sts_fail(out, "pq_win_verify_chain", ERROR_INVALID_PARAMETER);
        return 0;
    }

    /* The certificates the server sent, so Windows does not need to fetch them. */
    extra = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, NULL);
    if (extra == NULL)
    {
        pq_sts_fail(out, "CertOpenStore", GetLastError());
        goto done;
    }
    for (i = 0; i < count; i++)
    {
        if (!CertAddEncodedCertificateToStore(extra, PQ_CERT_ENCODING, certs[i].der,
                                              (DWORD) certs[i].len, CERT_STORE_ADD_USE_EXISTING,
                                              i == 0 ? &leaf : NULL))
        {
            pq_sts_fail(out, "CertAddEncodedCertificateToStore", GetLastError());
            goto done;
        }
    }

    /*
     * Machine stores only, as HCCE_LOCAL_MACHINE, but in our own engine so that its
     * timeout bounds each URL it fetches, such as a missing intermediate.
     * CERT_CHAIN_PARA's timeout covers only revocation, which is not asked for here.
     */
    memset(&cfg, 0, sizeof(cfg));
    cfg.cbSize = sizeof(cfg);
    cfg.dwFlags = CERT_CHAIN_USE_LOCAL_MACHINE_STORE;
    cfg.dwUrlRetrievalTimeout = (DWORD) timeout_ms;
    if (test_stores != NULL)
    {
        /* Tests only: the given store holds the only roots. */
        cfg.hExclusiveRoot = (HCERTSTORE) test_stores->roots;
    }
    out->engine_flags = cfg.dwFlags;
    out->engine_timeout_ms = cfg.dwUrlRetrievalTimeout;
    if (!CertCreateCertificateChainEngine(&cfg, &engine))
    {
        engine = NULL;
        pq_sts_fail(out, "CertCreateCertificateChainEngine", GetLastError());
        goto done;
    }

    memset(&para, 0, sizeof(para));
    para.cbSize = sizeof(para);
    para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
    para.RequestedUsage.Usage.cUsageIdentifier = 1;
    para.RequestedUsage.Usage.rgpszUsageIdentifier = &server_auth;

    if (!CertGetCertificateChain(engine, leaf, NULL, extra, &para, 0, NULL, &chain))
    {
        pq_sts_fail(out, "CertGetCertificateChain", GetLastError());
        goto done;
    }
    out->chain_status = chain->TrustStatus.dwErrorStatus;
    out->distrusted = (out->chain_status & CERT_TRUST_IS_EXPLICIT_DISTRUST) != 0;
    if (out->chain_status != CERT_TRUST_NO_ERROR)
    {
        goto done;
    }

    /* The base policy. The usage is checked above; libpq checks the host name. */
    memset(&policy, 0, sizeof(policy));
    policy.cbSize = sizeof(policy);
    memset(&status, 0, sizeof(status));
    status.cbSize = sizeof(status);
    if (!CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_BASE, chain, &policy, &status))
    {
        pq_sts_fail(out, "CertVerifyCertificateChainPolicy", GetLastError());
        goto done;
    }
    out->policy_error = status.dwError;
    if (status.dwError != 0)
    {
        goto done;
    }

    /*
     * The machine engine does not read the user's Disallowed store. Check it here, and
     * fail closed if it cannot be opened.
     */
    disallowed = test_stores != NULL
                     ? (HCERTSTORE) test_stores->disallowed
                     : CertOpenStore(CERT_STORE_PROV_SYSTEM_A, 0, 0,
                                     CERT_SYSTEM_STORE_CURRENT_USER | CERT_STORE_OPEN_EXISTING_FLAG |
                                         CERT_STORE_READONLY_FLAG,
                                     "Disallowed");
    if (disallowed == NULL)
    {
        pq_sts_fail(out, "CertOpenStore", GetLastError());
        goto done;
    }
    out->disallowed_position = pq_sts_find_disallowed(disallowed, chain);
    out->distrusted = out->disallowed_position >= 0;
    out->trusted = !out->distrusted;
    if (out->trusted && !pq_sts_copy_chain(chain->rgpChain[0], out))
    {
        pq_sts_fail(out, "malloc", ERROR_NOT_ENOUGH_MEMORY);
    }

done:
    if (disallowed != NULL && test_stores == NULL)
    {
        CertCloseStore(disallowed, 0);
    }
    if (chain != NULL)
    {
        CertFreeCertificateChain(chain);
    }
    if (engine != NULL)
    {
        CertFreeCertificateChainEngine(engine);
    }
    if (leaf != NULL)
    {
        CertFreeCertificateContext(leaf);
    }
    if (extra != NULL)
    {
        CertCloseStore(extra, 0);
    }
    return out->trusted;
}

#endif /* WIN32 */
