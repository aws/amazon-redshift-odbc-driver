/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * pq_cert_revocation_win.c
 *
 * Windows CryptoAPI revocation check for the server certificate chain. No OpenSSL
 * or postgres headers (see the .h).
 */

#ifdef WIN32

/* Windows Vista or later: GetTickCount64. */
#ifdef _WIN32_WINNT
#undef _WIN32_WINNT
#endif
#define _WIN32_WINNT 0x0600
#ifdef NTDDI_VERSION
#undef NTDDI_VERSION
#endif
#define NTDDI_VERSION 0x06000000

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
/* Exposes CERT_REVOCATION_PARA.dwUrlRetrievalTimeout and the other extended fields. */
#define CERT_REVOCATION_PARA_HAS_EXTRA_FIELDS
#include <windows.h>
#include <wincrypt.h>
#include <stdlib.h>
#include <string.h>

#include "pq_cert_revocation_win.h"

#define PQ_CERT_ENCODING (X509_ASN_ENCODING | PKCS_7_ASN_ENCODING)

#ifndef CERT_VERIFY_REV_ACCUMULATIVE_TIMEOUT_FLAG
#define CERT_VERIFY_REV_ACCUMULATIVE_TIMEOUT_FLAG 0x00000004
#endif

static void
pq_set_failure(pq_revocation_result *out, const char *call, DWORD win_error)
{
    out->verdict = PQ_REVOCATION_CHECK_FAILED;
    out->failed_call = call;
    out->win_error = win_error;
}

/* Fills the index, error and subject of the offending certificate. */
static void
pq_record_element(PCCERT_CONTEXT cert, int index, DWORD error, pq_revocation_result *out)
{
    out->element_index = index;
    out->element_error = error;
    if (CertGetNameStringA(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL,
                           out->element_subject,
                           (DWORD) sizeof(out->element_subject)) <= 1)
    {
        strncpy(out->element_subject, "(no subject name)",
                sizeof(out->element_subject) - 1);
    }
}

/*
 * A store with the sslcrl CRLs and, read-only, the CurrentUser CA store (which also
 * shows LocalMachine), so CRLs an administrator installed there are used as before.
 * A CRL Windows rejects is skipped and counted.
 */
static HCERTSTORE
pq_open_crl_store(const pq_der_cert *crls, int crl_count, pq_revocation_result *out)
{
    HCERTSTORE hCollection;
    HCERTSTORE hMem;
    HCERTSTORE hSystemCa;
    int        i;

    hCollection = CertOpenStore(CERT_STORE_PROV_COLLECTION, 0, 0, 0, NULL);
    hMem = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, NULL);
    if (hCollection == NULL || hMem == NULL ||
        !CertAddStoreToCollection(hCollection, hMem, 0, 0))
    {
        pq_set_failure(out, "CertOpenStore", GetLastError());
        if (hMem != NULL)
        {
            CertCloseStore(hMem, 0);
        }
        if (hCollection != NULL)
        {
            CertCloseStore(hCollection, 0);
        }
        return NULL;
    }
    for (i = 0; i < crl_count; i++)
    {
        if (!CertAddEncodedCRLToStore(hMem, PQ_CERT_ENCODING, crls[i].der, (DWORD) crls[i].len,
                                      CERT_STORE_ADD_USE_EXISTING, NULL))
        {
            if (out->skipped_crls == 0)
            {
                out->skipped_crl_error = GetLastError();
            }
            out->skipped_crls++;
        }
    }
    /* The collection holds its own reference to a sibling store. */
    CertCloseStore(hMem, 0);

    hSystemCa = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                              CERT_SYSTEM_STORE_CURRENT_USER | CERT_STORE_READONLY_FLAG |
                                  CERT_STORE_OPEN_EXISTING_FLAG,
                              L"CA");
    if (hSystemCa != NULL)
    {
        CertAddStoreToCollection(hCollection, hSystemCa, 0, 0);
        CertCloseStore(hSystemCa, 0);
    }
    return hCollection;
}

pq_revocation_verdict
pq_win_check_chain_revocation(const pq_der_cert *certs, int count,
                              const pq_der_cert *crls, int crl_count,
                              unsigned long timeout_ms,
                              pq_revocation_result *out)
{
    PCCERT_CONTEXT *ctx = NULL;
    HCERTSTORE      hCrls = NULL;
    ULONGLONG       start;
    int             i;

    memset(out, 0, sizeof(*out));
    out->element_index = -1;

    if (certs == NULL || count < 2)
    {
        pq_set_failure(out, "pq_win_check_chain_revocation", ERROR_INVALID_PARAMETER);
        return out->verdict;
    }

    ctx = (PCCERT_CONTEXT *) calloc((size_t) count, sizeof(*ctx));
    if (ctx == NULL)
    {
        pq_set_failure(out, "calloc", ERROR_NOT_ENOUGH_MEMORY);
        return out->verdict;
    }
    for (i = 0; i < count; i++)
    {
        ctx[i] = CertCreateCertificateContext(PQ_CERT_ENCODING, certs[i].der,
                                              (DWORD) certs[i].len);
        if (ctx[i] == NULL)
        {
            pq_set_failure(out, "CertCreateCertificateContext", GetLastError());
            goto cleanup;
        }
    }

    hCrls = pq_open_crl_store(crls, crl_count, out);
    if (hCrls == NULL)
    {
        goto cleanup;
    }

    /*
     * No chain is built: each certificate is checked against the next one as its
     * issuer, so Windows judges exactly the verified chain. The anchor is not checked.
     * One time limit covers the whole chain.
     */
    out->verdict = PQ_REVOCATION_GOOD;
    start = GetTickCount64();
    for (i = 0; i < count - 1; i++)
    {
        CERT_REVOCATION_PARA   para;
        CERT_REVOCATION_STATUS status;
        ULONGLONG              elapsed = GetTickCount64() - start;

        if (elapsed >= timeout_ms)
        {
            out->verdict = PQ_REVOCATION_UNDETERMINED;
            pq_record_element(ctx[i], i, ERROR_TIMEOUT, out);
            break;
        }

        memset(&para, 0, sizeof(para));
        para.cbSize = sizeof(para);
        para.pIssuerCert = ctx[i + 1];
        para.hCrlStore = hCrls;
        para.dwUrlRetrievalTimeout = (DWORD) (timeout_ms - elapsed);
        memset(&status, 0, sizeof(status));
        status.cbSize = sizeof(status);

        if (CertVerifyRevocation(PQ_CERT_ENCODING, CERT_CONTEXT_REVOCATION_TYPE, 1,
                                 (PVOID *) &ctx[i], CERT_VERIFY_REV_ACCUMULATIVE_TIMEOUT_FLAG,
                                 &para, &status))
        {
            continue;
        }
        switch (status.dwError)
        {
            case CRYPT_E_REVOKED:
                out->verdict = PQ_REVOCATION_REVOKED;
                pq_record_element(ctx[i], i, status.dwError, out);
                break;

            case CRYPT_E_NO_REVOCATION_CHECK:
            case CRYPT_E_REVOCATION_OFFLINE:
            case CRYPT_E_NOT_IN_REVOCATION_DATABASE:
            case CRYPT_E_NO_REVOCATION_DLL:
                out->verdict = PQ_REVOCATION_UNDETERMINED;
                pq_record_element(ctx[i], i, status.dwError, out);
                break;

            default:
                pq_set_failure(out, "CertVerifyRevocation", status.dwError);
                pq_record_element(ctx[i], i, status.dwError, out);
                break;
        }
        break;
    }
    /* A skipped CRL might have listed a certificate, so it cannot end in a pass. */
    if (out->verdict == PQ_REVOCATION_GOOD && out->skipped_crls > 0)
    {
        pq_set_failure(out, "CertAddEncodedCRLToStore", out->skipped_crl_error);
    }

cleanup:
    if (hCrls != NULL)
    {
        CertCloseStore(hCrls, 0);
    }
    for (i = 0; i < count; i++)
    {
        if (ctx[i] != NULL)
        {
            CertFreeCertificateContext(ctx[i]);
        }
    }
    free(ctx);
    return out->verdict;
}

#endif /* WIN32 */
