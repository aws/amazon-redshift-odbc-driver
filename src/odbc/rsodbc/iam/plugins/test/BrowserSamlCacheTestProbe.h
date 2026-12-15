/*
 * Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
 */

#ifndef _BROWSERSAMLCACHETESTPROBE_H_
#define _BROWSERSAMLCACHETESTPROBE_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Verifies cold load, warm reuse, and expired-entry reacquisition. */
#define RS_BROWSER_SAML_PROBE_COLD_WARM_EXPIRY 1
/** Verifies context separation and exact final-context restoration. */
#define RS_BROWSER_SAML_PROBE_SEPARATION_RESTORE 2
/** Verifies cache failures preserve the existing authentication outcome. */
#define RS_BROWSER_SAML_PROBE_FAILURES_ERRORS 3
/** Verifies cache metadata excludes forbidden credential material. */
#define RS_BROWSER_SAML_PROBE_FORBIDDEN_MATERIAL 4
/** Verifies connection properties reach IAM settings and configuration. */
#define RS_BROWSER_SAML_PROBE_SETTINGS_PROPAGATION 5
/** Verifies an enabled cache without a runtime falls back once. */
#define RS_BROWSER_SAML_PROBE_RUNTIME_FALLBACK 6
/** Verifies invalid post-auth state is returned but not persisted. */
#define RS_BROWSER_SAML_PROBE_POST_AUTH_REJECTION 7
/** Verifies only the stable configured STS region enters cache identity. */
#define RS_BROWSER_SAML_PROBE_CONFIGURED_REGION 8
/** Verifies BrowserIdc cold load, warm reuse, and issuer expiration. */
#define RS_BROWSER_IDC_PROBE_COLD_WARM_EXPIRY 9
/** Verifies BrowserIdc context isolation and exact token restoration. */
#define RS_BROWSER_IDC_PROBE_ISOLATION_RESTORE 10
/** Verifies BrowserIdc cache failures preserve authentication outcomes. */
#define RS_BROWSER_IDC_PROBE_FAILURES_ERRORS 11
/** Verifies BrowserIdc metadata excludes forbidden credential material. */
#define RS_BROWSER_IDC_PROBE_FORBIDDEN_MATERIAL 12
/** Verifies persistence requires a configured role. */
#define RS_BROWSER_SAML_PROBE_REQUIRES_ROLE 13
/** Verifies assertion-supplied identity is applied but never persisted. */
#define RS_BROWSER_SAML_PROBE_ASSERTED_IDENTITY 14
/** Verifies credential paths that send no database user are ineligible. */
#define RS_BROWSER_SAML_PROBE_UNSUPPORTED_PATHS 15

/**
 * Runs one exported browser-persistence scenario.
 *
 * @param in_scenario One RS_BROWSER_*_PROBE_* scenario identifier.
 * @param out_error Optional caller buffer receiving a failure explanation.
 * @param in_errorSize Size of out_error in bytes.
 * @return Zero on success; nonzero on scenario failure.
 */
int RS_BrowserSamlCacheTestProbe(int in_scenario, char *out_error,
                                 size_t in_errorSize);

#ifdef __cplusplus
}
#endif

#endif
