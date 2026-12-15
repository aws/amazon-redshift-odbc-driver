/*-------------------------------------------------------------------------
*
* Copyright(c) 2020, Amazon.com, Inc. or Its Affiliates. All rights reserved.
*
* Author: igarish
*-------------------------------------------------------------------------
*/

#include "rsodbc.h"
/* Needs the plugin name macros from rsodbc.h above. */
#include "rsodbc_setup/rs_dsn_ssl_keys.h"
/* Driver-private SSL mismatch policy, not a public libpq option. */
#include "pq_tls_policy.h"
#include "rsutil.h"
#include "rsunicode.h"
#include "rstrace.h"
#include "rslock.h"
#include "rsini.h"

#include "RsIamEntry.h"
#include "RsErrorException.h"
#include <aws/core/utils/StringUtils.h>
#include<algorithm>

#include <cerrno>
#include <climits>
#include <cstdio>
#include <iostream>
#include <map>
#include <vector>
#ifdef WIN32
#include "resource.h"
#endif

#include <exception>
#include <typeinfo>

const bool CAN_OVERRIDE_DSN = true;

RS_GLOBAL_VARS gRsGlobalVars;

#ifdef WIN32
BOOL SQL_API driverConnectProcLoop(HWND    hdlg,
                                    WORD    wMsg,
                                    WORD    wParam,
                                    LPARAM  lParam);
#endif


#ifdef __cplusplus
extern "C" {
#endif

// Call back function. Define in MessageLoopState.h also.
typedef short CSC_RESULT_HANDLER_CALLBACK(void *pCallerContext, PGresult *pgResult);

short RS_ResultHandlerCallbackFunc(void *pCallerContext, PGresult *pgResult);
struct _CscStatementContext *createCscStatementContext(void *pCallerContext, CSC_RESULT_HANDLER_CALLBACK *pResultHandlerCallbackFunc, 
                                                        PGconn *conn, int iUseMsgLoop);
struct _CscStatementContext *releaseCscStatementContext(struct _CscStatementContext *pCscStatementContext);
#ifdef __cplusplus
}
#endif




/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// In ODBC 3.x, the ODBC 2.x function SQLAllocEnv has been replaced by SQLAllocHandle. 
//
SQLRETURN  SQL_API SQLAllocEnv(SQLHENV *pphenv)
{
    SQLRETURN rc;

#if defined LINUX 
    sharedObjectAttach();
#endif

    beginApiMutex(NULL, NULL);

    rc = RS_ENV_INFO::RS_SQLAllocEnv(pphenv);

    endApiMutex(NULL, NULL);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLAllocEnv and SQLAllocHandle. 
//
SQLRETURN  SQL_API RS_ENV_INFO::RS_SQLAllocEnv(SQLHENV *pphenv)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_ENV_INFO *phenv = NULL;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLAllocEnv(FUNC_CALL, 0, pphenv);

    if(pphenv != NULL)
    {
        phenv = (RS_ENV_INFO *) new RS_ENV_INFO();

        if(phenv != NULL)
        {
            // Initialize HENV
            phenv->hApiMutex = rsCreateMutex();
            if(phenv->pEnvAttr != NULL && phenv->hApiMutex != NULL)
            {
                *pphenv = phenv;
            }
            else
            {
                rc = SQL_ERROR;
                goto error;
            }
        }
        else
        {
            rc = SQL_ERROR;
            goto error;
        }
    }
    else
    {
        rc = SQL_ERROR;
        goto error;
    }

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLAllocEnv(FUNC_RETURN, rc, pphenv);

    return rc;

error:

    // Clean-up
    if(phenv)
    {
        if(phenv->hApiMutex)
        {
            rsDestroyMutex(phenv->hApiMutex);
            phenv->hApiMutex = NULL;
        }

        if (phenv->pEnvAttr != NULL) {
          delete phenv->pEnvAttr;
          phenv->pEnvAttr = NULL;
        }

        if (phenv != NULL) {
          delete phenv;
          phenv = NULL;
        }
    }

    // Error condition.
    if(pphenv != NULL)
        *pphenv = SQL_NULL_HENV;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLAllocEnv(FUNC_RETURN, rc, pphenv);

    return rc; 
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// In ODBC 3.x, the ODBC 2.x function SQLAllocConnect has been replaced by SQLAllocHandle.
//
SQLRETURN  SQL_API SQLAllocConnect(SQLHENV phenv,
                                   SQLHDBC *pphdbc)
{
    SQLRETURN rc;

    beginApiMutex((RS_ENV_INFO *)phenv, NULL);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLAllocConnect(FUNC_CALL, 0, phenv, pphdbc);

    rc = RS_ENV_INFO::RS_SQLAllocConnect(phenv, pphdbc);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLAllocConnect(FUNC_RETURN, rc, phenv, pphdbc);

    endApiMutex((RS_ENV_INFO *)phenv, NULL);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLAllocConnect and SQLAllocHandle.
//
SQLRETURN  SQL_API RS_ENV_INFO::RS_SQLAllocConnect(SQLHENV phenv,
                                        SQLHDBC *pphdbc)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_ENV_INFO *pEnv = (RS_ENV_INFO *)phenv;
    RS_CONN_INFO *pConn = NULL;

    if(!VALID_HENV(phenv))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pEnv->pErrorList = clearErrorList(pEnv->pErrorList);

    if(pphdbc == NULL)
    {
        rc = SQL_ERROR;
        goto error;
    }
    else
    {
        pConn = (RS_CONN_INFO *) new RS_CONN_INFO((RS_ENV_INFO *)phenv);

        if(pConn != NULL)
        {
            pConn->pConnectProps = (RS_CONNECT_PROPS_INFO *) new  RS_CONNECT_PROPS_INFO();
            pConn->pConnAttr = (RS_CONN_ATTR_INFO *) new RS_CONN_ATTR_INFO();
            pConn->pCmdBuf =   (RS_STR_BUF *)rs_calloc(1, sizeof(RS_STR_BUF));
            pConn->hSemMultiStmt = rsCreateBinarySem(1);
            pConn->hApiMutex = rsCreateMutex();
            pConn->hStmtListMutex = rsCreateMutex();

            if(pConn->pConnectProps == NULL
                || pConn->pConnAttr == NULL
                || pConn->pCmdBuf == NULL
                || pConn->hSemMultiStmt == NULL
                || pConn->hApiMutex == NULL
                || pConn->hStmtListMutex == NULL
            )
            {
                rc = SQL_ERROR;
                addError(&pEnv->pErrorList,"HY001", "Memory allocation error", 0, NULL);
                goto error;
            }

            pConn->resetConnectProps();


            // Put HDBC in front in HENV list
            addConnection(pEnv, pConn);
            
            *pphdbc = pConn;
        }
        else
        {
            rc = SQL_ERROR;
            addError(&pEnv->pErrorList,"HY001", "Memory allocation error", 0, NULL);
            goto error;
        }
    }

    return rc;

error:

    // Cleanup
    if(pConn)
    {
        if (pConn->pConnectProps != NULL) {
          delete pConn->pConnectProps;
          pConn->pConnectProps = NULL;
        }

        if (pConn->pConnAttr != NULL) {
          delete pConn->pConnAttr;
          pConn->pConnAttr = NULL;
        }

        pConn->pCmdBuf = (struct _RS_STR_BUF *)rs_free(pConn->pCmdBuf);

        if(pConn->hApiMutex)
        {
            rsDestroyMutex(pConn->hApiMutex);
            pConn->hApiMutex = NULL;
        }

        if(pConn->hStmtListMutex)
        {
            rsDestroyMutex(pConn->hStmtListMutex);
            pConn->hStmtListMutex = NULL;
        }

        if(pConn->hSemMultiStmt)
        {
            rsDestroySem(pConn->hSemMultiStmt);
            pConn->hSemMultiStmt = NULL;
        }

        if (pConn != NULL) {
          delete pConn;
          pConn = NULL;
        }
    }

    // Error condition.
    if(pphdbc != NULL)
        *pphdbc = SQL_NULL_HDBC;

    return rc; 
}

/*====================================================================================================================================================*/

/**
 * @brief True when a browse call starts a new browse, so its log settings come
 *        from that call's input. A follow-up call's settings come from the
 *        whole browse string, in RS_SQLBrowseConnect.
 */
static bool browseStartsNow(SQLHDBC phdbc) {
    return VALID_HDBC(phdbc) && ((RS_CONN_INFO *)phdbc)->iBrowseIteration == 0;
}

/**
 * @brief Ends the log settings change a connect made: the settings stay in use
 *        if the connect succeeded, and are dropped if it failed or was
 *        cancelled. Call after the connect's return is logged, so the whole
 *        attempt lands in the log it asked for. For example, a connect with
 *        LogPath=/tmp/a and a wrong password logs its failure to /tmp/a. Then
 *        logging goes back to the settings in use before it.
 * @param phdbc The connection handle.
 * @param rc The connect result.
 */
static void finishLogChange(SQLHDBC phdbc, SQLRETURN rc) {
    if (!VALID_HDBC(phdbc)) {
        return;
    }
    // SQL_NEED_DATA: a browse is not finished, so its settings stay open for
    // the next call.
    if (rc == SQL_NEED_DATA) {
        return;
    }
    RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;
    endLogChange(&pConn->logChange, SQL_SUCCEEDED(rc) ? 1 : 0);
    pConn->logChange = {};
}

/*====================================================================================================================================================*/

/**
 * @brief Logs a warning for each DSN log value readLogSettingsFromDsn ignored.
 * @param ignored The RS_DSN_LOG_* bits it returned.
 */
static void warnIgnoredDsnLogSettings(int ignored) {
    if (ignored & RS_DSN_LOG_LEVEL_IGNORED) {
        RS_LOG_WARN("RSCNN", "Ignoring LogLevel from the DSN: "
                             "not a whole number from 0 to 6");
    }
    if (ignored & RS_DSN_LOG_LEVEL_TOO_LONG) {
        RS_LOG_WARN("RSCNN", "Ignoring LogLevel from the DSN: too long");
    }
    if (ignored & RS_DSN_LOG_PATH_IGNORED) {
        RS_LOG_WARN("RSCNN", "Ignoring LogPath from the DSN: too long");
    }
}

/**
 * @brief Reads a DSN's own LogLevel and LogPath into pConnectProps. A value
 *        that is not valid or too long is ignored; the caller logs it with
 *        warnIgnoredDsnLogSettings.
 * @param szDSN The data source name.
 * @param pConnectProps Receives the values read.
 * @return The RS_DSN_LOG_* bits of the values ignored.
 */
int readLogSettingsFromDsn(char *szDSN, RS_CONNECT_PROPS_INFO *pConnectProps) {
    int ignored{0};
    bool tooLong{false};
    char szDsnLogLevel[MAX_NUMBER_BUF_LEN] = {0};
    if (RS_CONN_INFO::readLogValFromDsn(szDSN, RS_LOG_LEVEL_OPTION_NAME, szDsnLogLevel, MAX_NUMBER_BUF_LEN, &tooLong)) {
        // parseLogLevelValue returns -1 for anything but 0 to 6, such as 100.
        int const level{parseLogLevelValue(szDsnLogLevel)};
        if (level >= 0) {
            pConnectProps->iLogLevel = level;
        } else {
            ignored |= RS_DSN_LOG_LEVEL_IGNORED;
        }
    } else if (tooLong) {
        ignored |= RS_DSN_LOG_LEVEL_TOO_LONG;
    }
    char szDsnLogPath[MAX_LOG_PATH_LEN] = {0};
    if (RS_CONN_INFO::readLogValFromDsn(szDSN, RS_LOG_PATH_OPTION_NAME, szDsnLogPath, MAX_LOG_PATH_LEN, &tooLong)) {
        if (isLogPathUsable(szDsnLogPath)) {
            rs_strncpy_safe(pConnectProps->szLogPath, szDsnLogPath, MAX_LOG_PATH_LEN);
        } else {
            ignored |= RS_DSN_LOG_PATH_IGNORED;
        }
    } else if (tooLong) {
        ignored |= RS_DSN_LOG_PATH_IGNORED;
    }
    return ignored;
}

/**
 * @brief Reads a connection-string LogLevel or LogPath into pConnectProps,
 *        over the DSN's value. A value that is empty or not valid is ignored,
 *        so the DSN's value stays in use.
 * @param pname The key.
 * @param pval The value; nullptr is allowed.
 * @param pConnectProps Receives the value read.
 * @param logIgnored true to log a warning for an ignored value.
 * @return true if pname is LogLevel or LogPath.
 */
static bool readLogSettingFromConnStr(char const *pname, char const *pval,
                                      RS_CONNECT_PROPS_INFO *pConnectProps,
                                      bool logIgnored) {
    if (_stricmp(pname, RS_LOG_LEVEL_OPTION_NAME) == 0) {
        if (pval && pval[0] != '\0') {
            int const level{parseLogLevelValue(pval)};
            if (level >= 0) {
                pConnectProps->iLogLevel = level;
            } else if (logIgnored) {
                RS_LOG_WARN("RSCNN",
                            "Ignoring LogLevel from the connection string: "
                            "not a whole number from 0 to 6");
            }
        }
        return true;
    }
    if (_stricmp(pname, RS_LOG_PATH_OPTION_NAME) == 0) {
        if (pval && pval[0] != '\0') {
            if (isLogPathUsable(pval)) {
                rs_strncpy_safe(pConnectProps->szLogPath, pval,
                                MAX_LOG_PATH_LEN);
            } else if (logIgnored) {
                RS_LOG_WARN("RSCNN",
                            "Ignoring LogPath from the connection string: "
                            "too long");
            }
        }
        return true;
    }
    return false;
}

/**
 * @brief Applies a connect's LogLevel and LogPath before anything for the
 *        connect is logged, so the whole attempt lands in the log it asks
 *        for. Only the DSN name and the DSN's and the connection string's
 *        LogLevel and LogPath are read here, with the connect's precedence:
 *        connection string, then DSN. A setting neither sets keeps its
 *        current value; a connect whose DSN cannot be read uses the
 *        connection string's settings only.
 * @param phdbc The connection handle.
 * @param szDsnName The DSN SQLConnect received, or nullptr to take it from
 *        szConnStr.
 * @param cchDsnName The length of szDsnName, or SQL_NTS.
 * @param szConnStr The connection string, or nullptr.
 * @param cbConnStr The length of szConnStr, or SQL_NTS.
 */
static void startLogChange(SQLHDBC phdbc, SQLCHAR *szDsnName,
                           SQLINTEGER cchDsnName, SQLCHAR *szConnStr,
                           SQLINTEGER cbConnStr) {
    if (!VALID_HDBC(phdbc)) {
        return;
    }
    RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;
    // Logging is best-effort: a failure here leaves logging as it is, and the
    // connect goes on. Nothing may throw into the ODBC caller.
    try {
        // On the heap: the properties are too large for the stack of a
        // driver-manager thread.
        std::unique_ptr<RS_CONNECT_PROPS_INFO> const pProps{
            new RS_CONNECT_PROPS_INFO()};
        StringMap settings{createCaseInsensitiveMap()};
        std::string connStr;
        // The connection string can hold a password.
        auto const zeroGuard = make_scope_exit([&]() noexcept {
            rs_secure_zero(&connStr[0], connStr.size());
            for (auto &setting : settings) {
                rs_secure_zero(&setting.second[0], setting.second.size());
            }
        });

        // A negative length other than SQL_NTS is not read here; the connect
        // reports it (HY090).
        if (szConnStr != nullptr && (cbConnStr == SQL_NTS || cbConnStr > 0)) {
            connStr = cbConnStr == SQL_NTS
                          ? std::string((char *)szConnStr)
                          : std::string((char *)szConnStr, cbConnStr);
            settings = parseConnectionString(connStr);
        }

        if (szDsnName != nullptr && (cchDsnName == SQL_NTS || cchDsnName > 0)) {
            std::string const dsnName = cchDsnName == SQL_NTS
                                            ? std::string((char *)szDsnName)
                                            : std::string((char *)szDsnName, cchDsnName);
            rs_strncpy_safe(pProps->szDSN, dsnName.c_str(), sizeof(pProps->szDSN));
        } else if (szDsnName == nullptr) {
            auto const dsn = settings.find(RS_DSN);
            if (dsn != settings.end()) {
                rs_strncpy_safe(pProps->szDSN, dsn->second.c_str(),
                                sizeof(pProps->szDSN));
            }
        }

        int dsnIgnored{0};
        if (pProps->szDSN[0] != '\0') {
            dsnIgnored = readLogSettingsFromDsn(pProps->szDSN, pProps.get());
        }
        for (auto const &setting : settings) {
            readLogSettingFromConnStr(setting.first.c_str(), setting.second.c_str(),
                                      pProps.get(), false);
        }

        pConn->logChange = initTraceFromConnectionString(pProps.get());
        // Logged after the switch, so the warnings go into the log now in use.
        warnIgnoredDsnLogSettings(dsnIgnored);
    } catch (std::exception const &) {
        // A change already applied stays in pConn->logChange, so the connect
        // still ends it.
    }
}

/**
 * @brief startLogChange for the Unicode connect functions.
 * @param phdbc The connection handle.
 * @param wszDsnName The DSN SQLConnectW received, or nullptr.
 * @param cchDsnName The length of wszDsnName, or SQL_NTS.
 * @param wszConnStr The connection string, or nullptr.
 * @param cchConnStr The length of wszConnStr, or SQL_NTS.
 */
static void startLogChangeW(SQLHDBC phdbc, SQLWCHAR *wszDsnName,
                            SQLINTEGER cchDsnName, SQLWCHAR *wszConnStr,
                            SQLINTEGER cchConnStr) {
    char *szDsnName = nullptr;
    char *szConnStr = nullptr;

    if (wszDsnName != nullptr) {
        sqlwchar_to_utf8_alloc(wszDsnName, cchDsnName, &szDsnName);
    }
    if (wszConnStr != nullptr) {
        sqlwchar_to_utf8_alloc(wszConnStr, cchConnStr, &szConnStr);
    }

    startLogChange(phdbc, (SQLCHAR *)szDsnName, SQL_NTS, (SQLCHAR *)szConnStr,
                   SQL_NTS);

    szDsnName = (char *)rs_free(szDsnName);
    if (szConnStr != nullptr) {
        // The connection string can hold a password.
        rs_secure_zero(szConnStr, strlen(szConnStr));
    }
    szConnStr = (char *)rs_free(szConnStr);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLConnect establishes connections to a driver and a data source. 
// The connection handle references storage of all information about the connection to the data source, 
// including status, transaction state, and error information.
//
SQLRETURN  SQL_API SQLConnect(SQLHDBC phdbc,
                                SQLCHAR *szDSN, 
                                SQLSMALLINT cchDSN,
                                SQLCHAR *szUID, 
                                SQLSMALLINT cchUID,
                                SQLCHAR *szAuthStr, 
                                SQLSMALLINT cchAuthStr)
{
    SQLRETURN rc;

    beginApiMutex(NULL, (RS_CONN_INFO *)phdbc);
    startLogChange(phdbc, szDSN, cchDSN, nullptr, 0);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLConnect(FUNC_CALL, 0, phdbc, szDSN, cchDSN, szUID, cchUID, szAuthStr, cchAuthStr);

    rc = RS_CONN_INFO::RS_SQLConnect(phdbc, szDSN, cchDSN, szUID, cchUID, szAuthStr, cchAuthStr);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLConnect(FUNC_RETURN, rc, phdbc, szDSN, cchDSN, szUID, cchUID, szAuthStr, cchAuthStr);
    finishLogChange(phdbc, rc);

    endApiMutex(NULL, (RS_CONN_INFO *)phdbc);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLConnect and SQLConnectW.
//
SQLRETURN  SQL_API RS_CONN_INFO::RS_SQLConnect(SQLHDBC phdbc,
                                SQLCHAR *szDSN, 
                                SQLSMALLINT cchDSN,
                                SQLCHAR *szUID, 
                                SQLSMALLINT cchUID,
                                SQLCHAR *szAuthStr, 
                                SQLSMALLINT cchAuthStr)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;
    char *szDsnName = NULL;
    char *szUserName = NULL;
    char *szPassword = NULL;
    // Lambda to handle cleanup of allocated memory and return appropriate code
    auto freeAndReturn = [&]() -> SQLRETURN {
        if (szDsnName != NULL && szDsnName != (char *)szDSN) {
            rs_free(szDsnName);
        }
        if (szUserName != NULL && szUserName != (char *)szUID) {
            rs_free(szUserName);
        }
        if (szPassword != NULL && szPassword != (char *)szAuthStr) {
            rs_free(szPassword);
        }
        return rc;
    };

    if(!VALID_HDBC(phdbc))
    {
        rc = SQL_INVALID_HANDLE;
        return freeAndReturn();
    }

    szDsnName = (char *)makeNullTerminatedStr((char *)szDSN, cchDSN, NULL);
    szUserName = (char *)makeNullTerminatedStr((char *)szUID, cchUID, NULL);
    szPassword = (char *)makeNullTerminatedStr((char *)szAuthStr, cchAuthStr, NULL);

    // Clear error list
    pConn->pErrorList = clearErrorList(pConn->pErrorList);

    RS_LOG_TRACE("RSCNN", "SQLConnect: DSN=%s, UID=%s, Password=%s",
                 szDsnName ? szDsnName : "(null)",
                 szUserName ? szUserName : "(null)",
                 szPassword ? "****" : "(null)");

    if(szDsnName != NULL  && *szDsnName != '\0')
    {
        RS_CONNECT_PROPS_INFO *pConnectProps = pConn->pConnectProps;
        if (NULL == pConnectProps) {
            rc = SQL_ERROR;
            addError(&pConn->pErrorList, "HY000", "Connect properties is NULL", 0, NULL);
            RS_LOG_ERROR("RSCNN", "Connect properties is NULL.");
            return freeAndReturn();
        }

        if(!pConn->iInternal)
          pConn->resetConnectProps();

        if (NULL == rs_strncpy_safe(pConnectProps->szDSN, szDsnName,
                                    sizeof(pConnectProps->szDSN))) {
            rc = SQL_ERROR;
            std::string err = "Failed to copy DSN: buffer size or invalid input";
            addError(&pConn->pErrorList, "HY000", err.data(), 0, NULL);
            RS_LOG_ERROR("RSCNN", "%s", err.data());
            return freeAndReturn();
        }

        if (szUserName) {
            if (NULL == rs_strncpy_safe(pConnectProps->szUser, szUserName,
                                        sizeof(pConnectProps->szUser))) {
                // Not an error. User name can be unspecified in some
                // authentication methods. Or DSN can already contain it.
                RS_LOG_DEBUG("RSCNN", "Did not process user name.");
            }
        }

        if (szPassword) {
            if (NULL == rs_strncpy_safe(pConnectProps->szPassword, szPassword,
                                        sizeof(pConnectProps->szPassword))) {
                // Not an error. Password can be unspecified in some
                // authentication methods. Or DSN can already contain it.
                RS_LOG_DEBUG("RSCNN", "Did not process password.");
            }
        }

        // Read properties using DSN
        if (!pConn->iInternal) {
            pConn->readMoreConnectPropsFromRegistry(FALSE);

        }

		// Check for AuthProfile
		rc = pConn->readAuthProfile(FALSE);
		if (rc == SQL_ERROR)
		{
			return freeAndReturn();
		}

        applyUseDeclareFetchExclusivity(pConnectProps);

        // Check for mandatory values
        if(!pConnectProps->isIAMAuth && !pConnectProps->isNativeAuth && pConnectProps->szUser[0] == '\0') {
            rc = SQL_ERROR;
            addError(&pConn->pErrorList, "HY000",
                    "User name is NULL or empty", 0, NULL);
            return freeAndReturn();
        }

        rc = doConnection(pConn);

        if(rc == SQL_ERROR) 
        {
            return freeAndReturn();
        }
    }
    else
    {
        rc = SQL_ERROR;
        addError(&pConn->pErrorList,"HY000", "DSN is NULL or empty", 0, NULL);
        return freeAndReturn();
    }

    return freeAndReturn();
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Unicode version of SQLConnect.
//
SQLRETURN SQL_API SQLConnectW(SQLHDBC phdbc, SQLWCHAR *wszDSN,
                              SQLSMALLINT cchDSN, SQLWCHAR *wszUID,
                              SQLSMALLINT cchUID, SQLWCHAR *wszAuthStr,
                              SQLSMALLINT cchAuthStr) 
{
    SQLRETURN rc = SQL_ERROR;
    char szDsnName[MAX_IDEN_LEN] = {0};
    char szUserName[MAX_IDEN_LEN] = {0};
    char szPassword[MAX_IDEN_LEN] = {0};
    size_t copiedChars = 0, totalCharsNeeded = 0;

    beginApiMutex(NULL, phdbc);
    startLogChangeW(phdbc, wszDSN, cchDSN, nullptr, 0);

    if (IS_TRACE_LEVEL_API_CALL())
        TraceSQLConnectW(FUNC_CALL, 0, phdbc, wszDSN, cchDSN, wszUID, cchUID,
                         wszAuthStr, cchAuthStr);

    auto cleanupGuard = make_scope_exit([&]() noexcept {
        rs_secure_zero(szDsnName, MAX_IDEN_LEN);
        rs_secure_zero(szUserName, MAX_IDEN_LEN);
        rs_secure_zero(szPassword, MAX_IDEN_LEN);
    });

    auto traceGuard = make_scope_exit([&]() noexcept {
        if (IS_TRACE_LEVEL_API_CALL())
            TraceSQLConnectW(FUNC_RETURN, rc, phdbc, wszDSN, cchDSN, wszUID,
                             cchUID, wszAuthStr, cchAuthStr);
        finishLogChange(phdbc, rc);

        endApiMutex(NULL, phdbc);
    });

    bool truncation = false;

    copiedChars = totalCharsNeeded = 0;
    copiedChars = sqlwchar_to_utf8_char(wszDSN, cchDSN, szDsnName, MAX_IDEN_LEN,
                                        &totalCharsNeeded);
    truncation |= (copiedChars < totalCharsNeeded);

    copiedChars = totalCharsNeeded = 0;
    copiedChars = sqlwchar_to_utf8_char(wszUID, cchUID, szUserName,
                                        MAX_IDEN_LEN, &totalCharsNeeded);
    truncation |= (copiedChars < totalCharsNeeded);

    copiedChars = totalCharsNeeded = 0;
    copiedChars = sqlwchar_to_utf8_char(wszAuthStr, cchAuthStr, szPassword,
                                        MAX_IDEN_LEN, &totalCharsNeeded);
    truncation |= (copiedChars < totalCharsNeeded);

    if (truncation) {
        RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;
        if (pConn) {
            addError(&pConn->pErrorList, "HY090",
                     "Input string exceeds maximum length for DSN/UID/PWD", 0,
                     NULL);
        }
        RS_LOG_ERROR("RSCNN",
                     "Input string exceeds maximum length for DSN/UID/PWD");
        rc = SQL_ERROR;
        return rc;
    }

    rc = RS_CONN_INFO::RS_SQLConnect(
        phdbc, (SQLCHAR *)szDsnName, SQL_NTS,
        (SQLCHAR *)((wszUID) ? szUserName : NULL), SQL_NTS,
        (SQLCHAR *)((wszAuthStr) ? szPassword : NULL), SQL_NTS);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLDriverConnect is an alternative to SQLConnect. It supports data sources that require more connection 
// information than the three arguments in SQLConnect, dialog boxes to prompt the user for all connection information, 
// and data sources that are not defined in the system information.
// SQLDriverConnect provides the following connection attributes:
//  Establish a connection using a connection string that contains the data source name, one or more user IDs, one or more passwords, 
//   and other information required by the data source.
//  Establish a connection using a partial connection string or no additional information; in this case, the Driver Manager and the 
//   driver can each prompt the user for connection information.
//  Establish a connection to a data source that is not defined in the system information. If the application supplies a partial 
//   connection string, the driver can prompt the user for connection information.
//  Establish a connection to a data source using a connection string constructed from the information in a .dsn file.
// After a connection is established, SQLDriverConnect returns the completed connection string. 
// The application can use this string for subsequent connection requests. 
//
SQLRETURN SQL_API SQLDriverConnect(SQLHDBC            phdbc,
                                    SQLHWND           hwnd,
                                    SQLCHAR           *szConnStrIn,
                                    SQLSMALLINT       cbConnStrIn,
                                    SQLCHAR           *szConnStrOut,
                                    SQLSMALLINT       cbConnStrOut,
                                    SQLSMALLINT       *pcbConnStrOut,
                                    SQLUSMALLINT       hDriverCompletion)
{
    SQLRETURN rc;

    beginApiMutex(NULL, phdbc);
    startLogChange(phdbc, nullptr, 0, szConnStrIn, cbConnStrIn);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLDriverConnect(FUNC_CALL, 0, phdbc, hwnd, szConnStrIn, cbConnStrIn, szConnStrOut, cbConnStrOut, pcbConnStrOut, hDriverCompletion);

    rc = RS_CONN_INFO::RS_SQLDriverConnect(phdbc, hwnd, szConnStrIn, cbConnStrIn, szConnStrOut, cbConnStrOut, pcbConnStrOut, hDriverCompletion);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLDriverConnect(FUNC_RETURN, rc, phdbc, hwnd, szConnStrIn, cbConnStrIn, szConnStrOut, cbConnStrOut, pcbConnStrOut, hDriverCompletion);
    finishLogChange(phdbc, rc);

    endApiMutex(NULL, phdbc);

    return rc;
}

/*====================================================================================================================================================*/

/**
 * @brief Enforce mutual exclusivity of UseDeclareFetch with StreamingCursorRows and CSC.
 *
 * When UseDeclareFetch=1, forces StreamingCursorRows=0 and CscEnable=0, and
 * applies the default fetch size if none is set. Called from all three connect
 * paths (DriverConnect, BrowseConnect, and DSN-based readMoreConnectPropsFromRegistry)
 * after connection properties are fully parsed.
 *
 * Declared in rsutil.h (not static) so it can be exercised directly by unit tests.
 *
 * @param pConnectProps  Connection properties struct to enforce exclusivity on
 */
void applyUseDeclareFetchExclusivity(RS_CONNECT_PROPS_INFO *pConnectProps)
{
    if (pConnectProps->iUseDeclareFetch) {
        if (pConnectProps->iStreamingCursorRows > 0 || pConnectProps->iCscEnable) {
            RS_LOG_TRACE("RSCNN",
                "UseDeclareFetch=1 overriding StreamingCursorRows=%d -> 0, CscEnable=%d -> 0",
                pConnectProps->iStreamingCursorRows, pConnectProps->iCscEnable);
        }
        pConnectProps->iStreamingCursorRows = 0;
        pConnectProps->iCscEnable = 0;
        // FetchRefCursor is intentionally left untouched so refcursor CALLs on
        // this connection keep their normal auto-expansion behavior. Portal
        // eligibility is decided per statement in the execution path (the portal
        // gate no longer depends on the connection-wide FetchRefCursor flag), so
        // UseDeclareFetch=1 activates on its own without changing refcursor handling.

        if (pConnectProps->iFetchSize <= 0) {
            pConnectProps->iFetchSize = RS_DEFAULT_FETCH_SIZE;
        }
    }
}

/*====================================================================================================================================================*/

/**
 * @brief Copies the supplied connection string to an output buffer.
 * @param szConnStrIn Input connection string.
 * @param cbConnStrIn Input length in bytes or SQL_NTS; any other negative
 *                    value copies nothing.
 * @param szConnStrOut Output buffer, or NULL for a length inquiry.
 * @param cbConnStrOut Output buffer size in bytes.
 * @param pTruncated Receives whether the output was truncated. A NULL output
 *                   buffer is never truncated; a zero-length buffer is.
 * @return Full input length in bytes, excluding the null terminator.
 */
size_t RS_copyDriverConnectInput(const SQLCHAR *szConnStrIn,
                                 SQLSMALLINT cbConnStrIn, SQLCHAR *szConnStrOut,
                                 SQLSMALLINT cbConnStrOut, bool *pTruncated) {
    size_t inputLen = 0;
    size_t copiedLen = 0;

    if (szConnStrIn) {
        if (cbConnStrIn == SQL_NTS) {
            inputLen = strlen((const char *)szConnStrIn);
        } else if (cbConnStrIn > 0) {
            inputLen = (size_t)cbConnStrIn;
        }
    }

    if (szConnStrOut && cbConnStrOut > 0) {
        copiedLen = (std::min)(inputLen, (size_t)cbConnStrOut - 1);
        memcpy(szConnStrOut, szConnStrIn, copiedLen);
        szConnStrOut[copiedLen] = '\0';
    }

    if (pTruncated) {
        *pTruncated = szConnStrOut != NULL && inputLen > copiedLen;
    }
    return inputLen;
}

/**
 * @brief Copies a supplied wide connection string to a wide output buffer
 * in SQLWCHAR units without character set conversion.
 *
 * The unit width is 2 or 4 bytes as selected by unicodeType.
 *
 * @param wszConnStrIn Wide input connection string.
 * @param cchConnStrIn Input length in characters, or SQL_NTS. Any other
 * negative value causes no input to be copied.
 * @param wszConnStrOut Wide output buffer. NULL performs a length inquiry.
 * @param cchConnStrOut Output buffer capacity in characters.
 * @param pTruncated Receives whether output was truncated. A NULL output
 * buffer is never truncated. A zero length output buffer is truncated.
 * @param unicodeType SQL_DD_CP_UTF16 or SQL_DD_CP_UTF32, the width of one
 * SQLWCHAR unit in the supplied and output buffers.
 * @return Full input length in characters, excluding the terminator.
 */
size_t RS_copyDriverConnectInputW(const SQLWCHAR *wszConnStrIn,
                                  SQLSMALLINT cchConnStrIn,
                                  SQLWCHAR *wszConnStrOut,
                                  SQLSMALLINT cchConnStrOut, bool *pTruncated,
                                  int unicodeType) {
    size_t inputLen = 0;
    size_t copiedLen = 0;

    // Measurement and copy use the same unit size.
    const size_t unitSize = sizeofSQLWCHAR(unicodeType);

    if (wszConnStrIn) {
        if (cchConnStrIn == SQL_NTS) {
            inputLen =
                sqlwcsnlen_cap(wszConnStrIn, kSQLWCHAR_SCAN_CAP, unicodeType);
        } else if (cchConnStrIn > 0) {
            inputLen = (size_t)cchConnStrIn;
        }
    }

    if (wszConnStrOut && cchConnStrOut > 0) {
        copyAndTerminateSqlwchar(wszConnStrOut, (size_t)cchConnStrOut,
                                 wszConnStrIn, inputLen, unitSize, &copiedLen);
    }

    if (pTruncated) {
        *pTruncated = wszConnStrOut != NULL && inputLen > copiedLen;
    }
    return inputLen;
}

/**
 * @brief Builds the completed connection string after a dialog was shown.
 * @param pConnectProps Connection properties selected by the dialog.
 * @param szConnStrOut Output buffer, or NULL for a length inquiry.
 * @param cbConnStrOut Output buffer size in bytes.
 * @return Full output length in bytes, excluding the null terminator.
 */
size_t RS_buildDriverConnectOutput(RS_CONNECT_PROPS_INFO *pConnectProps,
                                   SQLCHAR *szConnStrOut,
                                   SQLSMALLINT cbConnStrOut) {
    size_t actualOutputLen = 0;
    const char *pKeyword = NULL;

    if (szConnStrOut && cbConnStrOut > 0) {
        *szConnStrOut = '\0';
    }

    if (pConnectProps->szDSN[0]) {
        if (szConnStrOut && cbConnStrOut > 0) {
            strncat((char *)szConnStrOut,
                    "DSN=", cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, pConnectProps->szDSN,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, ";",
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
        }
        actualOutputLen += strlen("DSN=") + strlen(pConnectProps->szDSN) + 1;
    }

    if (pConnectProps->szDriver[0]) {
        if (szConnStrOut && cbConnStrOut > 0) {
            strncat((char *)szConnStrOut,
                    "Driver=", cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, pConnectProps->szDriver,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, ";",
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
        }
        actualOutputLen +=
            strlen("Driver=") + strlen(pConnectProps->szDriver) + 1;
    }

    if (pConnectProps->szDatabase[0]) {
        pKeyword = pConnectProps->iDatabaseKeyWordType == SHORT_NAME_KEYWORD
                       ? "DB="
                       : "Database=";
        if (szConnStrOut && cbConnStrOut > 0) {
            strncat((char *)szConnStrOut, pKeyword,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, pConnectProps->szDatabase,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, ";",
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
        }
        actualOutputLen +=
            strlen(pKeyword) + strlen(pConnectProps->szDatabase) + 1;
    }

    actualOutputLen += RS_appendSuppliedCredentialsToConnStr(
        pConnectProps, (char *)szConnStrOut, (size_t)cbConnStrOut);

    if (pConnectProps->szHost[0]) {
        pKeyword = pConnectProps->iHostNameKeyWordType == SHORT_NAME_KEYWORD
                       ? "Server="
                       : "HostName=";
        if (szConnStrOut && cbConnStrOut > 0) {
            strncat((char *)szConnStrOut, pKeyword,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, pConnectProps->szHost,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, ";",
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
        }
        actualOutputLen += strlen(pKeyword) + strlen(pConnectProps->szHost) + 1;
    }

    if (pConnectProps->szPort[0]) {
        pKeyword = pConnectProps->iPortKeyWordType == SHORT_NAME_KEYWORD
                       ? "Port="
                       : "PortNumber=";
        if (szConnStrOut && cbConnStrOut > 0) {
            strncat((char *)szConnStrOut, pKeyword,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, pConnectProps->szPort,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, ";",
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
        }
        actualOutputLen += strlen(pKeyword) + strlen(pConnectProps->szPort) + 1;
    }

    // A reconnect with this string must resolve the same way: a named or strict
    // mode is echoed, a blank SSLMode= is kept so it still masks the DSN.
    const char *pEchoSslMode = NULL;
    if ((pConnectProps->iSslModeSource != RS_SSL_MODE_SOURCE_BUILT_IN_DEFAULT ||
         pConnectProps->iSslMismatchPolicy == PQ_SSL_MISMATCH_STRICT) &&
        pConnectProps->szSslMode[0]) {
        pEchoSslMode = pConnectProps->szSslMode;
    } else if (pConnectProps->connSslMode.has_value()) {
        pEchoSslMode = "";
    }

    if (pEchoSslMode) {
        if (szConnStrOut && cbConnStrOut > 0) {
            strncat((char *)szConnStrOut, "SSLMode=",
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, pEchoSslMode,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, ";",
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
        }
        actualOutputLen += strlen("SSLMode=") + strlen(pEchoSslMode) + 1;
    }

    // Without this, a reconnect with this string would turn the revocation check off.
    if (pConnectProps->szCheckCertRevocation[0]) {
        if (szConnStrOut && cbConnStrOut > 0) {
            strncat((char *)szConnStrOut, RS_CHECK_CERT_REVOCATION "=",
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, pConnectProps->szCheckCertRevocation,
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
            strncat((char *)szConnStrOut, ";",
                    cbConnStrOut - strlen((char *)szConnStrOut) - 1);
        }
        actualOutputLen += strlen(RS_CHECK_CERT_REVOCATION "=") +
                           strlen(pConnectProps->szCheckCertRevocation) + 1;
    }

    return actualOutputLen;
}

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLDriverConnect and SQLDriverConnectW.
// pDialogShown, when supplied, receives whether the driver dialog completed
// the connection.
SQLRETURN SQL_API RS_CONN_INFO::RS_SQLDriverConnect(SQLHDBC            phdbc,
                                    SQLHWND           hwnd,
                                    SQLCHAR           *szConnStrIn,
                                    SQLSMALLINT       cbConnStrIn,
                                    SQLCHAR           *szConnStrOut,
                                    SQLSMALLINT       cbConnStrOut,
                                    SQLSMALLINT       *pcbConnStrOut,
                                    SQLUSMALLINT       hDriverCompletion,
                                    bool              *pDialogShown)
{
    SQLRETURN rc = SQL_SUCCESS;
#ifdef WIN32
    short iRet;
#endif
    int   iPrompt = FALSE;
    RS_CONNECT_PROPS_INFO *pConnectProps;
    size_t actualOutputLen = 0;
    size_t copiedOutputLen = 0;
    bool outputTruncated = false;

    if (pDialogShown) {
        *pDialogShown = false;
    }

    if(!VALID_HDBC(phdbc))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }
    else
    {
        RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;

        // Clear error list
        pConn->pErrorList = clearErrorList(pConn->pErrorList);

        RS_LOG_TRACE("RSCNN", "RS_SQLDriverConnect: processing connection string");

        // Check if connection is already open
        if (pConn->isConnectionOpen()) {
            addError(&pConn->pErrorList, "08002", "Connection name in use", 0,
                     NULL);
            rc = SQL_ERROR;
            goto error;
        }

        if ((hDriverCompletion        != SQL_DRIVER_COMPLETE)
            &&(hDriverCompletion    != SQL_DRIVER_PROMPT)
            && (hDriverCompletion    != SQL_DRIVER_COMPLETE_REQUIRED)
            && (hDriverCompletion    != SQL_DRIVER_NOPROMPT))
        {
            addError(&pConn->pErrorList,"HY110", "Invalid driver completion option", 0, NULL);
            rc = SQL_ERROR;
            goto error;
        }
        // Validate StringLength1 and BufferLength
        if (((cbConnStrIn != SQL_NTS) && (cbConnStrIn < 0)) ||
            (cbConnStrOut < 0)) {
            addError(&pConn->pErrorList, "HY090",
                     "Invalid string or buffer length", 0, NULL);
            rc = SQL_ERROR;
            goto error;
        }

        pConnectProps = pConn->pConnectProps;
        pConn->resetConnectProps();

        if ((szConnStrIn == NULL) || (!cbConnStrIn) ||
            ((cbConnStrIn == SQL_NTS) && (!szConnStrIn[0])))
        {
            iPrompt = TRUE;
        }

        // Parse the input string for DSN
        pConn->parseConnectString((char *)szConnStrIn, cbConnStrIn, FALSE , TRUE);

        // Read reg using DSN
        pConn->readMoreConnectPropsFromRegistry(TRUE);

        // Parse the input string for all
        pConn->parseConnectString((char *)szConnStrIn, cbConnStrIn, TRUE , FALSE);

        if(hDriverCompletion == SQL_DRIVER_NOPROMPT)
            iPrompt = FALSE;
        else
        {
            if(pConnectProps->szPort[0] == '\0' || pConnectProps->szDatabase[0] == '\0')
            {
                iPrompt = TRUE;
            }
        }

        if (pDialogShown) {
            *pDialogShown = iPrompt != FALSE;
        }

        if(iPrompt)
        {
#ifdef WIN32
            if(hwnd == NULL)
            {
                addError(&pConn->pErrorList,"HY092", "Invalid attribute/option identifier", 0, NULL);
                rc = SQL_ERROR;
                goto error;
            }

            iRet = (short)DialogBoxParam((HINSTANCE)gRsGlobalVars.hModule,
                                             MAKEINTRESOURCE(DRIVER_CONNECT_DIALOG), (HWND) hwnd,
                                             (DLGPROC) driverConnectProcLoop, (LPARAM)phdbc);


            if(iRet == -1)
            {
                addError(&pConn->pErrorList,"HY000", "Dialog couldn't created", 0, NULL);
                rc = SQL_ERROR;
                goto error;
            }
            else
            if(iRet == DRV_CONNECT_DLG_ERROR)
                rc = SQL_ERROR;
            else
            if (!iRet)
                rc = SQL_NO_DATA_FOUND;
            else
                rc = SQL_SUCCESS;
#endif
#if defined LINUX
            addError(&pConn->pErrorList,"HY000", "Dialog couldn't created", 0, NULL);
            rc = SQL_ERROR;
            goto error;
#endif

            if(rc != SQL_SUCCESS)
                goto error;
        }
        else
        {
            if (pConnectProps->szDSN[0] != '\0')
            {
                pConn->iInternal = TRUE;
                rc = RS_CONN_INFO::RS_SQLConnect(phdbc, (SQLCHAR *)(pConnectProps->szDSN), SQL_NTS, (SQLCHAR *)(pConnectProps->szUser), SQL_NTS, (SQLCHAR *)(pConnectProps->szPassword), SQL_NTS);
                pConn->iInternal = FALSE;
            }
            else
            {
				// Check for AuthProfile
				rc = pConn->readAuthProfile(TRUE);
				if (rc == SQL_ERROR)
				{
					goto error;
				}

                applyUseDeclareFetchExclusivity(pConnectProps);

                /* DSN less connection
                */
				if (pConnectProps->szPort[0] == '\0')
					strncpy(pConnectProps->szPort, DEFAULT_PORT, sizeof(pConnectProps->szPort));

                if(pConnectProps->szHost[0] == '\0')
                {
                    // When host is empty, the workgroup or cluster ID must be present. With managed VPC value
                    // the parameters should be supplied in order to identify the corrent instance to connect to.
                    // If managed VPC is not supplied, the parameters should present because we are making serverless
                    // connection using the GetClusterCredentials API.
                    if ((pConnectProps->pIamProps->szClusterId[0] == '\0') &&
                        (pConnectProps->pIamProps->szWorkGroup[0] == '\0'))
                    {
                        addError(
                            &pConn->pErrorList,
                            "HY000",
                            "Required keyword ClusterID or Workgroup not found in connection string for managed VPC connection",
                            0,
                            NULL
                        );
                        rc = SQL_ERROR;
                    }
                    else {
                        rc = doConnection(pConn);
                    }
                }
                else if (pConnectProps->szDatabase[0] == '\0') {
                    addError(&pConn->pErrorList, "HY000", "Required keyword Database not found in connection string", 0, NULL);
                    rc = SQL_ERROR;
                }
                else
                {
                    rc = doConnection(pConn);
                }
            }

            if (rc != SQL_SUCCESS)
                goto error;
        }

        if (iPrompt) {
            actualOutputLen = RS_buildDriverConnectOutput(
                pConnectProps, szConnStrOut, cbConnStrOut);
            if (szConnStrOut && cbConnStrOut > 0) {
                copiedOutputLen = strlen((char *)szConnStrOut);
            }
            // A NULL output buffer is a length inquiry, never a truncation.
            outputTruncated =
                szConnStrOut != NULL && actualOutputLen > copiedOutputLen;
        } else {
            actualOutputLen = RS_copyDriverConnectInput(
                szConnStrIn, cbConnStrIn, szConnStrOut, cbConnStrOut,
                &outputTruncated);
        }

        if (pcbConnStrOut) {
            *pcbConnStrOut = (SQLSMALLINT)(std::min)(
                actualOutputLen,
                (size_t)(std::numeric_limits<SQLSMALLINT>::max)());
        }

        if (outputTruncated) {
            rc = SQL_SUCCESS_WITH_INFO;
            addError(&pConn->pErrorList, "01004",
                     "String data, right truncated", 0, NULL);
        }
    }

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Unicode version of SQLDriverConnect.
//
SQLRETURN SQL_API SQLDriverConnectW(SQLHDBC             phdbc,
                                    SQLHWND             hwnd,
                                    SQLWCHAR*            wszConnStrIn,
                                    SQLSMALLINT         cchConnStrIn,
                                    SQLWCHAR*            wszConnStrOut,
                                    SQLSMALLINT         cchConnStrOut,
                                    SQLSMALLINT*        pcchConnStrOut,
                                    SQLUSMALLINT        hDriverCompletion)
{
    SQLRETURN rc = SQL_ERROR;
    char *szConnStrIn = NULL;
    size_t szConnStrInLen = 0;
    size_t copiedChars = 0;
    bool truncation = false;
    size_t totalCharsNeeded = 0;
    RS_CONN_INFO *pConn = nullptr;

    beginApiMutex(NULL, phdbc);
    startLogChangeW(phdbc, nullptr, 0, wszConnStrIn, cchConnStrIn);

    if (IS_TRACE_LEVEL_API_CALL()) {
        TraceSQLDriverConnectW(FUNC_CALL, 0, phdbc, hwnd, wszConnStrIn,
                               cchConnStrIn, wszConnStrOut, cchConnStrOut,
                               pcchConnStrOut, hDriverCompletion);
    }

    auto traceGuard = make_scope_exit([&]() noexcept {
        szConnStrIn = (char *)rs_free(szConnStrIn);
        if (truncation && pConn) {
            addError(&pConn->pErrorList, "01004", "String truncation occured.",
                     0, NULL);
        }

        if (IS_TRACE_LEVEL_API_CALL()) {
            TraceSQLDriverConnectW(FUNC_RETURN, rc, phdbc, hwnd, wszConnStrIn,
                                   cchConnStrIn, wszConnStrOut, copiedChars,
                                   pcchConnStrOut, hDriverCompletion);
        }
        finishLogChange(phdbc, rc);

        endApiMutex(NULL, phdbc);
    });

    if (!VALID_HDBC(phdbc)) {
        rc = SQL_INVALID_HANDLE;
        return rc;
    }

    pConn = (RS_CONN_INFO *)phdbc;

    // Start this call with an empty diagnostic list so the checks below do
    // not stack on records left by the previous call on this handle.
    pConn->pErrorList = clearErrorList(pConn->pErrorList);

    // Validate the input length before it is used for conversion or copying.
    if (cchConnStrIn != SQL_NTS && cchConnStrIn < 0) {
        addError(&pConn->pErrorList, "HY090",
                 "Invalid string or buffer length", 0, NULL);
        rc = SQL_ERROR;
        return rc;
    }

    // Resolve the client character width once for this call so the input
    // conversion and the output copy agree.
    const int unicodeType = get_app_unicode_type();

    // Convert input connection string (W -> UTF-8)
    szConnStrInLen = sqlwchar_to_utf8_alloc(wszConnStrIn, cchConnStrIn,
                                            &szConnStrIn, unicodeType);

    if (wszConnStrIn && cchConnStrIn != 0 && szConnStrInLen == 0 &&
        szConnStrIn == NULL) {
        addError(&pConn->pErrorList, "HY001",
                 "Memory allocation failure converting connection string", 0,
                 NULL);
        rc = SQL_ERROR;
        return rc; // traceGuard will fire
    }

    // Sanity checks on output buffer length
    if (wszConnStrOut && cchConnStrOut < 0) {
        // HY090: Invalid buffer length
        addError(&pConn->pErrorList, "HY090",
                 "Invalid buffer length specified (must be >= 0)", 0, NULL);
        rc = SQL_ERROR;
        return rc;
    }

    // The UTF-8 input is null terminated, so it is passed as SQL_NTS. The
    // output is produced below, so no output buffer is passed down.
    bool dialogShown = false;

    rc = RS_CONN_INFO::RS_SQLDriverConnect(
        phdbc, hwnd, (SQLCHAR *)szConnStrIn,
        (SQLSMALLINT)(szConnStrIn ? SQL_NTS : 0), NULL, 0, NULL,
        hDriverCompletion, &dialogShown);

    if (SQL_SUCCEEDED(rc)) {
        if (!dialogShown) {
            // No dialog: copy the wide input in SQLWCHAR units.
            totalCharsNeeded = RS_copyDriverConnectInputW(
                wszConnStrIn, cchConnStrIn, wszConnStrOut, cchConnStrOut,
                &truncation, unicodeType);
            if (wszConnStrOut && cchConnStrOut > 0) {
                copiedChars =
                    (std::min)(totalCharsNeeded, (size_t)cchConnStrOut - 1);
            }
        } else {
            // Dialog shown: build the string from the selected properties
            // and convert it to the wide form.
            const SQLSMALLINT ansiBufSize =
                (std::numeric_limits<SQLSMALLINT>::max)() - 1;
            std::vector<char> szConnStrOut(ansiBufSize + 1, 0);

            RS_buildDriverConnectOutput(pConn->pConnectProps,
                                        (SQLCHAR *)szConnStrOut.data(),
                                        ansiBufSize);
            size_t bytesAvailable = strlen(szConnStrOut.data());

            if (wszConnStrOut && cchConnStrOut > 0) {
                copiedChars = utf8_to_sqlwchar_str(
                    szConnStrOut.data(), bytesAvailable, wszConnStrOut,
                    cchConnStrOut, &totalCharsNeeded, unicodeType);

                if (copiedChars < totalCharsNeeded) {
                    truncation = true;
                }
            } else if (wszConnStrOut != NULL && cchConnStrOut == 0) {
                // A non-NULL zero-length buffer is reported as truncated.
                truncation = true;
            }

            if (totalCharsNeeded == 0) {
                totalCharsNeeded = utf8_to_sqlwchar_strlen(
                    szConnStrOut.data(), bytesAvailable, unicodeType);
            }
        }

        if (truncation) {
            rc = SQL_SUCCESS_WITH_INFO;
        }

        if (pcchConnStrOut) {
            *pcchConnStrOut = (SQLSMALLINT)(std::min)(
                totalCharsNeeded,
                (size_t)(std::numeric_limits<SQLSMALLINT>::max)());
        }
    } else if (pcchConnStrOut) {
        // Error path: provide a best-effort length hint from the wide input.
        size_t estimatedLen = RS_copyDriverConnectInputW(
            wszConnStrIn, cchConnStrIn, NULL, 0, NULL, unicodeType);
        *pcchConnStrOut = (SQLSMALLINT)(std::min)(
            estimatedLen, (size_t)(std::numeric_limits<SQLSMALLINT>::max)());
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLBrowseConnect supports an iterative method of discovering and enumerating the attributes and attribute values required to connect 
// to a data source. Each call to SQLBrowseConnect returns successive levels of attributes and attribute values. 
// When all levels have been enumerated, a connection to the data source is completed and a complete connection string is returned by 
// SQLBrowseConnect. A return code of SQL_SUCCESS or SQL_SUCCESS_WITH_INFO indicates that all connection information has been specified 
// and the application is now connected to the data source.
//
SQLRETURN SQL_API SQLBrowseConnect(SQLHDBC          phdbc,
                                    SQLCHAR       *szConnStrIn,
                                    SQLSMALLINT   cbConnStrIn,
                                    SQLCHAR       *szConnStrOut,
                                    SQLSMALLINT   cbConnStrOut,
                                    SQLSMALLINT   *pcbConnStrOut)
{
    SQLRETURN rc;

    beginApiMutex(NULL, phdbc);
    if (browseStartsNow(phdbc)) {
        startLogChange(phdbc, nullptr, 0, szConnStrIn, cbConnStrIn);
    }

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLBrowseConnect(FUNC_CALL, 0, phdbc, szConnStrIn, cbConnStrIn, szConnStrOut, cbConnStrOut, pcbConnStrOut);

    rc = RS_CONN_INFO::RS_SQLBrowseConnect(phdbc, szConnStrIn, cbConnStrIn, szConnStrOut, cbConnStrOut, pcbConnStrOut);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLBrowseConnect(FUNC_RETURN, rc, phdbc, szConnStrIn, cbConnStrIn, szConnStrOut, cbConnStrOut, pcbConnStrOut);
    finishLogChange(phdbc, rc);

    endApiMutex(NULL, phdbc);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLBrowseConnect and SQLBrowseConnectW.
//
SQLRETURN SQL_API RS_CONN_INFO::RS_SQLBrowseConnect(SQLHDBC          phdbc,
                                    SQLCHAR       *szConnStrIn,
                                    SQLSMALLINT   cbConnStrIn,
                                    SQLCHAR       *szConnStrOut,
                                    SQLSMALLINT   cbConnStrOut,
                                    SQLSMALLINT   *pcbConnStrOut)
{
    SQLRETURN   rc = SQL_SUCCESS;
    int  iNeedMoreData = 0;      
    char *pszBrowseConnectInStr = NULL;
    char *pConnStr;
    RS_CONNECT_PROPS_INFO *pConnectProps;
    size_t actualOutputLen = 0;

    if(!VALID_HDBC(phdbc))
    {
        rc = SQL_INVALID_HANDLE;
        return rc;
    }
    RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;

    // Clear error list
    pConn->pErrorList = clearErrorList(pConn->pErrorList);

    RS_LOG_TRACE("RSCNN", "RS_SQLBrowseConnect: processing connection string (iteration %d)",
                 pConn->iBrowseIteration + 1);

    // Check if connection is already open
    if (pConn->isConnectionOpen()) {
        addError(&pConn->pErrorList, "08002", "Connection name in use", 0, NULL);
        rc = SQL_ERROR;
        return rc;
    }

    // Validate input string length and output buffer length
    if (((cbConnStrIn != SQL_NTS) && (cbConnStrIn < 0) || (cbConnStrOut < 0)))
    {
        addError(&pConn->pErrorList, "HY090", "Invalid string or buffer length", 0, NULL);
        rc = SQL_ERROR;
        return rc;
    }

    pszBrowseConnectInStr = rs_strdup((char *)szConnStrIn, cbConnStrIn);
    pConnectProps = pConn->pConnectProps;

    if(pConn->iBrowseIteration == 0)
    {
        pConn->resetConnectProps();
        pConn->setConnectStr(pszBrowseConnectInStr);
    }
    else
        pConn->appendConnectStr(pszBrowseConnectInStr);

    // Free it bcoz we already copied it.
    pszBrowseConnectInStr = (char *)rs_free(pszBrowseConnectInStr);

    (pConn->iBrowseIteration)++;

    // A follow-up call: the settings come from the whole browse string, so a
    // DSN named by an earlier call still applies.
    if (pConn->iBrowseIteration > 1) {
        // End the previous call's change before this one replaces it.
        finishLogChange(phdbc, SQL_ERROR);
        startLogChange(phdbc, nullptr, 0, (SQLCHAR *)pConn->getConnectStr(), SQL_NTS);
    }

    pConnStr = pConn->getConnectStr();
    
    iNeedMoreData = RS_CONN_INFO::doesNeedMoreBrowseConnectStr(pConnStr, (char *)szConnStrOut, cbConnStrOut, pcbConnStrOut, pConn->iBrowseIteration, pConn);
    if (iNeedMoreData > 0) {
        rc = SQL_NEED_DATA;
        return rc;
    } else if (iNeedMoreData < 0) {
        addError(&pConn->pErrorList, "01S00",
                 "Invalid connection string attribute", 0, NULL);
        rc = SQL_ERROR;
        pConn->iBrowseIteration = 0;
        return rc;
    } else {
        pConn->iBrowseIteration = 0;
    }

    // Parse the input string for DSN
    pConn->parseConnectString(pConnStr, SQL_NTS, FALSE, TRUE);

    // Read reg using DSN
    pConn->readMoreConnectPropsFromRegistry(TRUE);

    // Parse the input string for all
    pConn->parseConnectString(pConnStr, SQL_NTS, TRUE, FALSE);

    if (pConnectProps->szDSN[0] != '\0')
    {
        pConn->iInternal = TRUE;
        rc = RS_CONN_INFO::RS_SQLConnect(phdbc, (SQLCHAR *)(pConnectProps->szDSN), SQL_NTS, (SQLCHAR *)(pConnectProps->szUser), SQL_NTS, (SQLCHAR *)(pConnectProps->szPassword), SQL_NTS);
        pConn->iInternal = FALSE;
    }
    else
    { 
        /* DSN less connection 
        */

        // Check for AuthProfile
        rc = pConn->readAuthProfile(TRUE);
        if (rc == SQL_ERROR)
        {
            return rc;
        }

        applyUseDeclareFetchExclusivity(pConnectProps);

        if(pConnectProps->szHost[0] == '\0'
            || pConnectProps->szPort[0] == '\0'
            || pConnectProps->szDatabase[0] == '\0'
            || pConnectProps->szUser[0] == '\0')
        {
            addError(&pConn->pErrorList,"HY000", "Required keyword(s) HOST/PORT/Database/UID does not found in connection string", 0, NULL);
            rc = SQL_ERROR;
        }
        else
        {
            rc = doConnection(pConn);
        }
    }

    if(rc != SQL_SUCCESS) {
        return rc;
    }

    if(pConnStr) {
        actualOutputLen = strlen(pConnStr);
    }

    if (pcbConnStrOut) {
        // Clamp to SHRT_MAX to avoid overflow UB on cast
        size_t req = actualOutputLen;
        if (req > SHRT_MAX) {
            req = SHRT_MAX;
        }
        *pcbConnStrOut = (SQLSMALLINT)req;
    }

    if (szConnStrOut && cbConnStrOut > 0) {
        // Always NUL-terminate the output buffer
        szConnStrOut[0] = '\0';
        // Copy up to cbConnStrOut - 1 chars and ensure NUL
        strncpy((char *)szConnStrOut, pConnStr ? pConnStr : "",
                cbConnStrOut - 1);
        szConnStrOut[cbConnStrOut - 1] = '\0';

        // If required length >= capacity (excluding NUL), it was truncated
        if (actualOutputLen >= (size_t)cbConnStrOut) {
            rc = SQL_SUCCESS_WITH_INFO;
            /* Optional but correct: 01004 for truncation */
            addError(&pConn->pErrorList, "01004",
                        "String data, right truncated", 0, NULL);
        }
    } else if (actualOutputLen > 0) {
        // Caller didn’t provide a buffer but wants length
        rc = SQL_SUCCESS_WITH_INFO;
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Unicode version of SQLBrowseConnect.
//
SQLRETURN SQL_API SQLBrowseConnectW(SQLHDBC      phdbc,
                                    SQLWCHAR*    wszConnStrIn,
                                    SQLSMALLINT  cchConnStrIn,
                                    SQLWCHAR*    wszConnStrOut,
                                    SQLSMALLINT  cchConnStrOut,
                                    SQLSMALLINT* pcchConnStrOut)
{
    SQLRETURN   rc = SQL_ERROR;
    char*       szConnStrIn   = nullptr;
    size_t      szConnStrInLen = 0;
    size_t      copiedChars   = 0;
    size_t      totalCharsNeeded = 0;
    bool        truncation    = false;
    RS_CONN_INFO* pConn       = nullptr;

    if (!VALID_HDBC(phdbc)) {
        return SQL_INVALID_HANDLE;
    }

    beginApiMutex(NULL, phdbc);
    if (browseStartsNow(phdbc)) {
        startLogChangeW(phdbc, nullptr, 0, wszConnStrIn, cchConnStrIn);
    }

    if (IS_TRACE_LEVEL_API_CALL()) {
        TraceSQLBrowseConnectW(FUNC_CALL, 0, phdbc,
                               wszConnStrIn, cchConnStrIn,
                               wszConnStrOut, cchConnStrOut,
                               pcchConnStrOut);
    }

    auto traceGuard = make_scope_exit([&]() noexcept {
        szConnStrIn = (char*)rs_free(szConnStrIn);

        if (truncation && pConn) {
            addError(&pConn->pErrorList,
                     "01004",
                     "String data, right truncation occurred.",
                     0,
                     NULL);
        }

        if (IS_TRACE_LEVEL_API_CALL()) {
            TraceSQLBrowseConnectW(FUNC_RETURN, rc, phdbc,
                                   wszConnStrIn, cchConnStrIn,
                                   wszConnStrOut,
                                   (SQLSMALLINT)copiedChars,
                                   pcchConnStrOut);
        }
        finishLogChange(phdbc, rc);

        endApiMutex(NULL, phdbc);
    });

    pConn = (RS_CONN_INFO*)phdbc;

    // ---- Input conversion: SQLWCHAR -> UTF-8 ----
    szConnStrInLen =
        sqlwchar_to_utf8_alloc(wszConnStrIn, cchConnStrIn, &szConnStrIn);

    if (wszConnStrIn && cchConnStrIn != 0 &&
        szConnStrInLen == 0 && szConnStrIn == nullptr) {
        addError(&pConn->pErrorList, "HY001",
                 "Memory allocation failure converting connection string", 0,
                 NULL);
        rc = SQL_ERROR;
        return rc;  // traceGuard will fire
    }

    // ---- Validate output buffer length ----
    if (wszConnStrOut && cchConnStrOut < 0) {
        addError(&pConn->pErrorList, "HY090",
                 "Invalid buffer length specified (must be >= 0)", 0, NULL);
        rc = SQL_ERROR;
        return rc;  // traceGuard will fire
    }

    // ---- Internal ANSI buffer for RS_SQLBrowseConnect ----
    // Make this independent of caller's buffer size so we always have
    // the full ANSI/UTF-8 connection string available.
    const SQLSMALLINT ansiBufSize =
        (std::numeric_limits<SQLSMALLINT>::max)() - 1;  // leave room for NUL
    std::vector<char> ansiOut(ansiBufSize + 1, 0);      // +1 for safety
    SQLSMALLINT ansiLength = 0;                         // bytes, excl. NUL

    rc = RS_CONN_INFO::RS_SQLBrowseConnect(
        phdbc,
        (SQLCHAR*)szConnStrIn,
        (SQLSMALLINT)szConnStrInLen,
        (SQLCHAR*)ansiOut.data(),
        ansiBufSize,
        &ansiLength);
    // Normalize ansiLength / bytesAvailable
    ansiLength = (std::max<SQLSMALLINT>)(ansiLength, 0);
    size_t bytesAvailable = (std::min<size_t>)(ansiLength, ansiBufSize);

    if (SQL_SUCCEEDED(rc) || rc == SQL_NEED_DATA) {
        // ---- Convert ANSI result into caller's wide buffer (if any) ----
        if (wszConnStrOut && cchConnStrOut > 0) {
            copiedChars = utf8_to_sqlwchar_str(
                ansiOut.data(),
                (SQLINTEGER)bytesAvailable,
                wszConnStrOut,
                cchConnStrOut,
                &totalCharsNeeded);

            if (copiedChars < totalCharsNeeded) {
                // Caller buffer too small -> truncation
                truncation = true;
                if (rc == SQL_SUCCESS) {
                    rc = SQL_SUCCESS_WITH_INFO;
                }
            }
        } else if (wszConnStrOut != nullptr && cchConnStrOut == 0) {
            // Non-NULL buffer pointer with zero size: truncation by spec
            truncation = true;
            if (rc == SQL_SUCCESS) {
                rc = SQL_SUCCESS_WITH_INFO;
            }
            // Don't touch wszConnStrOut; only report length below.
        } else {
            // wszConnStrOut == NULL: pure length inquiry
            // rc stays as returned by RS_SQLBrowseConnect (SUCCESS/NEED_DATA)
        }

        // ---- Report length in WCHARS (full output length, not truncated) ----
        if (pcchConnStrOut) {
            if (totalCharsNeeded == 0) {
                totalCharsNeeded = utf8_to_sqlwchar_strlen(
                    ansiOut.data(),
                    (SQLINTEGER)bytesAvailable);
            }
            *pcchConnStrOut = (SQLSMALLINT)totalCharsNeeded;
        }
    } else {
        // ---- Error path: provide best-effort length hint ----
        if (pcchConnStrOut) {
            size_t estimatedLen = 0;

            if (ansiLength > 0) {
                estimatedLen = utf8_to_sqlwchar_strlen(
                    ansiOut.data(),
                    (SQLINTEGER)bytesAvailable);
            } else if (szConnStrIn && szConnStrInLen > 0) {
                estimatedLen = utf8_to_sqlwchar_strlen(
                    szConnStrIn,
                    (SQLINTEGER)szConnStrInLen);
            }
            *pcchConnStrOut = (SQLSMALLINT)estimatedLen;
        }
    }

    return rc;
}

/*====================================================================================================================================================*/

/**
 * @brief Cancels the asynchronous executes still running on a connection's
 *        statements and waits for their threads, so no execute thread uses a
 *        statement or the connection after SQLDisconnect frees them.
 * @param pConn The connection; it must be valid.
 */
static void stopAsyncExecutes(RS_CONN_INFO *pConn)
{
    // Cancel every running execute before waiting for any, so one query that
    // a cancel does not stop does not hold back the other cancels.
    for(RS_STMT_INFO *curr = pConn->phstmtHead; curr != nullptr; curr = curr->pNext)
    {
        if(curr->pExecThread != nullptr
            && checkExecutingThread(curr) == SQL_STILL_EXECUTING)
        {
            libpqCancelQuery(curr);
        }
    }

    // A query that its cancel did not stop runs to its end before its thread
    // is joined.
    for(RS_STMT_INFO *curr = pConn->phstmtHead; curr != nullptr; curr = curr->pNext)
    {
        waitAndFreeExecThread(curr, TRUE);
    }
}

/*====================================================================================================================================================*/

/**
 * @brief Frees a connection's statements and explicit descriptors.
 *        SQLDisconnect calls it before it closes the connection. SQLFreeConnect
 *        calls it too, for an application that frees the handle without
 *        calling SQLDisconnect first.
 * @param pConn The connection; it must be valid.
 */
static void freeStatementsAndDescriptors(RS_CONN_INFO *pConn)
{
    RS_STMT_INFO *curr = pConn->phstmtHead;

    while(curr != nullptr)
    {
        RS_STMT_INFO *next = curr->pNext;

        RS_STMT_INFO::RS_SQLFreeStmt(curr, SQL_DROP, TRUE);

        curr = next;
    }

    pConn->phdescHead = releaseExplicitDescs(pConn->phdescHead);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLDisconnect closes the connection associated with a specific connection handle.
//
SQLRETURN  SQL_API SQLDisconnect(SQLHDBC phdbc)
{
    SQLRETURN rc = SQL_SUCCESS;

    beginApiMutex(NULL, phdbc);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLDisconnect(FUNC_CALL, 0, phdbc);

    if(!VALID_HDBC(phdbc))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }
    else
    {
        RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;

        // Clear error list
        pConn->pErrorList = clearErrorList(pConn->pErrorList);

        stopAsyncExecutes(pConn);

        // Free the statements the application left allocated, as the ODBC
        // spec requires, while the connection their results use is open. The
        // client-side cursor thread reads a statement's results, so it must
        // be done first.
        libpqWaitForCscThread(pConn);
        pConn->iFreeingForDisconnect = TRUE;
        freeStatementsAndDescriptors(pConn);
        pConn->iFreeingForDisconnect = FALSE;

        if(pConn->isConnectionOpen())
        {
            libpqDisconnect(pConn);

            // The socket is closed, so no server cursor is left. No statement
            // still on the connection may keep its cursor flags into a later
            // SQLConnect on this handle.
            if(pConn->pConnectProps->iUseDeclareFetch)
                libpqResetPortalsOnDisconnect(pConn);

            pConn->iStatus = RS_CLOSE_CONNECTION;
        }

        // Reset browse connect state so a subsequent SQLBrowseConnect
        // starts a fresh iteration (per ODBC spec, SQLDisconnect
        // returns the connection to an unconnected state). A browse left at
        // SQL_NEED_DATA ends its log change as a failed connect.
        if (pConn->iBrowseIteration > 0) {
            finishLogChange(phdbc, SQL_ERROR);
        }
        pConn->iBrowseIteration = 0;

        // No statement keeps the EnforceSingleStatement claim across a
        // disconnect, so a reused handle starts unclaimed.
        releaseConnectionClaim(pConn);
    }

error:

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLDisconnect(FUNC_RETURN, rc, phdbc);

    endApiMutex(NULL, phdbc);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// In ODBC 3.x, the ODBC 2.0 function SQLFreeConnect has been replaced by SQLFreeHandle. 
//
SQLRETURN  SQL_API SQLFreeConnect(SQLHDBC phdbc)
{
    SQLRETURN rc;
    RS_ENV_INFO *pEnv = (phdbc) ? ((RS_CONN_INFO *)phdbc)->phenv : NULL;

    beginApiMutex(pEnv, NULL);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFreeConnect(FUNC_CALL, 0, phdbc);

    rc = RS_CONN_INFO::RS_SQLFreeConnect(phdbc);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFreeConnect(FUNC_RETURN, rc, phdbc);

    endApiMutex(pEnv, NULL);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLFreeConnect and SQLFreeHandle.
//
SQLRETURN  SQL_API RS_CONN_INFO::RS_SQLFreeConnect(SQLHDBC phdbc)
{
    SQLRETURN rc = SQL_SUCCESS;

    if(!VALID_HDBC(phdbc))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }
    else
    {
        RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;

        // Clear error list
        pConn->pErrorList = clearErrorList(pConn->pErrorList);

        // A browse left at SQL_NEED_DATA ends its log change as a failed
        // connect, as SQLDisconnect does.
        if (pConn->iBrowseIteration > 0) {
            finishLogChange(phdbc, SQL_ERROR);
        }

        // Usually SQLDisconnect has already freed them.
        freeStatementsAndDescriptors(pConn);

        libpqFreeConnect(pConn);

        // Remove from HENV list
        removeConnection(pConn);

        // Reset values, in case application use it again
        pConn->phenv=NULL;

        // Free connection props
        if(pConn->pConnectProps != NULL)
        {
            pConn->pConnectProps->pConnectStr = (char *)rs_free(pConn->pConnectProps->pConnectStr);
            pConn->pConnectProps->pInitializationString = (char *)rs_free(pConn->pConnectProps->pInitializationString);
            if(pConn->pConnectProps->pIamProps)
            {
              pConn->pConnectProps->pIamProps->pszJwt = (char *)rs_free(pConn->pConnectProps->pIamProps->pszJwt);
              pConn->pConnectProps->pIamProps = (RS_IAM_CONN_PROPS_INFO *)rs_free(pConn->pConnectProps->pIamProps);
            }

            if(pConn->pConnectProps->pHttpsProps)
              pConn->pConnectProps->pHttpsProps = (RS_PROXY_CONN_PROPS_INFO *)rs_free(pConn->pConnectProps->pHttpsProps);

			if (pConn->pConnectProps->pTcpProxyProps)
				pConn->pConnectProps->pTcpProxyProps = (RS_TCP_PROXY_CONN_PROPS_INFO *)rs_free(pConn->pConnectProps->pTcpProxyProps);

            delete pConn->pConnectProps;
            pConn->pConnectProps = NULL;
        }

        // Free connection attr
        if(pConn->pConnAttr != NULL)
        {
            pConn->pConnAttr->pCurrentCatalog = (char *)rs_free(pConn->pConnAttr->pCurrentCatalog);
            pConn->pConnAttr->pTraceFile = (char *)rs_free(pConn->pConnAttr->pTraceFile);
            pConn->pConnAttr->pTranslateLib = (char *)rs_free(pConn->pConnAttr->pTranslateLib);

            delete pConn->pConnAttr;
            pConn->pConnAttr = NULL;
        }

        // Release cmd buffer
        releasePaStrBuf(pConn->pCmdBuf);
        pConn->pCmdBuf = (struct _RS_STR_BUF *)rs_free(pConn->pCmdBuf);

        // Delete API mutex
        rsDestroyMutex(pConn->hApiMutex);
        pConn->hApiMutex = NULL;

        // Delete statement list mutex
        rsDestroyMutex(pConn->hStmtListMutex);
        pConn->hStmtListMutex = NULL;

        // Delete sem
        rsDestroySem(pConn->hSemMultiStmt);
        pConn->hSemMultiStmt = NULL;

        // Free connection
        if (pConn != NULL) {
          delete pConn;
          pConn = NULL;
          phdbc = NULL;
        }
    }

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// In ODBC 3.x, the ODBC 2.0 function SQLFreeEnv has been replaced by SQLFreeHandle.
//
SQLRETURN  SQL_API SQLFreeEnv(SQLHENV phenv)
{
    SQLRETURN rc;

    beginApiMutex(NULL, NULL);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFreeEnv(FUNC_CALL, 0, phenv);

    rc = RS_ENV_INFO::RS_SQLFreeEnv(phenv);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFreeEnv(FUNC_RETURN, rc, phenv);

    endApiMutex(NULL, NULL);

#if defined LINUX 
    sharedObjectDetach();
#endif

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLFreeEnv and SQLFreeHandle.
//
SQLRETURN  SQL_API RS_ENV_INFO::RS_SQLFreeEnv(SQLHENV phenv)
{
    SQLRETURN rc = SQL_SUCCESS;

    if(!VALID_HENV(phenv))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }
    else
    {
        RS_ENV_INFO *pEnv = (RS_ENV_INFO *)phenv;
        RS_CONN_INFO *curr;

        // Clear error list
        pEnv->pErrorList = clearErrorList(pEnv->pErrorList);

        // Disconnect/free connection
        curr = pEnv->phdbcHead;
        while(curr != NULL)
        {
            RS_CONN_INFO *next = curr->pNext;

            SQLDisconnect(curr);
            SQLFreeConnect(curr);

            curr = next;
        }

        // Free HENV mutex
        rsDestroyMutex(pEnv->hApiMutex);
        pEnv->hApiMutex = NULL;

        // Free env
        if (pEnv->pEnvAttr != NULL) {
          delete pEnv->pEnvAttr;
          pEnv->pEnvAttr = NULL;
        }

        if (pEnv != NULL) {
          delete pEnv;
          pEnv = NULL;
          phenv = NULL;
        }
    }

//    dumpMemLeak();

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLAllocHandle allocates an environment, connection, statement, or descriptor handle.
//
SQLRETURN  SQL_API SQLAllocHandle(SQLSMALLINT hHandleType,
                                    SQLHANDLE pInputHandle, 
                                    SQLHANDLE *ppOutputHandle)
{
    SQLRETURN       rc;
    
#if defined LINUX 
    if(hHandleType == SQL_HANDLE_ENV)
        sharedObjectAttach();
#endif

    if(hHandleType == SQL_HANDLE_ENV)
        beginApiMutex(NULL, NULL);
    else
    if(hHandleType == SQL_HANDLE_DBC)
        beginApiMutex(pInputHandle, NULL);
    else
    if(hHandleType == SQL_HANDLE_STMT)
        beginApiMutex(NULL, pInputHandle);
    else
    if(hHandleType == SQL_HANDLE_DESC)
        beginApiMutex(NULL, pInputHandle);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLAllocHandle(FUNC_CALL, 0, hHandleType, pInputHandle, ppOutputHandle);

    rc = RS_SQLAllocHandle(hHandleType, pInputHandle, ppOutputHandle);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLAllocHandle(FUNC_RETURN, rc, hHandleType, pInputHandle, ppOutputHandle);

    if(hHandleType == SQL_HANDLE_ENV)
        endApiMutex(NULL, NULL);
    else
    if(hHandleType == SQL_HANDLE_DBC)
        endApiMutex(pInputHandle, NULL);
    else
    if(hHandleType == SQL_HANDLE_STMT)
        endApiMutex(NULL, pInputHandle);
    else
    if(hHandleType == SQL_HANDLE_DESC)
        endApiMutex(NULL, pInputHandle);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Call appropriate allocation function depend on handle type.
//
SQLRETURN  SQL_API RS_SQLAllocHandle(SQLSMALLINT hHandleType,
                                    SQLHANDLE pInputHandle, 
                                    SQLHANDLE *ppOutputHandle)
{
    SQLRETURN       rc;
    
    if(hHandleType == SQL_HANDLE_ENV)
        rc = RS_ENV_INFO::RS_SQLAllocEnv(ppOutputHandle);
    else
    if(hHandleType == SQL_HANDLE_DBC)
        rc = RS_ENV_INFO::RS_SQLAllocConnect(pInputHandle,ppOutputHandle);
    else
    if(hHandleType == SQL_HANDLE_STMT)
        rc = RS_CONN_INFO::RS_SQLAllocStmt(pInputHandle,ppOutputHandle);
    else
    if(hHandleType == SQL_HANDLE_DESC)
        rc = RS_DESC_INFO::RS_SQLAllocDesc(pInputHandle,ppOutputHandle);
    else
        rc = SQL_ERROR;

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLFreeHandle frees resources associated with a specific environment, connection, statement, or descriptor handle.
//
SQLRETURN  SQL_API SQLFreeHandle(SQLSMALLINT hHandleType, 
                                 SQLHANDLE pHandle)
{
    SQLRETURN       rc;
    RS_ENV_INFO *pEnv = NULL;
    RS_CONN_INFO  *pConn = NULL;

    // SQLDisconnect frees a connection's statements and explicit descriptors,
    // so a handle kept after it is not read.
    if((hHandleType == SQL_HANDLE_STMT || hHandleType == SQL_HANDLE_DESC)
        && !isLiveHandle(pHandle, hHandleType))
    {
        if(IS_TRACE_LEVEL_API_CALL())
        {
            TraceSQLFreeHandle(FUNC_CALL, 0, hHandleType, pHandle);
            TraceSQLFreeHandle(FUNC_RETURN, SQL_INVALID_HANDLE, hHandleType, pHandle);
        }
        return SQL_INVALID_HANDLE;
    }

    if(hHandleType == SQL_HANDLE_ENV)
        beginApiMutex(NULL, NULL);
    else
    if(hHandleType == SQL_HANDLE_DBC)
    {
        pEnv = (pHandle) ? ((RS_CONN_INFO  *)pHandle)->phenv : NULL;
        beginApiMutex(pEnv, NULL);
    }
    else
    if(hHandleType == SQL_HANDLE_STMT)
    {
        pConn = (pHandle) ? ((RS_STMT_INFO  *)pHandle)->phdbc : NULL;
        beginApiMutex(NULL, pConn);
    }
    else
    if(hHandleType == SQL_HANDLE_DESC)
    {
        pConn = (pHandle) ? ((RS_DESC_INFO  *)pHandle)->phdbc : NULL;
        beginApiMutex(NULL, pConn);
    }

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFreeHandle(FUNC_CALL, 0, hHandleType, pHandle);

    rc = RS_SQLFreeHandle(hHandleType, pHandle);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFreeHandle(FUNC_RETURN, rc, hHandleType, pHandle);

    if(hHandleType == SQL_HANDLE_ENV)
        endApiMutex(NULL, NULL);
    else
    if(hHandleType == SQL_HANDLE_DBC)
    {
        endApiMutex(pEnv, NULL);
    }
    else
    if(hHandleType == SQL_HANDLE_STMT)
    {
        endApiMutex(NULL, pConn);
    }
    else
    if(hHandleType == SQL_HANDLE_DESC)
    {
        endApiMutex(NULL, pConn);
    }

#if defined LINUX 
    if(hHandleType == SQL_HANDLE_ENV)
        sharedObjectDetach();
#endif

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Free the handle depending upon the handle type.
//
SQLRETURN  SQL_API RS_SQLFreeHandle(SQLSMALLINT hHandleType, 
                                    SQLHANDLE pHandle)
{
    SQLRETURN       rc;
 
    if(hHandleType == SQL_HANDLE_ENV)
        rc = RS_ENV_INFO::RS_SQLFreeEnv(pHandle);
    else
    if(hHandleType == SQL_HANDLE_DBC)
        rc = RS_CONN_INFO::RS_SQLFreeConnect(pHandle);
    else
    if(hHandleType == SQL_HANDLE_STMT)
        rc = RS_STMT_INFO::RS_SQLFreeStmt(pHandle,SQL_DROP, FALSE);
    else
    if(hHandleType == SQL_HANDLE_DESC)
        rc = RS_DESC_INFO::RS_SQLFreeDesc(pHandle);
    else
        rc = SQL_ERROR;

    return rc;
}

/*====================================================================================================================================================*/


//---------------------------------------------------------------------------------------------------------igarish
// In ODBC 3.x, the ODBC 2.x function SQLAllocStmt has been replaced by SQLAllocHandle. 
//
SQLRETURN  SQL_API SQLAllocStmt(SQLHDBC phdbc,
                                SQLHSTMT *pphstmt)
{
    SQLRETURN rc;

    beginApiMutex(NULL, phdbc);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLAllocStmt(FUNC_CALL, 0, phdbc, pphstmt);

    rc = RS_CONN_INFO::RS_SQLAllocStmt(phdbc, pphstmt);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLAllocStmt(FUNC_RETURN, rc, phdbc, pphstmt);

    endApiMutex(NULL, phdbc);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLAllocStmt and SQLAllocHandle.
//
SQLRETURN  SQL_API RS_CONN_INFO::RS_SQLAllocStmt(SQLHDBC phdbc,
                                    SQLHSTMT *pphstmt)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;
    RS_STMT_INFO *pStmt = NULL;

    if(!VALID_HDBC(phdbc))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pConn->pErrorList = clearErrorList(pConn->pErrorList);

    if(pphstmt == NULL)
    {
        rc = SQL_ERROR;
        goto error;
    }
    else
    {
        pStmt = (RS_STMT_INFO *)new RS_STMT_INFO((RS_CONN_INFO *)phdbc);

        if(pStmt != NULL)
        {
            // Initialize HSTMT
            pStmt->pAPD = allocateDesc(pConn, RS_APD, TRUE);
            pStmt->pIPD = allocateDesc(pConn, RS_IPD, TRUE);
            pStmt->pARD = allocateDesc(pConn, RS_ARD, TRUE);
            pStmt->pIRD = allocateDesc(pConn, RS_IRD, TRUE);

            pStmt->pStmtAttr = (RS_STMT_ATTR_INFO *)new RS_STMT_ATTR_INFO(pConn, pStmt);
            pStmt->pCmdBuf =   (struct _RS_STR_BUF *)rs_calloc(1, sizeof(RS_STR_BUF));

            if(!pStmt->pAPD
                || !pStmt->pIPD 
                || !pStmt->pARD
                || !pStmt->pIRD
                || !pStmt->pStmtAttr
                || !pStmt->pCmdBuf)
            {
                rc = SQL_ERROR;
                addError(&pConn->pErrorList,"HY001", "Memory allocation error", 0, NULL);
                goto error;
            }

            pStmt->pCscStatementContext = createCscStatementContext(pStmt, RS_ResultHandlerCallbackFunc, pConn->pgConn, TRUE);


            // Put HSTMT in front in HDBC list
            addStatement(pConn, pStmt);
            
            *pphstmt = pStmt;
        }
        else
        {
            rc = SQL_ERROR;
            addError(&pConn->pErrorList,"HY001", "Memory allocation error", 0, NULL);
            goto error;
        }
    }

    return rc;

error:

    // Cleanup
    if(pStmt != NULL)
    {
        // Free statement attr
      if (pStmt->pStmtAttr != NULL) {
        delete pStmt->pStmtAttr;
        pStmt->pStmtAttr = NULL;
      }

        // Free descriptor
        pStmt->pAPD = releaseDescriptor(pStmt->pAPD, TRUE);
        pStmt->pIPD = releaseDescriptor(pStmt->pIPD, TRUE);
        pStmt->pARD = releaseDescriptor(pStmt->pARD, TRUE);
        pStmt->pIRD = releaseDescriptor(pStmt->pIRD, TRUE);

        // Release cmd buffer
        releasePaStrBuf(pStmt->pCmdBuf);
        pStmt->pCmdBuf = (struct _RS_STR_BUF *)rs_free(pStmt->pCmdBuf);

        // Free statement
        if(pStmt != NULL) {
          delete pStmt;
          pStmt = NULL;
        }
    }

    // Error condition.
    if(pphstmt != NULL)
        *pphstmt = SQL_NULL_HSTMT;

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLFreeStmt stops processing associated with a specific statement, closes any open cursors associated with the statement, 
// discards pending results, frees all resources associated with the statement handle.
//
SQLRETURN  SQL_API SQLFreeStmt(SQLHSTMT phstmt,
                               SQLUSMALLINT uhOption)
{
    SQLRETURN rc;

    // SQLDisconnect frees a connection's statements, so a handle kept after
    // it is not read.
    if(!isLiveHandle(phstmt, SQL_HANDLE_STMT))
    {
        if(IS_TRACE_LEVEL_API_CALL())
        {
            TraceSQLFreeStmt(FUNC_CALL, 0, phstmt, uhOption);
            TraceSQLFreeStmt(FUNC_RETURN, SQL_INVALID_HANDLE, phstmt, uhOption);
        }
        return SQL_INVALID_HANDLE;
    }

    RS_CONN_INFO  *pConn = ((RS_STMT_INFO *)phstmt)->phdbc;

    beginApiMutex(NULL, pConn);

    rc = RS_STMT_INFO::RS_SQLFreeStmt(phstmt, uhOption, FALSE);

    endApiMutex(NULL, pConn);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLFreeStmt and SQLFreeHandle.
//
SQLRETURN  SQL_API RS_STMT_INFO::RS_SQLFreeStmt(SQLHSTMT phstmt,
                                    SQLUSMALLINT uhOption,
                                    int iInternalFlag)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFreeStmt(FUNC_CALL, 0, phstmt, uhOption);

    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);

    // Free option
    switch (uhOption) 
    {
        case SQL_DROP: 
        {
            // Free execution thread, if any
            waitAndFreeExecThread(pStmt, (iInternalFlag) ? FALSE : TRUE);

            // Close an open portal first. A portal can be bound to this
            // handle's prepared statement, so it is closed (and its implicit
            // transaction committed) before that statement is deallocated.
            // An internal drop (SQLFreeConnect, or a catalog statement, which
            // never opens a portal) does not join the execute thread, so it
            // must not wait for the connection lock that thread may hold. The
            // connection is being torn down and the server drops the portal
            // with the session, so only the portal state is cleared.
            if (pStmt->iPortalActive)
            {
                if (iInternalFlag)
                {
                    libpqForgetPortal(pStmt);
                }
                else
                {
                    libpqPortalClose(pStmt, TRUE);
                }
            }

            // Release prepared stmt in the server
            libpqClosePreparedStatement(pStmt, TRUE, TRUE);

            // Release prepare stmt related resources
            releasePrepares(pStmt);

            // Do any cleanup for libpq
            pStmt->InternalSQLCloseCursor();

            // Release cols binding
            clearBindColList(pStmt->pStmtAttr->pARD);

            // Release params binding
            clearBindParamList(pStmt);

            // Remove from HDBC list
            removeStatement(pStmt);

            // Reset values, in case application use it again
            pStmt->phdbc=NULL;
            pStmt->iStatus = RS_DROP_STMT;

            // Free statement attr
            if (pStmt->pStmtAttr != NULL) {
              delete pStmt->pStmtAttr;
              pStmt->pStmtAttr = NULL;
            }

            // Free descriptor
            pStmt->pAPD = releaseDescriptor(pStmt->pAPD, TRUE);
            pStmt->pIPD = releaseDescriptor(pStmt->pIPD, TRUE);
            pStmt->pARD = releaseDescriptor(pStmt->pARD, TRUE);
            pStmt->pIRD = releaseDescriptor(pStmt->pIRD, TRUE);

            // Release cmd buffer
            releasePaStrBuf(pStmt->pCmdBuf);
            pStmt->pCmdBuf = (struct _RS_STR_BUF *)rs_free(pStmt->pCmdBuf);
            setParamMarkerCount(pStmt, 0);

            // Release CSC statement context
            pStmt->pCscStatementContext = releaseCscStatementContext(pStmt->pCscStatementContext);

            // Release user insert command, if any.
            pStmt->resetMultiInsertInfo();

            // Free statement
            if (pStmt != NULL) {
              delete pStmt;
              pStmt = NULL;
              phstmt = NULL;
            }

            break;
        }

        case SQL_CLOSE: 
        {
            // Close the cursor
          pStmt->InternalSQLCloseCursor();
            break;
        }

        case SQL_UNBIND: 
        {
            // Release cols binding
            clearBindColList(pStmt->pStmtAttr->pARD);

            break;
        }

        case SQL_RESET_PARAMS:  
        {
            // Release params binding
            clearBindParamList(pStmt);

            break;
        }

        default: break;
    } // Switch

error:

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFreeStmt(FUNC_RETURN, rc, phstmt, uhOption);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLAllocDesc and SQLAllocHandle.
//
SQLRETURN  SQL_API RS_DESC_INFO::RS_SQLAllocDesc(SQLHDBC phdbc,
                                    SQLHDESC *pphdesc)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_CONN_INFO *pConn = (RS_CONN_INFO *)phdbc;


    if(!VALID_HDBC(phdbc))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pConn->pErrorList = clearErrorList(pConn->pErrorList);

    if(pphdesc == NULL)
    {
        rc = SQL_ERROR;
        goto error;
    }
    else
    {
        RS_DESC_INFO *pDesc = allocateDesc(pConn, RS_UNKNOWN_DESC_TYPE, FALSE);

        if(pDesc != NULL)
        {
            // Put HDESC in front in HDBC list
            addDescriptor(pConn, pDesc);
            
            *pphdesc = pDesc;
        }
        else
        {
            rc = SQL_ERROR;
            addError(&pConn->pErrorList,"HY001", "Memory allocation error", 0, NULL);
            goto error;
        }
    }

    return rc;

error:

    // Error condition.
    if(pphdesc != NULL)
        *pphdesc = SQL_NULL_HDESC;


    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLFreeDesc and SQLFreeHandle.
//
SQLRETURN  SQL_API RS_DESC_INFO::RS_SQLFreeDesc(SQLHDESC phdesc)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_DESC_INFO *pDesc = (RS_DESC_INFO *)phdesc;

    if(!VALID_HDESC(phdesc))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Remove from HDBC list
    removeDescriptor(pDesc);

    // Free descriptor
    pDesc = releaseDescriptor(pDesc, FALSE);

error:

    return rc;
}

/*====================================================================================================================================================*/

namespace {
/* A certificate option the identity-provider requests read. */
struct CaPathOption
{
    CertPathOption index;  // the option's slot in the connect properties
    const char *name;  // the connection-string key, for the message
};
/* The options rejectOverlongAuthCaPaths checks, in the order it checks them. */
const CaPathOption kAuthCaPaths[] = {
    {CertPathOption::CaFile, RS_IAM_CA_FILE},
    {CertPathOption::CaPath, RS_IAM_CA_PATH},
};
}  // namespace
/**
 * Fails before any credential is sent when a CaFile or CaPath was too long to keep.
 * The identity-provider requests read only those two, before libpqConnect runs.
 * @return SQL_ERROR with an HY000 diagnostic for the first dropped option, else SQL_SUCCESS.
 */
static SQLRETURN rejectOverlongAuthCaPaths(RS_CONN_INFO *pConn)
{
    RS_CONNECT_PROPS_INFO *pConnectProps = pConn->pConnectProps;
    char szError[MAX_TEMP_BUF_LEN * 2];

    for (const CaPathOption &opt : kAuthCaPaths) {
        const CertPathStatus &status = pConnectProps->certPathStatusOf(opt.index);

        if (!status.overlong) {
            continue;
        }

        if (status.requiredLength.has_value()) {
            snprintf(szError, sizeof(szError),
                     "The %s path is %zu bytes long, which is more than the %zu bytes "
                     "a certificate authority file path may have. The identity "
                     "provider request reads that path; shorten it or remove %s.",
                     opt.name, *status.requiredLength,
                     (size_t)(MAX_CERT_PATH_LEN - 1), opt.name);
        } else {
            snprintf(szError, sizeof(szError),
                     "The %s path is longer than the %zu bytes a certificate "
                     "authority file path may have. The identity provider request "
                     "reads that path; shorten it or remove %s.",
                     opt.name, (size_t)(MAX_CERT_PATH_LEN - 1), opt.name);
        }
        RS_LOG_ERROR("RSCNN", "%s", szError);
        addError(&pConn->pErrorList, "HY000", szError, 0, NULL);
        return SQL_ERROR;
    }

    return SQL_SUCCESS;
}

/*====================================================================================================================================================*/

int RS_CONN_INFO::readAuthProfile(int append)
{
	RS_CONN_INFO *pConn = this;
	int rc = SQL_SUCCESS;

	if (pConn->pConnectProps->pIamProps
		&& pConn->pConnectProps->pIamProps->szAuthProfile[0] != '\0')
	{
		// The profile fetch goes out over HTTPS before anything else reads the certificate options.
		rc = rejectOverlongAuthCaPaths(pConn);
		if (rc == SQL_ERROR) {
			return rc;
		}

		try
		{
			char *pAuthProfileConnStr;
			RS_IAM_CONN_PROPS_INFO *pIamProps = pConn->pConnectProps->pIamProps;

			// Copy some DB Properties required for IAM
			rs_strncpy(pIamProps->szHost, pConnectProps->szHost, sizeof(pIamProps->szHost));

			pAuthProfileConnStr = RsIamEntry::ReadAuthProfile(pConn->pConnectProps->isIAMAuth,
				pIamProps,
				pConn->pConnectProps->pHttpsProps);
			if (pAuthProfileConnStr && *pAuthProfileConnStr != '\0')
			{
				const bool callerEnablePersistentCache =
					pIamProps->isEnablePersistentCache;

				pConn->parseAuthProfileConnectString(pAuthProfileConnStr, append);
				// A fetched profile cannot grant or revoke persistence consent.
				pIamProps->isEnablePersistentCache =
					callerEnablePersistentCache;
			}

			if (pAuthProfileConnStr)
				free(pAuthProfileConnStr);
		}
		catch (RsErrorException& ex)
		{
			// Add error and return SQL_ERROR
			addError(&pConn->pErrorList, "HY000", ex.getErrorMessage(), 0, pConn);
			rc = SQL_ERROR;
			return rc;
		}
		catch (...)
		{
			addError(&pConn->pErrorList, "HY000", "IAM Unknown Error", 0, pConn);
			rc = SQL_ERROR;
			return rc;
		}

	}

	return rc;
}

/*====================================================================================================================================================*/

/* Logs once that a too-long value was dropped; does nothing for other statuses. */
static void warnIfCertPathNotKept(const char *pOption, const CertPathStatus &status,
                                  size_t capacity)
{
    if (!status.overlong) {
        return;
    }

    RS_LOG_WARN("RSCNN",
                "%s path is %zu bytes long, more than the %zu bytes such a "
                "path may have; the value was not kept",
                pOption, status.requiredLength.value(), capacity - 1);
}

/* The DSN read buffer exceeds a stored path, so a too-long value arrives whole. */
static_assert(CERT_PATH_READ_LEN > MAX_CERT_PATH_LEN, "read size must exceed the option size");

/**
 * Reads a certificate option from the DSN, stored as storeCertPathOrRecordOverflow does.
 * An absent key or an empty value names nothing. A too-long value is logged once.
 * @param readBuffer Scratch buffer, resized here and reusable across calls.
 */
static CertPathStatus readAndStoreCertPathFromDsn(const char *dsn, const char *key,
                                                  char *destination, size_t capacity,
                                                  std::vector<char> &readBuffer)
{
    readBuffer.assign(CERT_PATH_READ_LEN + 1, '\0');

    RS_SQLGetPrivateProfileString(dsn, (char *)key, (char *)"", readBuffer.data(),
                                  (int)readBuffer.size(), ODBC_INI);
    readBuffer.back() = '\0';

    CertPathStatus status =
        storeCertPathOrRecordOverflow(destination, capacity, readBuffer.data());
    warnIfCertPathNotKept(key, status, capacity);
    if (strlen(readBuffer.data()) >= CERT_PATH_READ_LEN) {
        status.requiredLength.reset();
    }
    return status;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Parse the connection string and put attribute and value in the connection object.
// Return TRUE if connection string is valid otherwise FALSE.
//
int RS_CONN_INFO::parseConnectString(char *szConnStrIn, size_t cbConnStrIn, int append,int onlyDSN)
{
    RS_CONN_INFO *pConn = this;
    int valid = TRUE;
    RS_CONNECT_PROPS_INFO *pConnectProps = pConn->pConnectProps;
    RS_CONN_ATTR_INFO *pConnAttr = pConn->pConnAttr;
    RS_IAM_CONN_PROPS_INFO *pIamProps = pConnectProps->pIamProps;
    RS_PROXY_CONN_PROPS_INFO *pHttpsProps = pConnectProps->pHttpsProps;
	RS_TCP_PROXY_CONN_PROPS_INFO *pTcpProxyProps = pConnectProps->pTcpProxyProps;

    if(!pConnectProps->pIamProps){
      pConnectProps->pIamProps = (RS_IAM_CONN_PROPS_INFO *)rs_calloc(1, sizeof(RS_IAM_CONN_PROPS_INFO));
      pIamProps = pConnectProps->pIamProps;
    }
    if(!pConnectProps->pHttpsProps){
      pConnectProps->pHttpsProps = (RS_PROXY_CONN_PROPS_INFO *)rs_calloc(1,sizeof(RS_PROXY_CONN_PROPS_INFO));
      pHttpsProps = pConnectProps->pHttpsProps;
    }
	if (!pConnectProps->pTcpProxyProps) {
      pConnectProps->pTcpProxyProps = (RS_TCP_PROXY_CONN_PROPS_INFO *)rs_calloc(
          1, sizeof(RS_TCP_PROXY_CONN_PROPS_INFO));
		pTcpProxyProps = pConnectProps->pTcpProxyProps;
	}

    // Internal lambda function applied to each extracted key-value
    auto processKeyVal = [&](const char *pname, const char *pval) {
      if (pname && pval) {
        RS_LOG_TRACE("RSCNN", "Connection option: %s=%s",
                     pname,
                     isSensitiveConnectionKey(pname) ? "****" : pval);
      }

      if (onlyDSN) {
        // We are looking for only DSN first.
        if (_stricmp(pname, RS_DSN) == 0) {
          if (pConnectProps->szDSN[0] == '\0') {
                            strncpy(pConnectProps->szDSN, pval, MAX_IDEN_LEN - 1);
                            pConnectProps->szDSN[MAX_IDEN_LEN - 1] = '\0';
          }
        }
      } else {
        /*
        * Store the value, if same param is not repeated.
        */
        if (_stricmp(pname, RS_HOST_NAME) == 0 ||
            _stricmp(pname, RS_HOST) == 0 || _stricmp(pname, RS_SERVER) == 0 ||
            _stricmp(pname, RS_SERVER_NAME) == 0) {
          pConnectProps->iHostNameKeyWordType =
              (_stricmp(pname, RS_HOST_NAME) == 0) ? LONG_NAME_KEYWORD
                                                   : SHORT_NAME_KEYWORD;
                if (CAN_OVERRIDE_DSN || pConnectProps->szHost[0] == '\0') {
                    strncpy(pConnectProps->szHost, pval, MAX_IDEN_LEN - 1);
                    pConnectProps->szHost[MAX_IDEN_LEN - 1] = '\0';
                }
            } else if (_stricmp(pname, RS_PORT_NUMBER) == 0 ||
                        _stricmp(pname, RS_PORT) == 0) {
                pConnectProps->iPortKeyWordType =
                    (_stricmp(pname, RS_PORT_NUMBER) == 0)
                        ? LONG_NAME_KEYWORD
                        : SHORT_NAME_KEYWORD;
                if (CAN_OVERRIDE_DSN || pConnectProps->szPort[0] == '\0') {
                    strncpy(pConnectProps->szPort, pval, MAX_IDEN_LEN - 1);
                    pConnectProps->szPort[MAX_IDEN_LEN - 1] = '\0';
                }
            } else if (_stricmp(pname, RS_DATABASE) == 0 ||
                        _stricmp(pname, RS_DB) == 0) {
                pConnectProps->iDatabaseKeyWordType =
                    (_stricmp(pname, RS_DATABASE) == 0)
                        ? LONG_NAME_KEYWORD
                        : SHORT_NAME_KEYWORD;
                if (CAN_OVERRIDE_DSN ||
                    pConnectProps->szDatabase[0] == '\0') {
                    strncpy(pConnectProps->szDatabase, pval,
                            MAX_IDEN_LEN - 1);
                    pConnectProps->szDatabase[MAX_IDEN_LEN - 1] = '\0';
                }
            } else if (_stricmp(pname, RS_LOGON_ID) == 0 ||
                        _stricmp(pname, RS_UID) == 0) {
                pConnectProps->iUserKeyWordType =
                    (_stricmp(pname, RS_LOGON_ID) == 0)
                        ? LONG_NAME_KEYWORD
                        : SHORT_NAME_KEYWORD;
                if (CAN_OVERRIDE_DSN || pConnectProps->szUser[0] == '\0') {
                    strncpy(pConnectProps->szUser, pval, MAX_IDEN_LEN - 1);
                    pConnectProps->szUser[MAX_IDEN_LEN - 1] = '\0';
                }
            } else if (_stricmp(pname, RS_USER) == 0) {
                if (CAN_OVERRIDE_DSN || pConnectProps->szUser[0] == '\0') {
                    strncpy(pConnectProps->szUser, pval, MAX_IDEN_LEN - 1);
                    pConnectProps->szUser[MAX_IDEN_LEN - 1] = '\0';
                }
            } else if (_stricmp(pname, RS_PASSWORD) == 0 ||
                        _stricmp(pname, RS_PWD) == 0) {
                pConnectProps->iPasswordKeyWordType =
                    (_stricmp(pname, RS_PASSWORD) == 0)
                        ? LONG_NAME_KEYWORD
                        : SHORT_NAME_KEYWORD;
                if (CAN_OVERRIDE_DSN ||
                    pConnectProps->szPassword[0] == '\0') {
                    // szPassword is sized PADB_MAX_PARAMETERS (not MAX_IDEN_LEN)
                    // to hold long IAM temporary passwords (~1900 chars), so copy
                    // up to the full buffer size rather than the identifier
                    // length used for the other properties here. Matches how the
                    // SQLConnect path stores the password.
                    if (NULL == rs_strncpy_safe(
                                    pConnectProps->szPassword, pval,
                                    sizeof(pConnectProps->szPassword))) {
                        // Not an error. Password can be unspecified in some
                        // authentication methods. Or DSN can already contain it.
                        RS_LOG_DEBUG("RSCNN", "Did not process password.");
                    }
                }
            } else if (_stricmp(pname, RS_DSN) == 0) {
                if (CAN_OVERRIDE_DSN || pConnectProps->szDSN[0] == '\0') {
                    strncpy(pConnectProps->szDSN, pval, MAX_IDEN_LEN - 1);
                    pConnectProps->szDSN[MAX_IDEN_LEN - 1] = '\0';
                }
            } else if (_stricmp(pname, RS_DRIVER) == 0) {
                if (CAN_OVERRIDE_DSN ||
                    pConnectProps->szDriver[0] == '\0') {
                    strncpy(pConnectProps->szDriver, pval,
                            MAX_IDEN_LEN - 1);
                    pConnectProps->szDriver[MAX_IDEN_LEN - 1] = '\0';
                }

						// Read DSN-less connection info from amazon.redshiftodbc.ini
						readCscOptionsForDsnlessConnection(pConnectProps);
        } else if (_stricmp(pname, RS_LOGIN_TIMEOUT) == 0 ||
                   _stricmp(pname, "LT") == 0) {
          sscanf(pval, "%d", &pConnAttr->iLoginTimeout);
        } else if (_stricmp(pname, RS_APPLICATION_USING_THREADS) == 0 ||
                 _stricmp(pname, "AUT") == 0) {
          sscanf(pval, "%d", &pConnectProps->iApplicationUsingThreads);
        } else if (_stricmp(pname, RS_FETCH_REF_CURSOR) == 0 ||
                   _stricmp(pname, "FRC") == 0) {
          sscanf(pval, "%d", &pConnectProps->iFetchRefCursor);
        } else if (_stricmp(pname, RS_TRANSACTION_ERROR_BEHAVIOR) == 0 ||
                   _stricmp(pname, "TEB") == 0) {
          sscanf(pval, "%d", &pConnectProps->iTransactionErrorBehavior);
        } else if (_stricmp(pname, RS_CONNECTION_RETRY_COUNT) == 0 ||
                   _stricmp(pname, "CRC") == 0) {
          sscanf(pval, "%d", &pConnectProps->iConnectionRetryCount);
        } else if (_stricmp(pname, RS_CONNECTION_RETRY_DELAY) == 0 ||
                   _stricmp(pname, "CRD") == 0) {
          sscanf(pval, "%d", &pConnectProps->iConnectionRetryDelay);
        } else if (_stricmp(pname, RS_QUERY_TIMEOUT) == 0 ||
                   _stricmp(pname, "QT") == 0) {
          sscanf(pval, "%d", &pConnectProps->iQueryTimeout);
        } else if (_stricmp(pname, RS_CLIENT_PROTOCOL_VERSION) == 0) {
						sscanf(pval, "%d", &pConnectProps->iClientProtocolVersion);
        } else if (_stricmp(pname, RS_INITIALIZATION_STRING) == 0 ||
                   _stricmp(pname, "IS") == 0) {
          if (pConnectProps->pInitializationString == NULL)
                            pConnectProps->pInitializationString = rs_strdup(pval, SQL_NTS);
        } else if (_stricmp(pname, RS_TRACE) == 0) {
          sscanf(pval, "%d", &pConnAttr->iTrace);

          if (pConnAttr->iTrace == SQL_OPT_TRACE_ON)
                            pConnectProps->iTraceLevel = LOG_LEVEL_DEBUG;
          else if (pConnAttr->iTrace == SQL_OPT_TRACE_OFF)
                            pConnectProps->iTraceLevel = LOG_LEVEL_OFF;
        } else if (_stricmp(pname, RS_TRACE_FILE) == 0) {
                        pConnAttr->pTraceFile = (char *)rs_free(pConnAttr->pTraceFile);
          pConnAttr->pTraceFile = rs_strdup(pval, SQL_NTS);
        } else if (_stricmp(pname, RS_TRACE_LEVEL) == 0) {
          sscanf(pval, "%d", &pConnectProps->iTraceLevel);

          if (pConnectProps->iTraceLevel == LOG_LEVEL_DEBUG)
                            pConnAttr->iTrace = SQL_OPT_TRACE_ON;
          else if (pConnectProps->iTraceLevel == LOG_LEVEL_OFF)
                            pConnAttr->iTrace = SQL_OPT_TRACE_OFF;
        } else if (_stricmp(pname, RS_CSC_ENABLE) == 0) {
          sscanf(pval, "%d", &pConnectProps->iCscEnable);
          if ((pConnectProps->iCscEnable) && (pConnectProps->iCscEnable != 1))
                            pConnectProps->iCscEnable = 0;
        } else if (_stricmp(pname, RS_CSC_MAX_FILE_SIZE) == 0) {
          sscanf(pval, "%lld", &pConnectProps->llCscMaxFileSize);
        } else if (_stricmp(pname, RS_CSC_PATH) == 0) {
          if (pval) {
            strncpy(pConnectProps->szCscPath, pval, MAX_PATH - 1);
                            pConnectProps->szCscPath[MAX_PATH - 1] = '\0';
                        }
        } else if (_stricmp(pname, RS_CSC_THRESHOLD) == 0) {
          sscanf(pval, "%lld", &pConnectProps->llCscThreshold);
        } else if (_stricmp(pname, RS_ENCRYPTION_METHOD) == 0 ||
                   _stricmp(pname, "EM") == 0) {
          // Recorded only. A blank value is absent; one that isn't a number is kept as unreadable.
          if (pval && pval[0] != '\0') {
            pConnectProps->connEncryptionMethod = RS_CONN_INFO::readEncryptionMethod(pval);
          }
        } else if (_stricmp(pname, RS_SSL_MODE) == 0) {
          if (pval) {
            // Record even a blank value: its presence overrides the DSN's SSLMode.
            pConnectProps->connSslMode = std::string(pval);
          }
        } else if (_stricmp(pname, RS_VALIDATE_SERVER_CERTIFICATE) == 0 ||
                   _stricmp(pname, "VSC") == 0) {
          sscanf(pval, "%d", &pConnectProps->iValidateServerCertificate);
        } else if (_stricmp(pname, RS_TRUST_STORE) == 0 ||
                   _stricmp(pname, "TS") == 0) {
          if (pval) {
            CertPathStatus &trustStore =
                pConnectProps->certPathStatusOf(CertPathOption::TrustStore);
            trustStore = storeCertPathOrRecordOverflow(
                pConnectProps->szTrustStore, sizeof(pConnectProps->szTrustStore), pval);
            warnIfCertPathNotKept(RS_TRUST_STORE, trustStore,
                                  sizeof(pConnectProps->szTrustStore));
          }
        } else if (_stricmp(pname, RS_KERBEROS_SERVICE_NAME) == 0 ||
                   _stricmp(pname, "KSN") == 0) {
          if (pval) {
            strncpy(pConnectProps->szKerberosServiceName, pval,
                    MAX_IDEN_LEN - 1);
                            pConnectProps->szKerberosServiceName[MAX_IDEN_LEN - 1] = '\0';
                        }
        } else if (_stricmp(pname, RS_STREAMING_CURSOR_ROWS) == 0 ||
                   _stricmp(pname, "SCR") == 0) {
          sscanf(pval, "%d", &pConnectProps->iStreamingCursorRows);
          if (pConnectProps->iStreamingCursorRows < 0)
                          pConnectProps->iStreamingCursorRows = 0;
        } else if (_stricmp(pname, RS_DATABASE_METADATA_CURRENT_DB_ONLY) == 0) {
						bool bVal = convertToBoolVal(pval);
						pConnectProps->iDatabaseMetadataCurrentDbOnly = (bVal) ? 1 : 0;
        } else if (_stricmp(pname, RS_READ_ONLY) == 0) {
						bool bVal = convertToBoolVal(pval);
						pConnectProps->iReadOnly = (bVal) ? 1 : 0;
        } else if (_stricmp(pname, RS_USE_UNICODE) == 0) {
						bool bVal = convertToBoolVal(pval);
						pConnectProps->iUseUnicode = (bVal) ? 1 : 0;
        } else if (_stricmp(pname, RS_ENABLE_TABLE_TYPES) == 0) {
						bool bVal = convertToBoolVal(pval);
						pConnectProps->iEnableTableTypes = (bVal) ? 1 : 0;
        } else if (_stricmp(pname, RS_BOOLS_AS_CHAR) == 0) {
						bool bVal = convertToBoolVal(pval);
						pConnectProps->iBoolsAsChar = (bVal) ? 1 : 0;
        } else if (_stricmp(pname, RS_ENFORCE_SINGLE_STATEMENT) == 0) {
						bool bVal = convertToBoolVal(pval);
						pConnectProps->iEnforceSingleStatement = (bVal) ? 1 : 0;
        } else if (_stricmp(pname, RS_USE_DECLARE_FETCH) == 0 ||
                   _stricmp(pname, "UDF") == 0) {
						bool bVal = convertToBoolVal(pval);
						pConnectProps->iUseDeclareFetch = (bVal) ? 1 : 0;
        } else if (_stricmp(pname, RS_FETCH_SIZE) == 0) {
            if (pval) {
                sscanf(pval, "%d", &pConnectProps->iFetchSize);
                if (pConnectProps->iFetchSize < 0)
                    pConnectProps->iFetchSize = 0;
            }
        } else if (_stricmp(pname, RS_KEEP_ALIVE) == 0) {
          if (pval) {
							strncpy(pConnectProps->szKeepAlive, pval, MAX_NUMBER_BUF_LEN - 1);
							pConnectProps->szKeepAlive[MAX_NUMBER_BUF_LEN - 1] = '\0';
						}
        } else if (_stricmp(pname, RS_APPLICATION_NAME) == 0) {
          if (pval) {
            rs_strncpy(pConnAttr->szApplicationName, pval,
                       sizeof(pConnAttr->szApplicationName));
					}
        } else if (_stricmp(pname, RS_COMPRESSION) == 0) {
		  if (pval) {
                rs_strncpy(pConnAttr->szCompression, pval,
                           sizeof(pConnAttr->szCompression));
                if (getGlobalLogVars()->isInitialized) {
                    RS_LOG_INFO("RSCNN", "Compression is set to: %s", pConnAttr->szCompression);
                }
          }
		} else if (_stricmp(pname, RS_KEEP_ALIVE_IDLE) == 0) {
		  if (pval) {
			strncpy(pConnectProps->szKeepAliveIdle, pval, MAX_NUMBER_BUF_LEN - 1);
		    pConnectProps->szKeepAliveIdle[MAX_NUMBER_BUF_LEN - 1] = '\0';
			        }
        } else if (_stricmp(pname, RS_KEEP_ALIVE_COUNT) == 0) {
          if (pval) {
            strncpy(pConnectProps->szKeepAliveCount, pval,
                    MAX_NUMBER_BUF_LEN - 1);
							pConnectProps->szKeepAliveCount[MAX_NUMBER_BUF_LEN - 1] = '\0';
			        }
        } else if (_stricmp(pname, RS_KEEP_ALIVE_INTERVAL) == 0) {
          if (pval) {
            strncpy(pConnectProps->szKeepAliveInterval, pval,
                    MAX_NUMBER_BUF_LEN - 1);
							pConnectProps->szKeepAliveInterval[MAX_NUMBER_BUF_LEN - 1] = '\0';
						}
        } else if (_stricmp(pname, RS_MIN_TLS) == 0) {
          if (pval) {
							strncpy(pConnectProps->szMinTLS, pval, MAX_NUMBER_BUF_LEN - 1);
							pConnectProps->szMinTLS[MAX_NUMBER_BUF_LEN - 1] = '\0';
						}
        } else if (_stricmp(pname, RS_PREFER_PQ) == 0) {
          if (pval) {
							strncpy(pConnectProps->szPreferPQ, pval, MAX_NUMBER_BUF_LEN - 1);
							pConnectProps->szPreferPQ[MAX_NUMBER_BUF_LEN - 1] = '\0';
						}
        } else if (_stricmp(pname, RS_USE_SYSTEM_TRUST_STORE) == 0) {
          // A blank value is absent, so it cannot turn on what the DSN turned off.
          if (pval && pval[0] != '\0') {
            strncpy(pConnectProps->szUseSystemTrustStore, pval, MAX_NUMBER_BUF_LEN - 1);
            pConnectProps->szUseSystemTrustStore[MAX_NUMBER_BUF_LEN - 1] = '\0';
          }
        } else if (_stricmp(pname, RS_ALLOW_SELF_SIGNED_SERVER_CERT) == 0) {
          // A blank value is off and replaces the DSN's value, so it cannot keep this option on.
          if (pval) {
            strncpy(pConnectProps->szAllowSelfSignedServerCert, pval, MAX_NUMBER_BUF_LEN - 1);
            pConnectProps->szAllowSelfSignedServerCert[MAX_NUMBER_BUF_LEN - 1] = '\0';
          }
        } else if (_stricmp(pname, RS_CHECK_CERT_REVOCATION) == 0) {
          // A blank value is absent, so it cannot turn off what the DSN turned on.
          if (pval && pval[0] != '\0') {
							strncpy(pConnectProps->szCheckCertRevocation, pval, MAX_NUMBER_BUF_LEN - 1);
							pConnectProps->szCheckCertRevocation[MAX_NUMBER_BUF_LEN - 1] = '\0';
						}
        } else if (_stricmp(pname, RS_IAM) == 0) {
                        pConnectProps->isIAMAuth = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_HTTPS_PROXY_HOST) == 0) {
          rs_strncpy(pHttpsProps->szHttpsHost, pval,
                     sizeof(pHttpsProps->szHttpsHost));
        } else if (_stricmp(pname, RS_HTTPS_PROXY_PORT) == 0) {
          sscanf(pval, "%d", &(pHttpsProps->iHttpsPort));
        } else if (_stricmp(pname, RS_HTTPS_PROXY_USER_NAME) == 0) {
          rs_strncpy(pHttpsProps->szHttpsUser, pval,
                     sizeof(pHttpsProps->szHttpsUser));
        } else if (_stricmp(pname, RS_HTTPS_PROXY_PASSWORD) == 0) {
          rs_strncpy(pHttpsProps->szHttpsPassword, pval,
                     sizeof(pHttpsProps->szHttpsPassword));
        } else if (_stricmp(pname, RS_IDP_USE_HTTPS_PROXY) == 0) {
                      pHttpsProps->isUseProxyForIdp = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_AUTH_TYPE) == 0) {
          rs_strncpy(pIamProps->szAuthType, pval,
                     sizeof(pIamProps->szAuthType));
        } else if (_stricmp(pname, RS_CLUSTER_ID) == 0) {
          rs_strncpy(pIamProps->szClusterId, pval,
                     sizeof(pIamProps->szClusterId));
        } else if (_stricmp(pname, RS_REGION) == 0) {
          rs_strncpy(pIamProps->szRegion, pval, sizeof(pIamProps->szRegion));
        } else if (_stricmp(pname, RS_END_POINT_URL) == 0) {
          rs_strncpy(pIamProps->szEndpointUrl, pval,
                     sizeof(pIamProps->szEndpointUrl));
        } else if (_stricmp(pname, RS_IAM_STS_ENDPOINT_URL) == 0) {
          rs_strncpy(pIamProps->szStsEndpointUrl, pval,
                     sizeof(pIamProps->szStsEndpointUrl));
        } else if (_stricmp(pname, RS_VPC_ENDPOINT_URL) == 0) {
          rs_strncpy(pIamProps->szManagedVpcUrl, pval,
                     sizeof(pIamProps->szManagedVpcUrl));
        } else if (_stricmp(pname, RS_DB_USER) == 0) {
          rs_strncpy(pIamProps->szDbUser, pval, sizeof(pIamProps->szDbUser));
        } else if (_stricmp(pname, RS_DB_GROUPS) == 0) {
          rs_strncpy(pIamProps->szDbGroups, pval,
                     sizeof(pIamProps->szDbGroups));
        } else if (_stricmp(pname, RS_DB_GROUPS_FILTER) == 0) {
          rs_strncpy(pIamProps->szDbGroupsFilter, pval,
                     sizeof(pIamProps->szDbGroupsFilter));
        } else if (_stricmp(pname, RS_AUTO_CREATE) == 0) {
                      pIamProps->isAutoCreate = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_SERVERLESS) == 0) {
                      pIamProps->isServerless = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_WORKGROUP) == 0) {
          rs_strncpy(pIamProps->szWorkGroup, pval,
                     sizeof(pIamProps->szWorkGroup));
        } else if (_stricmp(pname, RS_FORCE_LOWER_CASE) == 0) {
                      pIamProps->isForceLowercase = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_IDP_RESPONSE_TIMEOUT) == 0) {
          sscanf(pval, "%ld", &(pIamProps->lIdpResponseTimeout));
        } else if (_stricmp(pname, RS_IAM_DURATION) == 0) {
          sscanf(pval, "%ld", &(pIamProps->lIAMDuration));
        } else if (_stricmp(pname, RS_ACCESS_KEY_ID) == 0) {
          rs_strncpy(pIamProps->szAccessKeyID, pval,
                     sizeof(pIamProps->szAccessKeyID));
        } else if (_stricmp(pname, RS_SECRET_ACCESS_KEY) == 0) {
          rs_strncpy(pIamProps->szSecretAccessKey, pval,
                     sizeof(pIamProps->szSecretAccessKey));
        } else if (_stricmp(pname, RS_SESSION_TOKEN) == 0) {
          rs_strncpy(pIamProps->szSessionToken, pval,
                     sizeof(pIamProps->szSessionToken));
        } else if (_stricmp(pname, RS_PROFILE) == 0) {
          rs_strncpy(pIamProps->szProfile, pval, sizeof(pIamProps->szProfile));
        } else if (_stricmp(pname, RS_INSTANCE_PROFILE) == 0) {
                      pIamProps->isInstanceProfile = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_PLUGIN_NAME) == 0) {
          rs_strncpy(pIamProps->szPluginName, pval,
                     sizeof(pIamProps->szPluginName));
        } else if (_stricmp(pname, RS_PREFERRED_ROLE) == 0) {
          rs_strncpy(pIamProps->szPreferredRole, pval,
                     sizeof(pIamProps->szPreferredRole));
        } else if (_stricmp(pname, RS_IDP_HOST) == 0) {
          rs_strncpy(pIamProps->szIdpHost, pval, sizeof(pIamProps->szIdpHost));
        } else if (_stricmp(pname, RS_LOGIN_TO_RP) == 0) {
          rs_strncpy(pIamProps->szLoginToRp, pval,
                     sizeof(pIamProps->szLoginToRp));
        } else if (_stricmp(pname, RS_IDP_TENANT) == 0) {
          rs_strncpy(pIamProps->szIdpTenant, pval,
                     sizeof(pIamProps->szIdpTenant));
        } else if (_stricmp(pname, RS_IDP_PARTITION) == 0) {
          rs_strncpy(pIamProps->szIdpPartition, pval,
                     sizeof(pIamProps->szIdpPartition));
        } else if (_stricmp(pname, RS_CLIENT_ID) == 0) {
          rs_strncpy(pIamProps->szClientId, pval,
                     sizeof(pIamProps->szClientId));
        } else if (_stricmp(pname, RS_SCOPE) == 0) {
						rs_strncpy(pIamProps->szScope, pval, sizeof(pIamProps->szScope));
        } else if (_stricmp(pname, RS_CLIENT_SECRET) == 0) {
          rs_strncpy(pIamProps->szClientSecret, pval,
                     sizeof(pIamProps->szClientSecret));
        } else if (_stricmp(pname, RS_LOGIN_URL) == 0) {
          rs_strncpy(pIamProps->szLoginUrl, pval,
                     sizeof(pIamProps->szLoginUrl));
        } else if (_stricmp(pname, RS_PARTNER_SPID) == 0) {
          rs_strncpy(pIamProps->szPartnerSpid, pval,
                     sizeof(pIamProps->szPartnerSpid));
        } else if (_stricmp(pname, RS_APP_ID) == 0) {
          rs_strncpy(pIamProps->szAppId, pval, sizeof(pIamProps->szAppId));
        } else if (_stricmp(pname, RS_APP_NAME) == 0) {
          rs_strncpy(pIamProps->szAppName, pval, sizeof(pIamProps->szAppName));
        } else if (_stricmp(pname, RS_WEB_IDENTITY_TOKEN) == 0) {
					  int len = strlen(pval) + 1;
          pIamProps->pszJwt = (char *)rs_calloc(sizeof(char), len);

          rs_strncpy(pIamProps->pszJwt, pval, len);
        } else if (_stricmp(pname, RS_NATIVE_KEY_PROVIDER_NAME) == 0) {
          rs_strncpy(pConnectProps->szProviderName, pval, MAX_IDEN_LEN);
        } else if (_stricmp(pname, RS_ROLE_ARN) == 0) {
          rs_strncpy(pIamProps->szRoleArn, pval, sizeof(pIamProps->szRoleArn));
        } else if (_stricmp(pname, RS_ROLE_SESSION_NAME) == 0) {
          rs_strncpy(pIamProps->szRoleSessionName, pval,
                     sizeof(pIamProps->szRoleSessionName));
        } else if (_stricmp(pname, RS_SSL_INSECURE) == 0) {
          pIamProps->isSslInsecure = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_GROUP_FEDERATION) == 0) {
          pIamProps->isGroupFederation = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_DISABLE_CACHE) == 0) {
          pIamProps->isDisableCache = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_ENABLE_PERSISTENT_CACHE) == 0) {
          pIamProps->isEnablePersistentCache = convertToBoolVal(pval);
        } else if (_stricmp(pname, RS_IDP_PORT) == 0) {
          sscanf(pval, "%d", &(pIamProps->iIdpPort));
        } else if (_stricmp(pname, RS_LISTEN_PORT) == 0) {
          sscanf(pval, "%ld", &(pIamProps->lListenPort));
        } else if (_stricmp(pname, RS_DURATION) == 0) {
          sscanf(pval, "%ld", &(pIamProps->lDuration));
        } else if (_stricmp(pname, RS_TCP_PROXY_HOST) == 0) {
          rs_strncpy(pTcpProxyProps->szHost, pval,
                     sizeof(pTcpProxyProps->szHost));
        } else if (_stricmp(pname, RS_TCP_PROXY_PORT) == 0) {
          rs_strncpy(pTcpProxyProps->szPort, pval,
                     sizeof(pTcpProxyProps->szPort));
        } else if (_stricmp(pname, RS_TCP_PROXY_USER_NAME) == 0) {
          rs_strncpy(pTcpProxyProps->szUser, pval,
                     sizeof(pTcpProxyProps->szUser));
        } else if (_stricmp(pname, RS_TCP_PROXY_PASSWORD) == 0) {
          rs_strncpy(pTcpProxyProps->szPassword, pval,
                     sizeof(pTcpProxyProps->szPassword));
        } else if (_stricmp(pname, RS_IAM_AUTH_PROFILE) == 0) {
          rs_strncpy(pIamProps->szAuthProfile, pval,
                     sizeof(pIamProps->szAuthProfile));
        } else if (_stricmp(pname, RS_IAM_STS_CONNECTION_TIMEOUT) == 0) {
          sscanf(pval, "%d", &(pIamProps->iStsConnectionTimeout));
        } else if (_stricmp(pname, RS_BASIC_AUTH_TOKEN) == 0) {
          rs_strncpy(pIamProps->szBasicAuthToken, pval,
                     sizeof(pIamProps->szBasicAuthToken));
        } else if (_stricmp(pname, RS_TOKEN_TYPE) == 0) {
          rs_strncpy(pIamProps->szTokenType, pval,
                     sizeof(pIamProps->szTokenType));
        } else if (_stricmp(pname, RS_IDENTITY_NAMESPACE) == 0) {
          rs_strncpy(pIamProps->szIdentityNamespace, pval,
                     sizeof(pIamProps->szIdentityNamespace));
        } else if (_stricmp(pname, RS_ISSUER_URL) == 0){
          rs_strncpy(pIamProps->szIssuerUrl, pval,
                     sizeof(pIamProps->szIssuerUrl));
        } else if (_stricmp(pname, RS_IDC_REGION) == 0){
          rs_strncpy(pIamProps->szIdcRegion, pval,
                     sizeof(pIamProps->szIdcRegion));
        } else if (_stricmp(pname, RS_IDC_CLIENT_DISPLAY_NAME) == 0) {
          rs_strncpy(pIamProps->szIdcClientDisplayName, pval,
                     sizeof(pIamProps->szIdcClientDisplayName));
        } else if (_stricmp(pname, RS_IAM_CA_FILE) == 0) {
          if (pval) {
            // Both buffers hold MAX_CERT_PATH_LEN, so one check covers the pair.
            CertPathStatus &caFile =
                pConnectProps->certPathStatusOf(CertPathOption::CaFile);
            caFile = storeCertPathOrRecordOverflow(
                pConnectProps->szCaFile, sizeof(pConnectProps->szCaFile), pval);
            warnIfCertPathNotKept(RS_IAM_CA_FILE, caFile,
                                  sizeof(pConnectProps->szCaFile));
            // A dropped value must not replace the DSN's CA file for the identity-provider request.
            if (!caFile.overlong) {
              rs_strncpy(pIamProps->szCaFile, pConnectProps->szCaFile,
                         sizeof(pIamProps->szCaFile));
            }
          }
        } else if (_stricmp(pname, RS_IAM_CA_PATH) == 0) {
          if (pval) {
            CertPathStatus &caPath =
                pConnectProps->certPathStatusOf(CertPathOption::CaPath);
            caPath = storeCertPathOrRecordOverflow(
                pConnectProps->szCaPath, sizeof(pConnectProps->szCaPath), pval);
            warnIfCertPathNotKept(RS_IAM_CA_PATH, caPath,
                                  sizeof(pConnectProps->szCaPath));
            if (!caPath.overlong) {
              rs_strncpy(pIamProps->szCaPath, pConnectProps->szCaPath,
                         sizeof(pIamProps->szCaPath));
            }
          }
        } else if (_stricmp(pname, RS_STRING_TYPE) == 0) {
          if (pval)
            strncpy(pConnectProps->szStringType, pval,
                    sizeof(pConnectProps->szStringType));
        } else if (_stricmp(pname, RS_MAX_VARCHAR_SIZE) == 0) {
          if (pval) {
            sscanf(pval, "%d", &pConnectProps->iMaxVarcharSize);
            if (pConnectProps->iMaxVarcharSize < 0) {
              RS_LOG_WARN("RSCNN", "MaxVarcharSize=%d is negative, resetting to default %d",
                  pConnectProps->iMaxVarcharSize, RS_DEFAULT_MAX_VARCHAR_SIZE);
              pConnectProps->iMaxVarcharSize = RS_DEFAULT_MAX_VARCHAR_SIZE;
            }
          }
        } else if (_stricmp(pname, RS_MAX_LONGVARCHAR_SIZE) == 0) {
          if (pval) {
            sscanf(pval, "%d", &pConnectProps->iMaxLongVarcharSize);
            if (pConnectProps->iMaxLongVarcharSize < 0) {
              RS_LOG_WARN("RSCNN", "MaxLongVarcharSize=%d is negative, resetting to default %d",
                  pConnectProps->iMaxLongVarcharSize, RS_DEFAULT_MAX_LONGVARCHAR_SIZE);
              pConnectProps->iMaxLongVarcharSize = RS_DEFAULT_MAX_LONGVARCHAR_SIZE;
            }
            else if (pConnectProps->iMaxLongVarcharSize > RS_MAX_VARCHAR_COLUMN_SIZE) {
              RS_LOG_WARN("RSCNN", "MaxLongVarcharSize=%d exceeds max %d, clamping",
                  pConnectProps->iMaxLongVarcharSize, RS_MAX_VARCHAR_COLUMN_SIZE);
              pConnectProps->iMaxLongVarcharSize = RS_MAX_VARCHAR_COLUMN_SIZE;
            }
          }
        } else if (readLogSettingFromConnStr(pname, pval, pConnectProps,
                                             true)) {
          // LogLevel or LogPath, read by readLogSettingFromConnStr.
        }
#ifdef WIN32
        else if (_stricmp(pname, RS_KERBEROS_API) == 0 ||
                 _stricmp(pname, "KSA") == 0) {
          if (pval) {
            strncpy(pConnectProps->szKerberosAPI, pval, MAX_IDEN_LEN - 1);
            pConnectProps->szKerberosAPI[MAX_IDEN_LEN - 1] = '\0';
                    }
                    }
#endif
        else {
          if (append) {
            // Add into connect string pointer
            pConn->appendConnectAttribueStr(pname, pval);
					}
                    }
                    }
    };  // end of processKeyVal function

    std::string connStr = cbConnStrIn == SQL_NTS
                              ? std::string(szConnStrIn)
                              : std::string(szConnStrIn, cbConnStrIn);
    auto connectionSettingsMap = parseConnectionString(connStr);
    for (auto &kv : connectionSettingsMap) {
      processKeyVal(kv.first.c_str(), kv.second.c_str());
    }

    return valid;
}

// Reset connection properties to reuse for next connection.
//
void RS_CONN_INFO::resetConnectProps()
{
    RS_CONNECT_PROPS_INFO *pConnectProps = this->pConnectProps;
    RS_CONN_ATTR_INFO *pConnAttr = this->pConnAttr;

    pConnectProps->szHost[0] = '\0';
    pConnectProps->iHostNameKeyWordType = SHORT_NAME_KEYWORD;
    pConnectProps->szPort[0] = '\0';
    pConnectProps->iPortKeyWordType = SHORT_NAME_KEYWORD;
    pConnectProps->szDatabase[0] = '\0';
    pConnectProps->iDatabaseKeyWordType = SHORT_NAME_KEYWORD;
    pConnectProps->szUser[0] = '\0';
    pConnectProps->iUserKeyWordType = SHORT_NAME_KEYWORD;
    rs_secure_zero(pConnectProps->szPassword,
                   sizeof(pConnectProps->szPassword));
    pConnectProps->iPasswordKeyWordType = SHORT_NAME_KEYWORD;
    pConnectProps->szDSN[0] = '\0';
    pConnectProps->szDriver[0] = '\0';
    rs_secure_zero(pConnectProps->szOrigUser,
                   sizeof(pConnectProps->szOrigUser));
    rs_secure_zero(pConnectProps->szOrigPassword,
                   sizeof(pConnectProps->szOrigPassword));
    // Clear only this flag: a reused DSN-less handle must not inherit
    // permission to write credentials when its next connection string omits
    // the option. Existing IAM fields retain their legacy handle-reuse
    // behavior outside this feature.
    if (pConnectProps->pIamProps != NULL) {
        pConnectProps->pIamProps->isEnablePersistentCache = false;
    }

    if(pConnectProps->pConnectStr)
    {
        pConnectProps->pConnectStr = (char *)rs_free(pConnectProps->pConnectStr);
        pConnectProps->cbConnectStr = 0;
    }

    if(pConnAttr != NULL)
    {
        if(pConnAttr->pCurrentCatalog != NULL) {
            strncpy(pConnectProps->szDatabase, pConnAttr->pCurrentCatalog, MAX_IDEN_LEN-1);
            pConnectProps->szDatabase[MAX_IDEN_LEN-1] = '\0';
        }
    }

    // Advance properties from DSN
//    pConnectProps->iEnableDescribeParam = 1;
//    pConnectProps->iExtendedColumnMetaData = 1;
    pConnectProps->iApplicationUsingThreads = 1;
    // A reused handle must not keep a previous connect's EnforceSingleStatement.
    pConnectProps->iEnforceSingleStatement = 0;
    pConnectProps->iFetchRefCursor = 1;
    pConnectProps->iTransactionErrorBehavior = 1;
    pConnectProps->iConnectionRetryCount = 0;
    pConnectProps->iConnectionRetryDelay = 3;
    pConnectProps->iQueryTimeout = 0;
	pConnectProps->iClientProtocolVersion = -1;
	pConnectProps->pInitializationString = (char *)rs_free(pConnectProps->pInitializationString);

    pConnectProps->iTraceLevel = DEFAULT_TRACE_LEVEL;

    // Mark LogLevel and LogPath as not set (-1 and empty), so a reused HDBC
    // does not carry the previous connection's values into the next one.
    pConnectProps->iLogLevel = -1;
    pConnectProps->szLogPath[0] = '\0';

    // Default CSC options
    pConnectProps->iCscEnable = FALSE;
    pConnectProps->llCscMaxFileSize = (4 * 1024);
    pConnectProps->szCscPath[0] = '\0';
    pConnectProps->llCscThreshold = 1;

    // Default SSL options. Clear what a previous connect supplied so a reused
    // handle cannot inherit its SSL mode.
    pConnectProps->szSslMode[0] = '\0';
    pConnectProps->dsnSslMode.reset();
    pConnectProps->connSslMode.reset();
    pConnectProps->dsnEncryptionMethod.reset();
    pConnectProps->connEncryptionMethod.reset();
    pConnectProps->iSslMismatchPolicy = PQ_SSL_MISMATCH_STRICT;
    pConnectProps->iSslModeSource = RS_SSL_MODE_SOURCE_BUILT_IN_DEFAULT;
    pConnectProps->iEncryptionMethod = 2; // verify-full
    pConnectProps->iValidateServerCertificate = 1;
    pConnectProps->szUseSystemTrustStore[0] = '\0';
    pConnectProps->szAllowSelfSignedServerCert[0] = '\0';
    // A reused handle does not keep the previous setting.
    pConnectProps->szCheckCertRevocation[0] = '\0';
//    pConnectProps->szHostNameInCertificate[0] = '\0';
    pConnectProps->resetCertPathState();
    // pIamProps outlives a connection, so clear its CA copies as well.
    if (pConnectProps->pIamProps) {
        pConnectProps->pIamProps->szCaFile[0] = '\0';
        pConnectProps->pIamProps->szCaPath[0] = '\0';
    }

    // Multi-INSERT command conversion
    pConnectProps->iMultiInsertCmdConvertEnable = 1; // Default is ON

    // Default KSN
	pConnectProps->szKerberosServiceName[0] = '\0';

    // Default KSA
	pConnectProps->szKerberosAPI[0] = '\0';
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Set the connection string.
//
void RS_CONN_INFO::setConnectStr(char *szInitStr)
{
    RS_CONN_INFO *pConn = this;

    pConn->pConnectProps->pConnectStr = (char *)rs_free(pConn->pConnectProps->pConnectStr);

    if(szInitStr)
    {
        size_t len = strlen(szInitStr);
        
        len = (len >= INITIAL_CONNECT_STR_LEN) ? len + 1 : INITIAL_CONNECT_STR_LEN;

        pConn->pConnectProps->pConnectStr = (char *)rs_malloc(len);
        if(pConn->pConnectProps->pConnectStr)
        {
            pConn->pConnectProps->cbConnectStr = len;
            rs_strncpy(pConn->pConnectProps->pConnectStr, szInitStr, len);
        }
    }
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Append connection string.
//
void RS_CONN_INFO::appendConnectStr(char *szInitStr)
{
    RS_CONN_INFO *pConn = this;

    if(szInitStr)
    {
        size_t len = strlen(szInitStr);
        size_t len1 =  (pConn->pConnectProps->pConnectStr) ? strlen( pConn->pConnectProps->pConnectStr) : 0;
        
        if((len + len1 + 1) >= pConn->pConnectProps->cbConnectStr) // +1 for ';'
        {
            char *temp;
            len = (len + len1 + 2); // ';' and '\0'
            temp = (char *)rs_malloc(len);

            if(pConn->pConnectProps->pConnectStr)
            {
                rs_strncpy(temp,pConn->pConnectProps->pConnectStr,len);
                pConn->pConnectProps->pConnectStr = (char *)rs_free(pConn->pConnectProps->pConnectStr);
            }
            else
                temp[0] = '\0';

            pConn->pConnectProps->pConnectStr = temp;
            pConn->pConnectProps->cbConnectStr = len;
            temp = NULL;
        }


        if(pConn->pConnectProps->pConnectStr[0] != '\0' 
            && len1 > 0 
            && pConn->pConnectProps->pConnectStr[len1 - 1] != ';')
        {
            strncat(pConn->pConnectProps->pConnectStr,";", pConn->pConnectProps->cbConnectStr - strlen(pConn->pConnectProps->pConnectStr));
        }

        strncat(pConn->pConnectProps->pConnectStr,szInitStr, pConn->pConnectProps->cbConnectStr - strlen(pConn->pConnectProps->pConnectStr));
    }
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Append given attribute and value in the connection string.
//
void RS_CONN_INFO::appendConnectAttribueStr(const char *szName, const char *szVal)
{
    RS_CONN_INFO *pConn = this;

    if(szName && szVal)
    {
        size_t len = strlen(szName) + strlen(szVal);
        size_t len1 =  (pConn->pConnectProps->pConnectStr) ? strlen( pConn->pConnectProps->pConnectStr) : 0;
        
        if((len + len1 + 2) >= pConn->pConnectProps->cbConnectStr) // +2 for ';' and '='
        {
            char *temp;
            len = (len + len1 + 3); // ';', '=' and '\0'
            temp = (char *)rs_malloc(len);

            if(pConn->pConnectProps->pConnectStr)
            {
                rs_strncpy(temp,pConn->pConnectProps->pConnectStr,len);
                pConn->pConnectProps->pConnectStr = (char *)rs_free(pConn->pConnectProps->pConnectStr);
            }
            else
                temp[0] = '\0';

            pConn->pConnectProps->pConnectStr = temp;
            pConn->pConnectProps->cbConnectStr = len;
            temp = NULL;
        }

        if(pConn->pConnectProps->pConnectStr[0] != '\0' 
            && len1 > 0 
            && pConn->pConnectProps->pConnectStr[len1 - 1] != ';')
        {
            strncat(pConn->pConnectProps->pConnectStr,";", pConn->pConnectProps->cbConnectStr - strlen(pConn->pConnectProps->pConnectStr));
        }

        strncat(pConn->pConnectProps->pConnectStr,szName, pConn->pConnectProps->cbConnectStr - strlen(pConn->pConnectProps->pConnectStr));
        strncat(pConn->pConnectProps->pConnectStr,"=", pConn->pConnectProps->cbConnectStr - strlen(pConn->pConnectProps->pConnectStr));
        strncat(pConn->pConnectProps->pConnectStr,szVal, pConn->pConnectProps->cbConnectStr - strlen(pConn->pConnectProps->pConnectStr));
    }
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Get connection string.
//
char *RS_CONN_INFO::getConnectStr()
{
    return this->pConnectProps->pConnectStr;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Check for any needed connection option for browse connect.
//
// Returns 0, if no more connect options required, 
//        > 0, if more connect options required, 
//        < 0, means error
int RS_CONN_INFO::doesNeedMoreBrowseConnectStr(char *_szConnStrIn,char *szConnStrOut, SWORD cbConnStrOut, SWORD *pcbConnStrOut,
                                        int iBrowseIteration, RS_CONN_INFO *pConn)
{
    int iNeedMoreData = 0;
    char *pKeyword, *pDrvKeyword, *pDsnKeyword;
    int  iUpdated = 0;
    size_t cbBrowseConnectOutStr = INITIAL_CONNECT_STR_LEN;
    char *pszBrowseConnectOutStr = (char *)rs_malloc(cbBrowseConnectOutStr);
    char *szConnStrIn = NULL;
    RS_CONNECT_PROPS_INFO *pConnectProps = pConn->pConnectProps;
    char tempBuf[MAX_IDEN_LEN];
    char tempBuf2[MAX_IDEN_LEN];

    char *szRequiredConnKeywords[MAX_REQUIRED_CONNECT_KEYWORDS] =
        {
            "Database=", 
            "HostName=", 
            "PortNumber=", 
            "LogonID=", 
            NULL
        };

    char *szRequiredConnKeywordsSynonyms[MAX_REQUIRED_CONNECT_KEYWORDS] =
        {
            "DB=", 
            "Server=",
            "PORT=", 
            "UID=", 
            NULL
        };

    char *szOptionalConnKeywords[MAX_OPTIONAL_CONNECT_KEYWORDS] =
        {
            "Password=",
            NULL
        };

    char *szOptionalConnKeywordsSynonyms[MAX_OPTIONAL_CONNECT_KEYWORDS] =
        {
            "PWD=",
            NULL
        };

    int i;
    
    pszBrowseConnectOutStr[0] = '\0';

    if(_szConnStrIn && *_szConnStrIn != '\0')
    {
        szConnStrIn = rs_strdup(_szConnStrIn, SQL_NTS);

        pDrvKeyword = stristr(szConnStrIn,"Driver");
        pDsnKeyword = stristr(szConnStrIn,"DSN");

        if(pDrvKeyword || pDsnKeyword)
        {
            if (pDsnKeyword) {
              // Parse the input string for DSN
              pConn->parseConnectString(szConnStrIn, SQL_NTS, FALSE, TRUE);
            }

            /* Required keywords */
            for(i = 0;i < MAX_REQUIRED_CONNECT_KEYWORDS;i++)
            {
                if(szRequiredConnKeywords[i] == NULL)
                    break;

                pKeyword = stristr(szConnStrIn,szRequiredConnKeywords[i]);
                if(!pKeyword)
                    pKeyword = stristr(szConnStrIn,szRequiredConnKeywordsSynonyms[i]);

                if(!pKeyword && pDsnKeyword) {
                  tempBuf[0] = '\0';

                  rs_strncpy(tempBuf2, szRequiredConnKeywords[i], sizeof(tempBuf2));
                  tempBuf2[strlen(tempBuf2) -1] = '\0'; // Remove "="
                  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, tempBuf2, "", tempBuf, MAX_IDEN_LEN, ODBC_INI);

                  if (tempBuf[0] == '\0') {
                    rs_strncpy(tempBuf2, szRequiredConnKeywordsSynonyms[i],sizeof(tempBuf2));
                    tempBuf2[strlen(tempBuf2) -1] = '\0'; // Remove "="
                    RS_SQLGetPrivateProfileString(pConnectProps->szDSN, tempBuf2, "", tempBuf, MAX_IDEN_LEN, ODBC_INI);
                  }

                  if (tempBuf[0] != '\0')
                    pKeyword = pDsnKeyword; // DSN contains required keyword
                  else
                    pKeyword = NULL;
                } // DSN


                if(!pKeyword)
                {
                    pszBrowseConnectOutStr = appendStr(pszBrowseConnectOutStr, &cbBrowseConnectOutStr, szRequiredConnKeywords[i]);
                    pszBrowseConnectOutStr = appendStr(pszBrowseConnectOutStr, &cbBrowseConnectOutStr,"?;");
                    iUpdated = 1;
                }
            } // Loop

            /* Optional keywords */
            if(iBrowseIteration == 1)
            {
                for(i = 0;i < MAX_OPTIONAL_CONNECT_KEYWORDS;i++)
                {
                    if(szOptionalConnKeywords[i] == NULL)
                        break;

                    pKeyword = stristr(szConnStrIn,szOptionalConnKeywords[i]);
                    if(!pKeyword)
                        pKeyword = stristr(szConnStrIn,szOptionalConnKeywordsSynonyms[i]);

                    if(!pKeyword && pDsnKeyword) {
                      tempBuf[0] = '\0';

                      rs_strncpy(tempBuf2, szOptionalConnKeywords[i],sizeof(tempBuf2));
                      tempBuf2[strlen(tempBuf2) -1] = '\0'; // Remove "="
                      RS_SQLGetPrivateProfileString(pConnectProps->szDSN, tempBuf2, "", tempBuf, MAX_IDEN_LEN, ODBC_INI);

                      if (tempBuf[0] == '\0') {
                        rs_strncpy(tempBuf2, szOptionalConnKeywordsSynonyms[i],sizeof(tempBuf2));
                        tempBuf2[strlen(tempBuf2) -1] = '\0'; // Remove "="
                        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, tempBuf2, "", tempBuf, MAX_IDEN_LEN, ODBC_INI);
                      }

                      if (tempBuf[0] != '\0')
                        pKeyword = pDsnKeyword; // DSN contains required keyword
                      else
                        pKeyword = NULL;
                    } // DSN


                    if(!pKeyword)
                    {
                        pszBrowseConnectOutStr = appendStr(pszBrowseConnectOutStr, &cbBrowseConnectOutStr,"*");
                        pszBrowseConnectOutStr = appendStr(pszBrowseConnectOutStr, &cbBrowseConnectOutStr, szOptionalConnKeywords[i]);
                        pszBrowseConnectOutStr = appendStr(pszBrowseConnectOutStr, &cbBrowseConnectOutStr,"?;");
                        iUpdated = 1;
                    }
                } // Loop
            } // Iteration 1
        }
        else
            iNeedMoreData = -1;

        // Free mem
        szConnStrIn = (char *)rs_free(szConnStrIn);
    }
    else
        iNeedMoreData = -1;

    if(iUpdated)
    {
        iNeedMoreData = 1;

        if(szConnStrOut)
        {
            strncpy(szConnStrOut,pszBrowseConnectOutStr,cbConnStrOut - 1);
            if(pcbConnStrOut)
                *pcbConnStrOut = (SWORD)strlen((char *)szConnStrOut);
        }
        else
        {
            if (pcbConnStrOut)
                *pcbConnStrOut = (SWORD)strlen((char *)pszBrowseConnectOutStr);
        }
    }

    pszBrowseConnectOutStr = (char *)rs_free(pszBrowseConnectOutStr);

    return iNeedMoreData;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Return TRUE if connection open otherwise FALSE.
//
int RS_CONN_INFO::isConnectionOpen()
{
    return (this->iStatus == RS_OPEN_CONNECTION);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Return TRUE if connection dead otherwise FALSE.
//
int RS_CONN_INFO::isConnectionDead()
{
  RS_CONN_INFO *pConn = this;
	int rc = pConn->isConnectionOpen();

	if(rc)
	{
		PGconn * pgConn = pConn->pgConn; // libpq connection handle.

		if(pgConn)
		{
			if(libpqConnectionStatus(pConn) == CONNECTION_BAD)
				rc = 1; // Message loop detected bad connection or 10053 socket error occurs.
			else
				rc = 0; // Connection is live
		}
		else
			rc = 0; // Consider connection is live
	}
	else
		rc = 1; // Close means dead

    return rc;
}

// Log text for UseSystemTrustStore: default, on, off or invalid. Never the raw value.
static const char *systemTrustStoreStateText(const char *value)
{
    switch (pq_parse_system_trust_store(value))
    {
        case PQ_SYSTEM_TRUST_STORE_DEFAULT: return "default";
        case PQ_SYSTEM_TRUST_STORE_ON: return "on";
        case PQ_SYSTEM_TRUST_STORE_OFF: return "off";
        default: return "invalid";
    }
}

// Log text for AllowSelfSignedServerCert: on, off or invalid. Never the raw value.
static const char *selfSignedStateText(const char *value)
{
    switch (pq_parse_allow_self_signed(value))
    {
        case PQ_SELF_SIGNED_ON: return "on";
        case PQ_SELF_SIGNED_OFF: return "off";
        default: return "invalid";
    }
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Read connection properties from registry or odbc.ini using given DSN.
//
void RS_CONN_INFO::readMoreConnectPropsFromRegistry(int readUser)
{
    RS_CONN_INFO *pConn = this;
    RS_CONNECT_PROPS_INFO *pConnectProps = pConn->pConnectProps;
    RS_CONN_ATTR_INFO *pConnAttr = pConn->pConnAttr;
    int len;
    char temp[MAX_IAM_BUF_VAL];
	bool bVal;

    if(pConnectProps->szDSN[0] != '\0')
    {
        RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_IAM, &(pConnectProps->isIAMAuth));

        if(pConnectProps->isIAMAuth && pConnectProps->szUser[0] == '\0')
          readUser = TRUE;


        if(pConnectProps->szHost[0] == '\0') {
            RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_HOST_NAME, "", pConnectProps->szHost, MAX_IDEN_LEN, ODBC_INI);
            if(pConnectProps->szHost[0] == '\0') {
              RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_HOST, "", pConnectProps->szHost, MAX_IDEN_LEN, ODBC_INI);
              if(pConnectProps->szHost[0] == '\0')
                RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_SERVER, "", pConnectProps->szHost, MAX_IDEN_LEN, ODBC_INI);
              if(pConnectProps->szHost[0] == '\0')
                RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_SERVER_NAME, "", pConnectProps->szHost, MAX_IDEN_LEN, ODBC_INI);
            }
        }

        if(pConnectProps->szPort[0] == '\0') {
            RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PORT_NUMBER, "", pConnectProps->szPort, MAX_IDEN_LEN, ODBC_INI);
            if(pConnectProps->szPort[0] == '\0')
                RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PORT, "", pConnectProps->szPort, MAX_IDEN_LEN, ODBC_INI);

			if (pConnectProps->szPort[0] == '\0')
				strncpy(pConnectProps->szPort, DEFAULT_PORT, sizeof(pConnectProps->szPort));
        }

        if(pConnectProps->szDatabase[0] == '\0')
            RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_DATABASE, "", pConnectProps->szDatabase, MAX_IDEN_LEN, ODBC_INI);

        if(readUser)
        {
            if(pConnectProps->szUser[0] == '\0') {
                RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_LOGON_ID, "", pConnectProps->szUser, MAX_IDEN_LEN, ODBC_INI);
                if(pConnectProps->szUser[0] == '\0') {
                  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_UID, "", pConnectProps->szUser, MAX_IDEN_LEN, ODBC_INI);
                  if(pConnectProps->szUser[0] == '\0') {
                    RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_USER, "", pConnectProps->szUser, MAX_IDEN_LEN, ODBC_INI);
                  }
                }
            }

            if(pConnectProps->szPassword[0] == '\0') {
              RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PASSWORD, "", pConnectProps->szPassword, MAX_IDEN_LEN, ODBC_INI);
#ifdef WIN32
			  if (pConnectProps->szPassword[0] != '\0')
			  {
				  // Decrypt the password
				  char *pwd = (char *)decode64Password((const char *)(pConnectProps->szPassword), strlen(pConnectProps->szPassword));
				  if (pwd)
				  {
					  strncpy(pConnectProps->szPassword, pwd, sizeof(pConnectProps->szPassword));
					  free(pwd);
				  }

			  }
#endif
              if(pConnectProps->szPassword[0] == '\0') {
                RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PWD, "", pConnectProps->szPassword, MAX_IDEN_LEN, ODBC_INI);
              }
            }
        }

        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_LOGIN_TIMEOUT, &(pConnAttr->iLoginTimeout));
//        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_ENABLE_DESCRIBE_PARAM, &(pConnectProps->iEnableDescribeParam));
//        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_EXTENDED_COLUMN_METADATA, &(pConnectProps->iExtendedColumnMetaData));
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_APPLICATION_USING_THREADS, &(pConnectProps->iApplicationUsingThreads));
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_FETCH_REF_CURSOR, &(pConnectProps->iFetchRefCursor));
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_TRANSACTION_ERROR_BEHAVIOR, &(pConnectProps->iTransactionErrorBehavior));
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_CONNECTION_RETRY_COUNT, &(pConnectProps->iConnectionRetryCount));
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_CONNECTION_RETRY_DELAY, &(pConnectProps->iConnectionRetryDelay));
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_QUERY_TIMEOUT, &(pConnectProps->iQueryTimeout));
		RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_CLIENT_PROTOCOL_VERSION, &(pConnectProps->iClientProtocolVersion));
		RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_STRING_TYPE, pConnectProps->szStringType, pConnectProps->szStringType, sizeof(pConnectProps->szStringType), ODBC_INI);

        if(pConnectProps->pInitializationString == NULL)
        {
            len = ON_CONNECT_CMD_MAX_LEN;

            if(len > 0)
            {
                pConnectProps->pInitializationString = (char *)rs_calloc(1, len + 1);
                if(pConnectProps->pInitializationString)
                {
                    RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_INITIALIZATION_STRING, "", pConnectProps->pInitializationString, len, ODBC_INI);
                }
            }
        }

        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_TRACE, &(pConnAttr->iTrace));
        if(pConnAttr->iTrace == SQL_OPT_TRACE_ON)
            pConnectProps->iTraceLevel = LOG_LEVEL_DEBUG;
        else
        if(pConnAttr->iTrace == SQL_OPT_TRACE_OFF)
            pConnectProps->iTraceLevel = LOG_LEVEL_OFF;

        if(pConnAttr->pTraceFile == NULL || pConnAttr->pTraceFile[0] == '\0')
        {
            pConnAttr->pTraceFile = (char *)rs_free(pConnAttr->pTraceFile);
            pConnAttr->pTraceFile = (char *)rs_calloc(1, MAX_PATH + 1);

            RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_TRACE_FILE, "", pConnAttr->pTraceFile, MAX_PATH, ODBC_INI);
        }

        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_TRACE_LEVEL, &(pConnectProps->iTraceLevel));
        if(pConnectProps->iTraceLevel == LOG_LEVEL_DEBUG)
            pConnAttr->iTrace = SQL_OPT_TRACE_ON;
        else
        if(pConnectProps->iTraceLevel == LOG_LEVEL_OFF)
            pConnAttr->iTrace = SQL_OPT_TRACE_OFF;

        // Read CSC related parameters
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_CSC_ENABLE, &(pConnectProps->iCscEnable));
        if((pConnectProps->iCscEnable) && (pConnectProps->iCscEnable != 1))
            pConnectProps->iCscEnable = 0;
        RS_CONN_INFO::readLongLongValFromDsn(pConnectProps->szDSN, RS_CSC_THRESHOLD, &(pConnectProps->llCscThreshold));
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_CSC_PATH, "", pConnectProps->szCscPath, MAX_PATH, ODBC_INI);
        RS_CONN_INFO::readLongLongValFromDsn(pConnectProps->szDSN, RS_CSC_MAX_FILE_SIZE, &(pConnectProps->llCscMaxFileSize));

        // Read SSL related parameters. Recorded only; resolveSslPolicy picks the
        // mode once both sources are read.
        // The Linux reader leaves a value that fills the buffer unterminated, so
        // both reads terminate it themselves.
        char szSslModeFromDsn[MAX_IDEN_LEN];
        szSslModeFromDsn[0] = '\0';
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_SSL_MODE, "", szSslModeFromDsn, MAX_IDEN_LEN, ODBC_INI);
        szSslModeFromDsn[MAX_IDEN_LEN - 1] = '\0';
        if (szSslModeFromDsn[0] != '\0')
        {
            pConnectProps->dsnSslMode = std::string(szSslModeFromDsn);
        }
        // Read as text like SSLMode, so a value that isn't a number is kept as unreadable.
        char szEncryptionMethodFromDsn[MAX_NUMBER_BUF_LEN];
        szEncryptionMethodFromDsn[0] = '\0';
        int encryptionMethodLen = RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_ENCRYPTION_METHOD, "", szEncryptionMethodFromDsn, MAX_NUMBER_BUF_LEN, ODBC_INI);
        szEncryptionMethodFromDsn[MAX_NUMBER_BUF_LEN - 1] = '\0';
        if (encryptionMethodLen >= MAX_NUMBER_BUF_LEN - 1)
        {
            // A value that fills the buffer may be cut off, so it is never read as a number.
            pConnectProps->dsnEncryptionMethod = RS_ENCRYPTION_METHOD_UNREADABLE;
        }
        else if (szEncryptionMethodFromDsn[0] != '\0')
        {
            pConnectProps->dsnEncryptionMethod = RS_CONN_INFO::readEncryptionMethod(szEncryptionMethodFromDsn);
        }
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_VALIDATE_SERVER_CERTIFICATE, &(pConnectProps->iValidateServerCertificate));
//        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_HOST_NAME_IN_CERTIFICATE, "", pConnectProps->szHostNameInCertificate, MAX_IDEN_LEN, ODBC_INI);
        std::vector<char> certReadBuffer;
        pConnectProps->certPathStatusOf(CertPathOption::TrustStore) =
            readAndStoreCertPathFromDsn(pConnectProps->szDSN, RS_TRUST_STORE,
                                        pConnectProps->szTrustStore,
                                        sizeof(pConnectProps->szTrustStore),
                                        certReadBuffer);
        // moving cafile and capath from iam props to conection props
        pConnectProps->certPathStatusOf(CertPathOption::CaPath) =
            readAndStoreCertPathFromDsn(pConnectProps->szDSN, RS_IAM_CA_PATH,
                                        pConnectProps->szCaPath,
                                        sizeof(pConnectProps->szCaPath),
                                        certReadBuffer);
        pConnectProps->certPathStatusOf(CertPathOption::CaFile) =
            readAndStoreCertPathFromDsn(pConnectProps->szDSN, RS_IAM_CA_FILE,
                                        pConnectProps->szCaFile,
                                        sizeof(pConnectProps->szCaFile),
                                        certReadBuffer);
        

        // Read Multi-Insert command conversion
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_MULTI_INSERT_CMD_CONVERT_ENABLE, &(pConnectProps->iMultiInsertCmdConvertEnable));

        // Read KSN
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_KERBEROS_SERVICE_NAME, "", pConnectProps->szKerberosServiceName, MAX_IDEN_LEN, ODBC_INI);

#ifdef WIN32
        // Read KSA
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_KERBEROS_API, "", pConnectProps->szKerberosAPI, MAX_IDEN_LEN, ODBC_INI);
#endif

      // Read Streaming Cursor Rows
      RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_STREAMING_CURSOR_ROWS, &(pConnectProps->iStreamingCursorRows));

      // Read MaxVarcharSize threshold
      RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_MAX_VARCHAR_SIZE, &(pConnectProps->iMaxVarcharSize));
      if(pConnectProps->iMaxVarcharSize < 0) {
        RS_LOG_WARN("RSCNN", "DSN MaxVarcharSize=%d is negative, resetting to default %d",
            pConnectProps->iMaxVarcharSize, RS_DEFAULT_MAX_VARCHAR_SIZE);
        pConnectProps->iMaxVarcharSize = RS_DEFAULT_MAX_VARCHAR_SIZE;
      }

      // Read MaxLongVarcharSize cap
      RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_MAX_LONGVARCHAR_SIZE, &(pConnectProps->iMaxLongVarcharSize));
      if(pConnectProps->iMaxLongVarcharSize < 0) {
        RS_LOG_WARN("RSCNN", "DSN MaxLongVarcharSize=%d is negative, resetting to default %d",
            pConnectProps->iMaxLongVarcharSize, RS_DEFAULT_MAX_LONGVARCHAR_SIZE);
        pConnectProps->iMaxLongVarcharSize = RS_DEFAULT_MAX_LONGVARCHAR_SIZE;
      }
      else if(pConnectProps->iMaxLongVarcharSize > RS_MAX_VARCHAR_COLUMN_SIZE) {
        RS_LOG_WARN("RSCNN", "DSN MaxLongVarcharSize=%d exceeds max %d, clamping",
            pConnectProps->iMaxLongVarcharSize, RS_MAX_VARCHAR_COLUMN_SIZE);
        pConnectProps->iMaxLongVarcharSize = RS_MAX_VARCHAR_COLUMN_SIZE;
      }

      if(pConnectProps->iCscEnable)
        pConnectProps->iStreamingCursorRows = 0;
      else
      if(pConnectProps->iStreamingCursorRows < 0)
        pConnectProps->iStreamingCursorRows = 0;

      // NOTE: UseDeclareFetch mutual-exclusivity enforcement is applied at the
      // end of this function (after all DSN .ini reads of UseDeclareFetch/Fetch),
      // so it is intentionally NOT done here where iUseDeclareFetch may not yet
      // be populated from the DSN.

	  // Read current db only or multiple db
	  // If user didn't include DatabaseMetadataCurrentDbOnly flag in dsn, RS_SQLGetPrivateProfileString would return empty string, which will cause readBoolValFromDsn returning false to bVal
	  // In this case, we would use default value in iDatabaseMetadataCurrentDbOnly instead of calling readBoolValFromDsn
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_DATABASE_METADATA_CURRENT_DB_ONLY, "", temp, MAX_IAM_BUF_VAL, ODBC_INI);
	  if(temp[0] != '\0') {
        bVal = (pConnectProps->iDatabaseMetadataCurrentDbOnly == 1);
        RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_DATABASE_METADATA_CURRENT_DB_ONLY, &bVal);
        pConnectProps->iDatabaseMetadataCurrentDbOnly = (bVal) ? 1 : 0;
	  }

	  // Read READ ONLY session
	  bVal = (pConnectProps->iReadOnly == 1);
	  RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_READ_ONLY, &bVal);
	  pConnectProps->iReadOnly = (bVal) ? 1 : 0;

        // Read UseUnicode
        // If user didn't include UseUnicode flag in dsn, use default value
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_USE_UNICODE,
                                    "", temp, MAX_IAM_BUF_VAL, ODBC_INI);
        if (temp[0] != '\0') {
            bVal = (pConnectProps->iUseUnicode == 1);
            RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN,
                                            RS_USE_UNICODE, &bVal);
            pConnectProps->iUseUnicode = (bVal) ? 1 : 0;
        }

        // Read EnableTableTypes
        // If user didn't include EnableTableTypes flag in dsn, use default value
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_ENABLE_TABLE_TYPES,
                                    "", temp, MAX_IAM_BUF_VAL, ODBC_INI);
        if (temp[0] != '\0') {
            bVal = (pConnectProps->iEnableTableTypes == 1);
            RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN,
                                            RS_ENABLE_TABLE_TYPES, &bVal);
            pConnectProps->iEnableTableTypes = (bVal) ? 1 : 0;
        }

        // Read BoolsAsChar
        // If user didn't include BoolsAsChar flag in dsn, use default value
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_BOOLS_AS_CHAR,
                                    "", temp, MAX_IAM_BUF_VAL, ODBC_INI);
        if (temp[0] != '\0') {
            bVal = (pConnectProps->iBoolsAsChar == 1);
            RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN,
                                            RS_BOOLS_AS_CHAR, &bVal);
            pConnectProps->iBoolsAsChar = (bVal) ? 1 : 0;
        }
        RS_LOG_TRACE("RSCNN", "BoolsAsChar after DSN read: %d (DSN key present: %s)",
                     pConnectProps->iBoolsAsChar, (temp[0] != '\0') ? "yes" : "no");

        // Read EnforceSingleStatement
        // If user didn't include EnforceSingleStatement flag in dsn, use default value
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_ENFORCE_SINGLE_STATEMENT,
                                    "", temp, MAX_IAM_BUF_VAL, ODBC_INI);
        if (temp[0] != '\0') {
            bVal = (pConnectProps->iEnforceSingleStatement == 1);
            RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN,
                                            RS_ENFORCE_SINGLE_STATEMENT, &bVal);
            pConnectProps->iEnforceSingleStatement = (bVal) ? 1 : 0;
        }
        RS_LOG_TRACE("RSCNN", "EnforceSingleStatement after DSN read: %d (DSN key present: %s)",
                     pConnectProps->iEnforceSingleStatement, (temp[0] != '\0') ? "yes" : "no");

        // Read UseDeclareFetch
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_USE_DECLARE_FETCH,
                                    "", temp, MAX_IAM_BUF_VAL, ODBC_INI);
        if (temp[0] != '\0') {
            bVal = (pConnectProps->iUseDeclareFetch == 1);
            RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN,
                                            RS_USE_DECLARE_FETCH, &bVal);
            pConnectProps->iUseDeclareFetch = (bVal) ? 1 : 0;
        }

        // Read Fetch (batch size for UseDeclareFetch)
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_FETCH_SIZE,
                                    "", temp, MAX_IAM_BUF_VAL, ODBC_INI);
        if (temp[0] != '\0') {
            RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_FETCH_SIZE, &(pConnectProps->iFetchSize));
            if (pConnectProps->iFetchSize < 0)
                pConnectProps->iFetchSize = 0;
        }

	  // Read Application name
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_APPLICATION_NAME, "", pConnAttr->szApplicationName, sizeof(pConnAttr->szApplicationName), ODBC_INI);

	  // Read Compression
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_COMPRESSION, "", pConnAttr->szCompression, sizeof(pConnAttr->szCompression), ODBC_INI);

	  // Read Keep alive values
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_KEEP_ALIVE, "1", pConnectProps->szKeepAlive, MAX_NUMBER_BUF_LEN, ODBC_INI);
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_KEEP_ALIVE_COUNT, "", pConnectProps->szKeepAliveCount, MAX_NUMBER_BUF_LEN, ODBC_INI);
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_KEEP_ALIVE_IDLE, "", pConnectProps->szKeepAliveIdle, MAX_NUMBER_BUF_LEN, ODBC_INI);
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_KEEP_ALIVE_INTERVAL, "", pConnectProps->szKeepAliveInterval, MAX_NUMBER_BUF_LEN, ODBC_INI);

	  // Min TLS
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_MIN_TLS, "", pConnectProps->szMinTLS, MAX_NUMBER_BUF_LEN, ODBC_INI);

	  // Prefer post-quantum hybrid TLS groups (default true)
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PREFER_PQ, "", pConnectProps->szPreferPQ, MAX_NUMBER_BUF_LEN, ODBC_INI);

	  // Linux leaves a full buffer unterminated.
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_USE_SYSTEM_TRUST_STORE, "", pConnectProps->szUseSystemTrustStore, MAX_NUMBER_BUF_LEN, ODBC_INI);
	  pConnectProps->szUseSystemTrustStore[MAX_NUMBER_BUF_LEN - 1] = '\0';
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_ALLOW_SELF_SIGNED_SERVER_CERT, "", pConnectProps->szAllowSelfSignedServerCert, MAX_NUMBER_BUF_LEN, ODBC_INI);
	  pConnectProps->szAllowSelfSignedServerCert[MAX_NUMBER_BUF_LEN - 1] = '\0';
	  // Linux leaves a full buffer unterminated, so terminate it. Such a value is not on.
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_CHECK_CERT_REVOCATION, "", pConnectProps->szCheckCertRevocation, MAX_NUMBER_BUF_LEN, ODBC_INI);
	  pConnectProps->szCheckCertRevocation[MAX_NUMBER_BUF_LEN - 1] = '\0';

      char pluginName[MAX_IDEN_LEN];
      RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PLUGIN_NAME, "", pluginName, MAX_IDEN_LEN, ODBC_INI);

      if(_stricmp(pluginName, PLUGIN_IDP_TOKEN_AUTH) == 0 || _stricmp(pluginName, PLUGIN_BROWSER_IDC_AUTH) == 0) {
        pConnectProps->isNativeAuth = true;
      }

      // Read IAM props
      if(pConnectProps->isIAMAuth || pConnectProps->isNativeAuth)
        readIamConnectPropsFromRegistry();

      // Read HTTPS Proxy settings
      RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_HTTPS_PROXY_HOST, "", temp, MAX_IAM_BUF_VAL, ODBC_INI);
      if(temp[0] != '\0') {
        pConnectProps->pHttpsProps = (RS_PROXY_CONN_PROPS_INFO *)rs_calloc(1,sizeof(RS_PROXY_CONN_PROPS_INFO));

        RS_PROXY_CONN_PROPS_INFO *pHttpsProps = pConnectProps->pHttpsProps;
        rs_strncpy(pHttpsProps->szHttpsHost,temp,sizeof(pHttpsProps->szHttpsHost));
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_HTTPS_PROXY_PORT, &(pHttpsProps->iHttpsPort));
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_HTTPS_PROXY_USER_NAME, "", pHttpsProps->szHttpsUser, MAX_IDEN_LEN, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_HTTPS_PROXY_PASSWORD, "", pHttpsProps->szHttpsPassword, MAX_IDEN_LEN, ODBC_INI);

        RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_IDP_USE_HTTPS_PROXY, &(pHttpsProps->isUseProxyForIdp));
      }

	  // Read TCP Proxy settings
	  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_TCP_PROXY_HOST, "", temp, MAX_IAM_BUF_VAL, ODBC_INI);
	  if (temp[0] != '\0') {
		  pConnectProps->pTcpProxyProps = (RS_TCP_PROXY_CONN_PROPS_INFO *)rs_calloc(1, sizeof(RS_TCP_PROXY_CONN_PROPS_INFO));

		  RS_TCP_PROXY_CONN_PROPS_INFO *pTcpProxyProps = pConnectProps->pTcpProxyProps;
		  rs_strncpy(pTcpProxyProps->szHost, temp,sizeof(pTcpProxyProps->szHost));
		  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_TCP_PROXY_PORT, "", pTcpProxyProps->szPort, MAX_IDEN_LEN, ODBC_INI);
		  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_TCP_PROXY_USER_NAME, "", pTcpProxyProps->szUser, MAX_IDEN_LEN, ODBC_INI);
		  RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_TCP_PROXY_PASSWORD, "", pTcpProxyProps->szPassword, MAX_IDEN_LEN, ODBC_INI);
	  }

      RS_LOG_TRACE("RSCNN",
          "readMoreConnectPropsFromRegistry [connection]: DSN=%s, Host=%s, Port=%s, "
          "Database=%s, User=%s, Password=%s, "
          "SSLMode=%s, EncryptionMethod=%s, ValidateServerCertificate=%d, "
          "TrustStore=%s, CaFile=%s, CaPath=%s, MinTLS=%s, "
          "UseSystemTrustStore=%s, "
          "AllowSelfSignedServerCert=%s, "
          "CheckCertRevocation=%s, "
          "IAM=%s, NativeAuth=%s, PluginName=%s",
          pConnectProps->szDSN,
          pConnectProps->szHost[0] ? pConnectProps->szHost : "(empty)",
          pConnectProps->szPort[0] ? pConnectProps->szPort : "(empty)",
          pConnectProps->szDatabase[0] ? pConnectProps->szDatabase : "(empty)",
          pConnectProps->szUser[0] ? pConnectProps->szUser : "(empty)",
          pConnectProps->szPassword[0] ? "****" : "(empty)",
          // iEncryptionMethod keeps its initial value until resolveSslPolicy runs and has no
          // code for allow or prefer, so show what the DSN holds.
          szSslModeFromDsn[0] ? szSslModeFromDsn : "(empty)",
          szEncryptionMethodFromDsn[0] ? szEncryptionMethodFromDsn : "(empty)",
          pConnectProps->iValidateServerCertificate,
          pConnectProps->szTrustStore[0] ? pConnectProps->szTrustStore : "(empty)",
          pConnectProps->szCaFile[0] ? pConnectProps->szCaFile : "(empty)",
          pConnectProps->szCaPath[0] ? pConnectProps->szCaPath : "(empty)",
          pConnectProps->szMinTLS[0] ? pConnectProps->szMinTLS : "(empty)",
          systemTrustStoreStateText(pConnectProps->szUseSystemTrustStore),
          selfSignedStateText(pConnectProps->szAllowSelfSignedServerCert),
          pConnectProps->szCheckCertRevocation[0] ? pConnectProps->szCheckCertRevocation : "(empty)",
          pConnectProps->isIAMAuth ? "true" : "false",
          pConnectProps->isNativeAuth ? "true" : "false",
          pluginName[0] ? pluginName : "(empty)");

      RS_LOG_TRACE("RSCNN",
          "readMoreConnectPropsFromRegistry [behavior]: "
          "LoginTimeout=%d, QueryTimeout=%d, "
          "ApplicationUsingThreads=%d, FetchRefCursor=%d, "
          "TransactionErrorBehavior=%d, ConnectionRetryCount=%d, "
          "ConnectionRetryDelay=%d, ClientProtocolVersion=%d, "
          "StreamingCursorRows=%d, CscEnable=%d, "
          "DatabaseMetadataCurrentDbOnly=%d, ReadOnly=%d, EnableTableTypes=%d, "
          "MultiInsertCmdConvertEnable=%d, MaxVarcharSize=%d, MaxLongVarcharSize=%d, StringType=%s, "
          "KerberosServiceName=%s, Compression=%s, "
          "KeepAlive=%s, KeepAliveCount=%s, KeepAliveIdle=%s, "
          "KeepAliveInterval=%s, ApplicationName=%s, "
          "TraceLevel=%d, InitializationString=%s",
          pConnAttr->iLoginTimeout,
          pConnectProps->iQueryTimeout,
          pConnectProps->iApplicationUsingThreads,
          pConnectProps->iFetchRefCursor,
          pConnectProps->iTransactionErrorBehavior,
          pConnectProps->iConnectionRetryCount,
          pConnectProps->iConnectionRetryDelay,
          pConnectProps->iClientProtocolVersion,
          pConnectProps->iStreamingCursorRows,
          pConnectProps->iCscEnable,
          pConnectProps->iDatabaseMetadataCurrentDbOnly,
          pConnectProps->iReadOnly,
          pConnectProps->iEnableTableTypes,
          pConnectProps->iMultiInsertCmdConvertEnable,
          pConnectProps->iMaxVarcharSize,
          pConnectProps->iMaxLongVarcharSize,
          pConnectProps->szStringType[0] ? pConnectProps->szStringType : "(empty)",
          pConnectProps->szKerberosServiceName[0] ? pConnectProps->szKerberosServiceName : "(empty)",
          pConnAttr->szCompression[0] ? pConnAttr->szCompression : "(empty)",
          pConnectProps->szKeepAlive[0] ? pConnectProps->szKeepAlive : "(empty)",
          pConnectProps->szKeepAliveCount[0] ? pConnectProps->szKeepAliveCount : "(empty)",
          pConnectProps->szKeepAliveIdle[0] ? pConnectProps->szKeepAliveIdle : "(empty)",
          pConnectProps->szKeepAliveInterval[0] ? pConnectProps->szKeepAliveInterval : "(empty)",
          pConnAttr->szApplicationName[0] ? pConnAttr->szApplicationName : "(empty)",
          pConnectProps->iTraceLevel,
          pConnectProps->pInitializationString ? pConnectProps->pInitializationString : "(empty)");

    } // DSN is not empty
}

/*====================================================================================================================================================*/

void RS_CONN_INFO::readIamConnectPropsFromRegistry()
{
    RS_CONN_INFO *pConn = this;
    RS_CONNECT_PROPS_INFO *pConnectProps = pConn->pConnectProps;
    int len;

    if(pConnectProps->szDSN[0] != '\0')
    {
      // A reconnect on the same handle still holds the previous props, so reuse them.
      // pszJwt is the only owned allocation.
      if (pConnectProps->pIamProps) {
        pConnectProps->pIamProps->pszJwt =
            (char *)rs_free(pConnectProps->pIamProps->pszJwt);
        memset(pConnectProps->pIamProps, 0, sizeof(RS_IAM_CONN_PROPS_INFO));
      } else {
        pConnectProps->pIamProps =
            (RS_IAM_CONN_PROPS_INFO *)rs_calloc(1, sizeof(RS_IAM_CONN_PROPS_INFO));
      }
      if(pConnectProps->pIamProps)
      {
        RS_IAM_CONN_PROPS_INFO *pIamProps = pConnectProps->pIamProps;
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_AUTH_TYPE, "", pIamProps->szAuthType, MAX_IDEN_LEN, ODBC_INI);

        // Common properties
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_CLUSTER_ID, "", pIamProps->szClusterId, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_REGION, "", pIamProps->szRegion, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_END_POINT_URL, "", pIamProps->szEndpointUrl, MAX_IAM_BUF_VAL, ODBC_INI);
		RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_IAM_STS_ENDPOINT_URL, "", pIamProps->szStsEndpointUrl, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_VPC_ENDPOINT_URL, "", pIamProps->szManagedVpcUrl, MAX_IAM_BUF_VAL, ODBC_INI);
		RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_DB_USER, "", pIamProps->szDbUser, MAX_IDEN_LEN, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_DB_GROUPS, "", pIamProps->szDbGroups, MAX_IAM_DBGROUPS_LEN, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_DB_GROUPS_FILTER, "", pIamProps->szDbGroupsFilter, MAX_IAM_DBGROUPS_LEN, ODBC_INI);

        RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_AUTO_CREATE, &(pIamProps->isAutoCreate));
        RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_SERVERLESS, &(pIamProps->isServerless));
        RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_FORCE_LOWER_CASE, &(pIamProps->isForceLowercase));

        RS_CONN_INFO::readLongValFromDsn(pConnectProps->szDSN, RS_IDP_RESPONSE_TIMEOUT, &(pIamProps->lIdpResponseTimeout));

        pIamProps->lIAMDuration = 900;
        RS_CONN_INFO::readLongValFromDsn(pConnectProps->szDSN, RS_IAM_DURATION, &(pIamProps->lIAMDuration));

        // Read all IAM related properties
        // Read accesskey, secret key and session tokens
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_ACCESS_KEY_ID, "", pIamProps->szAccessKeyID, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_SECRET_ACCESS_KEY, "", pIamProps->szSecretAccessKey, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_SESSION_TOKEN, "", pIamProps->szSessionToken, MAX_IAM_SESSION_TOKEN_LEN, ODBC_INI);

        // Read Profile name and is instance profile
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PROFILE, "", pIamProps->szProfile, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN,RS_INSTANCE_PROFILE, &(pIamProps->isInstanceProfile));

        // Read plugin_name and all other related params to plugin
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PLUGIN_NAME, "", pIamProps->szPluginName, MAX_IDEN_LEN, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_WORKGROUP, "", pIamProps->szWorkGroup, MAX_IDEN_LEN, ODBC_INI);

        // Common properties of any plugin
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PREFERRED_ROLE, "", pIamProps->szPreferredRole, MAX_IAM_BUF_VAL, ODBC_INI);

        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_IDP_HOST, "", pIamProps->szIdpHost, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_IDP_PORT, &(pIamProps->iIdpPort));
        RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_SSL_INSECURE, &(pIamProps->isSslInsecure));
		RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_GROUP_FEDERATION, &(pIamProps->isGroupFederation));
		RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_LOGIN_TO_RP, "", pIamProps->szLoginToRp, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_IDP_TENANT, "", pIamProps->szIdpTenant, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_IDP_PARTITION, "", pIamProps->szIdpPartition, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_CLIENT_ID, "", pIamProps->szClientId, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_CLIENT_SECRET, "", pIamProps->szClientSecret, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_LOGIN_URL, "", pIamProps->szLoginUrl, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_CONN_INFO::readLongValFromDsn(pConnectProps->szDSN, RS_LISTEN_PORT, &(pIamProps->lListenPort));
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_PARTNER_SPID, "", pIamProps->szPartnerSpid, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_APP_ID, "", pIamProps->szAppId, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_APP_NAME, "", pIamProps->szAppName, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_BASIC_AUTH_TOKEN, "", pIamProps->szBasicAuthToken, MAX_BASIC_AUTH_TOKEN_LEN, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_IDENTITY_NAMESPACE, "", pIamProps->szIdentityNamespace, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_TOKEN_TYPE, "", pIamProps->szTokenType, MAX_IDEN_LEN, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_ISSUER_URL, "", pIamProps->szIssuerUrl, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_IDC_REGION, "", pIamProps->szIdcRegion, MAX_IDEN_LEN, ODBC_INI);
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_IDC_CLIENT_DISPLAY_NAME, "", pIamProps->szIdcClientDisplayName, MAX_IAM_BUF_VAL, ODBC_INI);

		RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_DISABLE_CACHE, &(pIamProps->isDisableCache));
		RS_CONN_INFO::readBoolValFromDsn(pConnectProps->szDSN, RS_ENABLE_PERSISTENT_CACHE, &(pIamProps->isEnablePersistentCache));

        if(_stricmp(pIamProps->szPluginName,IAM_PLUGIN_JWT) == 0 || _stricmp(pIamProps->szPluginName, JWT_IAM_AUTH_PLUGIN) == 0)
        {
          pIamProps->pszJwt = (char *)rs_calloc(sizeof(char),MAX_IAM_JWT_LEN);
          RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_WEB_IDENTITY_TOKEN, "", pIamProps->pszJwt, MAX_IAM_JWT_LEN, ODBC_INI);
        }

		RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_SCOPE, "", pIamProps->szScope, MAX_IAM_BUF_VAL, ODBC_INI);


		RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_NATIVE_KEY_PROVIDER_NAME, "", pConnectProps->szProviderName, MAX_IDEN_LEN, ODBC_INI);

        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_ROLE_ARN, "", pIamProps->szRoleArn, MAX_IAM_BUF_VAL, ODBC_INI);
        RS_CONN_INFO::readLongValFromDsn(pConnectProps->szDSN, RS_DURATION, &(pIamProps->lDuration));
        RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_ROLE_SESSION_NAME, "", pIamProps->szRoleSessionName, MAX_IAM_BUF_VAL, ODBC_INI);
		RS_CONN_INFO::readIntValFromDsn(pConnectProps->szDSN, RS_IAM_STS_CONNECTION_TIMEOUT, &(pIamProps->iStsConnectionTimeout));
		RS_SQLGetPrivateProfileString(pConnectProps->szDSN, RS_IAM_AUTH_PROFILE, "", pIamProps->szAuthProfile, MAX_IAM_BUF_VAL, ODBC_INI);

#ifndef WIN32
        char *driverPath = getDriverPath();
        if (driverPath != NULL && *driverPath != '\0')
        {
          snprintf(pIamProps->szCaFile,sizeof(pIamProps->szCaFile),"%s%c%s",driverPath, PATH_SEPARATOR_CHAR, REDSHIFT_ROOT_CERT_FILE);
        }
		if (driverPath)
			free(driverPath);
#endif

        RS_LOG_TRACE("RSCNN",
            "readIamConnectPropsFromRegistry [credentials]: AuthType=%s, PluginName=%s, "
            "AccessKeyID=%s, SecretAccessKey=%s, SessionToken=%s, "
            "Profile=%s, InstanceProfile=%s, "
            "BasicAuthToken=%s, TokenType=%s, WebIdentityToken=%s, "
            "ClientId=%s, ClientSecret=%s, Scope=%s, "
            "IdentityNamespace=%s, IssuerUrl=%s, "
            "AuthProfile=%s, ProviderName=%s",
            pIamProps->szAuthType[0] ? pIamProps->szAuthType : "(empty)",
            pIamProps->szPluginName[0] ? pIamProps->szPluginName : "(empty)",
            pIamProps->szAccessKeyID[0] ? "****" : "(empty)",
            pIamProps->szSecretAccessKey[0] ? "****" : "(empty)",
            pIamProps->szSessionToken[0] ? "****" : "(empty)",
            pIamProps->szProfile[0] ? pIamProps->szProfile : "(empty)",
            pIamProps->isInstanceProfile ? "true" : "false",
            pIamProps->szBasicAuthToken[0] ? "****" : "(empty)",
            pIamProps->szTokenType[0] ? pIamProps->szTokenType : "(empty)",
            (pIamProps->pszJwt && pIamProps->pszJwt[0]) ? "****" : "(empty)",
            pIamProps->szClientId[0] ? pIamProps->szClientId : "(empty)",
            pIamProps->szClientSecret[0] ? "****" : "(empty)",
            pIamProps->szScope[0] ? pIamProps->szScope : "(empty)",
            pIamProps->szIdentityNamespace[0] ? pIamProps->szIdentityNamespace : "(empty)",
            pIamProps->szIssuerUrl[0] ? pIamProps->szIssuerUrl : "(empty)",
            pIamProps->szAuthProfile[0] ? pIamProps->szAuthProfile : "(empty)",
            pConnectProps->szProviderName[0] ? pConnectProps->szProviderName : "(empty)");

        RS_LOG_TRACE("RSCNN",
            "readIamConnectPropsFromRegistry [cluster/idp]: "
            "ClusterId=%s, Region=%s, Workgroup=%s, Serverless=%s, "
            "EndpointUrl=%s, StsEndpointUrl=%s, VpcEndpointUrl=%s, "
            "DbUser=%s, DbGroups=%s, DbGroupsFilter=%s, "
            "AutoCreate=%s, ForceLowercase=%s, "
            "IdpHost=%s, IdpPort=%d, IdpTenant=%s, IdpPartition=%s, "
            "IdpResponseTimeout=%ld, IAMDuration=%ld, "
            "LoginUrl=%s, ListenPort=%ld, Duration=%ld, "
            "SslInsecure=%s, GroupFederation=%s, DisableCache=%s, "
            "EnablePersistentCache=%s, "
            "PreferredRole=%s, RoleArn=%s, RoleSessionName=%s, "
            "LoginToRp=%s, PartnerSpid=%s, AppId=%s, AppName=%s, "
            "StsConnectionTimeout=%d, IdcRegion=%s, IdcClientDisplayName=%s",
            pIamProps->szClusterId[0] ? pIamProps->szClusterId : "(empty)",
            pIamProps->szRegion[0] ? pIamProps->szRegion : "(empty)",
            pIamProps->szWorkGroup[0] ? pIamProps->szWorkGroup : "(empty)",
            pIamProps->isServerless ? "true" : "false",
            pIamProps->szEndpointUrl[0] ? pIamProps->szEndpointUrl : "(empty)",
            pIamProps->szStsEndpointUrl[0] ? pIamProps->szStsEndpointUrl : "(empty)",
            pIamProps->szManagedVpcUrl[0] ? pIamProps->szManagedVpcUrl : "(empty)",
            pIamProps->szDbUser[0] ? pIamProps->szDbUser : "(empty)",
            pIamProps->szDbGroups[0] ? pIamProps->szDbGroups : "(empty)",
            pIamProps->szDbGroupsFilter[0] ? pIamProps->szDbGroupsFilter : "(empty)",
            pIamProps->isAutoCreate ? "true" : "false",
            pIamProps->isForceLowercase ? "true" : "false",
            pIamProps->szIdpHost[0] ? pIamProps->szIdpHost : "(empty)",
            pIamProps->iIdpPort,
            pIamProps->szIdpTenant[0] ? pIamProps->szIdpTenant : "(empty)",
            pIamProps->szIdpPartition[0] ? pIamProps->szIdpPartition : "(empty)",
            pIamProps->lIdpResponseTimeout,
            pIamProps->lIAMDuration,
            pIamProps->szLoginUrl[0] ? pIamProps->szLoginUrl : "(empty)",
            pIamProps->lListenPort,
            pIamProps->lDuration,
            pIamProps->isSslInsecure ? "true" : "false",
            pIamProps->isGroupFederation ? "true" : "false",
            pIamProps->isDisableCache ? "true" : "false",
            pIamProps->isEnablePersistentCache ? "true" : "false",
            pIamProps->szPreferredRole[0] ? pIamProps->szPreferredRole : "(empty)",
            pIamProps->szRoleArn[0] ? pIamProps->szRoleArn : "(empty)",
            pIamProps->szRoleSessionName[0] ? pIamProps->szRoleSessionName : "(empty)",
            pIamProps->szLoginToRp[0] ? pIamProps->szLoginToRp : "(empty)",
            pIamProps->szPartnerSpid[0] ? pIamProps->szPartnerSpid : "(empty)",
            pIamProps->szAppId[0] ? pIamProps->szAppId : "(empty)",
            pIamProps->szAppName[0] ? pIamProps->szAppName : "(empty)",
            pIamProps->iStsConnectionTimeout,
            pIamProps->szIdcRegion[0] ? pIamProps->szIdcRegion : "(empty)",
            pIamProps->szIdcClientDisplayName[0] ? pIamProps->szIdcClientDisplayName : "(empty)");

      }
    }
}

/*====================================================================================================================================================*/

/**
 * @brief Reads a LogLevel or LogPath value from the DSN's section.
 * @param szDSN The data source name.
 * @param pKey The key to read.
 * @param pVal Receives the value; empty when false is returned.
 * @param iValLen Size of pVal, the terminating null included.
 * @param pTooLong Must not be nullptr. Set to whether the value fills pVal and
 *        may be cut off.
 * @return true if a value was read whole; false if the key is absent or empty,
 *         or the value is too long.
 */
bool RS_CONN_INFO::readLogValFromDsn(char *szDSN, char const *pKey, char *pVal, int iValLen, bool *pTooLong)
{
    char szNoValue[] = "";
    char szOdbcIni[] = ODBC_INI;
    int const len{RS_SQLGetPrivateProfileString(szDSN, const_cast<char *>(pKey), szNoValue, pVal, iValLen, szOdbcIni)};
    pVal[iValLen - 1] = '\0';
    *pTooLong = len >= iValLen - 1;
    if (*pTooLong) {
        pVal[0] = '\0';
        return false;
    }
    return pVal[0] != '\0';
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Read integer value from registry or odbc.ini using given DSN.
//
void RS_CONN_INFO::readIntValFromDsn(char *szDSN, char *pKey, int *piVal)
{
    char szTempNumBuf[MAX_NUMBER_BUF_LEN];

    snprintf(szTempNumBuf,sizeof(szTempNumBuf), "%d",*piVal);
#ifdef WIN32
    SQLGetPrivateProfileString(szDSN, pKey, szTempNumBuf, szTempNumBuf, MAX_NUMBER_BUF_LEN, ODBC_INI); // Windows DM API
#endif
#if defined LINUX 
    RsIni::getPrivateProfileString(szDSN, pKey, szTempNumBuf, szTempNumBuf, MAX_NUMBER_BUF_LEN, ODBC_INI); // Driver's own INI parser
#endif
    sscanf(szTempNumBuf,"%d",piVal);
}

/*====================================================================================================================================================*/

void RS_CONN_INFO::readLongValFromDsn(char *szDSN, char *pKey, long *plVal)
{
    char szTempNumBuf[MAX_NUMBER_BUF_LEN];

    snprintf(szTempNumBuf,sizeof(MAX_NUMBER_BUF_LEN), "%ld",*plVal);
#ifdef WIN32
    SQLGetPrivateProfileString(szDSN, pKey, szTempNumBuf, szTempNumBuf, MAX_NUMBER_BUF_LEN, ODBC_INI);
#endif
#if defined LINUX 
    RsIni::getPrivateProfileString(szDSN, pKey, szTempNumBuf, szTempNumBuf, MAX_NUMBER_BUF_LEN, ODBC_INI);
#endif
    sscanf(szTempNumBuf,"%ld",plVal);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Read long long value from registry or odbc.ini using given DSN.
//
void RS_CONN_INFO::readLongLongValFromDsn(char *szDSN, char *pKey, long long *pllVal)
{
    char szTempNumBuf[MAX_NUMBER_BUF_LEN];

    snprintf(szTempNumBuf,sizeof(szTempNumBuf), "%lld",*pllVal);
#ifdef WIN32
    SQLGetPrivateProfileString(szDSN, pKey, szTempNumBuf, szTempNumBuf, MAX_NUMBER_BUF_LEN, ODBC_INI);
#endif
#if defined LINUX 
    RsIni::getPrivateProfileString(szDSN, pKey, szTempNumBuf, szTempNumBuf, MAX_NUMBER_BUF_LEN, ODBC_INI);
#endif
    sscanf(szTempNumBuf,"%lld",pllVal);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Read boolean value from registry or odbc.ini using given DSN.
//
void RS_CONN_INFO::readBoolValFromDsn(char *szDSN, char *pKey, bool *pbVal)
{
    char szTempNumBuf[MAX_NUMBER_BUF_LEN];

    snprintf(szTempNumBuf,sizeof(szTempNumBuf), "%s",(*pbVal == true) ? "true" : "false");
#ifdef WIN32
    SQLGetPrivateProfileString(szDSN, pKey, szTempNumBuf, szTempNumBuf, MAX_NUMBER_BUF_LEN, ODBC_INI);
#endif
#if defined LINUX 
    RsIni::getPrivateProfileString(szDSN, pKey, szTempNumBuf, szTempNumBuf, MAX_NUMBER_BUF_LEN, ODBC_INI);
#endif
    *pbVal = convertToBoolVal(szTempNumBuf);
}

/*====================================================================================================================================================*/

bool RS_CONN_INFO::convertToBoolVal(const char *pVal)
{
  return (_stricmp(pVal,"TRUE") == 0
            || _stricmp(pVal,"1") == 0);

}

/*====================================================================================================================================================*/

static void
copyCommonConnectionProperties(RS_IAM_CONN_PROPS_INFO *pIamProps,
                               RS_CONNECT_PROPS_INFO *pConnectProps) {
    rs_strncpy(pIamProps->szSslMode, pConnectProps->szSslMode,
               sizeof(pIamProps->szSslMode));
    rs_strncpy(pIamProps->szHost, pConnectProps->szHost,
               sizeof(pIamProps->szHost));
    rs_strncpy(pIamProps->szPort, pConnectProps->szPort,
               sizeof(pIamProps->szPort));
    rs_strncpy(pIamProps->szDatabase, pConnectProps->szDatabase,
               sizeof(pIamProps->szDatabase));
    if (strlen(pConnectProps->szCaFile) > 0) { // overwrite
        RS_LOG_DEBUG(
            "RSCNN",
            "Setting pIamProps->szCaFile from  '%s' to '%s' of size:%zu",
            pIamProps->szCaFile, pConnectProps->szCaFile,
            strlen(pConnectProps->szCaFile));
        rs_strncpy(pIamProps->szCaFile, pConnectProps->szCaFile,
                   sizeof(pIamProps->szCaFile));
    }
    rs_strncpy(pIamProps->szCaPath, pConnectProps->szCaPath,
               sizeof(pIamProps->szCaPath));
}

static void invokeNativePluginAuthentication(RS_CONN_INFO* pConn, bool isIAMAuth) { 
    RsIamEntry::NativePluginAuthentication(isIAMAuth,
        pConn->pConnectProps->pIamProps,
        pConn->pConnectProps->pHttpsProps,
        pConn->iamSettings);
}

static void copyIdpToken(RS_IAM_CONN_PROPS_INFO* pIamProps, const std::string& web_identity_token) {
    const char* pval = web_identity_token.c_str();
    int len = strlen(pval) + 1;
    pIamProps->pszJwt = (char*)rs_calloc(sizeof(char), len);
    rs_strncpy(pIamProps->pszJwt, pval, len);
}

// Copies IdP token type back to connection properties
static void copyIdpTokenType(RS_IAM_CONN_PROPS_INFO* pIamProps, const std::string& idp_token_type) {
    if (!idp_token_type.empty()) {
        rs_strncpy(pIamProps->szTokenType, idp_token_type.c_str(), sizeof(pIamProps->szTokenType));
    }
}

static SQLRETURN handleFederatedNonIamConnection(RS_CONN_INFO* pConn) {
    
    RS_CONNECT_PROPS_INFO* pConnectProps = pConn->pConnectProps;
    RS_IAM_CONN_PROPS_INFO* pIamProps = pConn->pConnectProps->pIamProps;

    if (pIamProps && (pIamProps->szPluginName[0] != '\0') &&
        ((_stricmp(pIamProps->szPluginName, PLUGIN_IDP_TOKEN_AUTH) == 0) || 
         (_stricmp(pIamProps->szPluginName, PLUGIN_BROWSER_IDC_AUTH) == 0))) {
        copyCommonConnectionProperties(pIamProps, pConnectProps);
        pConnectProps->isNativeAuth = true;

        try {
            invokeNativePluginAuthentication(pConn, false);
            rs_strncpy(pConnectProps->szIdpType, RS_IDP_TYPE_AWS_IDC, MAX_IDEN_LEN);

            copyIdpToken(pIamProps, pConn->iamSettings.m_web_identity_token);
            copyIdpTokenType(pIamProps, pConn->iamSettings.m_idpAuthTokenType);
            return SQL_SUCCESS;
        }
        catch (RsErrorException& ex) {
            addError(&pConn->pErrorList, "HY000", ex.getErrorMessage(), 0, pConn);
            return SQL_ERROR;
        }
        catch (...) {
            addError(&pConn->pErrorList, "HY000", "IAM Unknown Error", 0, pConn);
            return SQL_ERROR;
        }
    }

    // Not a federated plugin. Falling off the end here would be undefined behavior.
    return SQL_SUCCESS;
}

/*====================================================================================================================================================*/

namespace {

// The sslmode values libpq accepts.
const char *const SSL_MODES[] = {"disable",  "allow",     "prefer",
                                 "require",  "verify-ca", "verify-full"};

/**
 * @brief Matches an SSLMode value against SSL_MODES, ignoring case.
 * @param value SSLMode value from the DSN or the connection string.
 * @return The mode as libpq spells it, or nullopt for a blank or unknown value,
 *         so a typo falls back to another source instead of failing the connect.
 */
std::optional<std::string> parseSslMode(const std::string &value) {
    for (const char *mode : SSL_MODES) {
        if (_stricmp(value.c_str(), mode) == 0) {
            return std::string(mode);
        }
    }
    return std::nullopt;
}

/**
 * @brief Maps an EncryptionMethod code to its SSL mode.
 * @param value 0 disable, 1 verify-ca, 2 verify-full or 3 require.
 * @return The SSL mode, or nullopt for any other code.
 */
std::optional<std::string> parseEncryptionMethod(int value) {
    switch (value) {
    case 0:
        return std::string("disable");
    case 1:
        return std::string("verify-ca");
    case 2:
        return std::string("verify-full");
    case 3:
        return std::string("require");
    default:
        return std::nullopt;
    }
}

/**
 * @brief Maps an SSL mode to the EncryptionMethod code libpqConnect uses, so
 *        iEncryptionMethod stays in step with szSslMode.
 * @param mode An SSL mode from SSL_MODES.
 * @return 0, 1, 2 or 3; allow and prefer have no code of their own and return 2.
 */
int encryptionMethodForMode(const std::string &mode) {
    if (_stricmp(mode.c_str(), "disable") == 0) {
        return 0;
    }
    if (_stricmp(mode.c_str(), "verify-ca") == 0) {
        return 1;
    }
    if (_stricmp(mode.c_str(), "require") == 0) {
        return 3;
    }
    return 2; // verify-full; allow and prefer have no number of their own
}

/**
 * @brief Checks whether any source set a non-blank SSL value that names no mode.
 *        Such a value still counts as a choice, so the mode it falls back to is strict.
 * @param pConnectProps Connection properties holding what each source recorded.
 * @return true if any SSLMode or EncryptionMethod value names no mode.
 */
bool anySslValueUnreadable(const RS_CONNECT_PROPS_INFO *pConnectProps) {
    if (pConnectProps->connSslMode.has_value() &&
        !pConnectProps->connSslMode->empty() &&
        !parseSslMode(*pConnectProps->connSslMode).has_value()) {
        return true;
    }
    if (pConnectProps->dsnSslMode.has_value() &&
        !pConnectProps->dsnSslMode->empty() &&
        !parseSslMode(*pConnectProps->dsnSslMode).has_value()) {
        return true;
    }
    if (pConnectProps->connEncryptionMethod.has_value() &&
        !parseEncryptionMethod(*pConnectProps->connEncryptionMethod).has_value()) {
        return true;
    }
    if (pConnectProps->dsnEncryptionMethod.has_value() &&
        !parseEncryptionMethod(*pConnectProps->dsnEncryptionMethod).has_value()) {
        return true;
    }
    return false;
}

/**
 * @brief Records the chosen SSL mode, where it came from and its mismatch policy.
 * @param pConnectProps Connection properties to update.
 * @param mode The chosen SSL mode.
 * @param source Which RS_SSL_MODE_SOURCE_* value supplied the mode.
 */
void applySslPolicy(RS_CONNECT_PROPS_INFO *pConnectProps, const std::string &mode,
                    int source) {
    rs_strncpy(pConnectProps->szSslMode, mode.c_str(),
               sizeof(pConnectProps->szSslMode));
    pConnectProps->iEncryptionMethod = encryptionMethodForMode(mode);
    pConnectProps->iSslModeSource = source;
    // Only the built-in default gets the mismatch allowance.
    pConnectProps->iSslMismatchPolicy =
        (source == RS_SSL_MODE_SOURCE_BUILT_IN_DEFAULT &&
         !anySslValueUnreadable(pConnectProps))
            ? PQ_SSL_MISMATCH_ALLOW_TEMPORARILY
            : PQ_SSL_MISMATCH_STRICT;
}

} // namespace

/**
 * @brief Reads an EncryptionMethod value that must be a whole number.
 * @param text The value as written; surrounding spaces are allowed.
 * @return The number, or RS_ENCRYPTION_METHOD_UNREADABLE if text is not entirely
 *         a number that fits in an int.
 */
int RS_CONN_INFO::readEncryptionMethod(const char *text) {
    // sscanf would read "0oops" as 0 (disable), so the whole value must be a number.
    char *end = nullptr;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (end == text || errno == ERANGE || value < INT_MIN || value > INT_MAX) {
        return RS_ENCRYPTION_METHOD_UNREADABLE;
    }
    while (*end == ' ' || *end == '\t') {
        ++end;
    }
    return *end == '\0' ? static_cast<int>(value) : RS_ENCRYPTION_METHOD_UNREADABLE;
}

/**
 * @brief Chooses the SSL mode and mismatch policy once the DSN and the connection
 *        string have both been read.
 * @param pConnectProps Connection properties; sets szSslMode, iEncryptionMethod,
 *        iSslModeSource and iSslMismatchPolicy.
 */
void RS_CONN_INFO::resolveSslPolicy(RS_CONNECT_PROPS_INFO *pConnectProps) {
    // Connection string beats DSN; SSLMode beats EncryptionMethod. A connection
    // SSLMode naming no mode masks the DSN SSLMode but not either EncryptionMethod.
    if (pConnectProps->connSslMode.has_value()) {
        std::optional<std::string> named =
            parseSslMode(*pConnectProps->connSslMode);
        if (named.has_value()) {
            applySslPolicy(pConnectProps, *named,
                           RS_SSL_MODE_SOURCE_CONN_SSL_MODE);
            return;
        }
        if (pConnectProps->connEncryptionMethod.has_value()) {
            named = parseEncryptionMethod(*pConnectProps->connEncryptionMethod);
            if (named.has_value()) {
                applySslPolicy(pConnectProps, *named,
                               RS_SSL_MODE_SOURCE_CONN_ENCRYPTION_METHOD);
                return;
            }
        }
        if (pConnectProps->dsnEncryptionMethod.has_value()) {
            named = parseEncryptionMethod(*pConnectProps->dsnEncryptionMethod);
            if (named.has_value()) {
                applySslPolicy(pConnectProps, *named,
                               RS_SSL_MODE_SOURCE_DSN_ENCRYPTION_METHOD);
                return;
            }
        }
        applySslPolicy(pConnectProps, "verify-full",
                       RS_SSL_MODE_SOURCE_BUILT_IN_DEFAULT);
        return;
    }

    if (pConnectProps->connEncryptionMethod.has_value()) {
        std::optional<std::string> named =
            parseEncryptionMethod(*pConnectProps->connEncryptionMethod);
        if (named.has_value()) {
            applySslPolicy(pConnectProps, *named,
                           RS_SSL_MODE_SOURCE_CONN_ENCRYPTION_METHOD);
            return;
        }
    }
    if (pConnectProps->dsnSslMode.has_value()) {
        std::optional<std::string> named =
            parseSslMode(*pConnectProps->dsnSslMode);
        if (named.has_value()) {
            applySslPolicy(pConnectProps, *named,
                           RS_SSL_MODE_SOURCE_DSN_SSL_MODE);
            return;
        }
    }
    if (pConnectProps->dsnEncryptionMethod.has_value()) {
        std::optional<std::string> named =
            parseEncryptionMethod(*pConnectProps->dsnEncryptionMethod);
        if (named.has_value()) {
            applySslPolicy(pConnectProps, *named,
                           RS_SSL_MODE_SOURCE_DSN_ENCRYPTION_METHOD);
            return;
        }
    }

    applySslPolicy(pConnectProps, "verify-full",
                   RS_SSL_MODE_SOURCE_BUILT_IN_DEFAULT);
}

/*====================================================================================================================================================*/

SQLRETURN RS_CONN_INFO::doConnection(RS_CONN_INFO *pConn) {
    // Both sources are read by now. Resolve before IAM copies szSslMode and
    // libpqConnect passes the mode and policy to libpq.
    RS_CONN_INFO::resolveSslPolicy(pConn->pConnectProps);


  SQLRETURN rc = SQL_SUCCESS;
  RS_CONNECT_PROPS_INFO *pConnectProps = pConn->pConnectProps;
  bool isNativeAuth = false;

  // Capture pre-authentication credentials before auth may overwrite them;
  // the completed connection string echoes these values.
  rs_strncpy(pConnectProps->szOrigUser, pConnectProps->szUser,
             sizeof(pConnectProps->szOrigUser));
  rs_strncpy(pConnectProps->szOrigPassword, pConnectProps->szPassword,
             sizeof(pConnectProps->szOrigPassword));

  // The credential requests below read CaFile or CaPath, so refuse a too-long path here,
  // before libpqConnect. A password connection is left alone. Plugin names identify native
  // connections because isNativeAuth is set later for connection-string-only ones.
  if (pConnectProps->isIAMAuth || pConnectProps->isNativeAuth ||
      (pConnectProps->pIamProps &&
       rs_auth_plugin_reaches_iam_path(pConnectProps->pIamProps->szPluginName))) {
    rc = rejectOverlongAuthCaPaths(pConn);
    if (rc == SQL_ERROR) {
      return rc;
    }
  }

  // Check for IAM connection
  if(pConnectProps->isIAMAuth) {

	// Check for Redahift Native Auth
    RS_IAM_CONN_PROPS_INFO *pIamProps =  pConn->pConnectProps->pIamProps;

	if (pIamProps->szPluginName[0] != '\0'
		&& _stricmp(pIamProps->szPluginName, IAM_PLUGIN_JWT) == 0)
	{
		rs_strncpy(pConnectProps->szIdpType, "AzureAD", MAX_IDEN_LEN);
		isNativeAuth = true;
	} // Redshift native auth
	else
	{
		// Copy some DB Properties required for IAM
		rs_strncpy(pIamProps->szUser, pConnectProps->szUser,sizeof(pIamProps->szUser));
		rs_strncpy(pIamProps->szPassword, pConnectProps->szPassword,sizeof(pIamProps->szPassword));
		copyCommonConnectionProperties(pIamProps, pConnectProps);

		// Do IAM authentication and get derived user name and the temp db password
		try
		{
			if (pIamProps->szPluginName[0] != '\0'
				&& _stricmp(pIamProps->szPluginName, IAM_PLUGIN_BROWSER_AZURE_OAUTH2) == 0)
			{
				isNativeAuth = true;
				invokeNativePluginAuthentication(pConn, true);
				rs_strncpy(pConnectProps->szIdpType, "AzureAD", MAX_IDEN_LEN);
			} // Redshift native auth
			else
			{
				RsIamEntry::IamAuthentication(pConn->pConnectProps->isIAMAuth,
					pConn->pConnectProps->pIamProps,
					pConn->pConnectProps->pHttpsProps,
					pConn->iamSettings);
			}
        } catch (const RsErrorException &ex) {
            // log output format for typeid(ex).name() depends on the compiler
            // implementation
            RS_LOG_ERROR("doConnection",
                         "Caught RsErrorException, typeid=%s, msg=%s",
                         typeid(ex).name(), ex.getErrorMessage());
            addError(&pConn->pErrorList, "HY000", ex.getErrorMessage(),
                        0, pConn);
            return SQL_ERROR;
        } catch (const std::exception &ex) {
            // log output format for typeid(ex).name() depends on the compiler
            // implementation
            RS_LOG_ERROR("doConnection",
                            "Caught std::exception, typeid=%s, msg=%s",
                            typeid(ex).name(), ex.what());
            addError(&pConn->pErrorList, "HY000", (char *)ex.what(), 0,
                        pConn);
            return SQL_ERROR;
        } catch (...) {
            RS_LOG_ERROR("doConnection", "Caught unknown exception");
            addError(&pConn->pErrorList, "HY000",
                        (char *)"IAM Unknown Error", 0, pConn);
            return SQL_ERROR;
        }

		if (!isNativeAuth)
		{
			// Copy user name, password, host, and port from IAM
			rs_strncpy(pConnectProps->szUser, pConn->iamSettings.m_username.c_str(), sizeof(pConnectProps->szUser));
			rs_strncpy(pConnectProps->szPassword, pConn->iamSettings.m_password.c_str(), sizeof(pConnectProps->szPassword));

			if (!(pConn->iamSettings.m_host.empty())) {
				rs_strncpy(pConnectProps->szHost, pConn->iamSettings.m_host.c_str(), sizeof(pConnectProps->szHost));
			}

			if (pConn->iamSettings.m_port != 0)
				snprintf(pConnectProps->szPort, sizeof(pConnectProps->szPort), "%d", pConn->iamSettings.m_port);
		}
		else
		{
			copyIdpToken(pIamProps, pConn->iamSettings.m_web_identity_token);
		}
	} // Non Redshift Native Auth

  } // IAM
  else {
    rc = handleFederatedNonIamConnection(pConn);
    if(rc == SQL_ERROR) {
        return rc;
    }
  }

  RS_LOG_DEBUG("RSCNN",
      "doConnection: DSN=%s, Host=%s, Port=%s, Database=%s, User=%s, "
      "SSLMode=%s, IAM=%s, NativeAuth=%s, AuthType=%s, PluginName=%s, "
      "ClusterId=%s, Region=%s, Workgroup=%s",
      pConnectProps->szDSN[0] ? pConnectProps->szDSN : "(empty)",
      pConnectProps->szHost[0] ? pConnectProps->szHost : "(empty)",
      pConnectProps->szPort[0] ? pConnectProps->szPort : "(empty)",
      pConnectProps->szDatabase[0] ? pConnectProps->szDatabase : "(empty)",
      pConnectProps->szUser[0] ? pConnectProps->szUser : "(empty)",
      pConnectProps->szSslMode[0] ? pConnectProps->szSslMode : "(empty)",
      pConnectProps->isIAMAuth ? "true" : "false",
      pConnectProps->isNativeAuth ? "true" : "false",
      pConnectProps->pIamProps && pConnectProps->pIamProps->szAuthType[0]
          ? pConnectProps->pIamProps->szAuthType : "(empty)",
      pConnectProps->pIamProps && pConnectProps->pIamProps->szPluginName[0]
          ? pConnectProps->pIamProps->szPluginName : "(empty)",
      pConnectProps->pIamProps && pConnectProps->pIamProps->szClusterId[0]
          ? pConnectProps->pIamProps->szClusterId : "(empty)",
      pConnectProps->pIamProps && pConnectProps->pIamProps->szRegion[0]
          ? pConnectProps->pIamProps->szRegion : "(empty)",
      pConnectProps->pIamProps && pConnectProps->pIamProps->szWorkGroup[0]
          ? pConnectProps->pIamProps->szWorkGroup : "(empty)");

  rc = libpqConnect(pConn);

  return rc;
}


/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Read registry or odbc.ini using given section name and key name.
//
int RS_SQLGetPrivateProfileString(const char *pSectionName, char *pKey, char *pDflt, char *pReturn, int iSize, char *pFile)
{
#ifdef WIN32
    return SQLGetPrivateProfileString(pSectionName, pKey, pDflt, pReturn, iSize, pFile);
#endif
#if defined LINUX 
    return RsIni::getPrivateProfileString(pSectionName, pKey, pDflt, pReturn, iSize, pFile);
#endif
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Read Redshift ini file using given section name and key name.
//
int RS_GetPrivateProfileString(const char *pSectionName, const char *pKey, const char *pDflt, char *pReturn, int iSize, char *pFile)
{
#ifdef WIN32
	return GetPrivateProfileString(pSectionName, pKey, pDflt, pReturn, iSize, pFile);
#endif
#if defined LINUX 
	return RsIni::getPrivateProfileStringWithFullPath(pSectionName, pKey, pDflt, pReturn, iSize, pFile);
#endif
}

// See rsodbc.h for the documented contract of this function.
size_t RS_appendSuppliedCredentialsToConnStr(
    RS_CONNECT_PROPS_INFO *pConnectProps, char *szConnStrOut, size_t cbConnStrOut)
{
    size_t addedLen = 0;
    const char *pKeyword = NULL;

    if (pConnectProps->szOrigUser[0])
    {
        pKeyword = (pConnectProps->iUserKeyWordType == SHORT_NAME_KEYWORD) ? "UID=" : "LogonID=";
        if (szConnStrOut && (cbConnStrOut > 0))
        {
            strncat(szConnStrOut, pKeyword, (cbConnStrOut - strlen(szConnStrOut) - 1));
            strncat(szConnStrOut, pConnectProps->szOrigUser, (cbConnStrOut - strlen(szConnStrOut) - 1));
            strncat(szConnStrOut, ";", (cbConnStrOut - strlen(szConnStrOut) - 1));
        }
        addedLen += strlen(pKeyword) + strlen(pConnectProps->szOrigUser) + strlen(";");
    }

    if (pConnectProps->szOrigPassword[0])
    {
        pKeyword = (pConnectProps->iPasswordKeyWordType == SHORT_NAME_KEYWORD) ? "PWD=" : "Password=";
        if (szConnStrOut && (cbConnStrOut > 0))
        {
            strncat(szConnStrOut, pKeyword, (cbConnStrOut - strlen(szConnStrOut) - 1));
            strncat(szConnStrOut, pConnectProps->szOrigPassword, (cbConnStrOut - strlen(szConnStrOut) - 1));
            strncat(szConnStrOut, ";", (cbConnStrOut - strlen(szConnStrOut) - 1));
        }
        addedLen += strlen(pKeyword) + strlen(pConnectProps->szOrigPassword) + strlen(";");
    }

    return addedLen;
}
