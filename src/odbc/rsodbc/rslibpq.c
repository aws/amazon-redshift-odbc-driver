/*-------------------------------------------------------------------------
*
* Copyright(c) 2020, Amazon.com, Inc. or Its Affiliates. All rights reserved.
*
* Author: igarish
*-------------------------------------------------------------------------
*/

#include "rsodbc.h"
/* Driver-private SSL mismatch policy, not a public libpq option. */
#include "pq_tls_policy.h"
#include "rs_pq_type.h"
#include "rsutil.h"
#include "rsunicode.h"
#include "rstrace.h"
#include "rslock.h"
#include "rsdrvinfo.h"
#include "rsMetadataAPIPostProcessor.h"

/* Which SSL modes load the driver's built-in root.crt. */
#include "rs_ssl_common.h"
/* MAXPGPATH, the path length libpq accepts for its certificate options. */
#include "pg_config_manual.h"
/* Option buffers feed sslrootcert, so they must hold a full libpq path. */
static_assert(MAX_CERT_PATH_LEN == MAXPGPATH,
              "certificate option buffers must hold a full libpq path");
/* libpq composes the user's default root.crt path in a MAXPGPATH buffer too. */
static_assert(RS_SSL_USER_DEFAULT_CERT_PATH_MAX == MAXPGPATH,
              "the user's default root.crt path must be held at libpq's limit");
#include <cstdarg>
#include <errno.h>
#include <optional>
#include <regex>
#include <string>
#include <variant>
#include <vector>
/* X509_STORE, to ask the same libcrypto libpq links whether a CA file parses. */
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

/* Buffer size for portal/statement name strings.
 * Format is "_rs_portal_%p" or "_rs_stmt_%p" which with a 64-bit pointer
 * is at most: 12 prefix + 18 hex digits + NUL = 31 chars. 64 is generous. */
#define RS_PORTAL_NAME_BUF_SIZE 64

/**
 * @brief Start of the HY000 error when an open UseDeclareFetch cursor in the
 *        driver's transaction (autocommit on) blocks another operation.
 */
#define RS_PORTAL_BUSY_TEXT "Connection is busy with an open UseDeclareFetch cursor on another statement. "

/**
 * @brief Buffer size for the server statement name. A prepared execution binds
 *        the statement created by SQLPrepare (szServerStmtName), which can
 *        hold up to MAX_IDEN_LEN - 1 characters.
 */
#define RS_STMT_NAME_BUF_SIZE MAX_IDEN_LEN

/* A suspended portal returning zero rows on a batch re-fetch is a protocol
 * contradiction (suspended means the server stopped only because it hit
 * the row limit, not because it ran out of data). Retry immediately, up
 * to this many attempts, before treating it as an error. */
#define RS_PORTAL_SUSPENDED_EMPTY_RETRY_LIMIT 5

#ifdef LINUX
#include <sys/utsname.h>
#endif
#include <rslog.h>

#define MAX_CONNECT_PROPS 128

#ifdef __cplusplus
extern "C" {
#endif

static void getResultDescription(PGresult *pgResult, RS_RESULT_INFO *pResult, int iFetchRefCursor);
static RS_RESULT_INFO *createResultObject(RS_STMT_INFO *pStmt, PGresult *pgResult);

int getCscThreadCreatedFlag(void *_pCscStatementContext);
void setCscThreadCreatedFlag(void *_pCscStatementContext, int flag);
int pgCloseCsc(PGresult * pgResult);

SQLRETURN setResultInStmt(SQLRETURN rc, RS_STMT_INFO *pStmt, PGresult *pgResult, int readStatusFlag, ExecStatusType pqRc, 
                          int *piStop,int iArrayBinding);
void pgSetSkipAllResultsCsc(void *_pCscStatementContext, int val);
void pgWaitForCscThreadToFinish(PGconn *conn, int calledFromConnectionClose);
void initCscLib(FILE    *fpTrace);
void uninitCscLib();
int getUnknownTypeSize(Oid pgType);
void setStreamingCursorRows(void *_pCscStatementContext, int iStreamingCursorRows);

void setEndOfStreamingCursorQuery(void *_pCscStatementContext, int flag);
int isEndOfStreamingCursor(void *_pCscStatementContext);
int isEndOfStreamingCursorQuery(void *_pCscStatementContext);

int getMaxRowsForCsc(void *pCallerContext);
int getResultSetTypeForCsc(void *pCallerContext);
short RS_ResultHandlerCallbackFunc(void *pCallerContext, PGresult *pgResult);
int getResultConcurrencyTypeForCsc(void *pCallerContext);

/* Declared here: libpq-int.h has no extern "C" guard. Defined in fe-connect.c. */
extern bool pqGetHomeDirectory(char *buf, int bufsize);

#ifdef __cplusplus
}
#endif


/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Connect using libpq with given connection attributes.
//
/**
 * @brief Names the source that settled the SSL mode, for the connection log.
 * @param source An RS_SSL_MODE_SOURCE_* value.
 * @return A fixed description such as "DSN SSLMode" or "built-in default".
 */
static const char *sslModeSourceName(int source)
{
    switch (source)
    {
    case RS_SSL_MODE_SOURCE_DSN_SSL_MODE:
        return "DSN SSLMode";
    case RS_SSL_MODE_SOURCE_DSN_ENCRYPTION_METHOD:
        return "DSN EncryptionMethod";
    case RS_SSL_MODE_SOURCE_CONN_SSL_MODE:
        return "connection SSLMode";
    case RS_SSL_MODE_SOURCE_CONN_ENCRYPTION_METHOD:
        return "connection EncryptionMethod";
    default:
        return "built-in default";
    }
}

/** The name a certificate option goes by in diagnostics. */
static const char *certOptionName(CertPathOption option)
{
    switch (option) {
        case CertPathOption::TrustStore: return RS_TRUST_STORE;
        case CertPathOption::CaFile:     return RS_IAM_CA_FILE;
        case CertPathOption::CaPath:     return RS_IAM_CA_PATH;
        default:                         return "certificate";
    }
}

/** Where the CA file came from. */
enum class CaSource { None, TrustStore, CaFile, CaPath, ServiceFile, Environment, UserDefault };

/** The name a CA file source goes by in the log and in messages. */
static const char *caSourceName(CaSource source)
{
    switch (source) {
        case CaSource::TrustStore:  return RS_TRUST_STORE;
        case CaSource::CaFile:      return RS_IAM_CA_FILE;
        case CaSource::CaPath:      return RS_IAM_CA_PATH;
        case CaSource::ServiceFile: return "service file sslrootcert";
        case CaSource::Environment: return "PGSSLROOTCERT";
        case CaSource::UserDefault: return "user default certificate file";
        default:                    return "none";
    }
}

/** The SSL options libpq gets once every CA file source has been read. */
struct SslConnectionOptions {
    std::string mode;
    // nullopt: pass no sslrootcert. Empty: pass it empty, so libpq cannot refill it.
    std::optional<std::string> rootCert;
    // The built-in root.crt, when libpq is to load it.
    std::optional<std::string> builtInRootCert;
    CaSource source = CaSource::None;
    std::vector<std::string> warnings;
};

/** Why the connection must not be tried. */
struct SslConfigError {
    std::string message;
};

using SslResolution = std::variant<SslConnectionOptions, SslConfigError>;

/**
 * Parses a CA file with the libcrypto libpq links.
 * InternalError means OpenSSL could not allocate a store.
 */
static CaLoadStatus caFileLoadStatus(const char *path)
{
    X509_STORE *pStore;
    int loaded;

    if (path == NULL || path[0] == '\0') {
        return CaLoadStatus::Invalid;
    }

    // Safe to repeat; libpq may not have initialized OpenSSL yet.
    SSL_library_init();

    pStore = X509_STORE_new();
    if (pStore == NULL) {
        ERR_clear_error();
        return CaLoadStatus::InternalError;
    }

    loaded = X509_STORE_load_locations(pStore, path, NULL);
    X509_STORE_free(pStore);

    if (loaded != 1) {
        // Else a later failure would report this error.
        ERR_clear_error();
        return CaLoadStatus::Invalid;
    }
    return CaLoadStatus::Loaded;
}

/* Reason text for CaLoadStatus::InternalError. */
#define CA_CHECK_FAILED_REASON "could not check the CA file: out of memory"

/* Longest path an error shows, so the reason and remedy fit the ODBC message limit. */
#define SSL_ERROR_PATH_SHOWN 100

/** A path short enough for an error message, with the middle of a long one elided. */
static std::string shownPath(const std::string &path)
{
    if (path.size() <= SSL_ERROR_PATH_SHOWN) {
        return path;
    }
    const size_t half = (SSL_ERROR_PATH_SHOWN - 3) / 2;
    return path.substr(0, half) + "..." + path.substr(path.size() - half);
}

/** printf into a std::string. */
static std::string formatText(const char *format, ...)
{
    char buf[MAXPGPATH + MAX_TEMP_BUF_LEN];
    va_list args;

    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    return buf;
}

/** The reason for a CA file state, "" when the state is Ok. */
static std::string caFileStateReason(TrustedCaFileState state, int savedErrno)
{
    switch (state) {
        case TrustedCaFileState::NotFound:
        case TrustedCaFileState::NotReadable:
            return formatText("could not be opened: %s", strerror(savedErrno));
        case TrustedCaFileState::NotRegular:
            return "is not a regular file";
        default:
            return std::string();
    }
}

/** The reason for a path too long to hold. */
static std::string tooLongReason(const std::optional<size_t> &needed)
{
    if (needed.has_value()) {
        return formatText("is %d bytes long, which is more than the %d bytes a CA file "
                          "path may have", (int)*needed, MAXPGPATH - 1);
    }
    return formatText("is longer than the %d bytes a CA file path may have",
                      MAXPGPATH - 1);
}

/** A CA file named or found, before it is checked. */
struct CaFileCandidate {
    CaSource source = CaSource::None;
    std::string path;              // empty when tooLong
    bool tooLong = false;
    std::optional<size_t> needed;  // the length a too-long path needs, when known
};

/** What checking a CA file found. */
enum class CaFileVerdict {
    Usable,
    Unresolved,  // the path names no file: missing, or too long to hold
    Unusable,    // a file is there, but holds no certificate OpenSSL can read
    CheckFailed  // the check itself could not run
};

/** Records a path, or that it is too long for libpq. */
static void setCandidatePath(CaFileCandidate &candidate, CaSource source,
                             const std::string &path)
{
    candidate.source = source;
    if (path.size() + 1 > MAXPGPATH) {
        candidate.tooLong = true;
        candidate.needed = path.size();
    } else {
        candidate.path = path;
    }
}

/** Checks a CA file the way libpq loads it: stat first, then parse. */
static CaFileVerdict checkCaFile(const CaFileCandidate &candidate, std::string &reason)
{
    int savedErrno = 0;

    if (candidate.tooLong) {
        reason = tooLongReason(candidate.needed);
        return CaFileVerdict::Unresolved;
    }

    // Separate statement: as arguments of one call, savedErrno could be read
    // before rs_ssl_ca_file_state sets it.
    const TrustedCaFileState state = rs_ssl_ca_file_state(candidate.path.c_str(), &savedErrno);

    reason = caFileStateReason(state, savedErrno);
    if (state == TrustedCaFileState::NotFound) {
        return CaFileVerdict::Unresolved;
    }
    if (!reason.empty()) {
        return CaFileVerdict::Unusable;
    }

    // libpq would fail the handshake, and prefer would then retry in plaintext.
    const CaLoadStatus loadStatus = caFileLoadStatus(candidate.path.c_str());
    if (loadStatus == CaLoadStatus::InternalError) {
        reason = CA_CHECK_FAILED_REASON;
        return CaFileVerdict::CheckFailed;
    }
    if (loadStatus == CaLoadStatus::Invalid) {
        reason = "holds no certificate the driver can load";
        return CaFileVerdict::Unusable;
    }
    return CaFileVerdict::Usable;
}

/**
 * Finds the built-in root.crt and says why it cannot be used, "" when it can.
 * Parsed in full only beside a CA file, as it holds 144 certificates.
 */
static std::string builtInRootUnusableReason(int caFileInPlay, std::string &path,
                                             bool &checkFailed)
{
    char *driverPath = getDriverPath();
    int savedErrno = 0;

    checkFailed = false;
    path.clear();
    if (driverPath == NULL || *driverPath == '\0') {
        if (driverPath != NULL) {
            free(driverPath);
        }
        return "cannot be found, because the driver directory could not be determined";
    }

    path = std::string(driverPath) + PATH_SEPARATOR_CHAR + REDSHIFT_ROOT_CERT_FILE;
    free(driverPath);

    // A shortened path would name no file.
    if (path.size() + 1 > MAXPGPATH) {
        return tooLongReason(path.size());
    }

    const TrustedCaFileState state = rs_ssl_ca_file_state(path.c_str(), &savedErrno);
    std::string reason = caFileStateReason(state, savedErrno);
    if (!reason.empty()) {
        return reason;
    }

    if (!rs_ssl_ca_file_has_certificate_header(path.c_str())) {
        return "holds no certificate in the PEM form libpq reads";
    }

    if (!caFileInPlay) {
        return std::string();
    }

    const CaLoadStatus loadStatus = caFileLoadStatus(path.c_str());
    if (loadStatus == CaLoadStatus::InternalError) {
        checkFailed = true;
        return CA_CHECK_FAILED_REASON;
    }
    if (loadStatus == CaLoadStatus::Invalid) {
        return "holds no certificate the driver can load";
    }
    return std::string();
}

/** What the libpq service file says about sslrootcert. */
struct ServiceCaSetting {
    bool present = false;  // the group sets it, possibly to ""
    std::string value;
    CaSource source = CaSource::ServiceFile;
};

/**
 * Reads the sslrootcert the PGSERVICE group sets. PQconndefaults() fills an unset option from
 * PGSSLROOTCERT, so a value equal to that variable is left to the environment.
 */
static ServiceCaSetting getServiceFileCaSetting(const char *pEnvRootCert)
{
    PQconninfoOption *pDefaults;
    PQconninfoOption *pOption;
    const char *pService = getenv("PGSERVICE");
    ServiceCaSetting setting;

    // Only a PGSERVICE group can name one; skip PQconndefaults otherwise.
    if (pService == NULL || pService[0] == '\0') {
        return setting;
    }

    pDefaults = PQconndefaults();
    if (pDefaults == NULL) {
        // libpq reports an unreadable service file when it connects, so carry on.
        RS_LOG_DEBUG("RSLIBPQ",
                     "PQconndefaults() read no settings for PGSERVICE=%s", pService);
        return setting;
    }

    for (pOption = pDefaults; pOption->keyword != NULL; pOption++) {
        if (strcmp(pOption->keyword, "sslrootcert") == 0) {
            if (pOption->val != NULL &&
                (pEnvRootCert == NULL || strcmp(pOption->val, pEnvRootCert) != 0)) {
                setting.present = true;
                setting.value = pOption->val;
            }
            break;
        }
    }

    PQconninfoFree(pDefaults);
    return setting;
}

/**
 * Finds the CA file in libpq's order: TrustStore, CaFile, CaPath, the service file,
 * PGSSLROOTCERT, then the user's default root.crt. The first one set wins.
 */
static CaFileCandidate findCaFile(const RS_CONNECT_PROPS_INFO &properties)
{
    CaFileCandidate candidate;
    const struct {
        CertPathOption option;
        CaSource source;
        const char *value;
    } callerOptions[] = {
        {CertPathOption::TrustStore, CaSource::TrustStore, properties.szTrustStore},
        {CertPathOption::CaFile, CaSource::CaFile, properties.szCaFile},
        {CertPathOption::CaPath, CaSource::CaPath, properties.szCaPath},
    };

    // A too-long option keeps its rank, so a lower one cannot take its place.
    for (const auto &caller : callerOptions) {
        const CertPathStatus &status = properties.certPathStatusOf(caller.option);

        if (status.overlong) {
            candidate.source = caller.source;
            candidate.tooLong = true;
            candidate.needed = status.requiredLength;
            return candidate;
        }
        if (caller.value[0] != '\0') {
            std::string path = caller.value;
            if (caller.source == CaSource::CaPath) {
                path = path + PATH_SEPARATOR_CHAR + REDSHIFT_ROOT_CERT_FILE;
            }
            setCandidatePath(candidate, caller.source, path);
            return candidate;
        }
    }

    // The service file ranks above the environment, as in libpq. An empty value set there
    // still stops the search, since libpq then never reads PGSSLROOTCERT.
    const char *pEnvRootCert = getenv("PGSSLROOTCERT");
    const ServiceCaSetting service = getServiceFileCaSetting(pEnvRootCert);

    if (service.present && !service.value.empty()) {
        setCandidatePath(candidate, service.source, service.value);
        return candidate;
    }
    if (!service.present && pEnvRootCert != NULL && pEnvRootCert[0] != '\0') {
        setCandidatePath(candidate, CaSource::Environment, pEnvRootCert);
        return candidate;
    }

    // libpq loads the user's default root.crt when nothing names a CA file. A look-up, not
    // a request, so an absent file is no CA file at all. The buffer is larger than libpq's,
    // so a home directory libpq would cut short is seen whole.
    char szHomeDir[2 * MAXPGPATH];
    char szPath[RS_SSL_USER_DEFAULT_CERT_PATH_MAX];

    szHomeDir[0] = '\0';
    if (!pqGetHomeDirectory(szHomeDir, (int)sizeof(szHomeDir))) {
        return candidate;
    }
    if (!rs_ssl_compose_user_default_cert_path(szHomeDir, szPath, sizeof(szPath))) {
        // libpq would look at a shortened path, so treat it as a CA file that cannot be found.
        if (szHomeDir[0] != '\0') {
            candidate.source = CaSource::UserDefault;
            candidate.tooLong = true;
            if (strlen(szHomeDir) + 1 < sizeof(szHomeDir)) {
                candidate.needed =
                    strlen(szHomeDir) + 1 + strlen(RS_SSL_USER_DEFAULT_CERT_SUFFIX);
            }
        }
        return candidate;
    }
    if (rs_ssl_ca_file_state(szPath, NULL) != TrustedCaFileState::NotFound) {
        // Passed to libpq as sslrootcert, so libpq does not compose it again.
        setCandidatePath(candidate, CaSource::UserDefault, szPath);
    }
    return candidate;
}

/** The error for a CA file or built-in root.crt that rules the connection out. */
static SslConfigError sslConfigError(const char *subject, const std::string &reason,
                                     const std::string &path, const char *mode,
                                     const char *remedy)
{
    if (path.empty()) {
        return SslConfigError{formatText("%s %s. SSLMode=%s needs it; %s.", subject,
                                         reason.c_str(), mode, remedy)};
    }
    return SslConfigError{formatText("%s %s: \"%s\". SSLMode=%s needs it; %s.", subject,
                                     reason.c_str(), shownPath(path).c_str(), mode,
                                     remedy)};
}

/**
 * Decides which CA file and which built-in root.crt libpq loads, before any socket opens.
 * @param sslMode The validated SSL mode; not "disable".
 */
static SslResolution resolveSslConnectionOptions(const RS_CONNECT_PROPS_INFO &properties,
                                                 const char *sslMode)
{
    SslConnectionOptions options;
    const CaFileCandidate candidate = findCaFile(properties);
    CaFileVerdict verdict = CaFileVerdict::Unresolved;
    std::string reason;
    std::string subject;

    options.mode = sslMode;
    options.source = candidate.source;

    // A too-long option ranked below the CA file would not have been read anyway.
    for (size_t i = 0; i < kCertPathOptionCount; i++) {
        const CertPathOption option = static_cast<CertPathOption>(i);
        if (properties.certPathStatusOf(option).overlong &&
            strcmp(certOptionName(option), caSourceName(candidate.source)) != 0) {
            options.warnings.push_back(formatText(
                "%s path was too long to keep and is ignored; the CA file comes from %s",
                certOptionName(option), caSourceName(candidate.source)));
        }
    }

    if (candidate.source != CaSource::None) {
        subject = formatText("The %s CA file", caSourceName(candidate.source));
        verdict = checkCaFile(candidate, reason);
        if (verdict == CaFileVerdict::CheckFailed) {
            return sslConfigError(subject.c_str(), reason, candidate.path, sslMode,
                                  "no connection was tried");
        }
        // Every mode stops here, so prefer and allow never reach libpq's plaintext
        // retry. A named file that is not a certificate is a mistake worth showing.
        if (verdict == CaFileVerdict::Unusable) {
            const std::string remedy =
                formatText("fix the file or remove %s", caSourceName(candidate.source));
            return sslConfigError(subject.c_str(), reason, candidate.path, sslMode,
                                  remedy.c_str());
        }
    }

    const int caFileInPlay = candidate.source != CaSource::None;
    const bool caFileUsable = caFileInPlay && verdict == CaFileVerdict::Usable;

    // The verify modes always validate. require, prefer and allow validate whenever a
    // usable caller or ambient CA was resolved; otherwise they keep libpq's non-verifying
    // behavior by suppressing its user-default lookup and loading no built-in root.
    bool validationRequired = rs_ssl_mode_verifies_cert(sslMode) || caFileUsable;
    if (!validationRequired) {
        if (caFileInPlay) {
            // A named CA that cannot resolve must not silently downgrade validation.
            validationRequired = true;
        } else {
            options.rootCert = std::string();
            return options;
        }
    }

    std::string builtInPath;
    bool builtInCheckFailed = false;
    const std::string builtInReason =
        builtInRootUnusableReason(caFileInPlay, builtInPath, builtInCheckFailed);

    if (builtInCheckFailed || (!builtInReason.empty() && !caFileUsable)) {
        // Nothing else is left to validate against. Name the CA file that would have
        // stood in, or the message reads as if none was asked for.
        if (caFileInPlay) {
            const std::string remedy =
                formatText("the %s CA file could not be used either, so fix %s or "
                           "reinstall the driver",
                           caSourceName(candidate.source),
                           caSourceName(candidate.source));
            return sslConfigError("The built-in root.crt", builtInReason, builtInPath,
                                  sslMode, remedy.c_str());
        }
        return sslConfigError("The built-in root.crt", builtInReason, builtInPath, sslMode,
                              "reinstall the driver, or name a CA file with CaFile");
    }

    if (!builtInReason.empty()) {
        options.warnings.push_back(formatText(
            "The built-in root.crt \"%s\" %s; validating against the %s CA file alone",
            builtInPath.c_str(), builtInReason.c_str(), caSourceName(candidate.source)));
    } else {
        options.builtInRootCert = builtInPath;
    }

    if (caFileUsable) {
        options.rootCert = candidate.path;
    } else if (caFileInPlay) {
        if (candidate.tooLong) {
            options.warnings.push_back(formatText(
                "%s path %s; validating against the built-in root.crt instead",
                subject.c_str(), reason.c_str()));
        } else {
            options.warnings.push_back(formatText(
                "%s \"%s\" %s; validating against the built-in root.crt instead",
                subject.c_str(), candidate.path.c_str(), reason.c_str()));
        }
        // Not empty, which libpq would fill from the home directory.
        options.rootCert = builtInPath;
    } else {
        options.rootCert = std::string();
    }
    return options;
}

SQLRETURN libpqConnect(RS_CONN_INFO *pConn)
{
//    RS_ENV_INFO *pEnv = pConn->phenv;
    RS_CONNECT_PROPS_INFO *pConnectProps = pConn->pConnectProps;
    RS_CONN_ATTR_INFO *pConnAttr = pConn->pConnAttr;
    char **ppKeywords = (char **)rs_calloc(MAX_CONNECT_PROPS, sizeof(char *));
    char **ppValues = (char **)rs_calloc(MAX_CONNECT_PROPS, sizeof(char *));
    PGconn * pgConn = NULL;
    char *pError = NULL;
    int fail = FALSE;
    int iCount = 0;
    char szLoginTimeout[MAX_NUMBER_BUF_LEN];
    int  networkError = 0;
    int  connectRetryCount = pConnectProps->iConnectionRetryCount;
    char szCscEnable[MAX_NUMBER_BUF_LEN];
    char szCscMaxFileSize[MAX_NUMBER_BUF_LEN];
    char szCscThreshold[MAX_NUMBER_BUF_LEN];
    char szSslMode[MAX_IDEN_LEN];
    char szStreamingCursorRows[MAX_NUMBER_BUF_LEN];
    // Holds the strings the SSL keywords point at until the connection is made.
    SslConnectionOptions sslOptions;
	char szClientProtocolVersion[MAX_NUMBER_BUF_LEN];
	char szDriverDiscoveryVersion[MAX_NUMBER_BUF_LEN];
	char szOsVersion[MAX_TEMP_BUF_LEN];
	char szDriverVersion[MAX_TEMP_BUF_LEN];

    if(ppKeywords && ppValues)
    {
        ppKeywords[iCount] = "host";
        ppValues[iCount++] = pConnectProps->szHost;

        ppKeywords[iCount] = "user";
		ppValues[iCount++] = (pConnectProps->szUser[0] == '\0') ? NULL : pConnectProps->szUser;

        ppKeywords[iCount] = "password";
        ppValues[iCount++] = pConnectProps->szPassword;

        ppKeywords[iCount] = "port";
        ppValues[iCount++] = pConnectProps->szPort;

        ppKeywords[iCount] = "dbname";
        ppValues[iCount++] = pConnectProps->szDatabase;

        // CscEnable
        snprintf(szCscEnable,sizeof(szCscEnable),"%d",pConnectProps->iCscEnable);
        ppKeywords[iCount] = "CscEnable";
        ppValues[iCount++] = szCscEnable;

        if(pConnectProps->iCscEnable)
        {
            // CscMaxFileSize
            snprintf(szCscMaxFileSize,sizeof(szCscMaxFileSize), "%lld",pConnectProps->llCscMaxFileSize);
            ppKeywords[iCount] = "CscMaxFileSize";
            ppValues[iCount++] = szCscMaxFileSize;

            // CscPath
            ppKeywords[iCount] = "CscPath";
            ppValues[iCount++] = pConnectProps->szCscPath;

            // CscThreshold
            snprintf(szCscThreshold,sizeof(szCscThreshold),"%lld",pConnectProps->llCscThreshold);
            ppKeywords[iCount] = "CscThreshold";
            ppValues[iCount++] = szCscThreshold;
        }

        if(pConnAttr)
        {
            // Login timeout
            snprintf(szLoginTimeout,sizeof(szLoginTimeout), "%d",pConnAttr->iLoginTimeout);
            ppKeywords[iCount] = "connect_timeout";
            ppValues[iCount++] = szLoginTimeout;
        }

        // SSL parameters
        szSslMode[0] = '\0';

        rs_strncpy(szSslMode, pConnectProps->szSslMode,sizeof(szSslMode));

        if(szSslMode[0] == '\0')
        {
          // sslmode
          if(pConnectProps->iEncryptionMethod == 0)
			  rs_strncpy(szSslMode,"disable", sizeof(szSslMode));
          else
		  if(pConnectProps->iEncryptionMethod == 1)
			  rs_strncpy(szSslMode, "verify-ca", sizeof(szSslMode));
		  else
		  if (pConnectProps->iEncryptionMethod == 2)
			  rs_strncpy(szSslMode,"verify-full", sizeof(szSslMode));
		  else
		  if (pConnectProps->iEncryptionMethod == 3)
			  rs_strncpy(szSslMode,"require", sizeof(szSslMode));
        }

        ppKeywords[iCount] = "sslmode";
        ppValues[iCount++] = szSslMode;

        // The mismatch policy goes to libpq as an argument, not a keyword, so no
        // connection string can ask for it.
        RS_LOG_DEBUG("RSLIBPQ",
                     "SSLMode=%s, SSLModeSource=%s, SSLMismatchPolicy=%s",
                     szSslMode, sslModeSourceName(pConnectProps->iSslModeSource),
                     pConnectProps->iSslMismatchPolicy ==
                             PQ_SSL_MISMATCH_ALLOW_TEMPORARILY
                         ? "tolerate mismatch" : "strict");

        if(_stricmp(szSslMode,"disable") != 0)
        {
          SslResolution resolution = resolveSslConnectionOptions(*pConnectProps, szSslMode);

          // The failure comes before any socket opens, so no server state is attached.
          if (const SslConfigError *pSslError = std::get_if<SslConfigError>(&resolution)) {
              RS_LOG_ERROR("RSLIBPQ", "%s", pSslError->message.c_str());
              addError(&pConn->pErrorList, "HY000", (char *)pSslError->message.c_str(), 0,
                       NULL);

              ppKeywords = (char **)rs_free(ppKeywords);
              ppValues = (char **)rs_free(ppValues);

              return SQL_ERROR;
          }

          sslOptions = std::get<SslConnectionOptions>(std::move(resolution));
          for (const std::string &warning : sslOptions.warnings) {
              RS_LOG_WARN("RSLIBPQ", "%s", warning.c_str());
          }

          // Logged after the checks, so "loaded" means the driver read a certificate from it.
          RS_LOG_DEBUG("RSLIBPQ",
                       "SSLMode=%s, CA file channel=%s, built-in root.crt=%s",
                       sslOptions.mode.c_str(), caSourceName(sslOptions.source),
                       sslOptions.builtInRootCert ? "loaded" : "not loaded");

          // libpq fills only unset options, so both are passed, empty when unused, and a
          // service file or the environment cannot refill them.
          ppKeywords[iCount] = "ssldefaultrootcert";
          ppValues[iCount++] = sslOptions.builtInRootCert
                                   ? (char *)sslOptions.builtInRootCert->c_str()
                                   : (char *)"";

          if (sslOptions.rootCert) {
              ppKeywords[iCount] = "sslrootcert";
              ppValues[iCount++] = (char *)sslOptions.rootCert->c_str();
          }
        }

        // Kerberos
        if(pConnectProps->szKerberosServiceName[0] != '\0')
        {
            ppKeywords[iCount] = "krbsrvname";
            ppValues[iCount++] = pConnectProps->szKerberosServiceName;
        }

#ifdef WIN32
        if(pConnectProps->szKerberosAPI[0] != '\0' && strcmp(pConnectProps->szKerberosAPI, "GSS") == 0)
        {
			// Set Kerberos API as GSS. Default is SSPI on Windows.
            ppKeywords[iCount] = "gsslib";
            ppValues[iCount++] = "gssapi";
        }
#endif
		if(IS_TRACE_LEVEL_DEBUG())
		{
			RS_LOG_DEBUG("RSLIBPQ", "pConnectProps->szKerberosServiceName=%s", pConnectProps->szKerberosServiceName);
			RS_LOG_DEBUG("RSLIBPQ", "pConnectProps->szKerberosAPI=%s", pConnectProps->szKerberosAPI);
		}

        if(pConnectProps->iStreamingCursorRows > 0)
        {
            // StreamingCursorRows
            snprintf(szStreamingCursorRows,sizeof(szStreamingCursorRows), "%d",pConnectProps->iStreamingCursorRows);
            ppKeywords[iCount] = "StreamingCursorRows";
            ppValues[iCount++] = szStreamingCursorRows;
		}

		// client_protocol_version
		if(pConnectProps->iClientProtocolVersion != -1)
			snprintf(szClientProtocolVersion, sizeof(szClientProtocolVersion), "%d", pConnectProps->iClientProtocolVersion);
		else
			snprintf(szClientProtocolVersion, sizeof(szClientProtocolVersion), "%d", EXTENDED_RESULT_METADATA_SERVER_PROTOCOL_VERSION);
		ppKeywords[iCount] = "client_protocol_version";
		ppValues[iCount++] = szClientProtocolVersion;

		// Driver discovery version
		snprintf(szDriverDiscoveryVersion, sizeof(szDriverDiscoveryVersion), "%d", DRIVER_DISCOVERY_VERSION);
		ppKeywords[iCount] = "driver_discovery_version";
		ppValues[iCount++] = szDriverDiscoveryVersion;

		// Driver version
		// The " | <pkg_type>" suffix is baked in at compile time via
		// ODBC_DRIVER_VERSION_PKG_SUFFIX (see rsversion.h.in). Source builds
		// resolve it to "" so the wire string matches the historical format.
		ppKeywords[iCount] = "driver_version";
		snprintf(szDriverVersion, sizeof(szDriverVersion),"Redshift ODBC Driver %s%s", ODBC_DRIVER_VERSION, ODBC_DRIVER_VERSION_PKG_SUFFIX);
		ppValues[iCount++] = szDriverVersion;

		// OS version
#if defined(WIN32) || defined(_WIN64)
		DWORD dwVersion = 0;
		DWORD dwMajorVersion = 0;
		DWORD dwMinorVersion = 0;
		DWORD dwBuild = 0;
		dwVersion = GetVersion();
		dwMajorVersion = (DWORD)(LOBYTE(LOWORD(dwVersion)));
		dwMinorVersion = (DWORD)(HIBYTE(LOWORD(dwVersion)));
		if (dwVersion < 0x80000000)
		{
			dwBuild = (DWORD)(HIWORD(dwVersion));
		}


		// Processor Architecture
		SYSTEM_INFO siSysInfo;
		GetSystemInfo(&siSysInfo);
		char *w_arch = "Unknown";

		switch (siSysInfo.wProcessorArchitecture)
		{
		case PROCESSOR_ARCHITECTURE_AMD64:
		{
			w_arch = "x64";
			break;
		}
		case PROCESSOR_ARCHITECTURE_ARM:
		{
			w_arch = "ARM";
			break;
		}
		case PROCESSOR_ARCHITECTURE_IA64:
		{
			w_arch = "Intel Itanium";
			break;
		}
		case PROCESSOR_ARCHITECTURE_UNKNOWN:
		default:
		{
			w_arch = "Unknown";
		}
		}

		snprintf(szOsVersion, sizeof(szOsVersion), "Windows  %ld.%ld(%ld) %s", dwMajorVersion, dwMinorVersion, dwBuild, w_arch);

#else
		struct utsname buffer;

		if (0 == uname(&buffer))
		{
			snprintf(szOsVersion, sizeof(szOsVersion),"%s %s %s %s", buffer.sysname, buffer.release, buffer.machine, buffer.version);
		}
		else
			snprintf(szOsVersion, sizeof(szOsVersion), "%s", "Unknown");

#endif // #if defined(WIN32) || defined(_WIN64)

		ppKeywords[iCount] = "os_version";
		ppValues[iCount++] = szOsVersion;

		// Plugin name
		char *plugin_name = (char *)((pConnectProps->isIAMAuth || pConnectProps->isNativeAuth)
			? ((pConnectProps->pIamProps->szPluginName[0] != '\0')
				? pConnectProps->pIamProps->szPluginName : "none")
			: "none");
		ppKeywords[iCount] = "plugin_name";
		ppValues[iCount++] = plugin_name;
		if(IS_TRACE_LEVEL_DEBUG()) {
			RS_LOG_DEBUG("RSLIBPQ", "using plugin_name=%s", plugin_name);
		}

		// TCP Proxy
		if (pConnectProps->pTcpProxyProps
			&&  pConnectProps->pTcpProxyProps->szHost[0] != '\0')
		{
			ppKeywords[iCount] = "proxy_host";
			ppValues[iCount++] = pConnectProps->pTcpProxyProps->szHost;
			ppKeywords[iCount] = "proxy_port";
			ppValues[iCount++] = pConnectProps->pTcpProxyProps->szPort;
			ppKeywords[iCount] = "proxy_user";
			ppValues[iCount++] = pConnectProps->pTcpProxyProps->szUser;
			ppKeywords[iCount] = "proxy_credentials";
			ppValues[iCount++] = pConnectProps->pTcpProxyProps->szPassword;
		}

		// Keep alive
		if (pConnectProps->szKeepAlive[0] != '\0')
		{
			ppKeywords[iCount] = "keepalives";
			ppValues[iCount++] = pConnectProps->szKeepAlive;
			if (pConnectProps->szKeepAliveIdle[0] != '\0')
			{
				ppKeywords[iCount] = "keepalives_idle";
				ppValues[iCount++] = pConnectProps->szKeepAliveIdle;
			}
			if (pConnectProps->szKeepAliveCount[0] != '\0')
			{
				ppKeywords[iCount] = "keepalives_count";
				ppValues[iCount++] = pConnectProps->szKeepAliveCount;
			}
			if (pConnectProps->szKeepAliveInterval[0] != '\0')
			{
				ppKeywords[iCount] = "keepalives_interval";
				ppValues[iCount++] = pConnectProps->szKeepAliveInterval;
			}
		}

		// Min TLS
		if (pConnectProps->szMinTLS[0] != '\0')
		{
			ppKeywords[iCount] = "min_tls";
			ppValues[iCount++] = pConnectProps->szMinTLS;
		}

		// Prefer post-quantum hybrid TLS groups (default on)
		if (pConnectProps->szPreferPQ[0] != '\0')
		{
			ppKeywords[iCount] = "prefer_pq";
			ppValues[iCount++] = pConnectProps->szPreferPQ;
		}

		// Always passed (empty when unset), so a service file cannot fill it.
		ppKeywords[iCount] = "use_system_trust_store";
		ppValues[iCount++] = pConnectProps->szUseSystemTrustStore;
		ppKeywords[iCount] = "allow_self_signed_cert";
		ppValues[iCount++] = pConnectProps->szAllowSelfSignedServerCert;
		ppKeywords[iCount] = "check_cert_revocation";
		ppValues[iCount++] = pConnectProps->szCheckCertRevocation;

		if (pConnectProps->szIdpType[0] != '\0')
		{
			ppKeywords[iCount] = "idp_type";
			ppValues[iCount++] = pConnectProps->szIdpType;
		}

		if(pConnectProps->pIamProps) {
            if(_stricmp(plugin_name, PLUGIN_BROWSER_IDC_AUTH) == 0) {
                ppKeywords[iCount] = RS_TOKEN_TYPE;
                ppValues[iCount++] = RS_TOKEN_TYPE_ACCESS_TOKEN;
            } else if(_stricmp(plugin_name, PLUGIN_IDP_TOKEN_AUTH) == 0 && pConnectProps->pIamProps->szTokenType[0] != '\0') {
				ppKeywords[iCount] = RS_TOKEN_TYPE;
				ppValues[iCount++] = pConnectProps->pIamProps->szTokenType;
			}
		}

		if (pConnectProps->pIamProps &&
			 (_stricmp(plugin_name, PLUGIN_IDP_TOKEN_AUTH) == 0) &&
			pConnectProps->pIamProps->szIdentityNamespace[0] != '\0') {
			ppKeywords[iCount] = RS_IDENTITY_NAMESPACE;
			ppValues[iCount++] = pConnectProps->pIamProps->szIdentityNamespace;
			if(IS_TRACE_LEVEL_DEBUG()) {
				RS_LOG_DEBUG("RSLIBPQ", "using identity_namespace=%s", pConnectProps->pIamProps->szIdentityNamespace);
			}
		}

		if (pConnectProps->szProviderName[0] != '\0')
		{
			ppKeywords[iCount] = "provider_name";
			ppValues[iCount++] = pConnectProps->szProviderName;
		}

		if (pConnectProps->pIamProps
			&& pConnectProps->pIamProps->pszJwt)
		{
			ppKeywords[iCount] = "web_identity_token";
			ppValues[iCount++] = pConnectProps->pIamProps->pszJwt;
		}

		if(pConnAttr->szApplicationName[0] == '\0')
			getApplicationName(pConn);
		if (pConnAttr->szApplicationName[0] != '\0')
		{
			ppKeywords[iCount] = "application_name";
			ppValues[iCount++] = pConnAttr->szApplicationName;
		}

		if (pConnAttr->szCompression[0] != '\0')
		{
			ppKeywords[iCount] = "compression";
			ppValues[iCount++] = pConnAttr->szCompression;
		}

        if (IS_TRACE_LEVEL_DEBUG())
        {
            RS_LOG_DEBUG("RSLIBPQ",
                            "pConnectProps->iStreamingCursorRows=%d",
                            pConnectProps->iStreamingCursorRows);
            RS_LOG_DEBUG("RSLIBPQ", "pConnectProps->iCscEnable=%d",
                            pConnectProps->iCscEnable);
            if (pConnectProps->iCscEnable) {
                RS_LOG_DEBUG(
                    "RSLIBPQ",
                    "Possible Cursor Mode (if rowset size exceed memory limit and may consume disk space): Client Side Cursor");
            } else if (pConnectProps->iStreamingCursorRows > 0) {
                RS_LOG_DEBUG("RSLIBPQ", "Possible Cursor Mode (if FWD only cursor): Streaming Cursor");
            } else {
                RS_LOG_DEBUG(
                    "RSLIBPQ",
                    "Possible Cursor Mode (may go OOM or slow down system depends on size of rows v/s actual physical memory): All-in-Memory Cursor");
            }
        }

        // Last terminated as NULL
        ppKeywords[iCount] = NULL; 

        do
        {
            networkError = FALSE;
            pgConn = pqConnectdbParamsWithSslPolicy(
                (const char **)ppKeywords, (const char **)ppValues, FALSE,
                (PQSslMismatchPolicy)pConnectProps->iSslMismatchPolicy);

            // Release previous connection resources
            libpqFreeConnect(pConn);

            // Set new connection
            pConn->pgConn = pgConn;

            // Enable libpq tracing

            pError = libpqErrorMsg(pConn);

            fail = (pError && *pError != '\0'); 

            if(pError) {
                RS_LOG_ERROR("RSLIBPQ", "pError=%s", pError);
            }
            else {
                RS_LOG_DEBUG("RSLIBPQ", "No error after PQconnectdbParams");
            }

            if(fail && pError && strstr(pError, NETWORK_ERR_MSG_TEXT))
            {
                if(connectRetryCount > 0)
                {
                    connectRetryCount--;
                    networkError = TRUE;
                    Sleep(pConnectProps->iConnectionRetryDelay * 1000);
                }
            }
        }while(networkError);

        if(fail)
            addError(&pConn->pErrorList,"HY000", pError, 0, pConn);

        if(!pgConn) 
            fail = TRUE;

        if(!fail)
        {
            char *pTemp = libpqParameterStatus(pConn,"padb_version"); // server_version

            // We will get and send the audit trail info as SET commands. 
            // getAuditTrailInfo(pConn);

            // Send audit trail info
            // onConnectAuditInfoExecute(pConn);

            // Check for on connect execute
            if(pConnectProps->pInitializationString && *(pConnectProps->pInitializationString))
            {
                SQLRETURN rc = onConnectExecute(pConn,pConnectProps->pInitializationString);
                fail = (rc != SQL_SUCCESS);
            }

			// Check for READONLY
			if (!fail 
				&& ((pConnAttr && pConnAttr->iAccessMode == SQL_MODE_READ_ONLY)
				|| (pConnectProps->iReadOnly == 1))
			)
			{
				SQLRETURN rc = onConnectExecute(pConn, "SET READONLY=1");
				fail = (rc != SQL_SUCCESS);
			}

            if(!fail)
                pConn->iStatus = RS_OPEN_CONNECTION;
        }
    }
    else
        fail = TRUE;

    ppKeywords = (char **)rs_free(ppKeywords);
    ppValues = (char **)rs_free(ppValues);

    return (fail) ? SQL_ERROR : SQL_SUCCESS;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Disconnect using libpq.
//
void libpqDisconnect(RS_CONN_INFO *pConn)
{
    if(pConn->pgConn != NULL)
    {
        // Wait for any csc thread executing, otherwise it may leads to IOException and some log on server side.
        pgWaitForCscThreadToFinish(pConn->pgConn, TRUE);

        pqCloseConnection(pConn->pgConn);
    }
}

/*====================================================================================================================================================*/

/**
 * @brief Waits for the connection's client-side cursor thread to read the rest
 *        of its query's results, if it is still reading.
 * @param pConn The connection; it must be valid.
 */
void libpqWaitForCscThread(RS_CONN_INFO *pConn)
{
    if(pConn->pgConn != NULL)
    {
        pgWaitForCscThreadToFinish(pConn->pgConn, FALSE);
    }
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Release libpq resources.
//
void libpqFreeConnect(RS_CONN_INFO *pConn)
{
    if(pConn->pgConn != NULL)
    {
        // Still open when the app frees the handle without SQLDisconnect, or
        // after a failed connect. SQLDisconnect has already closed it.
        if(PQsocket(pConn->pgConn) >= 0)
        {
            // Shut the socket first: a CSC thread blocked reading it then
            // returns, so the wait below ends, and closing sends no data that
            // could block on an unresponsive server.
            pqShutdownConnection(pConn->pgConn);
            pgWaitForCscThreadToFinish(pConn->pgConn, TRUE);

            // Close before freeing, so a failed connect also releases its socket and SSL state.
            pqCloseConnection(pConn->pgConn);
        }
        pqFreeConnection(pConn->pgConn);
        pConn->pgConn = NULL;
    }
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get connection parameter status using libpq.
//
char *libpqParameterStatus(RS_CONN_INFO *pConn, const char *paramName)
{
    return (char *) PQparameterStatus(pConn->pgConn,paramName); 
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get SQLState using libpq.
//
char *libpqGetNativeSqlState(RS_CONN_INFO *pConn)
{
    return (pConn) ? pqGetNativeSqlState(pConn->pgConn) : NULL;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get error message.
//
char *libpqErrorMsg(RS_CONN_INFO *pConn)
{
    return PQerrorMessage(pConn->pgConn);
}


/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Return TRUE if transaction status is idle otherwise FALSE.
//
int libpqIsTransactionIdle(RS_CONN_INFO *pConn)
{
    PGTransactionStatusType pgTxnStatus = PQtransactionStatus(pConn->pgConn);

    return(pgTxnStatus == PQTRANS_IDLE);
}

/**
 * @brief Tell whether the server aborted the open transaction.
 *
 * After an error inside a transaction the server rejects every command until
 * COMMIT or ROLLBACK, and the cursors of that transaction can no longer be
 * read.
 *
 * @param pConn Connection handle
 * @return 1 when the transaction status is PQTRANS_INERROR
 */
static int libpqIsTransactionAborted(RS_CONN_INFO *pConn)
{
    return PQtransactionStatus(pConn->pgConn) == PQTRANS_INERROR;
}

/*====================================================================================================================================================*/

/**
 * @brief Returns TRUE if a command is actively in-flight on the connection.
 *
 * Uses PQtransactionStatus to check PQTRANS_ACTIVE, which libpq sets whenever
 * a command has been sent and the server has not yet returned all results.
 * This covers sync execute, sync prepare, async execute, and transaction
 * commands (BEGIN/COMMIT/ROLLBACK) uniformly.
 *
 * Used by SQLCancel to distinguish "command in-flight" from "idle after
 * SQLMoreResults drained all results" — both states have pResultHead == NULL
 * but only the former should trigger a server-side cancel.
 *
 * @param pConn  Connection info; returns FALSE if NULL or not connected.
 * @return TRUE if PQTRANS_ACTIVE, FALSE otherwise.
 */
int libpqIsCommandInFlight(RS_CONN_INFO *pConn)
{
    if (!pConn || !pConn->pgConn)
        return FALSE;

    PGTransactionStatusType pgTxnStatus = PQtransactionStatus(pConn->pgConn);

    return(pgTxnStatus == PQTRANS_ACTIVE);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Execute BEGIN, END, COMMIT or ROLLBACK kind of transaction command.
//
SQLRETURN libpqExecuteTransactionCommand(RS_CONN_INFO *pConn, char *cmd, int iLockRequired)
{
    int fail = FALSE;
    PGresult *pgResult;


    if(iLockRequired)
    {
        // Lock connection sem to protect multiple stmt execution at same time.
        rsLockSem(pConn->hSemMultiStmt);

        // Wait for current csc thread to finish, if any.
        pgWaitForCscThreadToFinish(pConn->pgConn, FALSE);
    }

	// We have to release any result of streaming cursor before executing internal command
	skipAllResultsOfStreamingRowsUsingConnection(pConn);

    pgResult = PQexec(pConn->pgConn, cmd);

    if(PQresultStatus(pgResult) != PGRES_COMMAND_OK)
    {
        char *pError = libpqErrorMsg(pConn);

        fail = (pError && *pError != '\0'); 

        if(fail)
            addError(&pConn->pErrorList,"HY000", pError, 0, pConn);
    }

    PQclear(pgResult);
    pgResult = NULL;

    if(iLockRequired)
    {
        // Unlock connection sem
        rsUnlockSem(pConn->hSemMultiStmt);
    }

    return (fail) ? SQL_ERROR : SQL_SUCCESS;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Cancel the query.
//
// You don't have to lock on cancel request, but need to drain the pending result after sending cancel.
SQLRETURN libpqCancelQuery(RS_STMT_INFO *pStmt)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_CONN_INFO *pConn = pStmt->phdbc;

    // Validate connection handle
    // Cancellation requires a valid, active connection to the server
    // Without a connection, we cannot send the cancellation request
    if (!pConn || !pConn->pgConn) {
        RS_LOG_ERROR("libpqCancelQuery", "Invalid connection");
        addError(&pStmt->pErrorList, "HY000",
            "Invalid connection for cancellation", 0, NULL);
        return SQL_ERROR;
    }

    PGcancel *pgCancelObj = PQgetCancel(pConn->pgConn);

    if (pgCancelObj) {
        RS_LOG_TRACE("libpqCancelQuery", "Canceling query through PQgetCancel object");

        char errBuf[MAX_ERR_MSG_LEN + 1];
        int valid; 
            
        errBuf[0] = '\0';
        errBuf[MAX_ERR_MSG_LEN] = '\0';

        // Send cancellation request to the server
        // PQcancel performs the following:
        // 1. Opens a NEW connection to the server (separate from query connection)
        // 2. Sends a cancellation message
        // 3. Returns immediately without waiting for query to actually stop
        //
        // Return value:
        // - 1 (TRUE): Cancellation request sent successfully
        // - 0 (FALSE): Cancellation failed (errBuf contains reason)
        //
        // Important: Success means the REQUEST was sent, not that the query was canceled
        // The query may still complete if it finishes before cancellation takes effect
        valid = PQcancel(pgCancelObj, errBuf, MAX_ERR_MSG_LEN);
        if (!valid) {
            // Cancellation request failed
            // Possible reasons:
            // - Network error (cannot reach server)
            // - Invalid backend PID or secret key
            // - Server is shutting down
            // - Query already completed
            rc = SQL_ERROR;
            if (errBuf[0] == '\0') {
                snprintf(errBuf, sizeof(errBuf), "Cancellation failed without error message");
            }
            addError(&pStmt->pErrorList,"HY018", errBuf, 0, NULL);
            RS_LOG_DEBUG("libpqCancelQuery", "Error message: %s", errBuf);
        } else {
            // Cancellation request sent successfully
            // Set flag to skip all pending results from the canceled query
            //
            // Why this is needed:
            // - The server will send back error 57014 ("Query cancelled on user's request")
            // - There may be partial results already in the network buffer
            // - We need to discard these to prevent them from appearing in subsequent operations
            //
            // Important: This flag tells the driver to SKIP results, but does NOT consume them
            // The 57014 error remains in the connection's message stream until explicitly consumed
            // Caller must handle this by either:
            // 1. Consuming the error via PQgetResult loop (recommended)
            // 2. Calling SQLFreeStmt(SQL_CLOSE) to clear the statement
            // 3. Calling SQLEndTran(SQL_ROLLBACK) to clear the transaction
            pgSetSkipAllResultsCsc(pStmt->pCscStatementContext, TRUE);
            RS_LOG_DEBUG("libpqCancelQuery", "Query cancellation successfully, skipping results");
        }

        PQfreeCancel(pgCancelObj);
        pgCancelObj = NULL;
    } else {
        char *pError = libpqErrorMsg(pConn);
        RS_LOG_DEBUG("libpqCancelQuery", "Failed to get PGcancel object: %s",
            pError ? pError : "unknown error");
        rc = SQL_ERROR;
        if (!isNullOrEmptyString((SQLCHAR*)pError)) {
            addError(&pStmt->pErrorList,"HY000", pError, 0, pConn);
        } else {
            addError(&pStmt->pErrorList,"HY000", "Failed to obtain cancel object from server", 0, NULL);
        }
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Execute direct or prepare the SQL statement using libpq.
//
SQLRETURN libpqExecuteDirectOrPrepared(RS_STMT_INFO *pStmt, char *pszCmd, int executePrepared)
{
    SQLRETURN rc;
    int asyncEnable = isAsyncEnable(pStmt);

    if(!asyncEnable)
    {
        rc = libpqExecuteDirectOrPreparedOnThread(pStmt, pszCmd, executePrepared, TRUE, TRUE);
    }
    else
    {
        // Execute async on thread
        if(pStmt->pExecThread == NULL
            || pStmt->pExecThread->rc == SQL_NEED_DATA)
        {
            RS_EXEC_THREAD_INFO *pExecThread = pStmt->pExecThread;

            if(pExecThread == NULL)
            {
                pStmt->pExecThread = pExecThread = (RS_EXEC_THREAD_INFO *)new RS_EXEC_THREAD_INFO();
                if(pExecThread == NULL)
                {
                    rc = SQL_ERROR;
                    addError(&pStmt->pErrorList,"HY001", "Memory allocation error", 0, NULL);
                    goto error;
                }
            }

            // Set thread execution context
            pExecThread->executePrepared = executePrepared;
            pExecThread->pszCmd = (char *)rs_free(pExecThread->pszCmd);
            pExecThread->pszCmd = rs_strdup(pszCmd, SQL_NTS);
            pExecThread->rc = SQL_STILL_EXECUTING;
            pExecThread->iPrepare = 0;

            // create thread
            pExecThread->hThread = rsCreateThread((void *)libpqExecuteDirectOrPreparedThreadProc, pStmt);
            if(pExecThread->hThread == (THREAD_HANDLE)(long) NULL)
            {
                // Release thread info
                waitAndFreeExecThread(pStmt, FALSE);

                // Execute on same thread
                rc = libpqExecuteDirectOrPreparedOnThread(pStmt, pszCmd, executePrepared, TRUE, TRUE);
            }
            else
                rc = SQL_STILL_EXECUTING;
        }
        else
        {
            rc = checkExecutingThread(pStmt);
            if(rc != SQL_STILL_EXECUTING)
                waitAndFreeExecThread(pStmt, FALSE);
        }
    }

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Execute direct or prepare on a separate thread using this thread procedure.
//
#ifdef WIN32
void
#endif
#if defined LINUX 
void *
#endif
libpqExecuteDirectOrPreparedThreadProc(void *pArg)
{
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)pArg;
    RS_EXEC_THREAD_INFO *pExecThread = pStmt->pExecThread;
    SQLRETURN rc;

    rc = libpqExecuteDirectOrPreparedOnThread(pStmt, pExecThread->pszCmd, pExecThread->executePrepared, TRUE, TRUE);

    setThreadExecutionStatus(pExecThread, rc);

#ifdef WIN32
    return;
#endif
#if defined LINUX 
    return NULL;
#endif
}

/*====================================================================================================================================================*/

/**
 * @brief Decide whether another statement's open portal stops a new execution.
 *
 * Pure function so the rule can be unit tested without a connection. The
 * policy is described at prepareOtherPortalsForExecution.
 *
 * The rule is the same under autocommit on and off: while a portal still
 * has rows on the server, Redshift does not answer any other query on the
 * session (a simple query never returns; Parse fails and aborts the
 * transaction), so nothing else may be sent.
 *
 * @param iPortalActive    The other statement has an open portal
 * @param iPortalSuspended That portal still has rows on the server
 * @return 1 when the new execution must be refused, otherwise 0
 */
int portalBlocksOtherExecution(int iPortalActive, int iPortalSuspended)
{
    return iPortalActive && iPortalSuspended;
}

/**
 * @brief Find another statement whose UseDeclareFetch cursor still has rows
 *        on the server (portalBlocksOtherExecution).
 *
 * @warning The caller holds hSemMultiStmt and hStmtListMutex.
 *
 * @param pConn Connection handle
 * @param pSelf The statement about to use the connection (skipped)
 * @return The blocking statement, or NULL
 */
static RS_STMT_INFO *findBlockingPortal(RS_CONN_INFO *pConn, RS_STMT_INFO *pSelf)
{
    for (RS_STMT_INFO *pCur = pConn->phstmtHead; pCur; pCur = pCur->pNext) {
        if (pCur != pSelf && portalBlocksOtherExecution(pCur->iPortalActive, pCur->iPortalSuspended)) {
            return pCur;
        }
    }
    return NULL;
}

/**
 * @brief Tell whether the connection's open transaction is one the driver
 *        started for a UseDeclareFetch cursor under autocommit.
 *
 * Such a transaction is not the application's, so SQLEndTran must not end it:
 * committing would destroy the cursor while the application is still reading
 * it. The driver commits it itself when the cursor closes. Only possible with
 * UseDeclareFetch on, the only mode that opens portals.
 *
 * @param pConn Connection handle
 * @return 1 if a statement has an open portal in a driver-started transaction
 */
int libpqHasDriverPortalTransaction(RS_CONN_INFO *pConn)
{
    RS_STMT_INFO *pCur;
    int found = 0;

    if (!pConn) {
        return found;
    }

    // The list mutex keeps another thread from freeing a statement while
    // this walk reads it (see hStmtListMutex).
    rsLockMutex(pConn->hStmtListMutex);
    for (pCur = pConn->phstmtHead; pCur; pCur = pCur->pNext) {
        if (pCur->iPortalActive && pCur->iPortalNeedsCommit) {
            RS_LOG_DEBUG("PORTAL", "Open transaction is the cursor's own (autocommit on): portal=_rs_portal_%p",
                         (void *)pCur);
            found = 1;
            break;
        }
    }
    rsUnlockMutex(pConn->hStmtListMutex);
    return found;
}

/**
 * @brief Give the application the transactions of open UseDeclareFetch
 *        cursors when it turns autocommit off.
 *
 * Under autocommit on, the driver starts a transaction for each cursor and
 * commits it when the cursor closes. Once autocommit is off, the open
 * transaction is the application's: the cursors stay open, the driver
 * commits nothing when they close, and the application's commit or rollback
 * ends them, the same as for a cursor opened with autocommit off. The new
 * autocommit value is stored under the same lock, so a cursor another
 * thread opens in between cannot start a driver transaction under
 * autocommit off.
 *
 * @param pConn Connection handle
 */
void libpqAdoptPortalTransactions(RS_CONN_INFO *pConn)
{
    RS_STMT_INFO *pCur;

    if (!pConn) {
        return;
    }

    rsLockSem(pConn->hSemMultiStmt);
    rsLockMutex(pConn->hStmtListMutex);  // order: hSemMultiStmt, then the list mutex
    for (pCur = pConn->phstmtHead; pCur; pCur = pCur->pNext) {
        if (pCur->iPortalActive && pCur->iPortalNeedsCommit) {
            RS_LOG_DEBUG("PORTAL", "Autocommit off, cursor joins the application transaction: portal=_rs_portal_%p",
                         (void *)pCur);
            pCur->iPortalNeedsCommit = 0;
        }
    }
    pConn->pConnAttr->iAutoCommit = SQL_AUTOCOMMIT_OFF;
    rsUnlockMutex(pConn->hStmtListMutex);
    rsUnlockSem(pConn->hSemMultiStmt);
}

/**
 * @brief Update the driver's cursor state after the application's COMMIT or
 *        ROLLBACK ended the transaction.
 *
 * The server already dropped the portals (server-side cursors) of that
 * transaction; Redshift has no WITH HOLD. What is left is driver state: each
 * statement still marks its cursor open, and a statement the driver created
 * for direct execution still exists on the server (prepared statements
 * outlive transactions). If the marks stayed, the next batch would be asked
 * of a portal that is gone, which fails and aborts the next transaction.
 * So for each such statement this clears the marks and closes the
 * driver-created statement (libpqPortalClose; its Close('P') for a portal
 * the server already dropped is answered without error), and a cursor that
 * still had rows on the server is marked, so its next fetch past the rows in
 * memory fails locally with 24000.
 *
 * @warning Caller must hold pConn->hSemMultiStmt: the closes are sent on the
 * connection, and without it another thread's statement could send its own
 * messages in between, or open a cursor this walk then treats as ended.
 *
 * @note Holds hStmtListMutex while the cursors are closed on the server, so
 * addStatement and removeStatement on other threads wait for these round
 * trips (see hStmtListMutex).
 *
 * @param pConn Connection handle
 */
static void endApplicationTransactionPortals(RS_CONN_INFO *pConn)
{
    RS_STMT_INFO *pCur;

    if (!pConn) {
        return;
    }

    rsLockMutex(pConn->hStmtListMutex);  // order: hSemMultiStmt, then the list mutex
    for (pCur = pConn->phstmtHead; pCur; pCur = pCur->pNext) {
        if (pCur->iPortalActive && !pCur->iPortalNeedsCommit) {
            int iHadRowsLeft = pCur->iPortalSuspended;

            RS_LOG_DEBUG("PORTAL", "Transaction ended, closing cursor: portal=_rs_portal_%p rowsLeft=%d",
                         (void *)pCur, iHadRowsLeft);
            libpqPortalClose(pCur, FALSE);  // FALSE: caller holds the lock
            pCur->iPortalEndedByTransaction = iHadRowsLeft;
        }
    }
    rsUnlockMutex(pConn->hStmtListMutex);
}

/**
 * @brief Close the application-transaction cursors that still have rows on
 *        the server, before the application's COMMIT or ROLLBACK is sent.
 *
 * Redshift keeps the backend of a suspended portal that reads compute-node
 * data waiting for that portal's next Execute. A simple query sent in that
 * state is refused ("Invalid protocol sequence 'Q' while in PortalSuspended
 * state") and no ReadyForQuery follows, so the COMMIT would never return.
 * Close('P') is accepted in that state. The transaction end destroys these
 * cursors anyway, so closing them first loses nothing; each one is marked so
 * its next fetch past the rows in memory fails with 24000.
 *
 * @warning Caller must hold pConn->hSemMultiStmt.
 *
 * @note Holds hStmtListMutex while the cursors are closed on the server, so
 * addStatement and removeStatement on other threads wait for these round
 * trips (see hStmtListMutex).
 *
 * @param pConn Connection handle
 */
static void closeSuspendedApplicationPortals(RS_CONN_INFO *pConn)
{
    RS_STMT_INFO *pCur;

    if (!pConn) {
        return;
    }

    rsLockMutex(pConn->hStmtListMutex);  // order: hSemMultiStmt, then the list mutex
    for (pCur = pConn->phstmtHead; pCur; pCur = pCur->pNext) {
        if (pCur->iPortalActive && pCur->iPortalSuspended && !pCur->iPortalNeedsCommit) {
            RS_LOG_DEBUG("PORTAL", "Transaction ending, closing cursor with rows left: portal=_rs_portal_%p",
                         (void *)pCur);
            libpqPortalClose(pCur, FALSE);  // FALSE: caller holds the lock
            pCur->iPortalEndedByTransaction = 1;
        }
    }
    rsUnlockMutex(pConn->hStmtListMutex);
}

/**
 * @brief End the application-transaction cursors when no transaction is open.
 *
 * A server cursor exists only inside a transaction, so when the connection is
 * idle, every cursor still marked open in the application's transaction is
 * gone. This also covers a COMMIT or ROLLBACK sent as SQL text, which does not
 * go through SQLEndTran, and a failed COMMIT that left the transaction open
 * (then nothing is closed).
 *
 * @warning Caller must hold pConn->hSemMultiStmt and not the list mutex.
 *
 * @param pConn Connection handle
 */
static void endPortalsOfEndedTransaction(RS_CONN_INFO *pConn)
{
    if (libpqIsTransactionIdle(pConn)) {
        endApplicationTransactionPortals(pConn);
    }
}

/**
 * @brief Make room for a connection attribute change that the server applies
 *        to the session, such as SQL_ATTR_TXN_ISOLATION.
 *
 * Under autocommit on, a UseDeclareFetch cursor runs in a transaction the
 * driver started. That transaction is not the application's, so it must not
 * make the attribute look blocked by an open transaction. The same rule as for
 * another statement applies: while such a cursor still has rows on the server
 * the change is refused with HY000, and a fully read one is closed and
 * committed first.
 *
 * @note Holds hStmtListMutex while the cursors are closed on the server, so
 * addStatement and removeStatement on other threads wait for these round
 * trips (see hStmtListMutex).
 *
 * @param pConn Connection handle
 * @return SQL_SUCCESS, or SQL_ERROR with the error on the connection
 */
SQLRETURN libpqFreeDriverPortalTransaction(RS_CONN_INFO *pConn)
{
    RS_STMT_INFO *pCur;
    SQLRETURN rc = SQL_SUCCESS;

    if (!pConn) {
        return SQL_ERROR;
    }
    if (!pConn->pConnectProps->iUseDeclareFetch) {
        return SQL_SUCCESS;
    }

    rsLockSem(pConn->hSemMultiStmt);
    rsLockMutex(pConn->hStmtListMutex);
    for (pCur = pConn->phstmtHead; pCur; pCur = pCur->pNext) {
        if (portalBlocksOtherExecution(pCur->iPortalActive, pCur->iPortalSuspended)) {
            RS_LOG_ERROR("PORTAL", "Refusing attribute change, busy with portal=_rs_portal_%p",
                         (void *)pCur);
            addError(&pConn->pErrorList, "HY000",
                     RS_PORTAL_BUSY_TEXT
                     "Read all of its rows or close it before changing this attribute",
                     0, NULL);
            rc = SQL_ERROR;
            break;
        }
    }
    for (pCur = pConn->phstmtHead; rc == SQL_SUCCESS && pCur; pCur = pCur->pNext) {
        if (pCur->iPortalActive && pCur->iPortalNeedsCommit) {
            libpqPortalClose(pCur, FALSE);  // fully read: close and commit
        }
    }
    rsUnlockMutex(pConn->hStmtListMutex);
    rsUnlockSem(pConn->hSemMultiStmt);
    return rc;
}

/**
 * @brief Forget the portal state of every statement when the connection is
 *        closed.
 *
 * SQLDisconnect closes the socket, which ends the server cursors and their
 * transactions. It frees the application's statements first, so the list is
 * normally empty here; any statement still on it must not keep its cursor
 * flags, or a later SQLConnect on the same connection handle would refuse
 * every statement with "Connection is busy". Nothing is sent to the server.
 *
 * @param pConn Connection handle
 */
void libpqResetPortalsOnDisconnect(RS_CONN_INFO *pConn)
{
    RS_STMT_INFO *pCur;

    if (!pConn) {
        return;
    }

    // hSemMultiStmt first, then the list mutex, like every other walk: an
    // execution on another thread sets the cursor flags under hSemMultiStmt,
    // and must not set them again after this reset.
    rsLockSem(pConn->hSemMultiStmt);
    rsLockMutex(pConn->hStmtListMutex);
    for (pCur = pConn->phstmtHead; pCur; pCur = pCur->pNext) {
        libpqForgetPortal(pCur);
    }
    rsUnlockMutex(pConn->hStmtListMutex);
    rsUnlockSem(pConn->hSemMultiStmt);
}

/**
 * @brief Clear the portal state of one statement without contacting the
 *        server.
 *
 * Used when the server side of the portal is gone or is about to go with the
 * session: after SQLDisconnect, and for an internal SQL_DROP while the
 * connection is torn down.
 *
 * @param pStmt Statement handle
 */
void libpqForgetPortal(RS_STMT_INFO *pStmt)
{
    if (!pStmt) {
        return;
    }
    pStmt->iPortalActive = 0;
    pStmt->iPortalSuspended = 0;
    pStmt->iPortalNeedsCommit = 0;
    pStmt->iPortalOwnsStmt = 0;
    pStmt->iPortalCancelRequested = 0;
    pStmt->iPortalFetchInFlight = 0;
    pStmt->iPortalEndedByTransaction = 0;
}

/**
 * @brief Tell whether the statement's current result is read through a portal.
 *
 * Used by SQLRowCount and SQL_DIAG_CURSOR_ROW_COUNT: only one batch is ever in
 * memory, so the total row count is unknown, also after the portal closes.
 *
 * @param pStmt Statement handle
 * @return 1 when the result is (or was) read through a portal
 */
int libpqIsPortalResult(RS_STMT_INFO *pStmt)
{
    return pStmt && (pStmt->iPortalActive
                     || (pStmt->pResultHead && pStmt->pResultHead->iFromPortal));
}

/**
 * @brief Commit or roll back the application's transaction (SQLEndTran).
 *
 * Does nothing when no transaction is open, or when the open one is the
 * driver's own cursor transaction (libpqHasDriverPortalTransaction). With
 * UseDeclareFetch on, that check and the command run under hSemMultiStmt, so
 * a cursor another thread is opening at the same moment is seen before
 * COMMIT is sent. With it off, no cursors exist.
 *
 * @param pConn Connection handle
 * @param cmd   COMMIT or ROLLBACK
 * @return SQL_SUCCESS, or SQL_ERROR with the error on the connection
 */
SQLRETURN libpqEndApplicationTransaction(RS_CONN_INFO *pConn, char *cmd)
{
    SQLRETURN rc = SQL_SUCCESS;

    if (!pConn->pConnectProps->iUseDeclareFetch) {
        if (!libpqIsTransactionIdle(pConn)) {
            rc = libpqExecuteTransactionCommand(pConn, cmd, TRUE);
        }
        return rc;
    }

    rsLockSem(pConn->hSemMultiStmt);
    pgWaitForCscThreadToFinish(pConn->pgConn, FALSE);
    if (!libpqIsTransactionIdle(pConn) && !libpqHasDriverPortalTransaction(pConn)) {
        closeSuspendedApplicationPortals(pConn);  // Redshift refuses COMMIT next to a suspended portal
        rc = libpqExecuteTransactionCommand(pConn, cmd, FALSE);  // FALSE: lock held
        endPortalsOfEndedTransaction(pConn);  // only when the transaction really ended
    }
    rsUnlockSem(pConn->hSemMultiStmt);
    return rc;
}

/**
 * @brief SQLCancel on a UseDeclareFetch cursor that still has rows on the server.
 *
 * The cursor's batches are read during SQLFetch, so the query is still being
 * processed.
 *  - A batch is being read right now (SQLFetch on another thread): the server
 *    is asked to cancel it and that fetch fails with HY008.
 *  - No batch is being read: the cursor is closed here and its transaction
 *    committed, so the connection is free when SQLCancel returns. The next
 *    SQLFetch cannot be relied on to do it, because some driver managers
 *    (unixODBC) answer it themselves after SQLCancel.
 *
 * @note A server cancel applies to the connection, not to one statement.
 * Other statements are refused while this cursor has rows left, so the
 * cancel cannot land on another cursor; one that arrives after this batch
 * finished stops this cursor's next batch.
 *
 * @param pStmt Statement with an open, suspended portal
 * @return SQL_SUCCESS, or SQL_ERROR when the cancel request could not be sent
 */
SQLRETURN libpqCancelPortal(RS_STMT_INFO *pStmt)
{
    if (!pStmt) {
        RS_LOG_ERROR("PORTAL", "SQLCancel: invalid statement handle");
        return SQL_INVALID_HANDLE;
    }
    RS_CONN_INFO *pConn = pStmt->phdbc;

    // Set first, then read iPortalFetchInFlight; the fetch does the reverse.
    // Both are sequentially consistent (RsAtomicInt), so either this sees the
    // read in flight and cancels it on the server, or the fetch sees the flag
    // before it sends. If the server cancel arrives after that batch already
    // finished, the flag still stops the next batch.
    pStmt->iPortalCancelRequested = 1;
    if (pStmt->iPortalFetchInFlight) {
        RS_LOG_DEBUG("PORTAL", "SQLCancel: a batch is being read, cancelling it on the server: portal=_rs_portal_%p",
                     (void *)pStmt);
        SQLRETURN rc = libpqCancelQuery(pStmt);
        if (rc == SQL_ERROR) {
            // The cancel did not reach the server: SQLCancel reports the
            // failure, so the cursor must not stop at its next batch either.
            pStmt->iPortalCancelRequested = 0;
        }
        return rc;
    }

    // Autocommit off: the cursor is in the application's transaction and is
    // not closed here: closing would wait for the connection lock, which
    // another statement holds for its whole query. It stays open, so it still
    // refuses other statements on the connection (findBlockingPortal) until
    // the application closes it or ends the transaction. The flag set above
    // stops it: its next batch read fails with HY008 and closes it, as do
    // closing the cursor and ending the transaction.
    if (!pStmt->iPortalNeedsCommit) {
        RS_LOG_DEBUG("PORTAL", "SQLCancel: no batch being read, the cursor stops at its next batch (autocommit off): portal=_rs_portal_%p",
                     (void *)pStmt);
        return SQL_SUCCESS;
    }

    // No batch is being read, so nothing runs on the server. Take the
    // connection lock only now: a fetch holds it for the whole batch read,
    // and waiting for it above would delay the server cancel. If a fetch
    // starts right after the check above, it sees the flag set above and
    // fails (closing the cursor) before it sends, so this wait is short.
    RS_LOG_DEBUG("PORTAL", "SQLCancel: no batch being read, closing the cursor: portal=_rs_portal_%p",
                 (void *)pStmt);
    rsLockSem(pConn->hSemMultiStmt);
    int iWasActive = pStmt->iPortalActive;
    libpqPortalClose(pStmt, FALSE);  // FALSE: lock held; no-op if a fetch already closed it
    // The cursor is closed, but the rows already read are still returned and the
    // application must see the cancel when they run out (HY008, see SQLFetch).
    pStmt->iPortalCancelRequested = iWasActive;
    // With EnforceSingleStatement this statement owns the connection until its
    // cursor is closed. The cursor is closed now, but a driver manager may
    // answer the application's later SQLCloseCursor itself (24000) so the
    // release there would never run: give the connection back here.
    if (iWasActive) {
        releaseConnectionFromStatement(pStmt);
    }
    rsUnlockSem(pConn->hSemMultiStmt);
    return SQL_SUCCESS;
}

/**
 * @brief Make room for a new execution next to other statements' open portals.
 *
 * Only used with UseDeclareFetch, the only mode that opens portals.
 *  - If a portal still has rows on the server, the new execution is refused
 *    with HY000, under autocommit on and off. This covers every execution,
 *    catalog functions (SQLTables, SQLColumns) included, and SQLPrepare
 *    (libpqPrepareOnThread). Redshift does not answer another query while a
 *    portal on compute-node data is suspended: a simple query never returns,
 *    and Parse fails and aborts the transaction. The application must read
 *    the rest or close that cursor first, or use another connection.
 *  - Autocommit on: a fully read portal is closed and the driver's
 *    transaction committed before the new statement runs.
 *  - Autocommit off: a fully read portal is already closed; the
 *    application's transaction stays open until it commits or rolls back.
 *
 * @warning Caller MUST call rsLockSem(pConn->hSemMultiStmt) before calling
 * this function, and rsUnlockSem(pConn->hSemMultiStmt) after it returns.
 * This function does not lock or check locking itself, and passes FALSE
 * through to the inner libpqPortalClose so it doesn't try to re-acquire
 * the lock.
 *
 * Why this matters: hSemMultiStmt is a plain binary semaphore, not
 * reentrant. The execution path that reaches this function can itself be
 * entered recursively on the same thread (e.g. refcursor auto-fetch calling
 * back into the same execute function while the outer call still holds the
 * lock). If this function, or the caller wrapping it, tried to lock
 * hSemMultiStmt again while that same thread already holds it, the lock
 * attempt would block forever: only that same thread could release it, but
 * it can't, since it is stuck waiting on this call to return. That is why
 * locking is the caller's responsibility, gated on whether the caller
 * itself is the one that originally acquired the lock, rather than done
 * unconditionally inside this function.
 *
 * @note Holds hStmtListMutex while the cursors are closed on the server, so
 * addStatement and removeStatement on other threads wait for these round
 * trips (see hStmtListMutex).
 *
 * @param pConn  The connection to scan
 * @param pSelf  The statement about to execute (skipped; adds the error)
 * @return SQL_SUCCESS to go ahead, SQL_ERROR when the execution is refused
 */
static SQLRETURN prepareOtherPortalsForExecution(RS_CONN_INFO *pConn, RS_STMT_INFO *pSelf)
{
    RS_STMT_INFO *pCur;
    SQLRETURN rc = SQL_SUCCESS;

    // A COMMIT or ROLLBACK sent as SQL text by the previous statement ended
    // the application's transaction and its cursors.
    endPortalsOfEndedTransaction(pConn);

    // The list mutex keeps another thread from freeing a statement while
    // these walks read it. Order: hSemMultiStmt (held by the caller), then
    // the list mutex. Nothing below takes the list mutex again. It is
    // released on every way out, also if adding the error throws.
    rsLockMutex(pConn->hStmtListMutex);
    auto unlockList = make_scope_exit([pConn]() noexcept { rsUnlockMutex(pConn->hStmtListMutex); });

    // Check first, so nothing is closed when the execution is refused.
    pCur = findBlockingPortal(pConn, pSelf);
    pSelf->iPortalRefusedBusy = pCur ? 1 : 0;
    if (pCur) {
        RS_LOG_ERROR("PORTAL", "Refusing execution of stmt %p, busy with portal=_rs_portal_%p",
                     (void *)pSelf, (void *)pCur);
        addError(&pSelf->pErrorList, "HY000",
                 RS_PORTAL_BUSY_TEXT
                 "Read all of its rows or close it before running another statement "
                 "on this connection, or use another connection",
                 0, NULL);
        rc = SQL_ERROR;
    }

    for (pCur = pConn->phstmtHead; rc == SQL_SUCCESS && pCur; pCur = pCur->pNext) {
        if (pCur != pSelf && pCur->iPortalActive && pCur->iPortalNeedsCommit) {
            // Fully read: close and commit, so the new statement does not run
            // inside the driver's transaction.
            libpqPortalClose(pCur, FALSE);  // FALSE: caller already holds the lock
        }
    }

    return rc;
}

/**
 * @brief Refuse a new execution or SQLPrepare before anything is done for it,
 *        when another statement's UseDeclareFetch cursor still has rows on the
 *        server.
 *
 * Callers run this before makeItReadyForNewQueryExecution, which sends a
 * Close for the statement's old prepared query. That message must not go out
 * next to a suspended portal: the server may not answer it, and the driver
 * would forget a prepared statement that is still on the server (a later
 * SQLPrepare on the handle then fails with "already exists"). A refused
 * statement sends nothing and keeps its state. The same rule is checked again
 * under the lock when the execution starts (prepareOtherPortalsForExecution,
 * libpqPrepareOnThread), in case another thread opened a cursor in between.
 *
 * @param pStmt    The statement about to execute or prepare
 * @param iPrepare TRUE for SQLPrepare, FALSE for an execution; picks the text
 * @return SQL_ERROR (HY000 added) when refused, otherwise SQL_SUCCESS
 */
SQLRETURN libpqRefuseIfConnectionBusy(RS_STMT_INFO *pStmt, int iPrepare)
{
    RS_CONN_INFO *pConn = pStmt->phdbc;
    RS_STMT_INFO *pBlocking;

    if (!pConn->pConnectProps->iUseDeclareFetch) {
        return SQL_SUCCESS;
    }

    rsLockSem(pConn->hSemMultiStmt);
    auto unlockSem = make_scope_exit([pConn]() noexcept { rsUnlockSem(pConn->hSemMultiStmt); });

    // A COMMIT or ROLLBACK sent as SQL text ended the cursors it covered.
    endPortalsOfEndedTransaction(pConn);

    rsLockMutex(pConn->hStmtListMutex);
    pBlocking = findBlockingPortal(pConn, pStmt);
    rsUnlockMutex(pConn->hStmtListMutex);
    if (!pBlocking) {
        return SQL_SUCCESS;
    }

    RS_LOG_ERROR("PORTAL", "Refusing %s of stmt %p before cleanup, busy with portal=_rs_portal_%p",
                 iPrepare ? "SQLPrepare" : "execution", (void *)pStmt, (void *)pBlocking);
    pStmt->iPortalRefusedBusy = 1;
    if (iPrepare) {
        addError(&pStmt->pErrorList, "HY000",
                 RS_PORTAL_BUSY_TEXT
                 "Read all of its rows or close it before preparing another statement "
                 "on this connection, or use another connection",
                 0, NULL);
    } else {
        addError(&pStmt->pErrorList, "HY000",
                 RS_PORTAL_BUSY_TEXT
                 "Read all of its rows or close it before running another statement "
                 "on this connection, or use another connection",
                 0, NULL);
    }
    return SQL_ERROR;
}

//---------------------------------------------------------------------------------------------------------igarish
// Execute direct or prepare on a separate thread.
//
// executePrepared = 1, if execute prepared. 0 means execute direct.
SQLRETURN libpqExecuteDirectOrPreparedOnThread(RS_STMT_INFO *pStmt, char *pszCmd, int executePrepared, int iCheckForRefCursor, int iLockRequired)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_CONN_INFO *pConn = pStmt->phdbc;
    int  iNumBindParams = 0;
    char **ppBindParamVals = NULL;
    int *piParamFormats = NULL;
    RS_BIND_PARAM_STR_BUF *pBindParamStrBuf = NULL;
    int iBindParam;
    int iBeginCommand = FALSE;
    int iCscThreadCreated = FALSE;
    int iLastBatchMultiInsertPrepare = FALSE;
    std::vector<Oid> paramTypes;
    // Use for legacy functions that need pointer and need to indicate null as
    // empty
    auto getParamTypesPtr = [&]() -> const Oid * {
        return paramTypes.empty() ? nullptr : paramTypes.data();
    };

    // Check other statements' open portals before executing (UseDeclareFetch
    // only): an unread cursor in a transaction the driver started (autocommit
    // on) refuses this execution, a fully read one is closed and committed,
    // and cursors in the application's transaction (autocommit off) stay
    // open. See prepareOtherPortalsForExecution. This keeps this statement
    // out of another statement's hidden transaction. Done inside the same
    // lock acquisition as the rest of this function's execution (below), with
    // no unlock in between, so no other statement can open its own portal in
    // the gap between this check and this statement opening its own portal.
    // Gated on iLockRequired: when FALSE, this is a nested/recursive call
    // (e.g. refcursor auto-fetch) and an ancestor frame on this same thread
    // already holds hSemMultiStmt and already did this check for its own
    // execution.
    if(iLockRequired)
    {
        // Lock connection sem to protect multiple stmt execution at same time.
        rsLockSem(pConn->hSemMultiStmt);

        // Wait for current csc thread to finish, if any.
        pgWaitForCscThreadToFinish(pConn->pgConn, FALSE);

        if (pConn->pConnectProps->iUseDeclareFetch)
        {
            rc = prepareOtherPortalsForExecution(pConn, pStmt);
            if (rc == SQL_ERROR)
            {
                goto error;
            }
        }
    }

    if((pszCmd && !executePrepared) || executePrepared)
    {
        PGresult *pgResult = NULL;
        ExecStatusType pqRc = PGRES_COMMAND_OK;
        int asyncEnable = isAsyncEnable(pStmt);
        int sendStatus = 1;

        // Set query timeout in the server
        rc = setQueryTimeoutInServer(pStmt);

        if(rc == SQL_SUCCESS)
        {
            RS_DESC_HEADER &pIPDDescHeader = pStmt->pIPD->pDescHeader;
            RS_DESC_HEADER &pAPDDescHeader = pStmt->pStmtAttr->pAPD->pDescHeader;

            // Bind array/single value
            long lParamsToBind = (pAPDDescHeader.lArraySize <= 0) ? 1 : pAPDDescHeader.lArraySize;
            long lParamProcessed = 0;
            int  iArrayBinding = (lParamsToBind > 1);
            SQLLEN iBindOffset = (pAPDDescHeader.plBindOffsetPtr) ?  *((SQLLEN*)pAPDDescHeader.plBindOffsetPtr) : 0;
            int  iMultiInsert = pStmt->iMultiInsert;
            int  iLastBatchMultiInsert = pStmt->iLastBatchMultiInsert;
            int  iOffset = 0;

            for(lParamProcessed = 0; lParamProcessed < lParamsToBind; lParamProcessed++)
            {
                if(pStmt->pStmtAttr->pAPD->pDescRecHead)
                {
                    // Look for param at exec
                    if(!iMultiInsert && needDataAtExec(pStmt, pStmt->pStmtAttr->pAPD->pDescRecHead, lParamProcessed, executePrepared))
                    {
                        // Store arguments value for data-at-exec
                        pStmt->pszCmdDataAtExec = pszCmd;
                        pStmt->iExecutePreparedDataAtExec = executePrepared;
                        pStmt->lParamProcessedDataAtExec = lParamProcessed;
                        rc = SQL_NEED_DATA;
                    }
                    else
                    {
                        RS_DESC_REC *pDescRec;
                        RS_DESC_REC *pIPDRec;
                        int iConversionError;
                        int iNoOfParams = (pStmt->pPrepareHead) ? getNumberOfParams(pStmt) : getParamMarkerCount(pStmt);

                        iNumBindParams = countBindParams(pStmt->pStmtAttr->pAPD->pDescRecHead);

						if(!executePrepared && (pStmt->iNumOfOutOnlyParams > 0
													|| (!iArrayBinding && iNumBindParams > 0)))
							paramTypes = getParamTypes(iNumBindParams, pStmt->pStmtAttr->pAPD->pDescRecHead, pConn->pConnectProps);

                        // If user bind more than actually in query, we ignore unused.
                        if(iNoOfParams < iNumBindParams)
                            iNumBindParams = iNoOfParams;

                        if(!iMultiInsert)
                        {
                            if(iNumBindParams > 0)
                            {
                                ppBindParamVals = (char **)rs_calloc(iNumBindParams, sizeof(char *));
                                piParamFormats  = (int *)rs_calloc(iNumBindParams, sizeof(int));
                                pBindParamStrBuf = (RS_BIND_PARAM_STR_BUF *)rs_calloc(iNumBindParams, sizeof(RS_BIND_PARAM_STR_BUF));

                                if(ppBindParamVals == NULL 
                                    || piParamFormats == NULL
                                    || pBindParamStrBuf == NULL)
                                {
                                    rc = SQL_ERROR;
                                    goto error;
                                }
                            }
                        }
                        else
                        {
                            if((iNumBindParams > 0) && (ppBindParamVals == NULL))
                            {
                                ppBindParamVals = (char **)rs_calloc(iNumBindParams * iMultiInsert, sizeof(char *));
                                piParamFormats  = (int *)rs_calloc(iNumBindParams * iMultiInsert, sizeof(int));
                                pBindParamStrBuf = (RS_BIND_PARAM_STR_BUF *)rs_calloc(iNumBindParams * iMultiInsert, sizeof(RS_BIND_PARAM_STR_BUF));

                                if(ppBindParamVals == NULL 
                                    || piParamFormats == NULL
                                    || pBindParamStrBuf == NULL)
                                {
                                    rc = SQL_ERROR;
                                    goto error;
                                }
                            }
                        }

                        for(iBindParam = 0; iBindParam < iNumBindParams; iBindParam++)
                        {
                            // iValOffset is a stride = how many bytes to jump to reach the next row’s data or indicator.
                            SQLLEN iValOffset = 0;

                            pDescRec = findDescRec(pStmt->pStmtAttr->pAPD, iBindParam + 1);
                            pIPDRec  = findDescRec(pStmt->pIPD, iBindParam + 1);

                            if(!pDescRec)
                            {
                                rc = SQL_ERROR;
                                addError(&pStmt->pErrorList,"HY000", "Bind parameter not found.", 0, NULL);
                                goto error;
                            }

                            if (iArrayBinding) {
                                if (pAPDDescHeader.lBindType == SQL_BIND_BY_COLUMN) {
                                    // Column wise binding
                                    // If you are in column‑wise binding, iValOffset is handled per column (iOctetLen) which is the column size.
                                    iValOffset = pDescRec->iOctetLen;
                                }
                                else {
                                    // Row wise binding
                                    // If you are in row‑wise binding, lBindType is set to the size of your row structure 
                                    iValOffset = pAPDDescHeader.lBindType;   // how far to jump to get to next row
                                }
                                
                                if (iValOffset <= 0) {
                                    rc = SQL_ERROR;
                                    std::string err = "Invalid Array element length :" + std::to_string(iValOffset);
                                    RS_LOG_ERROR("rslibpq", "%s", err.data());
                                    addError(&pStmt->pErrorList, "HY000", err.data(), 0, NULL);
                                    goto error;
                                }
                            }

                            iOffset = (iMultiInsert) ? iOffset : iBindParam;

                            if (pDescRec->hInOutType == SQL_PARAM_OUTPUT)
                            {
                                ppBindParamVals[iOffset] = "null";
                            }
                            else
                            {
                                // -------- VALUE POINTER --------
                                char *pParamData = NULL;
                                if (pDescRec->pDataAtExec) {
                                    pParamData = pDescRec->pDataAtExec->pValue;
                                } else {
                                    if (pDescRec->pValue) {
                                        pParamData = (char *)pDescRec->pValue + (lParamProcessed * iValOffset) + iBindOffset;
                                    } else {
                                        pParamData = NULL;
                                    }
                                }
                                // -------- DATA LENGTH --------
                                SQLLEN iParamDataLen = 0;
                                if (pDescRec->pDataAtExec) {
                                    iParamDataLen = pDescRec->pDataAtExec->cbLen;
                                } else {//pcbLenInd
                                    iParamDataLen = pDescRec->cbLen;
                                }
                                // -------- INDICATOR POINTER --------
                                SQLLEN *plParamDataStrLenInd = NULL;
                                if (pDescRec->pDataAtExec) {
                                    plParamDataStrLenInd = (SQLLEN *)(void *)(&(
                                        pDescRec->pDataAtExec->cbLen));
                                } else if (pDescRec->pcbLenInd) {
                                    if (pAPDDescHeader.lBindType == SQL_BIND_BY_COLUMN) {
                                        plParamDataStrLenInd = (SQLLEN *)((char*)pDescRec->pcbLenInd + 
                                                                        iBindOffset +
                                                                        (lParamProcessed * sizeof(SQLLEN)));
                                    }
                                    else {
                                        plParamDataStrLenInd = (SQLLEN *)((char *)pDescRec->pcbLenInd +
                                                                        iBindOffset +
                                                                        (lParamProcessed * iValOffset));
                                    }
                                }
                                // -------- CONVERT --------
                                short hPrepSQLType;
                                if (pIPDRec && pIPDRec->hConciseType != 0) {
                                    hPrepSQLType = pIPDRec->hConciseType;
                                } else {
                                    hPrepSQLType = pDescRec->hParamSQLType;
                                }
                                ppBindParamVals[iOffset] = convertCParamDataToSQLData(
                                    pStmt,
                                    pParamData,
                                    iParamDataLen,
                                    plParamDataStrLenInd,
                                    pDescRec->hConciseType,
                                    pDescRec->hParamSQLType,
                                    hPrepSQLType,
                                    &(pBindParamStrBuf[iOffset]), 
                                    pDescRec,
                                    &iConversionError);
                                if (iConversionError)
                                {
                                    rc = SQL_ERROR;
                                    goto error;
                                }
                            }

                            piParamFormats[iOffset] = RS_TEXT_FORMAT;

                            iOffset++;

                        } // Bind param loop

                        // Put the param processed count
                        if(pIPDDescHeader.valid)
                        {
                            // Param processed count
                            if(pIPDDescHeader.plRowsProcessedPtr)
                                *(pIPDDescHeader.plRowsProcessedPtr) = lParamProcessed + 1;

                            // Param status
                            if(pIPDDescHeader.phArrayStatusPtr)
                            {
                                short hParamStatus;

                                if(rc == SQL_SUCCESS)
                                    hParamStatus = SQL_PARAM_SUCCESS;
                                else
                                if(rc == SQL_SUCCESS_WITH_INFO)
                                    hParamStatus = SQL_PARAM_SUCCESS_WITH_INFO;
                                else
                                if(rc == SQL_ERROR)
                                    hParamStatus = SQL_PARAM_ERROR;
                                else
                                    hParamStatus = SQL_PARAM_ERROR;

                                *(pIPDDescHeader.phArrayStatusPtr + lParamProcessed) = hParamStatus;
                            }

                    }

                    } /* !Data_At_Exec */
                }

                if(!iMultiInsert || (iMultiInsert && ((((lParamProcessed + 1) % iMultiInsert) == 0) 
                                                            || (iLastBatchMultiInsert && (lParamProcessed + 1 == lParamsToBind))
                                                      )
                                    )
                  )
                {
                    // Execute it using libpq
                    if(rc != SQL_NEED_DATA)
                    {
                        int iStopFlag = FALSE;
                        int nParams = 0;
						int iReadOutParamVals = pStmt->iFunctionCall;
                       
                        if(iMultiInsert)
                        {
                            if(iLastBatchMultiInsert && (lParamProcessed + 1 == lParamsToBind))
                            {
                                nParams = (iNumBindParams * iLastBatchMultiInsert);

                                if(!executePrepared)
                                    pszCmd = pStmt->pszLastBatchMultiInsertCmd->pBuf;
                                else
                                {
                                    iLastBatchMultiInsertPrepare = TRUE;
                                    // De-allocate previous multi-insert command and prepare last batch multi-insret command
                                    rc = rePrepareMultiInsertCommand(pStmt, pStmt->pszLastBatchMultiInsertCmd->pBuf);
                                    if(rc == SQL_ERROR)
                                         goto error;
                                }
                            }
                            else
                                nParams = (iNumBindParams * iMultiInsert);
                        }
                        else
                            nParams = iNumBindParams;

                        // Extended Query Protocol: use portal for eligible SELECT queries.
                        // Rules are in portalFetchIneligibleReason: UseDeclareFetch=1, one
                        // forward-only SELECT/WITH result, no array binding or multi-row INSERT,
                        // not a CALL or catalog query.
                        //
                        // Refcursor handling is consistent with the StreamingCursorRows path:
                        // neither batched-fetch mode auto-expands a refcursor. The streaming
                        // path reaches the shared refcursor block below but skips it via
                        // !iCscThreadCreated; the portal path returns before that block, so it
                        // skips expansion the same way. A refcursor-returning SELECT therefore
                        // yields the raw refcursor under either batched mode (see the shared
                        // TODO on the refcursor block below). Procedure CALLs are excluded here
                        // via iFunctionCall and keep their normal expansion on the Simple Query
                        // path.
                        //
                        // Prepared statements (SQLPrepare + SQLExecute) bind the application's
                        // server statement (szServerStmtName) instead of parsing a new one. Their
                        // SQL text was checked at SQLPrepare (iPreparedSingleQuery): it may sit in
                        // the application's buffer, which can change after SQLPrepare returns.
                        // Bound parameters are forwarded to Bind for both direct and prepared calls.
                        {
                            // The SQL text is only checked with UseDeclareFetch on, so
                            // nothing changes (no parse, no DEBUG line) when it is off.
                            int iSingleQuery = !pConn->pConnectProps->iUseDeclareFetch ? 0
                                : executePrepared ? pStmt->iPreparedSingleQuery
                                : isQueryEligibleForPortalFetch(pszCmd);

                            const char *pszIneligible = portalFetchIneligibleReason(
                                    pConn->pConnectProps->iUseDeclareFetch,
                                    pStmt->iFunctionCall,
                                    pStmt->iCatalogQuery,
                                    iMultiInsert,
                                    iArrayBinding,
                                    pStmt->pStmtAttr->iCursorType,
                                    iSingleQuery);

                            // Say why UseDeclareFetch did not apply, since the fallback
                            // reads the whole result into memory. When the SQL text is
                            // not a single query, isQueryEligibleForPortalFetch has
                            // already logged why, so do not log it again.
                            if (pszIneligible != NULL && iSingleQuery)
                            {
                                RS_LOG_DEBUG("PORTAL",
                                             "UseDeclareFetch not used, the whole result is read: %s (prepared=%d, params=%d)",
                                             pszIneligible, executePrepared, nParams);
                            }

                            if (pszIneligible == NULL)
                            {
                                // Lock is already held by this function, pass FALSE to avoid deadlock.
                                // Like the streaming-cursor path, batched fetch does not auto-expand
                                // refcursors, so we skip the shared refcursor block by returning here.
                                // A NULL command tells the portal path to bind the prepared statement.
                                rc = libpqExecuteWithPortal(
                                    pStmt, executePrepared ? NULL : pszCmd, nParams,
                                    executePrepared ? NULL : getParamTypesPtr(),
                                    (const char *const *)ppBindParamVals, piParamFormats,
                                    FALSE);
                                goto error;
                            }
                        }

                        // Look for whether to execute BEGIN or not
                        if((pConn->pConnAttr->iAutoCommit == SQL_AUTOCOMMIT_OFF || pStmt->iFunctionCall == TRUE)
                            && libpqIsTransactionIdle(pConn) && (lParamProcessed == 0 || iMultiInsert))
                        {
                            iBeginCommand = TRUE;
                            rc = libpqExecuteTransactionCommand(pConn, BEGIN_CMD, FALSE);
                            if(rc == SQL_ERROR)
                                goto error;
                        }

                        if(asyncEnable)
                        {
                            sendStatus = (!executePrepared) ? ( (iNumBindParams) ? PQsendQueryParams( pConn->pgConn, pszCmd, nParams, getParamTypesPtr(),(const char *const * )ppBindParamVals,NULL, piParamFormats, RS_TEXT_FORMAT)
                                                                                  : PQsendQuery(pConn->pgConn, pszCmd) )
                                                            : PQsendQueryPrepared(pConn->pgConn, pStmt->szServerStmtName, nParams, (const char *const * )ppBindParamVals, NULL, piParamFormats, RS_TEXT_FORMAT);

                            if(sendStatus)
                            {
                                pgResult = pqGetResult(pConn->pgConn, pStmt->pCscStatementContext);
                                pqRc = PQresultStatus(pgResult);
                            }
                            else
                                pqRc = PGRES_FATAL_ERROR;
                        } else {
                          if (!executePrepared) {
                            if (iNumBindParams) {
                              pgResult = pqexecParams(
                                  pConn->pgConn, pszCmd, nParams, getParamTypesPtr(),
                                  (const char *const *)ppBindParamVals, NULL,
                                  piParamFormats, RS_TEXT_FORMAT,
                                  pStmt->pCscStatementContext);
                            } else {
                              pgResult = pqExec(pConn->pgConn, pszCmd,
                                                pStmt->pCscStatementContext);
                            }
                          } else {
                            pgResult = pqExecPrepared(
                                pConn->pgConn, pStmt->szServerStmtName, nParams,
                                (const char *const *)ppBindParamVals, NULL,
                                piParamFormats, RS_TEXT_FORMAT,
                                pStmt->pCscStatementContext);
                          }
                          pqRc = PQresultStatus(pgResult);
                        }

                        // Multi result loop
                        do
                        {
                            // Even one result in error, we are retuning error.
                            rc = setResultInStmt(rc, pStmt, pgResult, FALSE, pqRc,&iStopFlag, iArrayBinding);
                            if(iStopFlag)
                                break;

							if((isStreamingCursorMode(pStmt))
								&& (rc != SQL_ERROR)
							)
							{
								iReadOutParamVals = FALSE;
								break; // We are not looping for multiple result right now
							}

                            if(!getCscThreadCreatedFlag(pStmt->pCscStatementContext))
                            {
                                // Loop for next result
                                if(asyncEnable)
                                {
                                    // If command not send, no need to check for next result.
                                    if(!sendStatus)
                                        break;

                                    // Get next result
                                    pgResult = pqGetResult(pConn->pgConn, pStmt->pCscStatementContext);
                                    if(!pgResult)
                                        break;

                                    // Get result status
                                    pqRc = PQresultStatus(pgResult);
                                }
                                else
                                {
                                    // Get next result
                                    pgResult = pqGetResult(pConn->pgConn, pStmt->pCscStatementContext);
                                    if(!pgResult)
                                        break;

                                    // Get result status
                                    pqRc = PQresultStatus(pgResult);
                                }
                            }
                            else
                            {
                                // CSC processing will happen on a thread.
                                iCscThreadCreated = TRUE;

                                // Reset the flag as we are breaking the loop
                                setCscThreadCreatedFlag(pStmt->pCscStatementContext, FALSE);

								iReadOutParamVals = FALSE;

                                break;
                            }
                        }while(TRUE); // Results  loop

						if (rc == SQL_SUCCESS)
						{
							// Put the OUT parameter values, if any
							if (iReadOutParamVals
								&& (pStmt->iNumOfOutOnlyParams > 0
									|| pStmt->iNumOfInOutOnlyParams > 0))
							{
								int rc1 = updateOutBindParametersValue(pStmt);
								if (rc1 == SQL_ERROR)
								{
									rc = rc1;
									addError(&pStmt->pErrorList, "HY000", "OUT parameter processing issue", 0, NULL);
									goto error;
								}
							}
						}
                    } // !SQL_NEED_DATA
                } 

                // Clean param buffers
                if((iNumBindParams > 0) && (!iMultiInsert || ( iMultiInsert && ((((lParamProcessed + 1) % iMultiInsert) == 0)
                                                                                    || (iLastBatchMultiInsert && (lParamProcessed + 1 == lParamsToBind))
                                                                               )
                                                             )
                                           )
                  )
                {
                    ppBindParamVals = (char **)rs_free(ppBindParamVals);
                    piParamFormats  = (int *)rs_free(piParamFormats);

                    if(pBindParamStrBuf)
                    {
                        for(iBindParam = 0; iBindParam < iNumBindParams; iBindParam++)
                        {
                            if(pBindParamStrBuf[iBindParam].iAllocDataLen > 0)
                            {
                                pBindParamStrBuf[iBindParam].pBuf = (char *)rs_free(pBindParamStrBuf[iBindParam].pBuf);
                                pBindParamStrBuf[iBindParam].iAllocDataLen = 0;
                            }
                        }

                        pBindParamStrBuf = (RS_BIND_PARAM_STR_BUF *)rs_free(pBindParamStrBuf);
                    }

					paramTypes.clear();

                    iOffset = 0;
                }
            } // Array binding loop

            if(iLastBatchMultiInsertPrepare)
            {
                iLastBatchMultiInsertPrepare = FALSE;
                // De-allocate previous multi-insert command and prepare regular multi-insret command
                rc = rePrepareMultiInsertCommand(pStmt, pStmt->pCmdBuf->pBuf);
                if(rc == SQL_ERROR)
                     goto error;
            }
        } // SQL_SUCCESS
    }
    else
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY000", "Invalid command buffer", 0, NULL);
        goto error;
    }

    // This will do recursion call, without lock
    if(iCheckForRefCursor && rc == SQL_SUCCESS && pConn->pConnectProps->iFetchRefCursor)
    {
        // TODO: We have to do RefCursor processing after CSC thread is done or do it for one result at a time.
        // Batched-fetch modes do not auto-expand refcursors: the streaming-cursor
        // path skips this block via !iCscThreadCreated, and the portal fetch path
        // (UseDeclareFetch) returns before reaching here. Both therefore return the
        // raw refcursor rather than expanded rows. Resolving the TODO above would
        // let both modes expand refcursors after the first batch.
        if(!iCscThreadCreated)
        {
            // Check for refcursor in result list, if exist execute fetch all and replce result node in-place.
            // Note that this may call this function again, so it become recursion.
            rc = checkAndAutoFetchRefCursor(pStmt);
            if(rc == SQL_ERROR)
                goto error;
        }
    }

    if(iBeginCommand)
    {
        if(pConn->pConnAttr->iAutoCommit != SQL_AUTOCOMMIT_OFF 
            && pStmt->iFunctionCall == TRUE
            && !libpqIsTransactionIdle(pConn))
        {
            // Send commit/rollback after function call, if auto commit is ON.
            libpqExecuteTransactionCommand(pConn, (char *)((rc != SQL_ERROR) ? COMMIT_CMD : ROLLBACK_CMD), FALSE);
        }
    }

    if(iLockRequired)
    {
        // Unlock connection sem
        rsUnlockSem(pConn->hSemMultiStmt);
    }

    return rc;

error:

    // Clean param buffers
    if(iNumBindParams > 0)
    {
        ppBindParamVals = (char **)rs_free(ppBindParamVals);
        piParamFormats  = (int *)rs_free(piParamFormats);

        if(pBindParamStrBuf)
        {
            for(iBindParam = 0; iBindParam < iNumBindParams; iBindParam++)
            {
                if(pBindParamStrBuf[iBindParam].iAllocDataLen > 0)
                {
                    pBindParamStrBuf[iBindParam].pBuf = (char *)rs_free(pBindParamStrBuf[iBindParam].pBuf);
                    pBindParamStrBuf[iBindParam].iAllocDataLen = 0;
                }
            }

            pBindParamStrBuf = (RS_BIND_PARAM_STR_BUF *)rs_free(pBindParamStrBuf);
        }
    }


    if(iLockRequired)
    {
        // Unlock connection sem
        rsUnlockSem(pConn->hSemMultiStmt);
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Release result related resources.
//
void libpqCloseResult(RS_RESULT_INFO *pResult)
{
    // Close csc, if any
    pgCloseCsc(pResult->pgResult);

    // Release buffers associated with result
    PQclear(pResult->pgResult);
    pResult->pgResult = NULL;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Map Pg type to SQL type.
//
short mapPgTypeToSqlType(Oid pgType, short *phRsSpecialType, int useUnicode, int boolAsChar)
{
    short sqlType;

    if(phRsSpecialType)
        *phRsSpecialType = 0;

    switch(pgType)
    {
        case BOOLOID:
        {
            if (boolAsChar) {
                sqlType = useUnicode ? SQL_WVARCHAR : SQL_VARCHAR;
                if (phRsSpecialType)
                    *phRsSpecialType = BOOLOID;
            } else {
                sqlType = SQL_BIT;
            }
            break;
        }

        case CHAROID:
        case BPCHAROID:
        {
            sqlType = useUnicode ? SQL_WCHAR : SQL_CHAR;
            break;
        }

        case INT8OID:
		case XIDOID:
		{
            sqlType = SQL_BIGINT;
            break;
        }

        case INT2OID:
        {
            sqlType = SQL_SMALLINT;
            break;
        }

        case INT4OID:
        case OIDOID:
        case CIDOID:
        {
            sqlType = SQL_INTEGER;
            break;
        }

        case FLOAT4OID:
        {
            sqlType = SQL_REAL;
            break;
        }

        case FLOAT8OID:
        {
            sqlType = SQL_DOUBLE;
            break;
        }

        case VARCHAROID:
        case NAMEOID:
        case VOIDOID:
        case INT2VECTOROID: 
        case REGPROCOID:
        case TIDOID:
        case OIDVECTOROID:
        case ABSTIMEOID:
        case INT2ARRAYOID:
        case INT4ARRAYOID:
        case NAMEARRAYOID:
        case TEXTARRAYOID:
        case FLOAT4ARRAYOID:
        case ACLITEMARRAYOID:
        case ANYARRAYOID:
        case INTERVALOID:
        case TEXTOID:
        {
            sqlType = useUnicode ? SQL_WVARCHAR : SQL_VARCHAR;
            break;
        }

        case DATEOID:
        {
            sqlType = SQL_TYPE_DATE; // SQL_DATE
            break;
        }

        case TIMESTAMPOID:
        {
            sqlType = SQL_TYPE_TIMESTAMP; // SQL_TIMESTAMP
            break;
        }

        case NUMERICOID:
        {
            sqlType = SQL_NUMERIC;
            break;
        }

        case REFCURSOROID:
        {
            sqlType = useUnicode ? SQL_WVARCHAR : SQL_VARCHAR;
            break;
        }

        case TIMEOID:
        {
            sqlType = SQL_TYPE_TIME; // SQL_TIME
            break;
        }

        case TIMETZOID:
        {
            if(phRsSpecialType)
                *phRsSpecialType = TIMETZOID;

            sqlType = SQL_TYPE_TIME; 
            break;
        }

		case TIMESTAMPTZOID:
		{
			if (phRsSpecialType)
				*phRsSpecialType = TIMESTAMPTZOID;

			sqlType = SQL_TYPE_TIMESTAMP;
			break;
		}

		case INTERVALY2MOID:
		{
			sqlType = SQL_INTERVAL_YEAR_TO_MONTH;
			break;
		}

		case INTERVALD2SOID:
		{
			sqlType = SQL_INTERVAL_DAY_TO_SECOND;
			break;
		}

		case SUPER:
		{
			if (phRsSpecialType)
				*phRsSpecialType = SUPER;

			sqlType = useUnicode ? SQL_WLONGVARCHAR : SQL_LONGVARCHAR;
			break;
		}

		case VARBYTE:
		{
			if (phRsSpecialType)
				*phRsSpecialType = VARBYTE;

			sqlType = SQL_LONGVARBINARY;
			break;
		}

		case HLLSKETCH:
		{
			if (phRsSpecialType)
				*phRsSpecialType = HLLSKETCH;

			sqlType = SQL_LONGVARBINARY;
			break;
		}

		case GEOGRAPHY:
		{
			if (phRsSpecialType)
				*phRsSpecialType = GEOGRAPHY;

			sqlType = SQL_LONGVARBINARY;
			break;
		}

		case GEOMETRY:
		{
			if (phRsSpecialType)
				*phRsSpecialType = GEOMETRY;

			sqlType = SQL_LONGVARBINARY;
			break;
		}

		case GEOMETRYHEX:
		{
			if (phRsSpecialType)
				*phRsSpecialType = GEOMETRYHEX;

			sqlType = SQL_LONGVARBINARY;
			break;
		}

		case UNKNOWNOID: // This happens when SELECT as parameter. e.g SELECT $1
		{
			sqlType = useUnicode ? SQL_WVARCHAR : SQL_VARCHAR;
			break;
		}


        default:    // Some pg data type in catalog table as such not supported by PADB (e.g. aclitem[]), so map not supported as SQL_VARCHAR.
        {
            sqlType = SQL_UNKNOWN_TYPE; // SQL_UNKNOWN_TYPE SQL_VARCHAR
            break;
        }
    } // Switch

    return sqlType;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get column value.
//
char *libpqGetData(RS_RESULT_INFO *pResult, short hCol, int *piLenInd, int *piFormat)
{
    char *pData = PQgetvalue(pResult->pgResult, pResult->iCurRow, hCol);
	int format = PQfformat(pResult->pgResult, hCol);

    if(pData == NULL || *pData == '\0')
    {
        int isNull = PQgetisnull(pResult->pgResult, pResult->iCurRow, hCol);

        if(isNull && piLenInd)
            *piLenInd = SQL_NULL_DATA;
		else
		{
			if (piLenInd)
			{
				int len = IS_TEXT_FORMAT(format)
					? 0
					: PQgetlength(pResult->pgResult, pResult->iCurRow, hCol);
				*piLenInd = len;
			}
		}
    }
    else
    {
        if(piLenInd)
            *piLenInd = PQgetlength(pResult->pgResult, pResult->iCurRow, hCol);
    }

	*piFormat = format;

    return pData;
}

 
/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Prepare SQL statement.
//
SQLRETURN libpqPrepare(RS_STMT_INFO *pStmt, char *pszCmd)
{
    SQLRETURN rc;
    int asyncEnable = isAsyncEnable(pStmt);

    if(!asyncEnable)
    {
        rc = libpqPrepareOnThread(pStmt, pszCmd);
    }
    else
    {
        // Prepare async on thread
        if(pStmt->pExecThread == NULL)
        {
            RS_EXEC_THREAD_INFO *pExecThread;

            pStmt->pExecThread = pExecThread = (RS_EXEC_THREAD_INFO *)new RS_EXEC_THREAD_INFO();
            if(pExecThread == NULL)
            {
                rc = SQL_ERROR;
                addError(&pStmt->pErrorList,"HY001", "Memory allocation error", 0, NULL);
                goto error;
            }

            // Set thread execution context
            pExecThread->executePrepared = 0;
            pExecThread->pszCmd = (char *)rs_free(pExecThread->pszCmd);
            pExecThread->pszCmd = rs_strdup(pszCmd, SQL_NTS);
            pExecThread->rc = SQL_STILL_EXECUTING;
            pExecThread->iPrepare = 1;

            // create thread
            pExecThread->hThread =  rsCreateThread((void *)libpqPrepareThreadProc, pStmt);
            if(pExecThread->hThread == (THREAD_HANDLE)(long) NULL)
            {
                // Release thread info
                waitAndFreeExecThread(pStmt, FALSE);

                // Execute on same thread
                rc = libpqPrepareOnThread(pStmt, pszCmd);
            }
            else
                rc = SQL_STILL_EXECUTING;
        }
        else
        {
            rc = checkExecutingThread(pStmt);
            if(rc != SQL_STILL_EXECUTING)
                waitAndFreeExecThread(pStmt, FALSE);
        }
    }

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Prepare SQL statement using thread procedure.
//
#ifdef WIN32
void
#endif
#if defined LINUX 
void *
#endif
libpqPrepareThreadProc(void *pArg)
{
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)pArg;
    RS_EXEC_THREAD_INFO *pExecThread = pStmt->pExecThread;
    SQLRETURN rc;

    rc = libpqPrepareOnThread(pStmt, pExecThread->pszCmd);

    setThreadExecutionStatus(pExecThread, rc);

#ifdef WIN32
    return;
#endif
#if defined LINUX 
    return NULL;
#endif
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Prepare SQL statement using thread.
//
SQLRETURN libpqPrepareOnThread(RS_STMT_INFO *pStmt, char *pszCmd)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_CONN_INFO *pConn = pStmt->phdbc;

    // Lock connection sem to protect multiple stmt execution at same time.
    rsLockSem(pConn->hSemMultiStmt);

    // Wait for current csc thread to finish, if any.
    pgWaitForCscThreadToFinish(pConn->pgConn, FALSE);

    // Parse next to another statement's suspended portal fails on Redshift
    // and aborts the transaction, which ends that cursor; refuse it first
    // (see prepareOtherPortalsForExecution).
    if(pszCmd && pConn->pConnectProps->iUseDeclareFetch)
    {
        rsLockMutex(pConn->hStmtListMutex);
        RS_STMT_INFO *pBlocking = findBlockingPortal(pConn, pStmt);
        rsUnlockMutex(pConn->hStmtListMutex);
        if(pBlocking)
        {
            RS_LOG_ERROR("PORTAL", "Refusing SQLPrepare of stmt %p, busy with portal=_rs_portal_%p",
                         (void *)pStmt, (void *)pBlocking);
            addError(&pStmt->pErrorList, "HY000",
                     RS_PORTAL_BUSY_TEXT
                     "Read all of its rows or close it before preparing another statement "
                     "on this connection, or use another connection",
                     0, NULL);
            rc = SQL_ERROR;
            goto error;
        }
    }

    // The server statement keeps this name until it is closed, even if
    // SQLSetCursorName renames the cursor afterwards. Set it on every prepare,
    // also one with no SQL text: an empty name would address the server's
    // unnamed statement, which may hold another query.
    rs_strncpy(pStmt->szServerStmtName, pStmt->szCursorName, sizeof(pStmt->szServerStmtName));

    if(pszCmd)
    {
        PGresult *pgResult = NULL;
        ExecStatusType pqRc = PGRES_COMMAND_OK;
        int asyncEnable = isAsyncEnable(pStmt);
        int sendStatus = 1;
        RS_PREPARE_INFO *pPrepare;
        // TODO: improve the code repetition in if and else
        if(asyncEnable)
        {
			int iNoOfBindParams = countBindParams(pStmt->pStmtAttr->pAPD->pDescRecHead);

			if (pStmt->iNumOfOutOnlyParams == 0 && iNoOfBindParams == 0)
				sendStatus = pqSendPrepareAndDescribe(pConn->pgConn, pStmt->szServerStmtName, pszCmd, 0, NULL);
            else {
                std::vector<Oid> paramTypes = getParamTypes(
                    iNoOfBindParams,
                    pStmt->pStmtAttr->pAPD->pDescRecHead,
                    pConn->pConnectProps);

                sendStatus = pqSendPrepareAndDescribe(
                    pConn->pgConn, pStmt->szServerStmtName, pszCmd,
                    iNoOfBindParams,
                    paramTypes.empty() ? nullptr
                                       : paramTypes.data());
            }

            if(sendStatus)
            {
                pgResult = PQgetResult(pConn->pgConn);
                pqRc = PQresultStatus(pgResult);
            }
            else
                pqRc = PGRES_FATAL_ERROR;
        }
        else
        {
			int iNoOfBindParams = countBindParams(pStmt->pStmtAttr->pAPD->pDescRecHead);
			if(pStmt->iNumOfOutOnlyParams == 0 && iNoOfBindParams == 0)
				pgResult = pqPrepare(pConn->pgConn, pStmt->szServerStmtName, pszCmd, 0, NULL);
            else {
                std::vector<Oid> paramTypes = getParamTypes(
                    iNoOfBindParams,
                    pStmt->pStmtAttr->pAPD->pDescRecHead,
                    pConn->pConnectProps);

                // OUT parameters in the stmt
                pgResult = pqPrepare(
                    pConn->pgConn, pStmt->szServerStmtName, pszCmd,
                    iNoOfBindParams,
                    paramTypes.empty() ? nullptr
                                       : paramTypes.data());
            }
            pqRc = PQresultStatus(pgResult);
        }

        // Multi prepare loop
        do
        {
            if (!(pqRc == PGRES_COMMAND_OK || pqRc == PGRES_TUPLES_OK))
            {
                char *pError = libpqErrorMsg(pConn);

                // Even one result in error, we are retuning error.
                rc = SQL_ERROR;

                if(pError && *pError != '\0')
                    addError(&pStmt->pErrorList,"HY000", pError, 0, pConn);

                // Clear this result because we are not storing it
                PQclear(pgResult);
                pgResult = NULL;

                pPrepare = NULL;
            }
            else {
                PGresult *pgResultDescParam = PQgetResult(pConn->pgConn);

                if(pgResultDescParam == NULL)
                {
                    // 'Z' must be followed to 't' during above PQgetResult
                    // So read from resultForDescParam

                    pgResultDescParam = pqgetResultForDescribeParam(pConn->pgConn);
                }

                // Create prepare object
                pPrepare = (RS_PREPARE_INFO *)new RS_PREPARE_INFO(pStmt, pgResult);


                // Get describe param result and then get param information
                rc = libpqDescribeParams(pStmt, pPrepare, pgResultDescParam);

                // Add prepared to statement
                addPrepare(pStmt, pPrepare);

                if(pqRc == PGRES_TUPLES_OK)
                {
                    // SELECT kind of operation returning rows description

                    pgResult = PQgetResult(pConn->pgConn);

                    if(pgResult)
                    {
                        // Create result  object for description
                        RS_RESULT_INFO *pResult = createResultObject(pStmt, pgResult);

                        getResultDescription(pgResult, pResult, FALSE);

                        // Add result to statement
                        pPrepare->pResultForDescribeCol = pResult;
                    }
                } // SELECT

            } // Success

            if ((pConn && pConn->pgConn && PQstatus(pConn->pgConn) == CONNECTION_BAD))
            {
                // No need to loop any more.
                break;
            }

            // Loop for next result
            if(asyncEnable)
            {
                // If command not send, no need to check for next result.
                if(!sendStatus)
                    break;
            }

            // Get next result description
            pgResult = PQgetResult(pConn->pgConn);
            if(!pgResult)
            {
                // 'Z' must be followed to 'T' during above PQgetResult
                // So read from resultForDescRowPrep and release it.
                PGresult *pgResultDescRowPrep = pqgetResultForDescribeRowPrep(pConn->pgConn);
                if(pgResultDescRowPrep)
                {

                    // Create result  object for description
                    RS_RESULT_INFO *pResult = createResultObject(pStmt, pgResultDescRowPrep);

                    getResultDescription(pgResultDescRowPrep, pResult, FALSE);

                    pPrepare->pResultForDescribeCol = pResult;
                }

                break;
            }

            // Get result status
            pqRc = PQresultStatus(pgResult);

        }while(TRUE); // Results  loop
    }
    else
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY000", "Invalid command buffer", 0, NULL);
        goto error;
    }

error:

    // Unlock connection sem
    rsUnlockSem(pConn->hSemMultiStmt);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Release prepared statement related resource.
//
void libpqReleasePrepare(RS_PREPARE_INFO *pPrepare)
{
    // Release prepare pgResult
    PQclear(pPrepare->pgResult);
    pPrepare->pgResult = NULL;

    // Release param info
    PQclear(pPrepare->pgResultDescribeParam);
    pPrepare->pgResultDescribeParam = NULL;

    // Release col info
    releaseResult(pPrepare->pResultForDescribeCol, FALSE, NULL);
    pPrepare->pResultForDescribeCol = NULL;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Describe parameter of a prepared SQL statement.
//
SQLRETURN libpqDescribeParams(RS_STMT_INFO *pStmt, RS_PREPARE_INFO *pPrepare, PGresult *pgResult)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_CONN_INFO *pConn = pStmt->phdbc;

    ExecStatusType pqRc = PGRES_COMMAND_OK;

    if(!(pqRc == PGRES_COMMAND_OK || pqRc == PGRES_TUPLES_OK))
    {
        char *pError = libpqErrorMsg(pConn);

        // Even one result in error, we are retuning error.
        rc = SQL_ERROR;

        if(pError && *pError != '\0')
            addError(&pStmt->pErrorList,"HY000", pError, 0, pConn);

        // Clear this result because we are not storing it
        PQclear(pgResult);
        pgResult = NULL;
    }
    else
    {
        // Store libpq result handle of describe param
        pPrepare->pgResultDescribeParam = pgResult;

        // Get param info

        // # of params
        pPrepare->iNumberOfParams = PQnparams(pPrepare->pgResultDescribeParam);

        if(pPrepare->iNumberOfParams > 0)
        {
            int iParam;

            pPrepare->pIPDRecs = (RS_DESC_REC *)rs_calloc(pPrepare->iNumberOfParams,sizeof(RS_DESC_REC));

            if(pPrepare->pIPDRecs)
            {
                // Get param(s) infomation
                for(iParam = 0; iParam < pPrepare->iNumberOfParams; iParam++)
                {
                    RS_DESC_REC *pDescRec = &pPrepare->pIPDRecs[iParam];
                    Oid pgType;

                    pDescRec->hRecNumber = iParam + 1;

                    if(iParam)
                    {
                        // Link previous element to this one.
                        pPrepare->pIPDRecs[iParam - 1].pNext = pDescRec;
                    }


                    pgType = PQparamtype(pgResult, iParam);

                    int useUnicode = pConn->pConnectProps ? pConn->pConnectProps->iUseUnicode : 0;
                    // BoolsAsChar is result-set only; don't remap input parameter types.
                    SQLSMALLINT conciseType = mapPgTypeToSqlType(pgType,&(pDescRec->hRsSpecialType), useUnicode, 0);
                    syncFieldsFromConciseType(pDescRec, conciseType);
                    pDescRec->iSize = getParamSize(conciseType);
                    pDescRec->hScale = getParamScale(conciseType);
                    pDescRec->hNullable = SQL_NULLABLE_UNKNOWN;
                } // Param loop
            } 
            else
            {
                rc = SQL_ERROR;

                addError(&pStmt->pErrorList,"HY001", "Memory allocation error", 0, pConn);

                // Clear this result because we are not storing it
                PQclear(pgResult);
                pgResult = NULL;
                pPrepare->iNumberOfParams = 0;
                pPrepare->pgResultDescribeParam = NULL;
            }
        } // params > 0
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Promote large VARCHAR/CHAR columns to LONGVARCHAR for MSDASQL/OLE DB compatibility.
// Matches ODBC-1.x CreateCharacterMetaData() behavior.
//
void applyVarcharPromotion(
    RS_DESC_REC *pDescRec,
    RS_CONNECT_PROPS_INFO *pConnectProps)
{
    if (pDescRec->hType != SQL_VARCHAR
        && pDescRec->hType != SQL_CHAR
        && pDescRec->hType != SQL_WVARCHAR
        && pDescRec->hType != SQL_WCHAR)
    {
        return;
    }

    int iMaxVarcharSize = pConnectProps->iMaxVarcharSize;
    if (iMaxVarcharSize <= 0
        || pDescRec->iSize <= iMaxVarcharSize)
    {
        if (!pConnectProps->iLoggedVarcharSkip) {
            RS_LOG_TRACE("RSLIBPQ",
                "[per-connection, logged once] "
                "Column '%s' not promoted: "
                "type %d, size %d, "
                "MaxVarcharSize=%d",
                pDescRec->szName,
                pDescRec->hType,
                pDescRec->iSize,
                iMaxVarcharSize);
            pConnectProps->iLoggedVarcharSkip = 1;
        }
        return;
    }

    short origType = pDescRec->hType;
    int origSize = pDescRec->iSize;

    if (pDescRec->hType == SQL_WVARCHAR
        || pDescRec->hType == SQL_WCHAR)
    {
        pDescRec->hType = SQL_WLONGVARCHAR;
    }
    else
    {
        pDescRec->hType = SQL_LONGVARCHAR;
    }
    pDescRec->hConciseType = pDescRec->hType;

    // Set reported column size to MaxLongVarcharSize
    // after promotion. MSDASQL has a dead zone for
    // SQL_LONGVARCHAR with sizes 8001-32768 where it
    // rejects the conversion. By setting the size to
    // a fixed value (default 65535), we ensure promoted
    // columns always land above the dead zone.
    int iMaxLongVarcharSize =
        pConnectProps->iMaxLongVarcharSize;
    if (iMaxLongVarcharSize > 0) {
        pDescRec->iSize = iMaxLongVarcharSize;
    }

    if (!pConnectProps->iLoggedVarcharPromotion) {
        RS_LOG_DEBUG("RSLIBPQ",
            "[per-connection, logged once] "
            "Column '%s' promoted: "
            "type %d -> %d, size %d -> %d "
            "(MaxVarcharSize=%d, "
            "MaxLongVarcharSize=%d)",
            pDescRec->szName,
            origType, pDescRec->hType,
            origSize, pDescRec->iSize,
            iMaxVarcharSize,
            iMaxLongVarcharSize);
        pConnectProps->iLoggedVarcharPromotion = 1;
    }
}

//---------------------------------------------------------------------------------------------------------igarish
// Get result description of a query.
//
static void getResultDescription(PGresult *pgResult, RS_RESULT_INFO *pResult, int iFetchRefCursor)
{
    // SELECT kind of operation returning rows
    int col;

    // #of cols
    pResult->iNumberOfCols = PQnfields(pgResult);

    pResult->pIRDRecs = (RS_DESC_REC *)rs_calloc(pResult->iNumberOfCols,sizeof(RS_DESC_REC));

    // Get column(s) infomation
    for(col = 0; col < pResult->iNumberOfCols; col++)
    {
        RS_DESC_REC *pDescRec = &pResult->pIRDRecs[col];
        Oid pgType;
        int pgMod;
        char *pName;
		char *pTemp;
		int case_sensitive;

        pDescRec->hRecNumber = col + 1;

        if(col)
        {
            // Link previous element to this one.
            pResult->pIRDRecs[col - 1].pNext = pDescRec;
        }

        // Column name is allocated in libpq
        pName = PQfname(pgResult, col);
        copyStrDataSmallLen(pName, SQL_NTS, pDescRec->szName, MAX_IDEN_LEN, NULL, (pResult->phstmt) ? &pResult->phstmt->pErrorList : NULL);
        if(pResult->phstmt && pResult->phstmt->iCatalogQuery)
        {
            // Make the column name upper case
            _strupr(pDescRec->szName);
        }

        pResult->columnNameIndexMap[pName] = col + 1;

        pgType = PQftype(pgResult, col);
        int useUnicode = RS_GET_USE_UNICODE(pResult->phstmt ? (pResult->phstmt->phdbc ? pResult->phstmt->phdbc->pConnectProps : NULL) : NULL);
        int boolAsChar = RS_GET_BOOLS_AS_CHAR(pResult->phstmt ? (pResult->phstmt->phdbc ? pResult->phstmt->phdbc->pConnectProps : NULL) : NULL);
        SQLSMALLINT conciseType = mapPgTypeToSqlType(pgType,&(pDescRec->hRsSpecialType), useUnicode, boolAsChar);

        syncFieldsFromConciseType(pDescRec, conciseType);

        if(iFetchRefCursor && (pgType == REFCURSOROID))
        {
            // Mark result for auto refcursor fetch
            pResult->iRefCursorInResult = TRUE;
        }

        pgMod = PQfmod(pgResult, col);
        if(pgMod < 0)
        {
            if(pgType == NAMEOID)
                pDescRec->iSize = MAX_NAMEOID_SIZE;
            else
            if(pgType == TIMETZOID)
                pDescRec->iSize = MAX_TIMETZOID_SIZE;
            else
            if(pgType == REFCURSOROID || pgType == VOIDOID)
                pDescRec->iSize = 65535;
            else
            if(pgType == TIMESTAMPTZOID)
                pDescRec->iSize = MAX_TIMESTAMPTZOID_SIZE;
            else
            if(pgType == INTERVALY2MOID)
                pDescRec->iSize = MAX_INTERVALY2MOID_SIZE;
            else
            if(pgType == INTERVALD2SOID)
                pDescRec->iSize = MAX_INTERVALD2SOID_SIZE;
            else
            if(pgType == SUPER)
                pDescRec->iSize = MAX_SUPER_SIZE;
            else
            if(pgType == VARBYTE)
                pDescRec->iSize = MAX_VARBYTE_SIZE;
			else
			if (pgType == GEOMETRY
					|| pgType == GEOMETRYHEX)
				pDescRec->iSize = MAX_GEOMETRY_SIZE;
			else
			if (pgType == GEOGRAPHY)
				pDescRec->iSize = MAX_GEOGRAPHY_SIZE;
			else
			if (pgType == HLLSKETCH)
				pDescRec->iSize = MAX_HLLSKETCH_SIZE;
            else if (pgType == BOOLOID && boolAsChar) {
                pDescRec->iSize = 1;
            } else {
                pDescRec->iSize = 0; // Unknown
            }
        }
        else
        {
            if(pDescRec->hConciseType == SQL_NUMERIC
                || pDescRec->hConciseType == SQL_DECIMAL)
            {
                // Upper 2 bytes are precision
                pDescRec->iSize = (pgMod >> 16) & 0xFFFF;
            }
            else if(pgType == TIMETZOID) {
                pDescRec->iSize = MAX_TIMETZOID_SIZE;
            }
            else if(pgType == GEOMETRY || pgType == GEOMETRYHEX) {
                pDescRec->iSize = MAX_GEOMETRY_SIZE;
            }
            else if(pgType == GEOGRAPHY) {
                pDescRec->iSize = MAX_GEOGRAPHY_SIZE;
            }
            else if(pgType == HLLSKETCH) {
                pDescRec->iSize = MAX_HLLSKETCH_SIZE;
            }
            else {
                pDescRec->iSize = pgMod - 4; // 4 for sizeof(int) itself.
            }
        }

        if(pDescRec->hConciseType == SQL_NUMERIC
            || pDescRec->hConciseType == SQL_DECIMAL)
        {
            if(pgMod == -1)
                pDescRec->hScale = 0;
            else
            {
                // Lower 2 bytes are scale
                pDescRec->hScale = (pgMod & 0xFFFF) -4; // 4 for sizeof(int) itself.
            }
        }
        else
            pDescRec->hScale = 0; 

        // Promote large VARCHAR/CHAR to LONGVARCHAR
        // for MSDASQL compatibility
        if (pResult->phstmt)
        {
            applyVarcharPromotion(
                pDescRec,
                pResult->phstmt->phdbc->pConnectProps);
        }

        pDescRec->hNullable = PQfnullable(pgResult, col);

        // Get col attributes
        pDescRec->cAutoInc = (PQfauto_increment(pgResult, col) == 1) ? SQL_TRUE : SQL_FALSE;

		// Catalog name is allocated in libpq
		pTemp = PQfcatalog_name(pgResult, col);
		if (pTemp)
		{
			copyStrDataSmallLen(pTemp, SQL_NTS, pDescRec->szCatalogName, MAX_IDEN_LEN, NULL, (pResult->phstmt) ? &pResult->phstmt->pErrorList : NULL);
			if (pResult->phstmt && pResult->phstmt->iCatalogQuery)
			{
				// Make the catalog name upper case
				_strupr(pDescRec->szCatalogName);
			}
		}
		else
			pDescRec->szCatalogName[0] = '\0';

		// Schema name is allocated in libpq
		pTemp = PQfschema_name(pgResult, col);
		if (pTemp)
		{
			copyStrDataSmallLen(pTemp, SQL_NTS, pDescRec->szSchemaName, MAX_IDEN_LEN, NULL, (pResult->phstmt) ? &pResult->phstmt->pErrorList : NULL);
			if (pResult->phstmt && pResult->phstmt->iCatalogQuery)
			{
				// Make the catalog name upper case
				_strupr(pDescRec->szSchemaName);
			}
		}
		else
			pDescRec->szSchemaName[0] = '\0';

		// Table name is allocated in libpq
		pTemp = PQftable_name(pgResult, col);
		if (pTemp)
		{
			copyStrDataSmallLen(pTemp, SQL_NTS, pDescRec->szTableName, MAX_IDEN_LEN, NULL, (pResult->phstmt) ? &pResult->phstmt->pErrorList : NULL);
			if (pResult->phstmt && pResult->phstmt->iCatalogQuery)
			{
				// Make the catalog name upper case
				_strupr(pDescRec->szTableName);
			}
		}
		else
			pDescRec->szTableName[0] = '\0';

        // Base column name (actual column name, not alias)
        pTemp = PQfcol_name(pgResult, col);
        if (pTemp && *pTemp != '\0') {
            copyStrDataSmallLen(pTemp, SQL_NTS, pDescRec->szBaseColumnName, MAX_IDEN_LEN, NULL, (pResult->phstmt) ? &pResult->phstmt->pErrorList : NULL);
        }
        else {
            // Fall back to szName if base column name not available
            copyStrDataSmallLen(pDescRec->szName, SQL_NTS, pDescRec->szBaseColumnName, MAX_IDEN_LEN, NULL, (pResult->phstmt) ? &pResult->phstmt->pErrorList : NULL);
        }

		case_sensitive = PQfcase_sensitive(pgResult, col);
        pDescRec->cCaseSensitive = getCaseSensitive(pDescRec->hConciseType, pDescRec->hRsSpecialType, case_sensitive);
        pDescRec->iDisplaySize = getDisplaySize(pDescRec->hConciseType, pDescRec->iSize, pDescRec->hRsSpecialType);
        pDescRec->cFixedPrecScale = SQL_FALSE;
        getLiteralPrefix(pDescRec->hConciseType, pDescRec->szLiteralPrefix, pDescRec->hRsSpecialType);
        getLiteralSuffix(pDescRec->hConciseType, pDescRec->szLiteralSuffix, pDescRec->hRsSpecialType);
        getTypeName(pDescRec->hConciseType, pDescRec->szTypeName, sizeof(pDescRec->szTypeName), pDescRec->hRsSpecialType);
        pDescRec->iNumPrecRadix = getNumPrecRadix(pDescRec->hConciseType);
        pDescRec->iOctetLen = getOctetLen(pDescRec->hConciseType, pDescRec->iSize, pDescRec->hRsSpecialType);
        pDescRec->iPrecision = getPrecision(pDescRec->hConciseType, pDescRec->iSize, pDescRec->hRsSpecialType);
        pDescRec->iSearchable = getSearchable(pDescRec->hConciseType, pDescRec->hRsSpecialType);
        pDescRec->iUnNamed = getUnNamed(pDescRec->szName);
        pDescRec->cUnsigned = getUnsigned(pDescRec->hConciseType);
        pDescRec->iUpdatable = getUpdatable();
    } // Col loop
}

/*====================================================================================================================================================*/

/**
 * @brief Close the prepared statement on the server.
 * @param pStmt Statement that owns the prepared statement.
 * @param iLockRequired Whether to acquire the connection semaphore.
 * @param calledFromDrop Whether cleanup was requested while dropping the handle.
 * @return SQL_SUCCESS when the close completes, otherwise SQL_ERROR.
 */
SQLRETURN libpqClosePreparedStatement(RS_STMT_INFO *pStmt, int iLockRequired,
                                      int calledFromDrop)
{
    int fail = FALSE;
    RS_CONN_INFO *pConn = pStmt->phdbc;

    if(pStmt->pPrepareHead && (calledFromDrop || pStmt->iStatus != RS_CANCEL_STMT)
        && !pConn->iFreeingForDisconnect)
    {
        PGresult *pgResult;

        if(iLockRequired)
        {
            // Lock connection sem to protect multiple stmt execution at same time.
            rsLockSem(pConn->hSemMultiStmt);

            // Wait for current csc thread to finish, if any.
            pgWaitForCscThreadToFinish(pConn->pgConn, FALSE);
        }

        // Release any streaming results before sending the close message.
        checkAndSkipAllResultsOfStreamingCursor(pStmt);

        // Drain pending results so the connection is idle before sending Close.
        while((pgResult = PQgetResult(pConn->pgConn)) != NULL)
            PQclear(pgResult);

        if(PQsendCloseStatement(pConn->pgConn, pStmt->szServerStmtName))
        {
            while((pgResult = PQgetResult(pConn->pgConn)) != NULL)
            {
                if(PQresultStatus(pgResult) != PGRES_COMMAND_OK)
                    fail = TRUE;
        
                PQclear(pgResult);
            }
        }
        else
        {
            fail = TRUE;
        }

        if(fail)
        {
            char *pError = libpqErrorMsg(pConn);
            addError(&pStmt->pErrorList, "HY000",
                     (pError && *pError != '\0') ? pError :
                     (char *)"Failed to close prepared statement", 0, pConn);
        }

        if(iLockRequired)
        {
            // Unlock connection sem
            rsUnlockSem(pConn->hSemMultiStmt);
        }
    }

    return (fail) ? SQL_ERROR : SQL_SUCCESS;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Create Result object with given libpq result handle.
//
static RS_RESULT_INFO *createResultObject(RS_STMT_INFO *pStmt, PGresult *pgResult)
{
    // Create result  object for description
    RS_RESULT_INFO *pResult = (RS_RESULT_INFO *)new RS_RESULT_INFO(pStmt, pgResult);

    return pResult;
}

static void releaseResultObject(RS_RESULT_INFO* pResult) {
    if (pResult != nullptr) {
        // Clear PostgreSQL result if it exists
        if (pResult->pgResult != nullptr) {
            PQclear(pResult->pgResult);
            pResult->pgResult = nullptr;
        }

        // Delete the result object
        delete pResult;
    }
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Callback function for result processing for CSC
//
short RS_ResultHandlerCallbackFunc(void *pCallerContext, PGresult *pgResult)
{
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)pCallerContext;
    SQLRETURN rc = SQL_SUCCESS;
    ExecStatusType pqRc = PGRES_COMMAND_OK;
    int iStopFlag = FALSE;

    // Mostly not needed bcoz we embed CSC in the pgResult when we return in memory result of the whole resultset of the first result.
    // We may have to see what to do for multi-result here.

    // Skip for the first result
    rc = setResultInStmt(rc, pStmt, pgResult, TRUE, pqRc, &iStopFlag, FALSE);

	return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get Max Rows from Stmt
//
int getMaxRowsForCsc(void *pCallerContext)
{
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)pCallerContext;
    int iMaxRows;

    if(pStmt)
    {
        iMaxRows = pStmt->pStmtAttr->iMaxRows;
    }
    else
        iMaxRows = 0;

    return iMaxRows;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get result set type from Stmt
//
int getResultSetTypeForCsc(void *pCallerContext)
{
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)pCallerContext;
    int iResultsetType;

    if(pStmt)
    {
        if(isScrollableCursor(pStmt))
            iResultsetType = (int) ~SQL_CURSOR_FORWARD_ONLY;
        else
            iResultsetType = SQL_CURSOR_FORWARD_ONLY;
    }
    else
       iResultsetType = SQL_CURSOR_FORWARD_ONLY;

    return iResultsetType;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get result concurrency type from Stmt
//
int getResultConcurrencyTypeForCsc(void *pCallerContext)
{
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)pCallerContext;
    int iResultConcurrencyType;

    if(pStmt)
    {
        if(isUpdatableCursor(pStmt))
            iResultConcurrencyType = (int) ~SQL_CONCUR_READ_ONLY;
        else
            iResultConcurrencyType = SQL_CONCUR_READ_ONLY;
    }
    else
       iResultConcurrencyType = SQL_CONCUR_READ_ONLY;

    return iResultConcurrencyType;
}


/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Set result 
//
SQLRETURN setResultInStmt(SQLRETURN rc, RS_STMT_INFO *pStmt, PGresult *pgResult, int readStatusFlag, ExecStatusType pqRc, int *piStop, int iArrayBinding)
{
    RS_CONN_INFO *pConn = pStmt->phdbc;
    int iAddResultInList = TRUE;

    *piStop = FALSE;

    if(readStatusFlag)
        pqRc = PQresultStatus(pgResult);

    if(!(pqRc == PGRES_COMMAND_OK
            || pqRc == PGRES_TUPLES_OK
            || pqRc == PGRES_EMPTY_QUERY))
    {
        char *pError = libpqErrorMsg(pConn);

        // Even one result in error, we are retuning error.
        rc = SQL_ERROR;

        if(pError && *pError != '\0')
            addError(&pStmt->pErrorList,"HY000", pError, 0, pConn);

        // Clear this result because we are not storing it
        PQclear(pgResult);
        pgResult = NULL;
    }
    else
    {
        // Create result object
        RS_RESULT_INFO *pResult = createResultObject(pStmt, pgResult);
        
        if(pqRc == PGRES_COMMAND_OK)
        {
            // non-SELECT command

            // Add rows affected count
            char *cmdStatus = PQcmdTuples(pgResult);

            if(cmdStatus)
            {
                long long llRowsUpdated = 0;

                sscanf(cmdStatus,"%lld",&llRowsUpdated);

                if((llRowsUpdated > 0) && (llRowsUpdated > LONG_MAX))
                    llRowsUpdated = LONG_MAX;

                if(iArrayBinding && pStmt->pResultHead != NULL && pStmt->pResultHead->lRowsUpdated > 0)
                {
                    // Accumulate the count for ARRAY processing of non-SELECT command.
                    iAddResultInList = FALSE;
                    pStmt->pResultHead->lRowsUpdated += (long)llRowsUpdated;

                    // Clear this result because we are not storing it
                    PQclear(pgResult);
                    pgResult = NULL;
                    if (pResult != NULL) {
                      delete pResult;
                      pResult = NULL;
                    }
                }
                else
                {
                    pResult->lRowsUpdated = (long)llRowsUpdated;

                    // 0-row DML: SQL_SUCCESS for ODBC 2.x, SQL_NO_DATA for ODBC 3.x.
                    // Skipped if rc already holds an error from an earlier parameter set.
                    if(llRowsUpdated == 0 && rc == SQL_SUCCESS) {
                        char *cmdTag = PQcmdStatus(pgResult);
                        if(cmdTag && (strncmp(cmdTag, "UPDATE", 6) == 0 ||
                                    strncmp(cmdTag, "INSERT", 6) == 0 ||
                                    strncmp(cmdTag, "DELETE", 6) == 0)) {
                            rc = isODBC2Behavior(pStmt) ? SQL_SUCCESS : SQL_NO_DATA;
                        }
                    }

                }
            }
        }
        else
        if(pqRc == PGRES_TUPLES_OK)
        {
            // SELECT kind of operation returning rows

            // #of rows in memory
            pResult->iNumberOfRowsInMem = PQntuples(pgResult);

            getResultDescription(pgResult, pResult, pConn->pConnectProps->iFetchRefCursor);
        }

        // Add result to statement
        if(iAddResultInList)
            addResult(pStmt, pResult);
    } // Success

    // pqRc == CONNECTION_BAD
    if ((pConn && pConn->pgConn && PQstatus(pConn->pgConn) == CONNECTION_BAD))
    {
        // No need to loop any more.
        *piStop = TRUE;

        return rc;
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Initialize PQ lib like CSC etc.
//
void initLibpq(FILE    *fpTrace)
{
    initCscLib(fpTrace);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Uninitialize PQ lib like CSC etc.
//
void uninitLibpq()
{
    uninitCscLib();
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Set query timeout in server
//
SQLRETURN setQueryTimeoutInServer(RS_STMT_INFO *pStmt)
{
    SQLRETURN rc = SQL_SUCCESS;

    if(pStmt)
    {
        RS_CONN_INFO *pConn = pStmt->phdbc;

        // If last set query timeout is not same as current statement timeout then set it with current statement value.
        if(pConn && pStmt->pStmtAttr && (pStmt->pStmtAttr->iQueryTimeout !=  pConn->iLastQueryTimeoutSetInServer))
        {
            char szSetCmd[SHORT_CMD_LEN];
            PGresult *pgResult = NULL;
            ExecStatusType pqRc;

            snprintf(szSetCmd,sizeof(szSetCmd),"set statement_timeout to %d;",(pStmt->pStmtAttr->iQueryTimeout * 1000));

            pgResult = PQexec(pConn->pgConn, szSetCmd);

            pqRc = PQresultStatus(pgResult);

            if(pqRc != PGRES_COMMAND_OK)
            {
                char *pError = libpqErrorMsg(pConn);

                // Even one result in error, we are retuning error.
                rc = SQL_ERROR;

                if(pError && *pError != '\0')
                    addError(&pStmt->pErrorList,"HY000", pError, 0, pConn);
            }
            else
            {
                pConn->iLastQueryTimeoutSetInServer = pStmt->pStmtAttr->iQueryTimeout;
            }

            // Clear this result because we are not storing it
            PQclear(pgResult);
            pgResult = NULL;
        }
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get size of unknown/unsupported datatype.
//
int getUnknownTypeSize(Oid pgType)
{
    if(pgType == REFCURSOROID 
        || pgType == VOIDOID 
        || pgType == INT2VECTOROID 
        || pgType == REGPROCOID
        || pgType == TIDOID
        || pgType == OIDVECTOROID
        || pgType == ABSTIMEOID 
        || pgType == INT2ARRAYOID
        || pgType == TEXTARRAYOID 
        || pgType == FLOAT4ARRAYOID
        || pgType == ACLITEMARRAYOID
        || pgType == ANYARRAYOID
       ) 
        return 65535;
    else
    if(pgType == INT4ARRAYOID
        || pgType == INTERVALOID)
        return 255;
    else
    if(pgType == TIMESTAMPTZOID)
        return 34;
    else
        return 0;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get connection status
//
ConnStatusType libpqConnectionStatus(RS_CONN_INFO *pConn)
{
	return PQstatus(pConn->pgConn);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Prepare SQL statement using thread.
//
SQLRETURN libpqPrepareOnThreadWithoutStoringResults(RS_STMT_INFO *pStmt, char *pszCmd)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_CONN_INFO *pConn = pStmt->phdbc;

    if(pszCmd)
    {
        PGresult *pgResult = NULL;
        ExecStatusType pqRc = PGRES_COMMAND_OK;
        int asyncEnable = isAsyncEnable(pStmt);
        int sendStatus = 1;

        // The server statement keeps this name until it is closed, even if
        // SQLSetCursorName renames the cursor afterwards.
        rs_strncpy(pStmt->szServerStmtName, pStmt->szCursorName, sizeof(pStmt->szServerStmtName));

        if(asyncEnable)
        {
            sendStatus = pqSendPrepareAndDescribe(pConn->pgConn, pStmt->szServerStmtName, pszCmd, 0, NULL);

            if(sendStatus)
            {
                pgResult = PQgetResult(pConn->pgConn);
                pqRc = PQresultStatus(pgResult);
            }
            else
                pqRc = PGRES_FATAL_ERROR;
        }
        else
        {
            pgResult = pqPrepare(pConn->pgConn, pStmt->szServerStmtName, pszCmd, 0, NULL);
            pqRc = PQresultStatus(pgResult);
        }

        // Multi prepare loop
        do
        {
            if (!(pqRc == PGRES_COMMAND_OK || pqRc == PGRES_TUPLES_OK))
            {
                char *pError = libpqErrorMsg(pConn);

                // Even one result in error, we are retuning error.
                rc = SQL_ERROR;

                if(pError && *pError != '\0')
                    addError(&pStmt->pErrorList,"HY000", pError, 0, pConn);

                // Clear this result because we are not storing it
                PQclear(pgResult);
                pgResult = NULL;
            }
            else {
                PGresult *pgResultDescParam = PQgetResult(pConn->pgConn);

                if(pgResultDescParam == NULL)
                {
                    // 'Z' must be followed to 't' during above PQgetResult
                    // So read from resultForDescParam

                    pgResultDescParam = pqgetResultForDescribeParam(pConn->pgConn);
                }

                PQclear(pgResultDescParam);
                pgResultDescParam = NULL;

                if(pqRc == PGRES_TUPLES_OK)
                {
                    // SELECT kind of operation returning rows description

                    pgResult = PQgetResult(pConn->pgConn);
                    PQclear(pgResult);
                    pgResult = NULL;
                } // SELECT

            } // Success

            if ((pConn && pConn->pgConn && PQstatus(pConn->pgConn) == CONNECTION_BAD))
            {
                // No need to loop any more.
                break;
            }

            // Loop for next result
            if(asyncEnable)
            {
                // If command not send, no need to check for next result.
                if(!sendStatus)
                    break;
            }

            PQclear(pgResult);
            pgResult = NULL;

            // Get next result description
            pgResult = PQgetResult(pConn->pgConn);
            if(!pgResult)
            {
                // 'Z' must be followed to 'T' during above PQgetResult
                // So read from resultForDescRowPrep and release it.
                PGresult *pgResultDescRowPrep = pqgetResultForDescribeRowPrep(pConn->pgConn);

                PQclear(pgResultDescRowPrep);
                pgResultDescRowPrep = NULL;

                break;
            }

            // Get result status
            pqRc = PQresultStatus(pgResult);

        }while(TRUE); // Results  loop
    }
    else
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY000", "Invalid command buffer", 0, NULL);
        goto error;
    }

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Free libpq buffer
//
void *libpqFreemem(void *ptr)
{
    if(ptr)
        PQfreemem(ptr);

    return NULL;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Set streaming cursor rows
//
void libpqSetStreamingCursorRows(RS_STMT_INFO *pStmt)
{
	setStreamingCursorRows(pStmt->pCscStatementContext, pStmt->phdbc->pConnectProps->iStreamingCursorRows);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Set end of stream indicator
//
void libpqSetEndOfStreamingCursorQuery(RS_STMT_INFO *pStmt, int flag)
{
    setEndOfStreamingCursorQuery(pStmt->pCscStatementContext, flag);
}


//---------------------------------------------------------------------------------------------------------igarish
// Get end of stream indicator
//
int libpqIsEndOfStreamingCursor(RS_STMT_INFO *pStmt)
{
	return(isEndOfStreamingCursor(pStmt->pCscStatementContext));
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get end of stream indicator
//
int libpqIsEndOfStreamingCursorQuery(RS_STMT_INFO *pStmt)
{
	return(isEndOfStreamingCursorQuery(pStmt->pCscStatementContext));
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Is it forward only curosr for given Stmt
//
int isForwardOnlyCursor(void *pCallerContext)
{
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)pCallerContext;
    int iResultsetType;

    if(pStmt)
    {
        if(isScrollableCursor(pStmt))
            iResultsetType = (int) ~SQL_CURSOR_FORWARD_ONLY;
        else
            iResultsetType = SQL_CURSOR_FORWARD_ONLY;
    }
    else
       iResultsetType = SQL_CURSOR_FORWARD_ONLY;

    return (iResultsetType == SQL_CURSOR_FORWARD_ONLY);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Is it streaming curosr for given Stmt
//
int isStreamingCursorMode(void *pCallerContext)
{
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)pCallerContext;
	int streamingCursorRows = (pStmt) ? pStmt->phdbc->pConnectProps->iStreamingCursorRows : 0;
	int iStreamingCursorMode = (streamingCursorRows > 0 && isForwardOnlyCursor(pCallerContext));

	return iStreamingCursorMode;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Lock and skip result of streaming cursor
//
void libpqCheckAndSkipAllResultsOfStreamingCursor(RS_STMT_INFO *pStmt, int iLockRequired)
{
    RS_CONN_INFO *pConn = pStmt->phdbc;

	if(iLockRequired)
	{
		iLockRequired = (pStmt->pCscStatementContext 
							&& isStreamingCursorMode(pStmt));
	}

    if(iLockRequired)
    {
        // Lock connection sem to protect multiple stmt execution at same time.
        rsLockSem(pConn->hSemMultiStmt);
	}

	// Skip all results of streaming cursor
	checkAndSkipAllResultsOfStreamingCursor(pStmt);

    if(iLockRequired)
    {
        // Unlock connection sem
        rsUnlockSem(pConn->hSemMultiStmt);
    }
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Lock and skip result of streaming cursor
//
int libpqSkipCurrentResultOfStreamingCursor(RS_STMT_INFO *pStmt, void *_pCscStatementContext, PGresult *pgResult, PGconn *conn, int iLockRequired)
{
    RS_CONN_INFO *pConn = pStmt->phdbc;
	int rc;

	if(iLockRequired)
	{
		iLockRequired = (pStmt->pCscStatementContext 
							&& isStreamingCursorMode(pStmt));
	}

    if(iLockRequired)
    {
        // Lock connection sem to protect multiple stmt execution at same time.
        rsLockSem(pConn->hSemMultiStmt);
	}

	// Skip current result of streaming cursor
	rc = pqSkipCurrentResultOfStreamingCursor(_pCscStatementContext, pgResult, conn);

    if(iLockRequired)
    {
        // Unlock connection sem
        rsUnlockSem(pConn->hSemMultiStmt);
    }

	return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Lock and read next batch of result rows of streaming cursor
//
void libpqReadNextBatchOfStreamingRows(RS_STMT_INFO *pStmt, void *_pCscStatementContext, PGresult *pgResult, PGconn *conn,int *piError,int iLockRequired)
{
    RS_CONN_INFO *pConn = pStmt->phdbc;

	if(iLockRequired)
	{
		iLockRequired = (pStmt->pCscStatementContext 
							&& isStreamingCursorMode(pStmt));
	}

    if(iLockRequired)
    {
        // Lock connection sem to protect multiple stmt execution at same time.
        rsLockSem(pConn->hSemMultiStmt);
	}

	if(!libpqIsEndOfStreamingCursor(pStmt))
	{
		// Read next batch of result rows of streaming cursor
		pqReadNextBatchOfStreamingRows(_pCscStatementContext, pgResult, conn, piError);
	}

    if(iLockRequired)
    {
        // Unlock connection sem
        rsUnlockSem(pConn->hSemMultiStmt);
    }
}

//---------------------------------------------------------------------------------------------------------igarish
// Lock and read next result of streaming cursor
//
short libpqReadNextResultOfStreamingCursor(RS_STMT_INFO *pStmt, void *_pCscStatementContext, PGconn *conn, int iLockRequired)
{
    RS_CONN_INFO *pConn = pStmt->phdbc;
	short rc = SQL_SUCCESS;

	if(iLockRequired)
	{
		iLockRequired = (pStmt->pCscStatementContext 
							&& isStreamingCursorMode(pStmt));
	}

    if(iLockRequired)
    {
        // Lock connection sem to protect multiple stmt execution at same time.
        rsLockSem(pConn->hSemMultiStmt);
	}

	if(!libpqIsEndOfStreamingCursorQuery(pStmt))
	{
		// Read next result of streaming cursor
		rc = pqReadNextResultOfStreamingCursor(_pCscStatementContext, conn);
	}

    if(iLockRequired)
    {
        // Unlock connection sem
        rsUnlockSem(pConn->hSemMultiStmt);
    }

	return rc;
}

//---------------------------------------------------------------------------------------------------------igarish
// Lock and find any other streaming cursor open. TRUE if open.
//
int libpqDoesAnyOtherStreamingCursorOpen(RS_STMT_INFO *pStmt, int iLockRequired)
{
    RS_CONN_INFO *pConn = pStmt->phdbc;
	int rc;

	if(iLockRequired)
	{
		iLockRequired = (pStmt->pCscStatementContext 
							&& isStreamingCursorMode(pStmt));
	}

    if(iLockRequired)
    {
        // Lock connection sem to protect multiple stmt execution at same time.
        rsLockSem(pConn->hSemMultiStmt);
	}

	rc = doesAnyOtherStreamingCursorOpen(pConn, pStmt);

    if(iLockRequired)
    {
        // Unlock connection sem
        rsUnlockSem(pConn->hSemMultiStmt);
    }

	return rc;
}

/**
 * Allocates memory for the Implementation Row Descriptor (IRD) records.
 *
 * @param pStmt Pointer to the statement information structure.
 * @return true if allocation is successful, false otherwise.
 */
bool allocateIRDRecords(RS_STMT_INFO *pStmt) {
    if (!pStmt || pStmt->pIRD == NULL) {
        return false;
    }

    // Allocate memory for IRD records based on the number of columns
    pStmt->pIRD->pDescRecHead = (RS_DESC_REC *)rs_calloc(
        pStmt->pResultHead->iNumberOfCols, sizeof(RS_DESC_REC));
    if (!pStmt->pIRD->pDescRecHead) {
        return false;
    }
    pStmt->pIRD->iRecListType = RS_DESC_RECS_ARRAY_LIST;
    return true;
}

/**
 * Initializes the Implementation Row Descriptor (IRD) records for all columns.
 *
 * @param pStmt Pointer to the statement information structure.
 * @param colNum Number of columns in the result set.
 * @return true if initialization is successful for all records, false
 * otherwise.
 */
bool initializeIRDRecords(RS_STMT_INFO *pStmt, int colNum) {
    RS_DESC_REC *iRD = pStmt->pIRD->pDescRecHead;
    RS_RESULT_INFO *pResult = pStmt->pResultHead;
    if (!pResult) {
        return false;
    }

    // Iterate through all columns and initialize their IRD records
    for (int i = 0; i < colNum; i++) {
        RS_DESC_REC *pDescRec = &iRD[i];

        // Initialize individual IRD record
        if (!initializeIRDRecord(pStmt, pResult, pDescRec, i)) {
            return false;
        }

        // Link the current record to the previous one (except for the first
        // record)
        if (i > 0) {
            iRD[i - 1].pNext = pDescRec;
        }
    }
    return true;
}

/**
 * Initializes a single Implementation Row Descriptor (IRD) record.
 *
 * @param pStmt Pointer to the statement information structure.
 * @param pResult Pointer to the result information structure.
 * @param pDescRec Pointer to the descriptor record to be initialized.
 * @param i Column index.
 * @return true if initialization is successful, false otherwise.
 */
bool initializeIRDRecord(RS_STMT_INFO *pStmt, RS_RESULT_INFO *pResult,
                         RS_DESC_REC *pDescRec, int i) {
    if (!pResult || !pDescRec) {
        return false;
    }

    // Retrieve the column name
    char *pName = PQfname(pResult->pgResult, i);
    if (!pName) {
        handleIRDInitializationError(
            pStmt, "Fail to retrieve column name from result object");
        return false;
    }

    // Retrieve the Data type OID
    Oid pgType = PQftype(pResult->pgResult, i);
    if (pgType == InvalidOid) {
        handleIRDInitializationError(
            pStmt, "Fail to retrieve data type oid from result object");
        return false;
    }

    // Set the record number (1-based index)
    pDescRec->hRecNumber = i + 1;

    // Copy the column name to the descriptor record
    copyStrDataSmallLen(pName, SQL_NTS, pDescRec->szName, MAX_IDEN_LEN, NULL, &pStmt->pErrorList);

    // Map Data type OID to SQL type
    int useUnicode = RS_STMT_USE_UNICODE(pStmt);
    int boolAsChar = RS_STMT_BOOLS_AS_CHAR(pStmt);
    SQLSMALLINT conciseType = mapPgTypeToSqlType(pgType,&(pDescRec->hRsSpecialType), useUnicode, boolAsChar);

    if (conciseType == SQL_UNKNOWN_TYPE) {
        handleIRDInitializationError(pStmt,
                                     "Fail to convert pg type oid to sql type");
        return false;
    }
    syncFieldsFromConciseType(pDescRec, conciseType);

    // Set additional attributes for the descriptor record
    setDescRecAttributes(pStmt, pDescRec, pgType, pName);
    return true;
}

/**
 * Sets various attributes for a descriptor record based on the Data type OID
 * and column name.
 *
 * @param pStmt Pointer to the statement information structure.
 * @param pDescRec Pointer to the descriptor record to be updated.
 * @param pgType Data type OID.
 * @param pName Column name.
 */
void setDescRecAttributes(RS_STMT_INFO *pStmt, RS_DESC_REC *pDescRec,
                          Oid pgType, const char *pName) {

    if (!pStmt || !pDescRec || !pName) {
        RS_LOG_ERROR("setDescRecAttributes", "Input validation failed");
        return;
    }

    // Set size and case sensitivity based on Data type OID
    int boolsAsChar = RS_STMT_BOOLS_AS_CHAR(pStmt);
    if (pgType == INT2OID || pgType == INT4OID || pgType == INT8OID) {
        pDescRec->iSize = (pgType == INT2OID) ? INT2_LEN :
                          (pgType == INT4OID) ? INT4_LEN : INT8_LEN;
        pDescRec->cCaseSensitive = SQL_FALSE;
    } else if (pgType == BOOLOID && boolsAsChar) {
        pDescRec->iSize = 1;
        pDescRec->cCaseSensitive = SQL_FALSE;
    } else {
        // Set size for special column names or use default
        if (strcmp(pName, "REMARKS") == 0) {
            pDescRec->iSize = DEFAULT_MAX_REMARK_LEN;
        } else if (strcmp(pName, "COLUMN_DEF") == 0) {
            pDescRec->iSize = MAX_COLUMN_DEF_LEN;
        } else {
            pDescRec->iSize = NAMEDATALEN;
        }
        pDescRec->cCaseSensitive = getCaseSensitive(pStmt);
    }

    // Set various other attributes
    pDescRec->hScale = 0;
    pDescRec->hNullable = SQL_TRUE;
    pDescRec->cAutoInc = SQL_FALSE;
    pDescRec->iDisplaySize = getDisplaySize(
        pDescRec->hConciseType, pDescRec->iSize, pDescRec->hRsSpecialType);
    pDescRec->cFixedPrecScale = SQL_FALSE;
    getLiteralPrefix(pDescRec->hConciseType, pDescRec->szLiteralPrefix,
                        pDescRec->hRsSpecialType);
    getLiteralSuffix(pDescRec->hConciseType, pDescRec->szLiteralSuffix,
                        pDescRec->hRsSpecialType);
    getTypeName(pDescRec->hConciseType, pDescRec->szTypeName,
                sizeof(pDescRec->szTypeName), pDescRec->hRsSpecialType);
    pDescRec->iNumPrecRadix = getNumPrecRadix(pDescRec->hConciseType);
    pDescRec->iOctetLen = getOctetLen(pDescRec->hConciseType, pDescRec->iSize,
                                        pDescRec->hRsSpecialType);
    pDescRec->iPrecision = getPrecision(
        pDescRec->hConciseType, pDescRec->iSize, pDescRec->hRsSpecialType);
    pDescRec->iSearchable =
        getSearchable(pDescRec->hConciseType, pDescRec->hRsSpecialType);
    pDescRec->iUnNamed = getUnNamed(pDescRec->szName);
    pDescRec->cUnsigned = getUnsigned(pDescRec->hConciseType);
    pDescRec->iUpdatable = getUpdatable();
}

/**
 * Handles errors during IRD record initialization.
 *
 * @param pStmt Pointer to the statement information structure.
 * @param errorMessage Error message to be logged and added to the error list.
 */
void handleIRDInitializationError(RS_STMT_INFO *pStmt, char *errorMessage) {
    if (!pStmt) {
        RS_LOG_ERROR("handleIRDInitializationError", "Invalid statement handler");
        return;
    }

    if (pStmt->pIRD != NULL) {
        pStmt->pIRD = releaseDescriptor(pStmt->pIRD, TRUE);
    }
    addError(&pStmt->pErrorList, "HY000", errorMessage, 0, NULL);
}

/**
 * Helper function to handle error cleanup and reporting in libpqInitializeResultSetField.
 *
 * @param pStmt Pointer to the statement information structure.
 * @param column Pointer to column attributes to be cleaned up.
 * @param colNum Number of columns.
 * @param result PGresult to be cleared (can be NULL).
 * @param errorMessage Error message to be added to the error list.
 * @return SQL_ERROR.
 */
SQLRETURN handleInitializeResultSetError(RS_STMT_INFO *pStmt,
                                               PGresAttDesc *column,
                                               int colNum,
                                               PGresult *result,
                                               char *errorMessage) {
    if (column) {
        PQcleanupCustomizeAttrs(column, colNum);
    }

    if (result) {
        PQclear(result);
    }

    if (pStmt && pStmt->pResultHead) {
        releaseResultObject(pStmt->pResultHead);
        pStmt->pResultHead = NULL;
    }

    if (pStmt && errorMessage) {
        addError(&pStmt->pErrorList, "HY000", errorMessage, 0, NULL);
    }

    return SQL_ERROR;
}

/**
 * Initializes a custom PGResult object for a result set.
 *
 * @param pStmt Pointer to the statement information structure.
 * @param colName Array of column names.
 * @param colNum Number of columns.
 * @param colDatatype Array of column data types.
 * @return SQL_SUCCESS if successful, SQL_ERROR or SQL_INVALID_HANDLE otherwise.
 */
SQLRETURN libpqInitializeResultSetField(RS_STMT_INFO *pStmt, char **colName,
                                        int colNum, int *colDatatype) {

    RS_LOG_TRACE("libpqInitializeResultSetField",
                 "Start creating customized result set object");

    // Validate input parameters
    if (!pStmt) {
        // Log the error instead of adding into error list since
        // statement is invalid
        RS_LOG_ERROR("libpqInitializeResultSetField", "Invalid statement handler");
        return SQL_INVALID_HANDLE;
    }
    if (!colName || !colDatatype) {
        addError(&pStmt->pErrorList, "HY000",
                "Column name / Column data type should be provided", 0, NULL);
        return SQL_ERROR;
    }

    SQLRETURN rc = SQL_SUCCESS;
    PGresAttDesc *column = NULL;
    PGresult *result = NULL;

    // Create customize column attribute description
    column = PQcreateCustomizeAttrs(colName, colNum, colDatatype);
    if (!column) {
        addError(&pStmt->pErrorList, "HY000",
                "Failed to create column attributes", 0, NULL);
        return SQL_ERROR;
    }

    // Create a newly allocated, initialized PGresult with given status
    result = PQmakeEmptyPGresult(pStmt->phdbc->pgConn, PGRES_TUPLES_OK);
    if (!result) {
        PQcleanupCustomizeAttrs(column, colNum);
        addError(&pStmt->pErrorList, "HY000",
                "Failed to create PGresult", 0, NULL);
        return SQL_ERROR;
    }

    // Create new RS_RESULT_INFO object with initialized PGresult
    pStmt->pResultHead = createResultObject(pStmt, result);
    if (!pStmt->pResultHead) {
        return handleInitializeResultSetError(pStmt, column, colNum, result, "Failed to create result object");
    }

    RS_RESULT_INFO *pResult = pStmt->pResultHead;

    // Set the column number in RS_RESULT_INFO object
    pResult->iNumberOfCols = colNum;

    // Populate column (PGresAttDesc*) into pResult->pgResult (PGresult *)

    if (!PQsetResultAttrs(pResult->pgResult, colNum, column)) {
        return handleInitializeResultSetError(pStmt, column, colNum, result, "Failed to set result attributes");
    }

    // Allocate IRD records
    if (!allocateIRDRecords(pStmt)) {
        return handleInitializeResultSetError(pStmt, column, colNum, result, "Failed to allocate IRD records");
    }

    // Initialized IRD records
    if (!initializeIRDRecords(pStmt, colNum)) {
        return handleInitializeResultSetError(pStmt, column, colNum, result, "Failed to initialize IRD records");
    }

    PQcleanupCustomizeAttrs(column, colNum);
    RS_LOG_TRACE("rslibpq", "Successfully create empty PGresult object");
    return rc;
}

/**
 * @brief Helper to call PQsetvalue with a std::optional<std::string> field.
 *
 * If the optional has a value, passes data/size to PQsetvalue.
 * If nullopt, passes NULL/NULL_LEN to store a proper SQL NULL.
 *
 * @param res      PGresult to set the value on
 * @param rowNum   Row index (0-based)
 * @param colNum   Column index (0-based)
 * @param val      Optional string value; nullopt produces SQL NULL
 */
static inline void setOptionalValue(PGresult *res, int rowNum, int colNum,
                                       const std::optional<std::string>& val) {
    if (val.has_value()) {
        PQsetvalue(res, rowNum, colNum, val->data(), val->size());
    } else {
        PQsetvalue(res, rowNum, colNum, NULL, NULL_LEN);
    }
}

SQLRETURN libpqCreateSQLGetTypeInfoCustomizedResultSet(
    RS_STMT_INFO *pStmt, short columnNum,
    const std::vector<RS_TYPE_INFO> &typeInfo) {

    const int typeInfoSize = typeInfo.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = typeInfoSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (typeInfoSize == 0) {
        return SQL_SUCCESS;
    }

    for (int i = 0; i < typeInfoSize; i++) {
        PQsetvalue(res, i, kSQLGetTypeInfo_TYPE_NAME_COL_NUM,
                   (char *)typeInfo[i].szTypeName.c_str(),
                   typeInfo[i].szTypeName.size());
        std::string dataType = std::to_string(typeInfo[i].hType);
        PQsetvalue(res, i, kSQLGetTypeInfo_DATA_TYPE_COL_NUM, dataType.data(),
                   dataType.size());
        std::string columnSize = std::to_string(typeInfo[i].iColumnSize);
        PQsetvalue(res, i, kSQLGetTypeInfo_COLUMN_SIZE_COL_NUM,
                   columnSize.data(), columnSize.size());
        PQsetvalue(res, i, kSQLGetTypeInfo_LITERAL_PREFIX_COL_NUM,
                   (char *)typeInfo[i].szLiteralPrefix.c_str(),
                   typeInfo[i].szLiteralPrefix.size());
        PQsetvalue(res, i, kSQLGetTypeInfo_LITERAL_SUFFIX_COL_NUM,
                   (char *)typeInfo[i].szLiteralSuffix.c_str(),
                   typeInfo[i].szLiteralSuffix.size());
        PQsetvalue(res, i, kSQLGetTypeInfo_CREATE_PARAMS_COL_NUM,
                   (char *)typeInfo[i].szCreateParams.c_str(),
                   typeInfo[i].szCreateParams.size());
        std::string nullable = std::to_string(typeInfo[i].hNullable);
        PQsetvalue(res, i, kSQLGetTypeInfo_NULLABLE_COL_NUM, nullable.data(),
                   nullable.size());
        std::string caseSensitive = std::to_string(typeInfo[i].iCaseSensitive);
        PQsetvalue(res, i, kSQLGetTypeInfo_CASE_SENSITIVE_COL_NUM,
                   caseSensitive.data(), caseSensitive.size());
        std::string searchable = std::to_string(typeInfo[i].iSearchable);
        PQsetvalue(res, i, kSQLGetTypeInfo_SEARCHABLE_COL_NUM,
                   searchable.data(), searchable.size());
        std::string unsignedAttr = std::to_string(typeInfo[i].iUnsigned);
        PQsetvalue(res, i, kSQLGetTypeInfo_UNSIGNED_ATTRIBUTE_COL_NUM,
                   unsignedAttr.data(), unsignedAttr.size());
        std::string precScale = std::to_string(typeInfo[i].iFixedPrecScale);
        PQsetvalue(res, i, kSQLGetTypeInfo_FIXED_PREC_SCALE_COL_NUM,
                   precScale.data(), precScale.size());
        std::string autoInc = std::to_string(typeInfo[i].iAutoInc);
        PQsetvalue(res, i, kSQLGetTypeInfo_AUTO_UNIQUE_VAL_COL_NUM,
                   autoInc.data(), autoInc.size());
        PQsetvalue(res, i, kSQLGetTypeInfo_LOCAL_TYPE_NAME_COL_NUM,
                   (char *)typeInfo[i].szLocalTypeName.c_str(),
                   typeInfo[i].szLocalTypeName.size());
        std::string minScale = std::to_string(typeInfo[i].hMinScale);
        PQsetvalue(res, i, kSQLGetTypeInfo_MINIMUM_SCALE_COL_NUM,
                   minScale.data(), minScale.size());
        std::string maxScale = std::to_string(typeInfo[i].hMaxScale);
        PQsetvalue(res, i, kSQLGetTypeInfo_MAXIMUM_SCALE_COL_NUM,
                   maxScale.data(), maxScale.size());
        std::string sqlDataType = std::to_string(typeInfo[i].hSqlDataType);
        PQsetvalue(res, i, kSQLGetTypeInfo_SQL_DATA_TYPE_COL_NUM,
                   sqlDataType.data(), sqlDataType.size());
        std::string sqlDateTimeSub =
            std::to_string(typeInfo[i].hSqlDateTimeSub);
        PQsetvalue(res, i, kSQLGetTypeInfo_SQL_DATETIME_SUB_COL_NUM,
                   sqlDateTimeSub.data(), sqlDateTimeSub.size());
        std::string numPrexRadix = std::to_string(typeInfo[i].iNumPrexRadix);
        PQsetvalue(res, i, kSQLGetTypeInfo_NUM_PREC_RADIX_COL_NUM,
                   numPrexRadix.data(), numPrexRadix.size());
        std::string intervalPrecision =
            std::to_string(typeInfo[i].iIntervalPrecision);
        PQsetvalue(res, i, kSQLGetTypeInfo_INTERVAL_PRECISION_COL_NUM,
                   intervalPrecision.data(), intervalPrecision.size());
    }

    return SQL_SUCCESS;
}

// Helper function to create result set for SQLTables special call to get
// catalog list
SQLRETURN libpqCreateSQLCatalogsCustomizedResultSet(
    RS_STMT_INFO *pStmt, short columnNum,
    const std::vector<std::string> &intermediateRS) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLCatalogsCustomizedResultSet",
            "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    for (int i = 0; i < intermediateRSSize; i++) {
        PQsetvalue(res, i, kSQLTables_TABLE_CATALOG_COL_NUM,
                   (char *)intermediateRS[i].c_str(), intermediateRS[i].size());
        PQsetvalue(res, i, kSQLTables_TABLE_SCHEM_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_TABLE_NAME_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_TABLE_TYPE_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_REMARKS_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_OWNER_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_LAST_ALTERED_TIME_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_LAST_MODIFIED_TIME_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_DIST_STYLE_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_TABLE_SUBTYPE_COL_NUM, NULL, NULL_LEN);
    }

    return SQL_SUCCESS;
}

// Helper function to create result set for SQLTables special call to get schema
// list
SQLRETURN libpqCreateSQLSchemasCustomizedResultSet(
    RS_STMT_INFO *pStmt, short columnNum,
    const std::vector<SHOWSCHEMASResult> &intermediateRS) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLSchemasCustomizedResultSet",
            "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    for (int i = 0; i < intermediateRSSize; i++) {
        setOptionalValue(res, i, kSQLTables_TABLE_CATALOG_COL_NUM,
                   intermediateRS[i].database_name);
        setOptionalValue(res, i, kSQLTables_TABLE_SCHEM_COL_NUM,
                   intermediateRS[i].schema_name);
        PQsetvalue(res, i, kSQLTables_TABLE_NAME_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_TABLE_TYPE_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_REMARKS_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_OWNER_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_LAST_ALTERED_TIME_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_LAST_MODIFIED_TIME_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_DIST_STYLE_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_TABLE_SUBTYPE_COL_NUM, NULL, NULL_LEN);
    }

    return SQL_SUCCESS;
}

// Helper function to create result set for SQLTables special call to get table
// type list
SQLRETURN libpqCreateSQLTableTypesCustomizedResultSet(
    RS_STMT_INFO *pStmt, short columnNum,
    const std::vector<std::string> &tableTypeList) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLTableTypesCustomizedResultSet",
            "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = tableTypeList.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    for (int i = 0; i < intermediateRSSize; i++) {
        PQsetvalue(res, i, kSQLTables_TABLE_CATALOG_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_TABLE_SCHEM_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_TABLE_NAME_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_TABLE_TYPE_COL_NUM,
                   (char *)tableTypeList[i].c_str(), tableTypeList[i].size());
        PQsetvalue(res, i, kSQLTables_REMARKS_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_OWNER_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_LAST_ALTERED_TIME_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_LAST_MODIFIED_TIME_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_DIST_STYLE_COL_NUM, NULL, NULL_LEN);
        PQsetvalue(res, i, kSQLTables_TABLE_SUBTYPE_COL_NUM, NULL, NULL_LEN);
    }

    return SQL_SUCCESS;
}

// Helper function to create result set for SQLTables and apply table type
// filter
SQLRETURN libpqCreateSQLTablesCustomizedResultSet(
    RS_STMT_INFO *pStmt, short columnNum, const std::string &tableType,
    const std::vector<SHOWTABLESResult> &intermediateRS) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLTablesCustomizedResultSet",
            "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;
        return SQL_SUCCESS;
    }

    int finalRowNum = 0;

    // Create table type filter
    std::unordered_set<std::string> typeSet;
    if (!tableType.empty()) {
        std::stringstream ss(tableType);
        std::string temp;
        while (std::getline(ss, temp, ',')) {
            if (temp.find('\'') != std::string::npos) {
                // Remove the surrounding single quotes
                temp = temp.substr(1, temp.length() - 2);
            }
            typeSet.insert(temp);
        }
    }

    for (int i = 0; i < intermediateRSSize; i++) {
        if (tableType.empty() ||
            typeSet.find(intermediateRS[i].table_type.value_or("")) !=
                typeSet.end()) {
            setOptionalValue(res, finalRowNum, kSQLTables_TABLE_CATALOG_COL_NUM,
                       intermediateRS[i].database_name);
            setOptionalValue(res, finalRowNum, kSQLTables_TABLE_SCHEM_COL_NUM,
                       intermediateRS[i].schema_name);
            setOptionalValue(res, finalRowNum, kSQLTables_TABLE_NAME_COL_NUM,
                       intermediateRS[i].table_name);
            setOptionalValue(res, finalRowNum, kSQLTables_TABLE_TYPE_COL_NUM,
                       intermediateRS[i].table_type);
            setOptionalValue(res, finalRowNum, kSQLTables_REMARKS_COL_NUM,
                       intermediateRS[i].remarks);
            setOptionalValue(res, finalRowNum, kSQLTables_OWNER_COL_NUM,
                       intermediateRS[i].owner);
            setOptionalValue(res, finalRowNum, kSQLTables_LAST_ALTERED_TIME_COL_NUM,
                       intermediateRS[i].last_altered_time);
            setOptionalValue(res, finalRowNum, kSQLTables_LAST_MODIFIED_TIME_COL_NUM,
                       intermediateRS[i].last_modified_time);
            setOptionalValue(res, finalRowNum, kSQLTables_DIST_STYLE_COL_NUM,
                       intermediateRS[i].dist_style);
            setOptionalValue(res, finalRowNum, kSQLTables_TABLE_SUBTYPE_COL_NUM,
                       intermediateRS[i].table_subtype);
            finalRowNum += 1;
        }
    }

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = finalRowNum;

    return SQL_SUCCESS;
}

// Helper function to create result set for SQLColumns
SQLRETURN libpqCreateSQLColumnsCustomizedResultSet(
    RS_STMT_INFO *pStmt, short columnNum,
    const std::vector<SHOWCOLUMNSResult> &intermediateRS) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLColumnsCustomizedResultSet",
            "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    SQLINTEGER ODBCVer = pStmt->phdbc->phenv->pEnvAttr->iOdbcVersion;
    RS_LOG_DEBUG("RSLIBPQ", "ODBC spec version: %d", ODBCVer);

    int useUnicode = RS_STMT_USE_UNICODE(pStmt);
    int boolAsChar = RS_STMT_BOOLS_AS_CHAR(pStmt);

    int columnSize = 0, bufferLen = 0, charOctetLen = 0;
    short sqlType = 0, sqlDataType = 0, sqlDateSub = 0, precisions = 0,
          decimalDigit = 0, num_pre_radix = 0;

    std::string numStr = {0};

    bool dateTimeCustomizePrecision = false;

    for (int i = 0; i < intermediateRSSize; i++) {
        // Reset the variable
        columnSize = 0;
        bufferLen = 0;
        charOctetLen = 0;
        sqlType = 0;
        sqlDataType = 0;
        sqlDateSub = 0;
        precisions = 0;
        decimalDigit = 0;
        num_pre_radix = 0;
        dateTimeCustomizePrecision = false;
        std::string rsType;
        std::string dataType = intermediateRS[i].data_type.value_or("");

        ProcessedTypeInfo processedType = RsMetadataAPIHelper::processDataTypeInfo(
            dataType,
            ODBCVer,
            useUnicode,
            boolAsChar
        );

        if (processedType.typeInfoResult.found) {
            sqlType = processedType.typeInfoResult.typeInfo.sqlType;
            sqlDataType = processedType.typeInfoResult.typeInfo.sqlDataType;
            sqlDateSub = processedType.typeInfoResult.typeInfo.sqlDateSub;
            rsType = processedType.typeInfoResult.typeInfo.typeName;
        } else {
            rsType = processedType.cleanedTypeName;
        }

        if (processedType.dateTimeInfo.hasCustomPrecision) {
            precisions = processedType.dateTimeInfo.precision;
            dateTimeCustomizePrecision = true;
        }

        columnSize = RsMetadataAPIHelper::getColumnSize(
            rsType, intermediateRS[i].character_maximum_length,
            intermediateRS[i].numeric_precision);

        bufferLen = RsMetadataAPIHelper::getBufferLen(
            rsType, intermediateRS[i].character_maximum_length,
            intermediateRS[i].numeric_precision);

        decimalDigit = RsMetadataAPIHelper::getDecimalDigit(
            rsType, intermediateRS[i].numeric_scale, precisions,
            dateTimeCustomizePrecision);

        num_pre_radix = RsMetadataAPIHelper::getNumPrecRadix(rsType);

        charOctetLen = RsMetadataAPIHelper::getCharOctetLen(
            rsType, intermediateRS[i].character_maximum_length);

        // Catalog name
        setOptionalValue(res, i, kSQLColumns_TABLE_CAT_COL_NUM,
                   intermediateRS[i].database_name);

        // Schema name
        setOptionalValue(res, i, kSQLColumns_TABLE_SCHEM_COL_NUM,
                   intermediateRS[i].schema_name);

        // Table name
        setOptionalValue(res, i, kSQLColumns_TABLE_NAME_COL_NUM,
                   intermediateRS[i].table_name);

        // Column name
        setOptionalValue(res, i, kSQLColumns_COLUMN_NAME_COL_NUM,
                   intermediateRS[i].column_name);

        // SQL type (concise data type)
        numStr = std::to_string(sqlType);
        PQsetvalue(res, i, kSQLColumns_DATA_TYPE_COL_NUM, numStr.data(),
                   numStr.size());

        // Redshift type name
        PQsetvalue(res, i, kSQLColumns_TYPE_NAME_COL_NUM, (char *)rsType.c_str(),
                   rsType.size());

        // Column size
        if (columnSize == kNotApplicable) {
            PQsetvalue(res, i, kSQLColumns_COLUMN_SIZE_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(columnSize);
            PQsetvalue(res, i, kSQLColumns_COLUMN_SIZE_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Buffer length
        if (bufferLen == kNotApplicable) {
            PQsetvalue(res, i, kSQLColumns_BUFFER_LENGTH_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(bufferLen);
            PQsetvalue(res, i, kSQLColumns_BUFFER_LENGTH_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Decimal digits
        if (decimalDigit == kNotApplicable) {
            // Return NULL where DECIMAL_DIGITS is not applicable
            PQsetvalue(res, i, kSQLColumns_DECIMAL_DIGITS_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(decimalDigit);
            PQsetvalue(res, i, kSQLColumns_DECIMAL_DIGITS_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Num prec radix
        if (num_pre_radix == kNotApplicable) {
            // Return NULL where NUM_PREC_RADIX is not applicable
            PQsetvalue(res, i, kSQLColumns_NUM_PREC_RADIX_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(num_pre_radix);
            PQsetvalue(res, i, kSQLColumns_NUM_PREC_RADIX_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Nullable
        numStr = std::to_string(RsMetadataAPIHelper::getNullable(
            intermediateRS[i].is_nullable.value_or("")));
        PQsetvalue(res, i, kSQLColumns_NULLABLE_COL_NUM, numStr.data(),
                   numStr.size());

        // Remarks
        setOptionalValue(res, i, kSQLColumns_REMARKS_COL_NUM,
                   intermediateRS[i].remarks);

        // Column default
        setOptionalValue(res, i, kSQLColumns_COLUMN_DEF_COL_NUM,
                   intermediateRS[i].column_default);

        // SQL Data type (non-concise data type)
        numStr = std::to_string(sqlDataType);
        PQsetvalue(res, i, kSQLColumns_SQL_DATA_TYPE_COL_NUM, numStr.data(),
                   numStr.size());

        // SQL Date data type subtype code
        if (sqlDateSub == kNotApplicable) {
            PQsetvalue(res, i, kSQLColumns_SQL_DATETIME_SUB_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(sqlDateSub);
            PQsetvalue(res, i, kSQLColumns_SQL_DATETIME_SUB_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // char octet length
        if (charOctetLen == kNotApplicable) {
            PQsetvalue(res, i, kSQLColumns_CHAR_OCTET_LENGTH_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(charOctetLen);
            PQsetvalue(res, i, kSQLColumns_CHAR_OCTET_LENGTH_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Ordinal position
        numStr = std::to_string(intermediateRS[i].ordinal_position);
        PQsetvalue(res, i, kSQLColumns_ORDINAL_POSITION_COL_NUM, numStr.data(),
                   numStr.size());

        // Is nullable
        setOptionalValue(res, i, kSQLColumns_IS_NULLABLE_COL_NUM,
                   intermediateRS[i].is_nullable);

        // Sort key type
        setOptionalValue(res, i, kSQLColumns_SORT_KEY_TYPE_COL_NUM,
                   intermediateRS[i].sort_key_type);

        // Sort key
        if (intermediateRS[i].sort_key_Len == SQL_NULL_DATA) {
            PQsetvalue(res, i, kSQLColumns_SORT_KEY_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(intermediateRS[i].sort_key);
            PQsetvalue(res, i, kSQLColumns_SORT_KEY_COL_NUM, numStr.data(),
                    numStr.size());
        }

        // Dist key
        if (intermediateRS[i].dist_key_Len == SQL_NULL_DATA) {
            PQsetvalue(res, i, kSQLColumns_DIST_KEY_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(intermediateRS[i].dist_key);
            PQsetvalue(res, i, kSQLColumns_DIST_KEY_COL_NUM, numStr.data(),
                    numStr.size());
        }
        // Encoding
        setOptionalValue(res, i, kSQLColumns_ENCODING_COL_NUM,
                   intermediateRS[i].encoding);

        // Collation
        setOptionalValue(res, i, kSQLColumns_COLLATION_COL_NUM,
                   intermediateRS[i].collation);
    }

    return SQL_SUCCESS;
}

SQLRETURN libpqCreateSQLPrimaryKeysCustomizedResultSet(
    RS_STMT_INFO *pStmt, short columnNum,
    const std::vector<SHOWCONSTRAINTSPRIMARYKEYSResult>& intermediateRS) {

    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLPrimaryKeysCustomizedResultSet", "Statement handle allocation failed");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    for (int i = 0; i < intermediateRSSize; i++) {
        const auto& row = intermediateRS[i];

        // TABLE_CAT (catalog name)
        setOptionalValue(res, i, kSQLPrimaryKeys_TABLE_CAT_COL_NUM,
                   row.database_name);

        // TABLE_SCHEM (schema name)
        setOptionalValue(res, i, kSQLPrimaryKeys_TABLE_SCHEM_COL_NUM,
                   row.schema_name);

        // TABLE_NAME
        setOptionalValue(res, i, kSQLPrimaryKeys_TABLE_NAME_COL_NUM,
                   row.table_name);

        // COLUMN_NAME
        setOptionalValue(res, i, kSQLPrimaryKeys_COLUMN_NAME_COL_NUM,
                   row.column_name);

        // KEY_SEQ (sequence number within primary key)
        std::string keySeqStr = std::to_string(row.key_seq);
        if (PQsetvalue(res, i, kSQLPrimaryKeys_KEY_SEQ_COL_NUM,
                    keySeqStr.data(), keySeqStr.length()) != 1) {
            RS_LOG_ERROR("libpqCreateSQLPrimaryKeysCustomizedResultSet", "Failed to set KEY_SEQ");
            return SQL_ERROR;
        }

        // PK_NAME (primary key name)
        setOptionalValue(res, i, kSQLPrimaryKeys_PK_NAME_COL_NUM,
                   row.pk_name);
    }

    return SQL_SUCCESS;
}

// Helper function to create result set for SQLForeignKeys
SQLRETURN libpqCreateSQLForeignKeysCustomizedResultSet(
    RS_STMT_INFO *pStmt, short columnNum,
    const std::vector<SHOWCONSTRAINTSFOREIGNKEYSResult> &intermediateRS) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLForeignKeysCustomizedResultSet", "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    std::string numStr = {0};
    for (int i = 0; i < intermediateRSSize; i++) {
        // pk Catalog name
        setOptionalValue(res, i, kSQLForeignKeys_PKTABLE_CAT_COL_NUM,
                   intermediateRS[i].pk_table_cat);

        // pk Schema name
        setOptionalValue(res, i, kSQLForeignKeys_PKTABLE_SCHEM_COL_NUM,
                   intermediateRS[i].pk_table_schem);

        // pk Table name
        setOptionalValue(res, i, kSQLForeignKeys_PKTABLE_NAME_COL_NUM,
                   intermediateRS[i].pk_table_name);

        // pk Column name
        setOptionalValue(res, i, kSQLForeignKeys_PKCOLUMN_NAME_COL_NUM,
                   intermediateRS[i].pk_column_name);

        // fk Catalog name
        setOptionalValue(res, i, kSQLForeignKeys_FKTABLE_CAT_COL_NUM,
                   intermediateRS[i].fk_table_cat);

        // fk Schema name
        setOptionalValue(res, i, kSQLForeignKeys_FKTABLE_SCHEM_COL_NUM,
                   intermediateRS[i].fk_table_schem);

        // fk Table name
        setOptionalValue(res, i, kSQLForeignKeys_FKTABLE_NAME_COL_NUM,
                   intermediateRS[i].fk_table_name);

        // fk Column name
        setOptionalValue(res, i, kSQLForeignKeys_FKCOLUMN_NAME_COL_NUM,
                   intermediateRS[i].fk_column_name);

        // Key sequence number
        numStr = std::to_string(intermediateRS[i].key_seq);
        PQsetvalue(res, i, kSQLForeignKeys_KEY_SEQ_COL_NUM, numStr.data(),
                   numStr.size());

        // Update role
        numStr = intermediateRS[i].update_rule_Len == SQL_NULL_DATA
                       ? std::to_string(SQL_NO_ACTION)
                       : std::to_string(intermediateRS[i].update_rule);
        PQsetvalue(res, i, kSQLForeignKeys_UPDATE_RULE_COL_NUM, numStr.data(),
                   numStr.size());

        // Delete role
        numStr = intermediateRS[i].delete_rule_Len == SQL_NULL_DATA
                       ? std::to_string(SQL_NO_ACTION)
                       : std::to_string(intermediateRS[i].delete_rule);
        PQsetvalue(res, i, kSQLForeignKeys_DELETE_RULE_COL_NUM, numStr.data(),
                   numStr.size());

        // fk name
        setOptionalValue(res, i, kSQLForeignKeys_FK_NAME_COL_NUM,
                   intermediateRS[i].fk_name);

        // pk name
        setOptionalValue(res, i, kSQLForeignKeys_PK_NAME_COL_NUM,
                   intermediateRS[i].pk_name);

        // deferrability
        numStr = std::to_string(intermediateRS[i].deferrability_Len == SQL_NULL_DATA
                                       ? SQL_NOT_DEFERRABLE
                                       : intermediateRS[i].deferrability);
        PQsetvalue(res, i, kSQLForeignKeys_DEFERRABILITY_COL_NUM,
                   numStr.data(), numStr.size());
    }
    return SQL_SUCCESS;
}

SQLRETURN libpqCreateSQLSpecialColumnsCustomizedResultSet(
    RS_STMT_INFO *pStmt,
    short columnNum,
    const std::vector<SHOWCOLUMNSResult> &intermediateRS,
    SQLUSMALLINT identifierType) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLSpecialColumnsCustomizedResultSet",
            "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    SQLINTEGER ODBCVer = pStmt->phdbc->phenv->pEnvAttr->iOdbcVersion;
    RS_LOG_DEBUG("RSLIBPQ", "ODBC spec version: %d", ODBCVer);

    int useUnicode = RS_STMT_USE_UNICODE(pStmt);
    int boolAsChar = RS_STMT_BOOLS_AS_CHAR(pStmt);

    int columnSize = 0, bufferLen = 0, charOctetLen = 0;
    short sqlType = 0, sqlDataType = 0, sqlDateSub = 0, precisions = 0,
          decimalDigit = 0, num_pre_radix = 0;

    std::string strValue = {0};

    bool dateTimeCustomizePrecision = false;

    for (int i = 0; i < intermediateRSSize; i++) {
        // Reset variables
        sqlType = 0;
        columnSize = 0;
        bufferLen = 0;
        precisions = 0;
        decimalDigit = 0;
        dateTimeCustomizePrecision = false;
        std::string rsType;
        std::string dataType = intermediateRS[i].data_type.value_or("");

        ProcessedTypeInfo processedType = RsMetadataAPIHelper::processDataTypeInfo(
            dataType,
            ODBCVer,
            useUnicode,
            boolAsChar
        );

        if (processedType.typeInfoResult.found) {
            sqlType = processedType.typeInfoResult.typeInfo.sqlType;
            sqlDataType = processedType.typeInfoResult.typeInfo.sqlDataType;
            sqlDateSub = processedType.typeInfoResult.typeInfo.sqlDateSub;
            rsType = processedType.typeInfoResult.typeInfo.typeName;
        } else {
            rsType = processedType.cleanedTypeName;
        }

        if (processedType.dateTimeInfo.hasCustomPrecision) {
            precisions = processedType.dateTimeInfo.precision;
            dateTimeCustomizePrecision = true;
        }

        columnSize = RsMetadataAPIHelper::getColumnSize(
            rsType, intermediateRS[i].character_maximum_length,
            intermediateRS[i].numeric_precision);

        bufferLen = RsMetadataAPIHelper::getBufferLen(
            rsType, intermediateRS[i].character_maximum_length,
            intermediateRS[i].numeric_precision);

        decimalDigit = RsMetadataAPIHelper::getDecimalDigit(
            rsType, intermediateRS[i].numeric_scale, precisions,
            dateTimeCustomizePrecision);

        // SCOPE 
        strValue = std::to_string(identifierType == SQL_BEST_ROWID ? 2 : 0);
        PQsetvalue(res, i, kSQLSpecialColumns_SCOPE,
                  strValue.data(),
                  strValue.length());

        // COLUMN_NAME
        setOptionalValue(res, i, kSQLSpecialColumns_COLUMN_NAME,
                  intermediateRS[i].column_name);

        // DATA_TYPE
        strValue = std::to_string(sqlType);
        PQsetvalue(res, i, kSQLSpecialColumns_DATA_TYPE,
                  strValue.data(),
                  strValue.length());

        // TYPE_NAME
        PQsetvalue(res, i, kSQLSpecialColumns_TYPE_NAME,
                  rsType.data(),
                  rsType.length());

        // COLUMN_SIZE
        columnSize = RsMetadataAPIHelper::getColumnSize(
            rsType,
            intermediateRS[i].character_maximum_length,
            intermediateRS[i].numeric_precision);
        
        if (columnSize == kNotApplicable) {
            PQsetvalue(res, i, kSQLSpecialColumns_COLUMN_SIZE, NULL, NULL_LEN);
        } else {
            strValue = std::to_string(columnSize);
            PQsetvalue(res, i, kSQLSpecialColumns_COLUMN_SIZE,
                      strValue.data(),
                      strValue.length());
        }

        // BUFFER_LENGTH
        bufferLen = RsMetadataAPIHelper::getBufferLen(
            rsType,
            intermediateRS[i].character_maximum_length,
            intermediateRS[i].numeric_precision);
        
        if (bufferLen == kNotApplicable) {
            PQsetvalue(res, i, kSQLSpecialColumns_BUFFER_LENGTH, NULL, NULL_LEN);
        } else {
            strValue = std::to_string(bufferLen);
            PQsetvalue(res, i, kSQLSpecialColumns_BUFFER_LENGTH,
                      strValue.data(),
                      strValue.length());
        }

        // DECIMAL_DIGITS
        decimalDigit = RsMetadataAPIHelper::getDecimalDigit(
            rsType,
            intermediateRS[i].numeric_scale,
            precisions,
            dateTimeCustomizePrecision);
        
        if (decimalDigit == kNotApplicable) {
            PQsetvalue(res, i, kSQLSpecialColumns_DECIMAL_DIGITS, NULL, NULL_LEN);
        } else {
            strValue = std::to_string(decimalDigit);
            PQsetvalue(res, i, kSQLSpecialColumns_DECIMAL_DIGITS,
                      strValue.data(),
                      strValue.length());
        }

        // PSEUDO_COLUMN
        int pseudoColumnValue = (identifierType == SQL_BEST_ROWID) ? 1 :
                              (identifierType == SQL_ROWVER) ? 2 : 0;
        strValue = std::to_string(pseudoColumnValue);
        PQsetvalue(res, i, kSQLSpecialColumns_PSEUDO_COLUMN,
                  strValue.data(),
                  strValue.length());
    }

    return SQL_SUCCESS;
}


SQLRETURN libpqCreateSQLTablePrivilegesCustomizedResultSet(
    RS_STMT_INFO *pStmt, 
    short columnNum,
    const std::vector<SHOWGRANTSTABLEResult>& intermediateRS) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLTablePrivilegesCustomizedResultSet", "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    std::string isGrantable = "NO";
    for (int i = 0; i < intermediateRSSize; i++) {
        // TABLE_CAT (catalog name)
        setOptionalValue(res, i, kSQLTablePrivileges_TABLE_CAT_COL_NUM,
                  intermediateRS[i].table_cat);

        // TABLE_SCHEM (schema name)
        setOptionalValue(res, i, kSQLTablePrivileges_TABLE_SCHEM_COL_NUM,
                  intermediateRS[i].table_schem);

        // TABLE_NAME
        setOptionalValue(res, i, kSQLTablePrivileges_TABLE_NAME_COL_NUM,
                  intermediateRS[i].table_name);

        // GRANTOR
        setOptionalValue(res, i, kSQLTablePrivileges_GRANTOR_COL_NUM,
                  intermediateRS[i].grantor);

        // GRANTEE
        setOptionalValue(res, i, kSQLTablePrivileges_GRANTEE_COL_NUM,
                  intermediateRS[i].grantee);

        // PRIVILEGE
        setOptionalValue(res, i, kSQLTablePrivileges_PRIVILEGE_COL_NUM,
                  intermediateRS[i].privilege);

        // IS_GRANTABLE
        isGrantable = (intermediateRS[i].admin_option_len != SQL_NULL_DATA &&
               intermediateRS[i].admin_option != 0) ? "YES" : "NO";
        PQsetvalue(res, i, kSQLTablePrivileges_IS_GRANTABLE_COL_NUM,
                  isGrantable.data(),
                  isGrantable.size());
    }

    return SQL_SUCCESS;
}

SQLRETURN libpqCreateSQLColumnPrivilegesCustomizedResultSet(
    RS_STMT_INFO *pStmt,
    short columnNum,
    const std::vector<SHOWGRANTSCOLUMNResult> &intermediateRS) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLColumnPrivilegesCustomizedResultSet", "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    std::string isGrantable = "NO";

    for (int i = 0; i < intermediateRSSize; i++) {
        // TABLE_CAT
        setOptionalValue(res, i, kSQLColumnPrivileges_TABLE_CAT_COL_NUM,
                  intermediateRS[i].table_cat);

        // TABLE_SCHEM
        setOptionalValue(res, i, kSQLColumnPrivileges_TABLE_SCHEM_COL_NUM,
                  intermediateRS[i].table_schem);

        // TABLE_NAME
        setOptionalValue(res, i, kSQLColumnPrivileges_TABLE_NAME_COL_NUM,
                  intermediateRS[i].table_name);

        // COLUMN_NAME
        setOptionalValue(res, i, kSQLColumnPrivileges_COLUMN_NAME_COL_NUM,
                  intermediateRS[i].column_name);

        // GRANTOR
        setOptionalValue(res, i, kSQLColumnPrivileges_GRANTOR_COL_NUM,
                  intermediateRS[i].grantor);

        // GRANTEE
        setOptionalValue(res, i, kSQLColumnPrivileges_GRANTEE_COL_NUM,
                  intermediateRS[i].grantee);

        // PRIVILEGE
        setOptionalValue(res, i, kSQLColumnPrivileges_PRIVILEGE_COL_NUM,
                  intermediateRS[i].privilege);

        // IS_GRANTABLE
        isGrantable = (intermediateRS[i].admin_option_len != SQL_NULL_DATA &&
               intermediateRS[i].admin_option != 0) ? "YES" : "NO";
        PQsetvalue(res, i, kSQLColumnPrivileges_IS_GRANTABLE_COL_NUM,
                  isGrantable.data(),
                  isGrantable.size());
    }

    return SQL_SUCCESS;
}

SQLRETURN libpqCreateSQLProceduresCustomizedResultSet(
    RS_STMT_INFO *pStmt,
    short columnNum,
    const std::vector<SHOWPROCEDURESFUNCTIONSResult> &intermediateRS) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLProceduresCustomizedResultSet", "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    std::string numStr = {0};

    for (int i = 0; i < intermediateRSSize; i++) {
        // PROCEDURE_CAT
        setOptionalValue(res, i, kSQLProcedures_PROCEDURE_CAT_COL_NUM,
                  intermediateRS[i].object_cat);

        // PROCEDURE_SCHEM
        setOptionalValue(res, i, kSQLProcedures_PROCEDURE_SCHEM_COL_NUM,
                  intermediateRS[i].object_schem);

        // PROCEDURE_NAME
        setOptionalValue(res, i, kSQLProcedures_PROCEDURE_NAME_COL_NUM,
                  intermediateRS[i].object_name);

        // NUM_INPUT_PARAMS (reserved for future use)
        PQsetvalue(res, i, kSQLProcedures_NUM_INPUT_PARAMS_COL_NUM, NULL, NULL_LEN);

        // NUM_OUTPUT_PARAMS (reserved for future use)
        PQsetvalue(res, i, kSQLProcedures_NUM_OUTPUT_PARAMS_COL_NUM, NULL, NULL_LEN);

        // NUM_RESULT_SETS (reserved for future use)
        PQsetvalue(res, i, kSQLProcedures_NUM_RESULT_SETS_COL_NUM, NULL, NULL_LEN);

        // REMARKS - Always empty string since Redshift doesn't support
        // comment on procedure or function
        PQsetvalue(res, i, kSQLProcedures_REMARKS_COL_NUM, "", 1);

        // PROCEDURE_TYPE
        numStr = std::to_string(intermediateRS[i].object_type);
        PQsetvalue(res, i, kSQLProcedures_PROCEDURE_TYPE_COL_NUM, numStr.data(),
                  numStr.size());
    }

    return SQL_SUCCESS;
}


// Helper function to create result set for SQLProcedureColumns
SQLRETURN libpqCreateSQLProcedureColumnsCustomizedResultSet(
    RS_STMT_INFO *pStmt, short columnNum,
    const std::vector<SHOWCOLUMNSResult> &intermediateRS) {

    // Result handler validation
    if (pStmt == NULL || pStmt->pResultHead == NULL || pStmt->pResultHead->pgResult == NULL) {
        RS_LOG_ERROR("libpqCreateSQLProcedureColumnsCustomizedResultSet",
            "Invalid statement handler or Result head");
        return SQL_INVALID_HANDLE;
    }

    const int intermediateRSSize = intermediateRS.size();
    PGresult *res = pStmt->pResultHead->pgResult;

    // Set the total column number
    PQsetNumAttributes(res, columnNum);

    // Update the cursor state
    pStmt->iStatus = RS_EXECUTE_STMT;

    // Set the total row number
    pStmt->pResultHead->iNumberOfRowsInMem = intermediateRSSize;

    // Reset the current row number for fetching result
    pStmt->pResultHead->iCurRow = -1;

    // Return early if intermediate result set is empty
    if (intermediateRSSize == 0) {
        return SQL_SUCCESS;
    }

    SQLINTEGER ODBCVer = pStmt->phdbc->phenv->pEnvAttr->iOdbcVersion;
    RS_LOG_DEBUG("RSLIBPQ", "ODBC spec version: %d", ODBCVer);

    int useUnicode = RS_STMT_USE_UNICODE(pStmt);
    int boolAsChar = RS_STMT_BOOLS_AS_CHAR(pStmt);

    int columnSize = 0, bufferLen = 0, charOctetLen = 0;
    short sqlType = 0, sqlDataType = 0, sqlDateSub = 0, precisions = 0,
          decimalDigit = 0, num_pre_radix = 0;

    std::string numStr = {0};

    bool dateTimeCustomizePrecision = false;

    for (int i = 0; i < intermediateRSSize; i++) {
        // Reset the variable
        columnSize = 0;
        bufferLen = 0;
        charOctetLen = 0;
        sqlType = 0;
        sqlDataType = 0;
        sqlDateSub = 0;
        precisions = 0;
        decimalDigit = 0;
        num_pre_radix = 0;
        dateTimeCustomizePrecision = false;
        std::string rsType;
        std::string dataType = intermediateRS[i].data_type.value_or("");

        ProcessedTypeInfo processedType = RsMetadataAPIHelper::processDataTypeInfo(
            dataType,
            ODBCVer,
            useUnicode,
            boolAsChar
        );

        if (processedType.typeInfoResult.found) {
            sqlType = processedType.typeInfoResult.typeInfo.sqlType;
            sqlDataType = processedType.typeInfoResult.typeInfo.sqlDataType;
            sqlDateSub = processedType.typeInfoResult.typeInfo.sqlDateSub;
            rsType = processedType.typeInfoResult.typeInfo.typeName;
        } else {
            rsType = processedType.cleanedTypeName;
        }

        if (processedType.dateTimeInfo.hasCustomPrecision) {
            precisions = processedType.dateTimeInfo.precision;
            dateTimeCustomizePrecision = true;
        }

        columnSize = RsMetadataAPIHelper::getColumnSize(
            rsType, intermediateRS[i].character_maximum_length,
            intermediateRS[i].numeric_precision);

        bufferLen = RsMetadataAPIHelper::getBufferLen(
            rsType, intermediateRS[i].character_maximum_length,
            intermediateRS[i].numeric_precision);

        decimalDigit = RsMetadataAPIHelper::getDecimalDigit(
            rsType, intermediateRS[i].numeric_scale, precisions,
            dateTimeCustomizePrecision);

        num_pre_radix = RsMetadataAPIHelper::getNumPrecRadix(rsType);

        charOctetLen = RsMetadataAPIHelper::getCharOctetLen(
            rsType, intermediateRS[i].character_maximum_length);

        // Catalog name
        setOptionalValue(res, i, kSQLProcedureColumns_PROCEDURE_CAT_COL_NUM,
                   intermediateRS[i].database_name);

        // Schema name
        setOptionalValue(res, i, kSQLProcedureColumns_PROCEDURE_SCHEM_COL_NUM,
                   intermediateRS[i].schema_name);

        // Procedure name
        setOptionalValue(res, i, kSQLProcedureColumns_PROCEDURE_NAME_COL_NUM,
                   intermediateRS[i].procedure_function_name);

        // Column name
        setOptionalValue(res, i, kSQLProcedureColumns_COLUMN_NAME_COL_NUM,
                   intermediateRS[i].column_name);

        // Column type
        numStr = std::to_string(
            RsMetadataAPIHelper::getProcedureFunctionColumnType(intermediateRS[i].parameter_type.value_or(""))
        );
        PQsetvalue(res, i, kSQLProcedureColumns_COLUMN_TYPE_COL_NUM, numStr.data(),
                   numStr.size());

        // SQL type (concise data type)
        numStr = std::to_string(sqlType);
        PQsetvalue(res, i, kSQLProcedureColumns_DATA_TYPE_COL_NUM, numStr.data(),
                   numStr.size());

        // Redshift type name
        PQsetvalue(res, i, kSQLProcedureColumns_TYPE_NAME_COL_NUM, (char *)rsType.c_str(),
                   rsType.size());

        // Column size
        if (columnSize == kNotApplicable) {
            PQsetvalue(res, i, kSQLProcedureColumns_COLUMN_SIZE_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(columnSize);
            PQsetvalue(res, i, kSQLProcedureColumns_COLUMN_SIZE_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Length
        if (bufferLen == kNotApplicable) {
            PQsetvalue(res, i, kSQLProcedureColumns_BUFFER_LENGTH_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(bufferLen);
            PQsetvalue(res, i, kSQLProcedureColumns_BUFFER_LENGTH_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Decimal digit
        if (decimalDigit == kNotApplicable) {
            // Return NULL where Scale is not applicable
            PQsetvalue(res, i, kSQLProcedureColumns_DECIMAL_DIGITS_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(decimalDigit);
            PQsetvalue(res, i, kSQLProcedureColumns_DECIMAL_DIGITS_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Radix
        if (num_pre_radix == kNotApplicable) {
            // Return NULL where RADIX is not applicable
            PQsetvalue(res, i, kSQLProcedureColumns_NUM_PREC_RADIX_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(num_pre_radix);
            PQsetvalue(res, i, kSQLProcedureColumns_NUM_PREC_RADIX_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Nullable return unknown based on old hardcoded query
        numStr = std::to_string(SQL_NULLABLE_UNKNOWN);
        PQsetvalue(res, i, kSQLProcedureColumns_NULLABLE_COL_NUM, numStr.data(),
                   numStr.size());

        // Remarks
        PQsetvalue(res, i, kSQLProcedureColumns_REMARKS_COL_NUM, (char *)"",0);

        // Column default
        PQsetvalue(res, i, kSQLProcedureColumns_COLUMN_DEF_COL_NUM, NULL, NULL_LEN);

        // SQL Data type (non-concise data type)
        numStr = std::to_string(sqlDataType);
        PQsetvalue(res, i, kSQLProcedureColumns_SQL_DATA_TYPE_COL_NUM, numStr.data(),
                   numStr.size());

        // SQL Date data type subtype code
        if (sqlDateSub == kNotApplicable) {
            PQsetvalue(res, i, kSQLProcedureColumns_SQL_DATETIME_SUB_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(sqlDateSub);
            PQsetvalue(res, i, kSQLProcedureColumns_SQL_DATETIME_SUB_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // char octet length
        if (charOctetLen == kNotApplicable) {
            PQsetvalue(res, i, kSQLProcedureColumns_CHAR_OCTET_LENGTH_COL_NUM, NULL, NULL_LEN);
        } else {
            numStr = std::to_string(charOctetLen);
            PQsetvalue(res, i, kSQLProcedureColumns_CHAR_OCTET_LENGTH_COL_NUM, numStr.data(),
                       numStr.size());
        }

        // Ordinal position
        numStr = std::to_string(intermediateRS[i].ordinal_position);
        PQsetvalue(res, i, kSQLProcedureColumns_ORDINAL_POSITION_COL_NUM, numStr.data(),
                   numStr.size());

        // Is nullable return empty string based on old hardcoded query
        PQsetvalue(res, i, kSQLProcedureColumns_IS_NULLABLE_COL_NUM, (char *)"",0);
    }

    return SQL_SUCCESS;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------
// Extended Query Protocol portal management for batched DECLARE/FETCH.
// Uses protocol-level portals (Parse/Bind/Execute) instead of SQL-level
// DECLARE CURSOR statements. Only used for user SELECT queries when
// UseDeclareFetch=1 and the result set needs batching.
//

/**
 * @brief Skip a single-quoted SQL string literal.
 *
 * Supports SQL-standard doubled quotes and, for E'...' escape strings,
 * backslash-escaped characters. An unterminated literal consumes the
 * remainder of the command so its contents cannot be misread as SQL tokens.
 *
 * @example skipSingleQuotedString("'hello' world", 0) -> " world"
 * @example skipSingleQuotedString("'it''s fine' x", 0) -> " x"
 * @example skipSingleQuotedString("'esc\\'d' x", 1) -> " x"
 *
 * @param s              Pointer to the opening single quote
 * @param isEscapeString Whether backslash escapes apply inside this literal
 * @return Position immediately after the literal, or the command terminator
 */
static const char *skipSingleQuotedString(const char *s, int isEscapeString)
{
    s++;
    while (*s)
    {
        if (*s == '\\') {
            if (isEscapeString && s[1]) {
                s += 2;
                continue;
            }
        } else if (*s == '\'') {
            if (s[1] == '\'') {
                s += 2;
                continue;
            }
            return s + 1;
        }
        s++;
    }
    return s;
}

/**
 * @brief Skip a double-quoted SQL identifier.
 *
 * @example skipDoubleQuotedIdentifier("\"col\" FROM t") -> " FROM t"
 * @example skipDoubleQuotedIdentifier("\"has\"\"quote\" x") -> " x"
 *
 * @param s Pointer to the opening double quote
 * @return Position immediately after the identifier, or the command terminator
 */
static const char *skipDoubleQuotedIdentifier(const char *s)
{
    s++;
    while (*s)
    {
        if (*s == '"') {
            if (s[1] == '"') {
                s += 2;
                continue;
            }
            return s + 1;
        }
        s++;
    }
    return s;
}

/**
 * @brief Check whether c is valid in a PostgreSQL dollar-quote tag.
 *
 * PostgreSQL supports dollar-quoted string literals: $$body$$ or $tag$body$tag$.
 * The tag (between the two $ delimiters) may contain letters, digits, and
 * underscores, but must not start with a digit. This function validates a
 * single character within such a tag.
 *
 * @param c  Character to test
 * @return Non-zero if c is valid in a dollar-quote tag, 0 otherwise
 */
static int isDollarQuoteTagChar(char c)
{
    return (c == '_' || (c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'));
}

/**
 * @brief Skip a PostgreSQL dollar-quoted string literal, if present.
 *
 * Recognizes both $$...$$ and $tag$...$tag$. A nonmatching dollar sign is
 * left for the caller to inspect normally.
 *
 * @example skipDollarQuotedString("$$body$$ rest") -> " rest"
 * @example skipDollarQuotedString("$fn$body$fn$ rest") -> " rest"
 * @example skipDollarQuotedString("$1 not a tag") -> "$1 not a tag" (unchanged)
 *
 * @param s Pointer to a possible opening dollar delimiter
 * @return Position after the literal, or s when no opening delimiter exists
 */
static const char *skipDollarQuotedString(const char *s)
{
    const char *tagEnd;
    const char *content;
    size_t delimiterLength;

    if (*s != '$') {
        return s;
    }

    tagEnd = s + 1;
    if (*tagEnd != '$') {
        if (!((*tagEnd == '_') || (*tagEnd >= 'a' && *tagEnd <= 'z') ||
              (*tagEnd >= 'A' && *tagEnd <= 'Z'))) {
            return s;
        }
        while (isDollarQuoteTagChar(*tagEnd)) {
            tagEnd++;
        }
        if (*tagEnd != '$') {
            return s;
        }
    }

    delimiterLength = (size_t)(tagEnd - s + 1);
    content = tagEnd + 1;
    while (*content)
    {
        if (*content == '$' && strncmp(content, s, delimiterLength) == 0) {
            return content + delimiterLength;
        }
        content++;
    }
    return content;
}

/**
 * @brief Skip a complete SQL comment or quoted literal at the scan position.
 *
 * Recognizes line and block comments, standard and escape single-quoted
 * strings, double-quoted identifiers, and PostgreSQL dollar-quoted strings.
 * The callers can therefore safely inspect only positions returned unchanged.
 *
 * @example skipQuotedOrCommented("-- comment\nSELECT", ...) -> "SELECT"
 * @example skipQuotedOrCommented("'str' x", ...) -> " x"
 * @example skipQuotedOrCommented("x ...", ...) -> "x ..." (unchanged, not a literal)
 *
 * @param s     Current scan position
 * @param pInSingleQuote Legacy single-quote state retained for scanner call sites
 * @param pInDoubleQuote Legacy double-quote state retained for scanner call sites
 * @return Updated scan position, or s when no comment or literal starts here
 */
static const char *skipQuotedOrCommented(const char *s, int *pInSingleQuote, int *pInDoubleQuote)
{
    if (!*pInSingleQuote && !*pInDoubleQuote)
    {
        if (s[0] == '-' && s[1] == '-')
        {
            s += 2;
            while (*s && *s != '\n') {
                s++;
            }
            if (*s) {
                s++;
            }
            return s;
        }
        if (s[0] == '/' && s[1] == '*')
        {
            s += 2;
            while (*s && !(s[0] == '*' && s[1] == '/')) {
                s++;
            }
            if (*s) {
                s += 2;
            }
            return s;
        }
        if ((*s == 'E' || *s == 'e') && s[1] == '\'') {
            return skipSingleQuotedString(s + 1, 1);
        }
        {
            const char *next = skipDollarQuotedString(s);
            if (next != s) {
                return next;
            }
        }
    }
    if (*s == '\'' && !*pInDoubleQuote) {
        return skipSingleQuotedString(s, 0);
    }
    if (*s == '"' && !*pInSingleQuote) {
        return skipDoubleQuotedIdentifier(s);
    }
    return s;
}

/**
 * @brief Check if a character is SQL whitespace.
 */
static int isSqlWhitespace(char c)
{
    return (c == ' ' || c == '\t' || c == '\n' || c == '\r');
}

/**
 * @brief Check if position s is at a word boundary on the left side.
 *
 * Returns true if s is at the start of the string (s == start), or the
 * character immediately before s is whitespace or a grouping delimiter.
 */
static int isWordBoundaryLeft(const char *s, const char *start)
{
    if (s == start) {
        return 1;
    }
    char prev = s[-1];
    return (prev == ' ' || prev == '\t' || prev == '\n' || prev == '\r'
            || prev == ')' || prev == '(');
}

/**
 * @brief Check if a WITH query contains a data-modifying CTE or a top-level INTO.
 *
 * Scans for UPDATE/DELETE/INSERT at any paren depth (data-modifying CTEs place
 * the DML keyword inside their own parens), and for INTO at top level only.
 *
 * @example hasDataModifyingCTEOrInto("WITH x AS (DELETE FROM t ...) SELECT ...") -> 1
 * @example hasDataModifyingCTEOrInto("WITH x AS (SELECT 1) SELECT * INTO y ...") -> 1
 * @example hasDataModifyingCTEOrInto("WITH x AS (SELECT 1) SELECT * FROM x") -> 0
 *
 * @param queryStart  Pointer to the start of the WITH query (after leading whitespace)
 * @return 1 if ineligible (DML CTE or INTO found), 0 if eligible
 */
static int hasDataModifyingCTEOrInto(const char *queryStart)
{
    const char *s = queryStart;
    int inSingleQuote = 0, inDoubleQuote = 0;
    int parenDepth = 0;

    while (*s)
    {
        const char *next = skipQuotedOrCommented(s, &inSingleQuote, &inDoubleQuote);
        if (next != s) {
            s = next;
            continue;
        }
        if (inSingleQuote || inDoubleQuote) {
            s++;
            continue;
        }

        if (*s == '(') {
            parenDepth++;
            s++;
            continue;
        }
        if (*s == ')') {
            parenDepth--;
            s++;
            continue;
        }

        // Data-modifying CTE: UPDATE/DELETE/INSERT at any depth
        if ((*s == 'u' || *s == 'U') && _strnicmp(s, "update", 6) == 0
            && isWordBoundaryLeft(s, queryStart)
            && isSqlWhitespace(s[6]))
        {
            return 1;
        }
        if ((*s == 'd' || *s == 'D') && _strnicmp(s, "delete", 6) == 0
            && isWordBoundaryLeft(s, queryStart)
            && isSqlWhitespace(s[6]))
        {
            return 1;
        }
        if ((*s == 'i' || *s == 'I') && _strnicmp(s, "insert", 6) == 0
            && isWordBoundaryLeft(s, queryStart)
            && isSqlWhitespace(s[6]))
        {
            return 1;
        }

        if (parenDepth > 0) {
            s++;
            continue;
        }

        // Top-level INTO
        if ((*s == 'i' || *s == 'I')
            && _strnicmp(s, "into", 4) == 0
            && isWordBoundaryLeft(s, queryStart)
            && isSqlWhitespace(s[4]))
        {
            return 1;
        }
        s++;
    }
    return 0;
}

/**
 * @brief Check if a SELECT query contains a top-level INTO keyword before FROM.
 *
 * Detects both "SELECT INTO tab ..." and "SELECT a, b INTO tab FROM ..."
 * while ignoring INTO inside subqueries, quotes, or comments.
 *
 * @example hasSelectInto(" INTO newtab FROM t") -> 1
 * @example hasSelectInto(" a, b INTO tmp FROM t") -> 1
 * @example hasSelectInto(" * FROM into_table") -> 0 (INTO is after FROM)
 * @example hasSelectInto(" (SELECT 1) FROM t") -> 0 (no INTO)
 *
 * @param selectStart  Pointer to the first character after "SELECT"
 * @return 1 if SELECT INTO detected, 0 otherwise
 */
static int hasSelectInto(const char *selectStart)
{
    const char *s = selectStart;
    int inSingleQuote = 0, inDoubleQuote = 0;
    int parenDepth = 0;

    while (*s)
    {
        const char *next = skipQuotedOrCommented(s, &inSingleQuote, &inDoubleQuote);
        if (next != s) {
            s = next;
            continue;
        }
        if (inSingleQuote || inDoubleQuote) {
            s++;
            continue;
        }

        if (*s == '(') {
            parenDepth++;
            s++;
            continue;
        }
        if (*s == ')') {
            parenDepth--;
            s++;
            continue;
        }

        // Stop scanning at top-level FROM (depth 0)
        if (parenDepth == 0
            && (*s == 'f' || *s == 'F')
            && _strnicmp(s, "from", 4) == 0
            && (s == selectStart || isSqlWhitespace(s[-1]))
            && (s[4] == ' ' || s[4] == '\t' || s[4] == '\n' || s[4] == '\r' || s[4] == '\0'))
        {
            break;
        }

        // Check for INTO keyword at top level (word boundary on both sides)
        if (parenDepth == 0
            && (*s == 'i' || *s == 'I')
            && _strnicmp(s, "into", 4) == 0
            && (s == selectStart || s[-1] == ' ' || s[-1] == '\t' || s[-1] == '\n' || s[-1] == '\r' || s[-1] == ',' || s[-1] == '/')
            && (isSqlWhitespace(s[4]) || s[4] == '"'))
        {
            return 1;
        }
        s++;
    }
    return 0;
}

/**
 * @brief Check if a query contains only a single SQL statement.
 *
 * Scans for unquoted semicolons with meaningful content after them.
 * A trailing semicolon followed only by whitespace or comments is allowed.
 *
 * @example isSingleStatement("SELECT 1") -> 1
 * @example isSingleStatement("SELECT 1;") -> 1 (trailing semicolon OK)
 * @example isSingleStatement("SELECT 1; SELECT 2") -> 0
 * @example isSingleStatement("SELECT 'a;b'") -> 1 (semicolon inside quotes)
 *
 * @param pszCmd  Query string to check
 * @return 1 if single statement, 0 if multi-statement
 */
static int isSingleStatement(const char *pszCmd)
{
    const char *pos = pszCmd;
    int inSingleQuote = 0, inDoubleQuote = 0;

    while (*pos) {
        const char *next = skipQuotedOrCommented(pos, &inSingleQuote, &inDoubleQuote);
        if (next != pos) {
            pos = next;
            continue;
        }
        if (*pos == ';' && !inSingleQuote && !inDoubleQuote) {
            // Check if there's anything meaningful after the semicolon
            const char *after = pos + 1;
            while (*after) {
                while (*after == ' ' || *after == '\t' || *after == '\n' || *after == '\r') {
                    after++;
                }
                if (*after == '-' && after[1] == '-') {
                    after += 2;
                    while (*after && *after != '\n') {
                        after++;
                    }
                    if (*after) {
                        after++;
                    }
                    continue;
                }
                if (*after == '/' && after[1] == '*') {
                    after += 2;
                    while (*after && !(after[0] == '*' && after[1] == '/')) {
                        after++;
                    }
                    if (*after) {
                        after += 2;
                    }
                    continue;
                }
                break;  // Found non-whitespace, non-comment content
            }
            if (*after != '\0') {
                return 0;  // Multi-statement
            }
            break;  // Trailing semicolon (possibly with comments) is OK
        }
        pos++;
    }
    return 1;
}

/**
 * @brief Skip leading whitespace, comments and opening parentheses.
 *
 * Lets "/ * hint * / SELECT ...", "-- note\nSELECT ..." and
 * "(SELECT ...) UNION (SELECT ...)" be recognised as SELECT queries.
 *
 * @param s Start of the SQL text
 * @return First character that is not whitespace, a comment or '('
 */
static const char *skipLeadingSqlNoise(const char *s)
{
    int inSingleQuote = 0;
    int inDoubleQuote = 0;

    for (;;) {
        while (isSqlWhitespace(*s) || *s == '(') {
            s++;
        }
        if ((s[0] == '-' && s[1] == '-') || (s[0] == '/' && s[1] == '*')) {
            s = skipQuotedOrCommented(s, &inSingleQuote, &inDoubleQuote);
            continue;
        }
        return s;
    }
}

/**
 * @brief Determine if a query is eligible for portal-based batched fetch.
 *
 * Eligible queries must:
 * - Start with SELECT or WITH (case-insensitive), after any leading
 *   whitespace, comments and opening parentheses
 * - Not contain an unquoted INTO keyword before FROM (SELECT INTO exclusion)
 * - Not be a multi-statement query (no unquoted semicolons with trailing SQL)
 *
 * NOT eligible: DML, DDL, SHOW, SET, SELECT INTO, multi-statement batches and
 * empty input. These return no rows (or cannot be one extended-protocol
 * statement), so batching them gains nothing.
 *
 * @param pszCmd  SQL query string to evaluate (NULL-safe)
 * @return 1 if eligible for portal fetch, 0 if not (falls back to Simple Query)
 */
int isQueryEligibleForPortalFetch(const char *pszCmd)
{
    const char *cmd;

    if (!pszCmd || !*pszCmd) {
        RS_LOG_DEBUG("PORTAL", "Query not eligible: NULL or empty command");
        return 0;
    }

    // Skip leading whitespace, comments and opening parentheses
    cmd = skipLeadingSqlNoise(pszCmd);

    // Must start with SELECT or WITH (CTE) — case-insensitive. SELECT may be
    // followed by anything that cannot continue an identifier ("select*from t").
    int isSelect = (_strnicmp(cmd, "select", 6) == 0
        && cmd[6] != '\0' && !isalnum((unsigned char)cmd[6]) && cmd[6] != '_' && cmd[6] != '$');
    int isWithCTE = (_strnicmp(cmd, "with", 4) == 0
        && isSqlWhitespace(cmd[4]));

    if (!isSelect && !isWithCTE) {
        RS_LOG_DEBUG("PORTAL", "Query not eligible: does not start with SELECT or WITH");
        return 0;
    }

    if (isWithCTE) {
        if (hasDataModifyingCTEOrInto(cmd)) {
            RS_LOG_DEBUG("PORTAL", "Query not eligible: WITH clause contains data-modifying CTE or INTO");
            return 0;
        }
        if (!isSingleStatement(pszCmd)) {
            RS_LOG_DEBUG("PORTAL", "Query not eligible: WITH query is multi-statement");
            return 0;
        }
        return 1;
    }

    // Route SELECT INTO to the fast, one-round-trip Simple Query path on
    // purpose: SELECT INTO creates a table and returns no rows, so batching
    // gives it nothing. The portal path costs an extra round trip (PQprepare
    // is a separate synchronous call before Bind/Describe/Execute are
    // pipelined) for zero benefit on a statement that can't be batched anyway.
    if (isSelect) {
        if (hasSelectInto(cmd + 6)) {
            RS_LOG_DEBUG("PORTAL", "Query not eligible: SELECT INTO detected");
            return 0;
        }
    }

    if (!isSingleStatement(pszCmd)) {
        RS_LOG_DEBUG("PORTAL", "Query not eligible: multi-statement query");
        return 0;
    }
    return 1;
}

/**
 * @brief Why one execution may not use the portal (batched fetch) path.
 *
 * The only place that decides which executions use the portal. Prepared and
 * direct executions are both eligible, with or without bound parameters, as
 * long as the call produces exactly one forward-only result:
 *  - array binding runs the statement once per parameter set, producing one
 *    result per set, which a single portal cannot represent;
 *  - multi-row INSERT rewriting is never a SELECT;
 *  - function/procedure calls keep OUT parameter and refcursor handling on
 *    the Simple Query path;
 *  - catalog queries post-process their whole result.
 * Pure function so the rules can be unit tested without a connection. The
 * reason goes to the driver log.
 *
 * @param iUseDeclareFetch  Connection UseDeclareFetch setting
 * @param iFunctionCall     Statement is a CALL / {call} escape
 * @param iCatalogQuery     Statement is a metadata (catalog) query
 * @param iMultiInsert      INSERT rewritten to multi-row INSERT (> 0)
 * @param iArrayBinding     More than one parameter set is bound
 * @param iCursorType       SQL_ATTR_CURSOR_TYPE of the statement
 * @param iSingleQuery      1 when the SQL text is one SELECT or WITH query
 *                          (isQueryEligibleForPortalFetch; for SQLExecute,
 *                          decided at SQLPrepare)
 * @return NULL when the portal path may be used, otherwise a short reason.
 *         Every exclusion returns its reason before the final return, so
 *         NULL is reached only when no exclusion applies.
 */
const char *portalFetchIneligibleReason(int iUseDeclareFetch, int iFunctionCall,
                                        int iCatalogQuery, int iMultiInsert,
                                        int iArrayBinding, int iCursorType,
                                        int iSingleQuery)
{
    if (!iUseDeclareFetch)
    {
        return "UseDeclareFetch is off";
    }
    if (iFunctionCall)
    {
        return "procedure or function call";
    }
    if (iCatalogQuery)
    {
        return "catalog query";
    }
    if (iMultiInsert)
    {
        return "multi-row INSERT";
    }
    if (iArrayBinding)
    {
        return "more than one parameter set is bound (array binding)";
    }
    if (iCursorType != SQL_CURSOR_FORWARD_ONLY)
    {
        return "cursor is not forward-only";
    }
    if (!iSingleQuery)
    {
        return "statement is not a single SELECT or WITH query";
    }
    return NULL;
}

/* --- Portal management helpers --- */

static void makePortalName(char *buf, size_t bufSize, RS_STMT_INFO *pStmt)
{
    snprintf(buf, bufSize, "_rs_portal_%p", (void*)pStmt);
}

/**
 * @brief Build the server statement name the portal path binds or creates.
 *
 * A prepared execution binds the application's statement, named when it was
 * prepared (szServerStmtName). That name can be up to MAX_IDEN_LEN - 1 characters,
 * so a name that does not fit is rejected instead of being cut short, which
 * would make Bind refer to a statement that does not exist. A direct
 * execution creates its own statement named after the statement handle.
 *
 * @param buf               Output buffer
 * @param bufSize           Size of buf in bytes
 * @param pszPreparedName   Server name of the prepared statement, or NULL for a
 *                          direct execution
 * @param pStmt             Statement handle, used to name a driver-owned statement
 * @return 1 when the name fits in buf, otherwise 0 (buf is left empty)
 */
int makePortalStatementName(char *buf, size_t bufSize,
                            const char *pszPreparedName, const void *pStmt)
{
    int len;

    if (!buf || bufSize == 0)
    {
        return 0;
    }

    if (pszPreparedName)
    {
        len = snprintf(buf, bufSize, "%s", pszPreparedName);
    }
    else
    {
        len = snprintf(buf, bufSize, "_rs_stmt_%p", pStmt);
    }

    if (len < 0 || (size_t)len >= bufSize)
    {
        buf[0] = '\0';
        return 0;
    }
    return 1;
}

/**
 * @brief Add the server or libpq error of a failed portal step to the
 *        statement, and log it with the step, which the error text does not
 *        name when the server sent it.
 *
 * @param pStmt    Statement whose portal step failed
 * @param pConn    Its connection
 * @param fallback Step that failed; also the error text when libpq has none
 */
static void addPortalError(RS_STMT_INFO *pStmt, RS_CONN_INFO *pConn, const char *fallback)
{
    char *pError = libpqErrorMsg(pConn);
    int iHasError = pError && *pError;
    RS_LOG_ERROR("PORTAL", "%s: portal=_rs_portal_%p error=%s",
                 fallback, (void *)pStmt, iHasError ? pError : "");
    addError(&pStmt->pErrorList, "HY000",
             iHasError ? pError : (char*)fallback, 0, pConn);
}

/**
 * @brief Common bailout for portal re-fetch failures.
 *
 * Marks the portal as no longer suspended, closes it (committing if needed),
 * and returns the error sentinel. Called from each error path in
 * libpqPortalFetchNextBatch to avoid repeating the same three lines.
 *
 * @param pStmt  Statement handle with the failing portal
 * @return Always returns -1 (error sentinel for libpqPortalFetchNextBatch)
 */
static long portalFetchFail(RS_STMT_INFO *pStmt)
{
    pStmt->iPortalSuspended = 0;
    libpqPortalClose(pStmt, TRUE);
    return -1;
}

/**
 * @brief Report a cursor that another thread closed while this fetch waited.
 *
 * SQLCancel, or the application's COMMIT or ROLLBACK, can close the cursor
 * between two batches. Returning 0 would read as the end of the result, so
 * the reason is reported the same way SQLFetch reports it for a cursor that
 * was already closed: HY008 for a cancel, 24000 for an ended transaction.
 * A cursor closed for no such reason has simply no more rows.
 *
 * @param pStmt Statement whose cursor is closed
 * @return -1 with the error on the statement, or 0
 */
static long portalClosedDuringFetch(RS_STMT_INFO *pStmt)
{
    if (pStmt->iPortalCancelRequested) {
        pStmt->iPortalCancelRequested = 0;
        addError(&pStmt->pErrorList, "HY008", "Operation canceled", 0, NULL);
        return -1;
    }
    if (pStmt->iPortalEndedByTransaction) {
        pStmt->iPortalEndedByTransaction = 0;
        addError(&pStmt->pErrorList, "24000",
                 "Invalid cursor state: the transaction that held this UseDeclareFetch cursor ended", 0, NULL);
        return -1;
    }
    return 0;
}

/**
 * @brief Drain and discard all pending results from the connection.
 *
 * Repeatedly calls PQgetResult() until it returns NULL, clearing each
 * result. Used after sending a Close/Execute message (and its implicit
 * trailing NULL terminator) to leave the connection in IDLE state.
 *
 * @param pgConn Connection to drain
 */
static void drainPortalResults(PGconn *pgConn)
{
    PGresult *pgResult;

    while ((pgResult = PQgetResult(pgConn)) != NULL) {
        PQclear(pgResult);
    }
}

/**
 * @brief Execute a SELECT query using Extended Query Protocol with a named portal.
 *
 * Flow: BEGIN (if autocommit) -> Parse -> Bind + Describe + Execute(fetchSize) -> Sync
 * If result is PGRES_PORTAL_SUSPENDED, more rows are available via
 * libpqPortalFetchNextBatch().
 *
 * Redshift requires an explicit transaction for portals to survive between
 * Execute calls. We issue BEGIN if not already in a transaction.
 *
 * Only called when UseDeclareFetch=1 and query passes eligibility check.
 *
 * Two statement sources:
 *  - Direct execution (pszCmd != NULL): Parse creates a driver-owned statement
 *    "_rs_stmt_%p", which is closed together with the portal.
 *  - Prepared execution (pszCmd == NULL): Bind uses the application's
 *    statement created by SQLPrepare (pStmt->szServerStmtName). Parse is skipped
 *    and the statement is never closed here, so later SQLExecute calls on the
 *    same handle keep working.
 *
 * @param pStmt         Statement info handle
 * @param pszCmd        SQL query string, or NULL to bind the prepared statement
 * @param nParams       Number of bound parameter values
 * @param paramTypes    Parameter type OIDs for Parse (direct execution only); may be NULL
 * @param paramValues   Text parameter values; a NULL entry sends SQL NULL
 * @param paramFormats  Parameter format codes
 * @param iLockRequired Whether to acquire the connection semaphore
 * @return SQL_SUCCESS or SQL_ERROR
 */
SQLRETURN libpqExecuteWithPortal(RS_STMT_INFO *pStmt, char *pszCmd,
                                 int nParams, const Oid *paramTypes,
                                 const char *const *paramValues,
                                 const int *paramFormats, int iLockRequired)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_CONN_INFO *pConn = pStmt->phdbc;
    PGconn *pgConn = pConn->pgConn;
    PGresult *pgResult = NULL;
    ExecStatusType pqRc;
    int fetchSize;
    char portalName[RS_PORTAL_NAME_BUF_SIZE];
    char stmtName[RS_STMT_NAME_BUF_SIZE];
    int sendStatus;
    int needsBegin = 0;
    int ownsStmt = (pszCmd != NULL);
    // TRUE once a server-side portal may exist and must be closed on error.
    int portalMayExist = 0;
    // TRUE once the driver-owned statement exists and must be closed on error.
    int ownedStmtCreated = 0;

    fetchSize = pConn->pConnectProps->iFetchSize;
    if (fetchSize <= 0) {
        fetchSize = RS_DEFAULT_FETCH_SIZE;
    }

    // Generate unique portal/statement names derived from statement handle address.
    // Uniqueness is guaranteed because no two active statement handles share the
    // same memory address, and only one portal is active per statement at a time
    // (single-threaded-per-pStmt contract enforced by hSemMultiStmt).
    makePortalName(portalName, sizeof(portalName), pStmt);
    if (!makePortalStatementName(stmtName, sizeof(stmtName),
                                 ownsStmt ? NULL : pStmt->szServerStmtName, pStmt)) {
        // Cannot happen through the ODBC API today: szServerStmtName and stmtName are
        // both MAX_IDEN_LEN. Kept so a future size change fails instead of
        // binding a shortened name. Nothing has been sent and the lock is not
        // taken yet, so return directly.
        addError(&pStmt->pErrorList, "HY000",
                 "Prepared statement name is too long for portal execution", 0, NULL);
        return SQL_ERROR;
    }

    RS_LOG_DEBUG("PORTAL", "Executing with portal: stmt=%s portal=%s fetchSize=%d params=%d prepared=%d",
                 stmtName, portalName, fetchSize, nParams, !ownsStmt);

    // NOTE: closing other portals on this connection is handled by the
    // caller (libpqExecuteDirectOrPreparedOnThread, prepareOtherPortalsForExecution)
    // while it holds hSemMultiStmt.  We must NOT do it here because our
    // only caller passes iLockRequired=FALSE (lock already held), and
    // libpqPortalClose(TRUE) would deadlock trying to re-acquire it.

    if (iLockRequired) {
        rsLockSem(pConn->hSemMultiStmt);
        pgWaitForCscThreadToFinish(pgConn, FALSE);
    }

    // Skip any pending streaming cursor results
    skipAllResultsOfStreamingRowsUsingConnection(pConn);

    // Step 1: BEGIN if not already in a transaction.
    // Redshift requires explicit transactions for portals to survive between Executes.
    // Always BEGIN when idle — even under autocommit OFF the connection may be idle
    // (e.g., right after connect or after user commits). Without BEGIN, Sync destroys
    // the named portal. Only auto-COMMIT on close when autocommit is ON.
    if (libpqIsTransactionIdle(pConn)) {
        pgResult = PQexec(pgConn, "BEGIN");
        if (PQresultStatus(pgResult) != PGRES_COMMAND_OK) {
            addPortalError(pStmt, pConn, "BEGIN failed for portal");
            PQclear(pgResult);
            rc = SQL_ERROR;
            goto error;
        }
        PQclear(pgResult);
        pgResult = NULL;
        needsBegin = 1;
    }

    // Step 2: Parse - create a named prepared statement (synchronous).
    // Skipped for SQLExecute: SQLPrepare already created szServerStmtName.
    if (ownsStmt) {
        pgResult = PQprepare(pgConn, stmtName, pszCmd, nParams, paramTypes);
        if (PQresultStatus(pgResult) != PGRES_COMMAND_OK) {
            addPortalError(pStmt, pConn, "Parse failed for portal execution");
            PQclear(pgResult);
            rc = SQL_ERROR;
            goto error;
        }
        PQclear(pgResult);
        pgResult = NULL;
        ownedStmtCreated = 1;
    }

    // Step 3: Bind (constructs Bind message in output buffer, no flush).
    // Parameter values are copied into the message, so the caller may free
    // its buffers as soon as this returns.
    portalMayExist = 1;
    sendStatus = PQsendBindPortal(pgConn, stmtName, portalName, nParams,
                                  paramValues, NULL, paramFormats, RS_TEXT_FORMAT);
    if (!sendStatus) {
        addPortalError(pStmt, pConn, "Bind portal failed");
        rc = SQL_ERROR;
        goto error;
    }

    // Step 3b: Describe Portal (needed so server sends RowDescription before DataRows)
    if (!PQqueueDescribePortal(pgConn, portalName)) {
        addPortalError(pStmt, pConn, "Failed to construct Describe Portal message");
        rc = SQL_ERROR;
        goto error;
    }

    // Step 4: Execute with row limit (sends Execute+Sync+Flush)
    sendStatus = PQsendExecutePortal(pgConn, portalName, fetchSize);
    if (!sendStatus) {
        addPortalError(pStmt, pConn, "Execute portal failed");
        rc = SQL_ERROR;
        goto error;
    }

    // Step 5: Get result (PQgetResult returns one PGresult with the rows)
    pgResult = PQgetResult(pgConn);
    if (!pgResult) {
        addError(&pStmt->pErrorList, "HY000", "No result from portal execute", 0, NULL);
        rc = SQL_ERROR;
        goto error;
    }

    pqRc = PQresultStatus(pgResult);
    if (pqRc != PGRES_TUPLES_OK && pqRc != PGRES_PORTAL_SUSPENDED) {
        addPortalError(pStmt, pConn, "Execute portal returned unexpected status");
        PQclear(pgResult);
        rc = SQL_ERROR;
        goto error;
    }

    // Consume any trailing NULL result from PQgetResult
    drainPortalResults(pgConn);

    // Set portal state
    pStmt->iPortalActive = 1;
    pStmt->iPortalSuspended = (pqRc == PGRES_PORTAL_SUSPENDED) ? 1 : 0;
    // Only auto-COMMIT on portal close when autocommit is ON.
    // Under autocommit OFF, the user manages COMMIT/ROLLBACK — standard ODBC
    // behavior where every statement implicitly starts a transaction and the user
    // must commit explicitly. Our existing non-portal path (line ~1219) does the
    // same lazy BEGIN without auto-COMMIT under autocommit OFF.
    // Error path ROLLBACKs because the query failed (unusable transaction).
    pStmt->iPortalNeedsCommit = (pConn->pConnAttr->iAutoCommit != SQL_AUTOCOMMIT_OFF) ? needsBegin : 0;
    pStmt->iPortalOwnsStmt = ownsStmt;
    pStmt->iPortalCancelRequested = 0;
    pStmt->iPortalEndedByTransaction = 0;

    // Normalize result status: downstream code expects PGRES_TUPLES_OK for valid row data.
    // We've already captured the suspended state in iPortalSuspended above.
    // setResultInStmt is called with PGRES_TUPLES_OK explicitly (readStatusFlag=FALSE),
    // so it treats this result as valid tuples regardless of the internal status field.

    RS_LOG_DEBUG("PORTAL", "First batch: %d rows, suspended=%d, needsCommit=%d",
                 PQntuples(pgResult), (int)pStmt->iPortalSuspended, needsBegin);

    // Store result using the existing result infrastructure
    {
        int iStopFlag = FALSE;
        rc = setResultInStmt(rc, pStmt, pgResult, FALSE, PGRES_TUPLES_OK, &iStopFlag, FALSE);
    }

    if (rc == SQL_ERROR) {
        goto error;
    }

    // SQLRowCount reports -1 for this result even after the portal closes:
    // only the current batch is in memory, never the whole result.
    if (pStmt->pResultHead) {
        pStmt->pResultHead->iFromPortal = 1;
    }

    pStmt->iStatus = RS_EXECUTE_STMT;

    // The whole result fit in the first batch: nothing will resume the
    // portal, so close it (and commit the driver's transaction) now. The rows
    // stay in memory. Leaving it open would keep the session in a transaction
    // that SQLEndTran treats as the driver's and does not end.
    if (!pStmt->iPortalSuspended) {
        libpqPortalClose(pStmt, FALSE);  // FALSE: the lock is held here
    }

    if (iLockRequired) {
        rsUnlockSem(pConn->hSemMultiStmt);
    }

    return rc;

error:
    // Drain any pending responses so the connection is back in IDLE state
    drainPortalResults(pgConn);

    // Close the portal if Bind was attempted, and deallocate the statement
    // only when this function created it. The application's prepared
    // statement must survive so the next SQLExecute can reuse it.
    if (portalMayExist) {
        int closeStatus = PQsendClosePortal(pgConn, portalName);
        if (closeStatus) {
            drainPortalResults(pgConn);
        }
    }
    if (ownedStmtCreated) {
        int closeStmtStatus = PQsendCloseStatement(pgConn, stmtName);
        if (closeStmtStatus) {
            drainPortalResults(pgConn);
        }
    }

    // Rollback if we started a transaction
    if (needsBegin) {
        PGresult *rbResult = PQexec(pgConn, "ROLLBACK");
        if (rbResult) {
            PQclear(rbResult);
        }
    }

    pStmt->iPortalActive = 0;
    pStmt->iPortalSuspended = 0;
    pStmt->iPortalNeedsCommit = 0;
    pStmt->iPortalOwnsStmt = 0;

    if (iLockRequired) {
        rsUnlockSem(pConn->hSemMultiStmt);
    }

    return rc;
}

/**
 * @brief Fetch the next batch from an open portal.
 *
 * Called when all rows in the current batch are consumed and
 * iPortalSuspended == 1 (more rows available). Sends Execute+Sync
 * and pre-populates column metadata via PQprepareResultForResume.
 *
 * @param pStmt     Statement info handle with active portal
 * @return >0 number of rows in new batch, 0 if no more rows, -1 on error
 */
long libpqPortalFetchNextBatch(RS_STMT_INFO *pStmt)
{
    RS_CONN_INFO *pConn = pStmt->phdbc;
    PGconn *pgConn = pConn->pgConn;
    PGresult *pgResult = NULL;
    ExecStatusType pqRc;
    int fetchSize;
    int sendStatus;
    char portalName[RS_PORTAL_NAME_BUF_SIZE];
    long ntuples;
    int iRetry;
    int iSuspended = 0;

    if (!pStmt->iPortalActive || !pStmt->iPortalSuspended) {
        return 0;
    }

    fetchSize = pConn->pConnectProps->iFetchSize;
    if (fetchSize <= 0) {
        fetchSize = RS_DEFAULT_FETCH_SIZE;
    }

    makePortalName(portalName, sizeof(portalName), pStmt);

    // "Suspended" means the server stopped only because it hit the row
    // limit, not because it ran out of rows. Suspended + 0 rows is a
    // contradiction; retry instead of silently reporting "no more data"
    // and truncating the result set. Bounded so a persistent contradiction
    // becomes an error instead of an infinite loop.
    for (iRetry = 0; iRetry < RS_PORTAL_SUSPENDED_EMPTY_RETRY_LIMIT; iRetry++)
    {
        rsLockSem(pConn->hSemMultiStmt);

        // Another thread may have closed the cursor while this one waited for
        // the lock. Resuming a portal that is gone fails on the server and
        // aborts the application's transaction.
        if (!pStmt->iPortalActive || !pStmt->iPortalSuspended) {
            rsUnlockSem(pConn->hSemMultiStmt);
            return portalClosedDuringFetch(pStmt);
        }

        // Validate before sending so a missing prior result cannot leave an
        // unread Execute response on the connection. The actual preparation
        // must happen after the send: PQsendQueryStart clears conn->result.
        PGresult *prevResult = pStmt->pResultHead ? pStmt->pResultHead->pgResult : NULL;
        if (!prevResult) {
            addError(&pStmt->pErrorList, "HY000",
                     "No previous batch result to resume portal fetch from", 0, NULL);
            rsUnlockSem(pConn->hSemMultiStmt);
            return portalFetchFail(pStmt);
        }

        // Safety net: the application's transaction ended (other statements
        // are refused while this cursor has rows left, so nothing in the
        // driver ends it), and this cursor with it. Fail here instead of
        // asking the server for a cursor that no longer exists, which would
        // abort the next transaction.
        if (!pStmt->iPortalNeedsCommit && libpqIsTransactionIdle(pConn)) {
            RS_LOG_ERROR("PORTAL", "No transaction is open, the cursor ended with it: portal=_rs_portal_%p",
                         (void *)pStmt);
            endApplicationTransactionPortals(pConn);
            pStmt->iPortalEndedByTransaction = 0;
            addError(&pStmt->pErrorList, "24000",
                     "Invalid cursor state: the transaction that held this UseDeclareFetch cursor ended", 0, NULL);
            rsUnlockSem(pConn->hSemMultiStmt);
            return -1;
        }

        // Safety net: the server aborted the application's transaction,
        // which also ended this cursor. Report it without asking the server,
        // which would only answer "current transaction is aborted". The
        // portal is closed as usual when the application closes the cursor
        // or ends the transaction.
        if (!pStmt->iPortalNeedsCommit && libpqIsTransactionAborted(pConn)) {
            RS_LOG_ERROR("PORTAL", "Transaction is aborted, the cursor ended with it: portal=_rs_portal_%p",
                         (void *)pStmt);
            addError(&pStmt->pErrorList, "24000",
                     "Invalid cursor state: the transaction that held this UseDeclareFetch cursor was aborted", 0, NULL);
            rsUnlockSem(pConn->hSemMultiStmt);
            return -1;
        }

        // No query is sent before the batch, not even SET statement_timeout:
        // Redshift does not answer a simple query while this portal is
        // suspended. The timeout set at execution applies to every batch, and
        // no other statement can change it in between (they are refused while
        // this cursor has rows left, prepareOtherPortalsForExecution).

        // Marked before the cancel check, so SQLCancel on another thread can
        // cancel this read on the server (libpqCancelPortal).
        pStmt->iPortalFetchInFlight = 1;
        if (pStmt->iPortalCancelRequested) {
            pStmt->iPortalFetchInFlight = 0;
            addError(&pStmt->pErrorList, "HY008", "Operation canceled", 0, NULL);
            rsUnlockSem(pConn->hSemMultiStmt);
            return portalFetchFail(pStmt);
        }

        // Resume skips Describe because the server rejects Describe while a
        // portal is suspended; its normal send path still requires IDLE.
        sendStatus = PQsendExecutePortalResume(pgConn, portalName, fetchSize);
        if (!sendStatus) {
            pStmt->iPortalFetchInFlight = 0;
            addPortalError(pStmt, pConn, "Execute portal failed on re-fetch");
            rsUnlockSem(pConn->hSemMultiStmt);
            return portalFetchFail(pStmt);
        }

        // The server does not resend RowDescription for a resumed portal.
        // Prepare metadata after the send path has reset conn->result, but
        // before PQgetResult parses the incoming DataRow messages.
        PQprepareResultForResume(pgConn, prevResult);

        pgResult = PQgetResult(pgConn);

        // Consume trailing NULL
        drainPortalResults(pgConn);

        pStmt->iPortalFetchInFlight = 0;
        rsUnlockSem(pConn->hSemMultiStmt);

        if (!pgResult) {
            addError(&pStmt->pErrorList, "HY000", "No result from portal re-fetch", 0, NULL);
            return portalFetchFail(pStmt);
        }

        pqRc = PQresultStatus(pgResult);
        if (pqRc != PGRES_TUPLES_OK && pqRc != PGRES_PORTAL_SUSPENDED) {
            const char *pszSqlState = PQresultErrorField(pgResult, PG_DIAG_SQLSTATE);

            if (pStmt->iPortalCancelRequested && pszSqlState
                && strncmp(pszSqlState, "57014", SQL_SQLSTATE_SIZE) == 0) {
                // SQLCancel stopped this batch on the server (57014). Report
                // the ODBC SQLSTATE for a canceled function, as
                // RS_SQLExecDirect does. Any other failure keeps its own error.
                addError(&pStmt->pErrorList, "HY008", "Operation canceled", 0, NULL);
            } else {
                addPortalError(pStmt, pConn, "FETCH failed");
            }
            PQclear(pgResult);
            return portalFetchFail(pStmt);
        }

        ntuples = PQntuples(pgResult);
        // Stored on the statement only under the lock, below, after the
        // check that the portal is still open.
        iSuspended = (pqRc == PGRES_PORTAL_SUSPENDED) ? 1 : 0;

        if (ntuples > 0 || pqRc == PGRES_TUPLES_OK) {
            break;
        }

        // pqRc == PGRES_PORTAL_SUSPENDED && ntuples == 0: contradiction, retry.
        RS_LOG_WARN("PORTAL", "Portal suspended with 0 rows on re-fetch, retrying (attempt %d of %d)",
                    iRetry + 1, RS_PORTAL_SUSPENDED_EMPTY_RETRY_LIMIT);
        PQclear(pgResult);
        pgResult = NULL;
    }

    if (!pgResult) {
        addError(&pStmt->pErrorList, "HY000",
                 "Portal repeatedly suspended with 0 rows on re-fetch", 0, NULL);
        return portalFetchFail(pStmt);
    }

    // Note: pgResult->resultStatus may be PGRES_PORTAL_SUSPENDED internally,
    // but the only downstream PQresultStatus check (rsutil.c:13736) is guarded
    // by isStreamingCursorMode which is mutually exclusive with portal fetch.

    RS_LOG_DEBUG("PORTAL", "Next batch: %ld rows, suspended=%d", ntuples, iSuspended);

    if (ntuples == 0) {
        PQclear(pgResult);
        // The portal is exhausted: close it and its transaction. The close
        // reads iPortalSuspended (no Close('P') for a completed portal
        // under autocommit on) and checks iPortalActive under the lock.
        pStmt->iPortalSuspended = iSuspended;
        libpqPortalClose(pStmt, TRUE);
        return 0;
    }

    // Replace the current PGresult in the result chain, under the lock: a
    // close on another thread (SQLCancel of an ODBC 2.x application) frees
    // the results after it has closed the portal under the same lock.
    rsLockSem(pConn->hSemMultiStmt);
    if (!pStmt->iPortalActive) {
        rsUnlockSem(pConn->hSemMultiStmt);
        PQclear(pgResult);
        return portalClosedDuringFetch(pStmt);
    }
    if (pStmt->pResultHead && pStmt->pResultHead->pgResult) {
        PQclear(pStmt->pResultHead->pgResult);
        pStmt->pResultHead->pgResult = pgResult;
        pStmt->pResultHead->iNumberOfRowsInMem = (int)ntuples;
        pStmt->iPortalSuspended = iSuspended;
        rsUnlockSem(pConn->hSemMultiStmt);
    } else {
        rsUnlockSem(pConn->hSemMultiStmt);
        PQclear(pgResult);
        return portalFetchFail(pStmt);
    }

    // This was the last batch: close the portal and its transaction now. The
    // rows of the batch stay in memory for the application to read.
    if (!pStmt->iPortalSuspended) {
        libpqPortalClose(pStmt, TRUE);
    }

    return ntuples;
}

/**
 * @brief Close an open portal.
 *
 * Sends Close('P') for the portal, Close('S') for the server statement only
 * when the driver created it (iPortalOwnsStmt; the application's SQLPrepare
 * statement is kept), and COMMIT when the driver started the transaction
 * under autocommit (iPortalNeedsCommit). Close('P') is skipped when that
 * COMMIT follows and the portal has already returned its last row: the
 * COMMIT ends the portal. Called on cursor close
 * (SQLFreeStmt(SQL_CLOSE) / SQLCloseCursor), re-execution, SQL_DROP, when
 * SQLFetch reaches SQL_ATTR_MAX_ROWS, on SQLMoreResults, on a failed batch
 * fetch (including one stopped by SQLCancel), as soon as the last batch has
 * arrived, and before another statement runs once this cursor is fully read
 * (prepareOtherPortalsForExecution).
 *
 * @param pStmt         Statement info handle with active portal
 * @param iLockRequired Whether to acquire the connection semaphore
 */
void libpqPortalClose(RS_STMT_INFO *pStmt, int iLockRequired)
{
    RS_CONN_INFO *pConn;
    PGconn *pgConn;
    char portalName[RS_PORTAL_NAME_BUF_SIZE];
    char stmtName[RS_STMT_NAME_BUF_SIZE];
    int sendStatus;
    int iCommits;
    int iSkipClosePortal;
    PGresult *pgResult;

    if (!pStmt || !pStmt->iPortalActive) {
        return;
    }

    pConn = pStmt->phdbc;
    if (!pConn) {
        return;
    }

    // Check and clear the portal state while holding the lock, so a thread
    // that gets the lock after this close (for example SQLCancel) sees the
    // portal closed instead of closing it a second time.
    if (iLockRequired) {
        rsLockSem(pConn->hSemMultiStmt);
    }
    if (!pStmt->iPortalActive) {
        // Another thread closed it while this one waited for the lock.
        goto unlock;
    }

    pgConn = pConn->pgConn;
    if (!pgConn || PQstatus(pgConn) != CONNECTION_OK) {
        goto cleanup_state;
    }

    makePortalName(portalName, sizeof(portalName), pStmt);
    // The statement the portal is bound to: the driver's own, or the
    // application's SQLPrepare statement (szServerStmtName).
    makePortalStatementName(stmtName, sizeof(stmtName),
                            pStmt->iPortalOwnsStmt ? NULL : pStmt->szServerStmtName, pStmt);

    // When the driver commits its own transaction below (autocommit on) and
    // the portal has returned its last row, the COMMIT ends the portal, so a
    // separate Close('P') would only cost a round trip. A suspended portal
    // (rows left on the server) is closed first: Redshift does not answer a
    // COMMIT while such a portal is open. In the application's transaction
    // (autocommit off) nothing is committed here, so the portal is closed.
    iCommits = pStmt->iPortalNeedsCommit && !libpqIsTransactionIdle(pConn);
    iSkipClosePortal = iCommits && !pStmt->iPortalSuspended;

    RS_LOG_DEBUG("PORTAL", "Closing portal=%s stmt=%s needsCommit=%d ownsStmt=%d suspended=%d skipClosePortal=%d",
                 portalName, stmtName, (int) pStmt->iPortalNeedsCommit,
                 pStmt->iPortalOwnsStmt, (int) pStmt->iPortalSuspended, iSkipClosePortal);

    if (!iSkipClosePortal) {
        sendStatus = PQsendClosePortal(pgConn, portalName);
        if (sendStatus) {
            drainPortalResults(pgConn);
        } else {
            RS_LOG_ERROR("PORTAL", "Failed to send Close Portal for portal=%s: %s",
                         portalName, libpqErrorMsg(pConn));
        }
    }

    // Deallocate the driver-owned statement using protocol Close('S').
    // A portal bound to the application's SQLPrepare statement leaves that
    // statement in place; it is released by re-prepare or SQL_DROP.
    if (pStmt->iPortalOwnsStmt) {
        sendStatus = PQsendCloseStatement(pgConn, stmtName);
        if (sendStatus) {
            drainPortalResults(pgConn);
        } else {
            RS_LOG_ERROR("PORTAL", "Failed to send Close Statement for stmt=%s: %s",
                         stmtName, libpqErrorMsg(pConn));
        }
    }

    // COMMIT if we started a transaction for this portal; it also ends the portal.
    if (iCommits) {
        pgResult = PQexec(pgConn, "COMMIT");
        if (pgResult) {
            if (PQresultStatus(pgResult) != PGRES_COMMAND_OK) {
                RS_LOG_ERROR("PORTAL", "COMMIT failed while closing portal=%s: %s",
                             portalName, libpqErrorMsg(pConn));
            }
            PQclear(pgResult);
        }
        // The COMMIT can fail and leave the driver's transaction open, for
        // example when a cancel request SQLCancel sent for a batch arrives
        // after that batch and cancels the COMMIT. End it, or every later
        // statement on the connection fails with 25P02.
        if (!libpqIsTransactionIdle(pConn)) {
            RS_LOG_DEBUG("PORTAL", "Rolling back the cursor transaction of portal=%s after a failed COMMIT",
                         portalName);
            pgResult = PQexec(pgConn, "ROLLBACK");
            PQclear(pgResult);
        }
    }

cleanup_state:
    pStmt->iPortalActive = 0;
    pStmt->iPortalSuspended = 0;
    pStmt->iPortalNeedsCommit = 0;
    pStmt->iPortalOwnsStmt = 0;
    pStmt->iPortalCancelRequested = 0;

unlock:
    if (iLockRequired) {
        rsUnlockSem(pConn->hSemMultiStmt);
    }
}
