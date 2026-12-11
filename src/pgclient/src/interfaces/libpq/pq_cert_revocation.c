/*
 * Copyright (c) Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * pq_cert_revocation.c
 *
 * Revocation check of the server certificate chain after the TLS handshake
 * (check_cert_revocation / CheckCertRevocation, RedshiftDP-128063).
 *
 * AWS-LC has already decided trust. This file only adds a revocation verdict from
 * Windows CryptoAPI (pq_cert_revocation_win.c), which uses the Windows CRL and OCSP
 * cache. Other platforms log that the option is not enforced.
 *
 * The log and error texts are asserted by tests. Change them together.
 */

#include "postgres_fe.h"

#include <stdlib.h>

#include "libpq-fe.h"
#include "libpq-int.h"
#include <rslog.h>

#include "pq_cert_revocation.h"

#ifdef USE_SSL
#include <openssl/pem.h>
#include <openssl/x509.h>

int
pq_load_sslcrl_crls(X509_STORE *store, const char *path, int *certs_ignored)
{
    BIO                 *bio;
    STACK_OF(X509_INFO) *infos;
    int                  added = 0;
    size_t               i;

    if (certs_ignored != NULL)
    {
        *certs_ignored = 0;
    }
    bio = store != NULL && path != NULL ? BIO_new_file(path, "r") : NULL;
    infos = bio != NULL ? PEM_X509_INFO_read_bio(bio, NULL, NULL, NULL) : NULL;
    BIO_free(bio);
    if (infos == NULL)
    {
        return -1;
    }
    for (i = 0; i < sk_X509_INFO_num(infos); i++)
    {
        X509_INFO *info = sk_X509_INFO_value(infos, i);

        if (info->x509 != NULL && certs_ignored != NULL)
        {
            (*certs_ignored)++;
        }
        if (info->crl != NULL && X509_STORE_add_crl(store, info->crl) == 1)
        {
            added++;
        }
    }
    sk_X509_INFO_pop_free(infos, X509_INFO_free);
    return added;
}
#endif /* USE_SSL */

#if defined(USE_SSL) && defined(WIN32)
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include "pq_cert_revocation_win.h"

/* The fixed guidance goes before the subject, so a short diagnostic record cuts the subject. */
#define PQ_OUTBOUND_TEXT "Revocation checking requires outbound access to the CRL or OCSP endpoint named in the certificate."

/* Used instead when the certificate names no endpoint, so no outbound access would help. */
#define PQ_NO_ENDPOINT_TEXT "The certificate names no CRL or OCSP endpoint."

/* Smallest retrieval time when the login timeout is nearly used up. */
#define PQ_CERT_REVOCATION_MIN_MS 1000UL

/*
 * Retrieval limit: what is left of the login timeout, at least
 * PQ_CERT_REVOCATION_MIN_MS and at most PQ_CERT_REVOCATION_TIMEOUT_MS. With no login
 * timeout, PQ_CERT_REVOCATION_TIMEOUT_MS.
 */
static unsigned long
pq_revocation_timeout_ms(const PGconn *conn)
{
    time_t        now;
    unsigned long left_ms;

    if (conn->login_deadline == 0)
    {
        return PQ_CERT_REVOCATION_TIMEOUT_MS;
    }
    now = time(NULL);
    if (conn->login_deadline <= now)
    {
        return PQ_CERT_REVOCATION_MIN_MS;
    }
    /* Compare in seconds first, so the multiplication cannot overflow. */
    if ((unsigned long) (conn->login_deadline - now) >= PQ_CERT_REVOCATION_TIMEOUT_MS / 1000UL)
    {
        return PQ_CERT_REVOCATION_TIMEOUT_MS;
    }
    left_ms = (unsigned long) (conn->login_deadline - now) * 1000UL;
    return left_ms < PQ_CERT_REVOCATION_MIN_MS ? PQ_CERT_REVOCATION_MIN_MS : left_ms;
}

/* The handshake's certificate store, which holds any CRL loaded from sslcrl. */
static X509_STORE *
pq_handshake_store(PGconn *conn)
{
    SSL_CTX *ctx = SSL_get_SSL_CTX(conn->ssl);

    return ctx != NULL ? SSL_CTX_get_cert_store(ctx) : NULL;
}

/* True when cert has a CRL distribution point or an OCSP responder in its AIA. */
static int
pq_names_revocation_endpoint(X509 *cert)
{
    CRL_DIST_POINTS      *cdp;
    AUTHORITY_INFO_ACCESS *aia;
    int                    found = 0;
    size_t                 i;

    cdp = (CRL_DIST_POINTS *) X509_get_ext_d2i(cert, NID_crl_distribution_points, NULL, NULL);
    if (cdp != NULL)
    {
        found = sk_DIST_POINT_num(cdp) > 0;
        CRL_DIST_POINTS_free(cdp);
    }
    if (found)
    {
        return 1;
    }
    aia = (AUTHORITY_INFO_ACCESS *) X509_get_ext_d2i(cert, NID_info_access, NULL, NULL);
    if (aia != NULL)
    {
        for (i = 0; i < sk_ACCESS_DESCRIPTION_num(aia) && !found; i++)
        {
            found = OBJ_obj2nid(sk_ACCESS_DESCRIPTION_value(aia, i)->method) == NID_ad_OCSP;
        }
        AUTHORITY_INFO_ACCESS_free(aia);
    }
    return found;
}

/* The reason text for an undetermined verdict. */
static const char *
pq_undetermined_reason(STACK_OF(X509) *chain, int count, const pq_revocation_result *r)
{
    if (r->element_index >= 0 && r->element_index < count &&
        !pq_names_revocation_endpoint(sk_X509_value(chain, (size_t) r->element_index)))
    {
        return PQ_NO_ENDPOINT_TEXT;
    }
    return PQ_OUTBOUND_TEXT;
}

/*
 * DER copies of the CRLs in store. *n is set to the count and *lost to the CRLs that
 * could not be copied; free with pq_free_ders.
 */
static pq_der_cert *
pq_store_crl_ders(X509_STORE *store, int *n, int *lost)
{
    STACK_OF(X509_OBJECT) *objs;
    pq_der_cert           *ders = NULL;
    int                    total;
    int                    i;

    *n = 0;
    *lost = 0;
    if (store == NULL)
    {
        return NULL;
    }
    X509_STORE_lock(store);
    objs = X509_STORE_get0_objects(store);
    total = objs != NULL ? (int) sk_X509_OBJECT_num(objs) : 0;
    ders = total > 0 ? (pq_der_cert *) calloc((size_t) total, sizeof(*ders)) : NULL;
    for (i = 0; i < total; i++)
    {
        X509_OBJECT   *obj = sk_X509_OBJECT_value(objs, (size_t) i);
        unsigned char *der = NULL;
        int            len;

        if (X509_OBJECT_get_type(obj) != X509_LU_CRL)
        {
            continue;
        }
        len = ders != NULL ? i2d_X509_CRL(X509_OBJECT_get0_X509_CRL(obj), &der) : 0;
        if (len > 0 && der != NULL)
        {
            ders[*n].der = der;
            ders[*n].len = (size_t) len;
            (*n)++;
        }
        else
        {
            (*lost)++;
        }
    }
    X509_STORE_unlock(store);
    return ders;
}

static void
pq_free_ders(pq_der_cert *ders, int n)
{
    int i;

    for (i = 0; ders != NULL && i < n; i++)
    {
        OPENSSL_free((void *) ders[i].der);
    }
    free(ders);
}

/* Asks CryptoAPI about every certificate except the anchor. 1 to continue, 0 to fail. */
static int
pq_check_chain(PGconn *conn, STACK_OF(X509) *chain, int count, unsigned long timeout_ms)
{
    pq_der_cert         *certs = (pq_der_cert *) calloc((size_t) count, sizeof(pq_der_cert));
    pq_der_cert         *crls = NULL;
    int                  crl_count = 0;
    int                  crls_lost = 0;
    pq_revocation_result result;
    int                  ok = 0;
    int                  i;

    if (certs == NULL)
    {
        printfPQExpBuffer(&conn->errorMessage, libpq_gettext("out of memory\n"));
        goto cleanup;
    }
    for (i = 0; i < count; i++)
    {
        unsigned char *der = NULL;
        int            len = i2d_X509(sk_X509_value(chain, i), &der);

        if (len <= 0 || der == NULL)
        {
            printfPQExpBuffer(&conn->errorMessage,
                              libpq_gettext("could not check the server certificate chain for revocation: "
                                            "certificate at chain position %d could not be encoded\n"),
                              i);
            goto cleanup;
        }
        certs[i].der = der;
        certs[i].len = (size_t) len;
    }
    crls = pq_store_crl_ders(pq_handshake_store(conn), &crl_count, &crls_lost);
    if (crls_lost > 0)
    {
        printfPQExpBuffer(&conn->errorMessage,
                          libpq_gettext("could not check the server certificate chain for revocation: "
                                        "%d sslcrl CRL(s) could not be copied\n"),
                          crls_lost);
        goto cleanup;
    }

    pq_win_check_chain_revocation(certs, count, crls, crl_count, timeout_ms, &result);
    if (result.skipped_crls > 0)
    {
        RS_LOG_WARN("FESEC",
                    "check_cert_revocation: %d sslcrl CRL(s) could not be given to Windows "
                    "and were skipped\n",
                    result.skipped_crls);
    }

    switch (result.verdict)
    {
        case PQ_REVOCATION_GOOD:
            RS_LOG_INFO("FESEC",
                        "check_cert_revocation: no certificate in the server chain is revoked\n");
            ok = 1;
            break;

        case PQ_REVOCATION_REVOKED:
            printfPQExpBuffer(&conn->errorMessage,
                              libpq_gettext("server certificate chain contains a revoked certificate "
                                            "at chain position %d (Windows error 0x%08lX): \"%s\"\n"),
                              result.element_index, result.element_error,
                              result.element_subject);
            break;

        case PQ_REVOCATION_UNDETERMINED:
            printfPQExpBuffer(&conn->errorMessage,
                              libpq_gettext("could not determine the revocation status of the server "
                                            "certificate chain. %s Certificate at chain position %d "
                                            "(Windows error 0x%08lX): \"%s\"\n"),
                              pq_undetermined_reason(chain, count, &result),
                              result.element_index, result.element_error,
                              result.element_subject);
            break;

        case PQ_REVOCATION_CHECK_FAILED:
        default:
            printfPQExpBuffer(&conn->errorMessage,
                              libpq_gettext("could not check the server certificate chain for revocation: "
                                            "%s failed (Windows error %lu)\n"),
                              result.failed_call ? result.failed_call : "CryptoAPI",
                              result.win_error);
            break;
    }

cleanup:
    pq_free_ders(certs, count);
    pq_free_ders(crls, crl_count);
    return ok;
}

static int
pq_check_verified_chain(PGconn *conn)
{
    STACK_OF(X509) *chain;
    int             count;
    unsigned long   timeout_ms = pq_revocation_timeout_ms(conn);

    /*
     * The server certificate is verified only when a CA file is in use, whatever the
     * SSLMode. An unverified chain proves nothing, so skip the check and say so.
     */
    if (!(SSL_get_verify_mode(conn->ssl) & SSL_VERIFY_PEER) ||
        SSL_get_verify_result(conn->ssl) != X509_V_OK)
    {
        RS_LOG_WARN("FESEC",
                    "check_cert_revocation=on is ignored: the server certificate was not "
                    "verified (SSLMode %s)\n",
                    conn->sslmode != NULL ? conn->sslmode : "(unset)");
        return 1;
    }

    /*
     * When Windows trusted the chain (UseSystemTrustStore), AWS-LC's verified chain stops
     * short of the root, so check the chain Windows built. Without it, fail closed.
     */
    if (conn->system_store_verdict == 1 && conn->system_store_chain == NULL)
    {
        printfPQExpBuffer(&conn->errorMessage,
                          libpq_gettext("could not check the server certificate chain for revocation: "
                                        "the chain Windows built could not be read\n"));
        RS_LOG_ERROR("FESEC", "%s", conn->errorMessage.data);
        return 0;
    }
    chain = conn->system_store_chain != NULL ? conn->system_store_chain
                                             : SSL_get0_verified_chain(conn->ssl);
    count = chain != NULL ? (int) sk_X509_num(chain) : 0;
    if (count < 1)
    {
        printfPQExpBuffer(&conn->errorMessage,
                          libpq_gettext("could not check the server certificate chain for revocation: "
                                        "the server presented no certificate chain\n"));
        RS_LOG_ERROR("FESEC", "%s", conn->errorMessage.data);
        return 0;
    }
    if (count == 1)
    {
        /* A pinned self-signed certificate is its own anchor, and the anchor is not checked. */
        RS_LOG_INFO("FESEC",
                    "check_cert_revocation: nothing to check, the verified chain is only "
                    "its trust anchor\n");
        return 1;
    }

    RS_LOG_WARN("FESEC",
                "check_cert_revocation=on; the certificate chain will be checked for "
                "revocation. This requires outbound access to the CRL or OCSP endpoints "
                "named in the certificates.\n");
    RS_LOG_DEBUG("FESEC",
                 "check_cert_revocation: checking %d certificate(s), anchored at the verified "
                 "root, timeout %lu ms\n",
                 count - 1, timeout_ms);

    if (pq_check_chain(conn, chain, count, timeout_ms))
    {
        return 1;
    }
    RS_LOG_ERROR("FESEC", "%s", conn->errorMessage.data);
    return 0;
}
#endif /* USE_SSL && WIN32 */

int
pq_check_peer_revocation(PGconn *conn)
{
    switch (pq_parse_cert_revocation(conn->check_cert_revocation))
    {
        case PQ_CERT_REVOCATION_UNRECOGNISED:
            RS_LOG_WARN("FESEC",
                        "check_cert_revocation=\"%s\" is not a recognised value; "
                        "revocation checking is off\n",
                        conn->check_cert_revocation);
            return 1;

        case PQ_CERT_REVOCATION_OFF:
            RS_LOG_DEBUG("FESEC", "check_cert_revocation=off\n");
            return 1;

        case PQ_CERT_REVOCATION_ON:
        default:
            break;
    }

#if defined(USE_SSL) && defined(WIN32)
    return pq_check_verified_chain(conn);
#else
    RS_LOG_WARN("FESEC", "check_cert_revocation is not enforced on this platform\n");
    return 1;
#endif
}

void
pq_log_revocation_without_tls(PGconn *conn)
{
    if (pq_parse_cert_revocation(conn->check_cert_revocation) == PQ_CERT_REVOCATION_ON)
    {
        RS_LOG_WARN("FESEC",
                    "check_cert_revocation=on is ignored: this connection does not use TLS "
                    "(SSLMode %s)\n",
                    conn->sslmode != NULL ? conn->sslmode : "(unset)");
    }
}
