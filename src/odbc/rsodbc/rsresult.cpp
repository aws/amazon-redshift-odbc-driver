/*-------------------------------------------------------------------------
*
* Copyright(c) 2020, Amazon.com, Inc. or Its Affiliates. All rights reserved.
*
* Author: igarish
*-------------------------------------------------------------------------
*/

#include "rsodbc.h"
#include "rsutil.h"
#include "rsunicode.h"
#include "rstrace.h"
#include "rsoptions.h"
#include "rsmin.h"
#include <string>

#ifdef __cplusplus
extern "C" {
#endif

int pgIsFileCreatedCsc(PGresult * pgResult);
int pgReadNextBatchOfRowsCsc(PGresult * res, int *piError);
int pgReadPreviousBatchOfRowsCsc(PGresult * res, int *piError);
int pgReadFirstBatchOfRowsCsc(PGresult * res, int *piError);
int pgGetFirstRowIndexCsc(PGresult * res);
int pgReadLastBatchOfRowsCsc(PGresult * res, int *piError);
int pgReadAbsoluteBatchOfRowsCsc(PGresult * res, int *piError, int *indexBuf);
int pgIsFirstBatchCsc(PGresult * pgResult);
int pgIsLastBatchCsc(PGresult * pgResult);
int pgGetExecuteNumberCsc(PGresult * pgResult);
void pgWaitForCscNextResult(void *_pCscStatementContext, PGresult * res, int resultExecutionNumber);

#ifdef __cplusplus
}
#endif

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLNumResultCols returns the number of columns in a result set.
//
// IRD: SQL_DESC_COUNT 
SQLRETURN  SQL_API SQLNumResultCols(SQLHSTMT phstmt,
                                    SQLSMALLINT *pColumnCount)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
    RS_RESULT_INFO *pResult;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLNumResultCols(FUNC_CALL, 0, phstmt, pColumnCount);

    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);

    if(pColumnCount == NULL)
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY009", "Invalid use of null pointer", 0, NULL);
        goto error; 
    }

    *pColumnCount = 0;
    pResult = pStmt->pResultHead;

    if(pResult)
        *pColumnCount = (SQLSMALLINT) pResult->iNumberOfCols;
    else 
    if(pStmt->pPrepareHead && pStmt->pPrepareHead->pResultForDescribeCol && pStmt->iStatus == RS_PREPARE_STMT)
        *pColumnCount = (SQLSMALLINT) pStmt->pPrepareHead->pResultForDescribeCol->iNumberOfCols;

error:

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLNumResultCols(FUNC_RETURN, rc, phstmt, pColumnCount);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLDescribeCol returns the result descriptor  column name,type, column size, decimal digits, and nullability  
// for one column in the result set. This information also is available in the fields of the IRD.
//
SQLRETURN  SQL_API SQLDescribeCol(SQLHSTMT phstmt,
                                   SQLUSMALLINT hCol, 
                                   SQLCHAR *pColName,
                                   SQLSMALLINT cbLen, 
                                   SQLSMALLINT *pcbLen,
                                   SQLSMALLINT *pDataType,  
                                   SQLULEN *pColSize,
                                   SQLSMALLINT *pDecimalDigits,  
                                   SQLSMALLINT *pNullable)
{
    SQLRETURN rc;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLDescribeCol(FUNC_CALL, 0, phstmt, hCol, pColName, cbLen, pcbLen, pDataType, pColSize, pDecimalDigits, pNullable);

    rc = RS_STMT_INFO::RS_SQLDescribeCol(phstmt, hCol, pColName, cbLen, pcbLen, pDataType, pColSize, pDecimalDigits, pNullable);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLDescribeCol(FUNC_RETURN, rc, phstmt, hCol, pColName, cbLen, pcbLen, pDataType, pColSize, pDecimalDigits, pNullable);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLDescribeCol and SQLDescribeColW.
//
// IRD: SQL_DESC_NAME
// IRD: SQL_DESC_CONCISE_TYPE
// IRD: SQL_DESC_NULLABLE
SQLRETURN  SQL_API RS_STMT_INFO::RS_SQLDescribeCol(SQLHSTMT phstmt,
                                       SQLUSMALLINT hCol, 
                                       SQLCHAR *pColName,
                                       SQLSMALLINT cbLen, 
                                       SQLSMALLINT *pcbLen,
                                       SQLSMALLINT *pDataType,  
                                       SQLULEN *pColSize,
                                       SQLSMALLINT *pDecimalDigits,  
                                       SQLSMALLINT *pNullable)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
    RS_RESULT_INFO *pResult;
    RS_DESC_REC *pDescRecHead = NULL;

    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);
    pResult = pStmt->pResultHead;
    if(!pResult)
    {
        if(pStmt->pPrepareHead && pStmt->pPrepareHead->pResultForDescribeCol && pStmt->iStatus == RS_PREPARE_STMT)
        {
            pResult = pStmt->pPrepareHead->pResultForDescribeCol;
            if(pResult)
                pDescRecHead = pResult->pIRDRecs;
        }
    }
    else
        pDescRecHead = pStmt->pIRD->pDescRecHead;

    if(pResult)
    {
        if(pResult->iNumberOfCols && pDescRecHead)
        {
            if(hCol > 0 && hCol <= pResult->iNumberOfCols)
            {
                RS_DESC_REC *pDescRec = &pDescRecHead[hCol - 1];

                rc = copyStrDataSmallLen(pDescRec->szName, SQL_NTS, (char *)pColName, cbLen, pcbLen, &pStmt->pErrorList);

                if(pDataType)
                    *pDataType = pDescRec->hConciseType;

                if(pColSize)
                    *pColSize = getSize(pDescRec->hConciseType, pDescRec->iSize);

                if(pDecimalDigits)
                    *pDecimalDigits = getScale(pDescRec->hConciseType, pDescRec->hScale);

                if(pNullable)
                    *pNullable = pDescRec->hNullable;

                // Convert to ODBC2 type, if needed
                CONVERT_TO_ODBC2_SQL_DATE_TYPES(pStmt, pDataType);
            }
            else
            {
                rc = SQL_ERROR;
                addError(&pStmt->pErrorList,"HY000", "SQLDescribeCol: Invalid column number", 0, NULL);
                goto error; 
            }
        }
        else
        {
            rc = SQL_ERROR;
            addError(&pStmt->pErrorList,"07005", "No columns found", 0, NULL);
            goto error; 
        }
    }
    else
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY000", "No result found", 0, NULL);
        goto error; 
    }

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Unicode version of SQLDescribeCol.
//
SQLRETURN SQL_API SQLDescribeColW(SQLHSTMT phstmt, SQLUSMALLINT hCol,
                                  SQLWCHAR *pwColName, SQLSMALLINT cchLen,
                                  SQLSMALLINT *pcchLen, SQLSMALLINT *pDataType,
                                  SQLULEN *pColSize,
                                  SQLSMALLINT *pDecimalDigits,
                                  SQLSMALLINT *pNullable) {
    SQLRETURN rc = SQL_SUCCESS;
    char szColName[MAX_IDEN_LEN + 1] = {0};
    size_t copiedChars = 0;
    size_t totalCharsNeeded = 0;

    if (IS_TRACE_LEVEL_API_CALL()) {
        TraceSQLDescribeColW(FUNC_CALL, 0, phstmt, hCol, pwColName, cchLen,
                             pcchLen, pDataType, pColSize, pDecimalDigits,
                             pNullable);
    }

    // RAII: always trace the return once, no matter where we exit
    auto trace_on_exit = make_scope_exit([&]() noexcept {
        if (IS_TRACE_LEVEL_API_CALL()) {
            TraceSQLDescribeColW(FUNC_RETURN, rc, phstmt, hCol, pwColName,
                                 (SQLSMALLINT)copiedChars, pcchLen, pDataType,
                                 pColSize, pDecimalDigits, pNullable);
        }
    });

    // Validate handle
    if (!VALID_HSTMT(phstmt)) {
        rc = SQL_INVALID_HANDLE;
        return rc;
    }
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;

    // Validate BufferLength
    if (cchLen < 0) {
        if (pcchLen)
            *pcchLen = 0;
        addError(&pStmt->pErrorList, "HY090", "Invalid string or buffer length",
                 0, NULL);
        RS_LOG_ERROR("SQLDescribeColW", "Invalid string or buffer length");
        rc = SQL_ERROR;
        return rc;
    }

    // Inner ANSI call
    rc = RS_STMT_INFO::RS_SQLDescribeCol(phstmt, hCol, (SQLCHAR *)szColName,
                                         MAX_IDEN_LEN, nullptr, pDataType,
                                         pColSize, pDecimalDigits, pNullable);
    if (!SQL_SUCCEEDED(rc)) {
        if (pcchLen)
            *pcchLen = 0;
        return rc;
    }
    if (szColName[0] == '\0') {
        if (pcchLen)
            *pcchLen = 0;
        return rc;
    }

    // Compute required wide length
    totalCharsNeeded = utf8_to_sqlwchar_strlen(szColName, SQL_NTS);

    const size_t capChars = (cchLen > 0) ? (size_t)cchLen : 0;

    // Length inquiry: no buffer → success, just set length
    if (pwColName == nullptr) {
        if (pcchLen)
            *pcchLen = (SQLSMALLINT)totalCharsNeeded;
        return rc;
    }

    // Zero-capacity buffer: truncation, no write
    if (capChars == 0) {
        if (pcchLen)
            *pcchLen = (SQLSMALLINT)totalCharsNeeded;
        if (rc == SQL_SUCCESS)
            rc = SQL_SUCCESS_WITH_INFO;
        addError(&pStmt->pErrorList, "01004", "String data, right truncated", 0,
                 NULL);
        return rc;
    }

    // Convert to temp wide buffer and copy
    SQLWCHAR *tempBuffer = nullptr;
    auto free_temp = make_scope_exit([&]() noexcept {
        if (tempBuffer)
            rs_free(tempBuffer);
    });

    const size_t srcLenBytes = std::strlen(szColName);
    size_t allocLen =
        utf8_to_sqlwchar_alloc(szColName, srcLenBytes, &tempBuffer);
    if (!tempBuffer) {
        if (pcchLen)
            *pcchLen = 0;
        addError(&pStmt->pErrorList, "HY000",
                 "Memory allocation failure during character conversion", 0,
                 NULL);
        rc = SQL_ERROR;
        return rc;
    }

    SQLRETURN copy_rc =
        copySqlwForClient(pwColName, tempBuffer, totalCharsNeeded, capChars,
                          nullptr, &copiedChars, sizeofSQLWCHAR());

    if (!SQL_SUCCEEDED(copy_rc)) {
        if (pcchLen)
            *pcchLen = 0;
        rc = copy_rc;
        return rc;
    }

    // Merge severities: any SWI wins
    rc = (copy_rc == SQL_SUCCESS_WITH_INFO) ? SQL_SUCCESS_WITH_INFO : rc;
    if (pcchLen)
        *pcchLen = (SQLSMALLINT)totalCharsNeeded;

    return rc; // both scope_exit guards run
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// In ODBC 3.x, the ODBC 2.0 function SQLColAttributes has been replaced by SQLColAttribute. 
//
SQLRETURN SQL_API SQLColAttributes(SQLHSTMT  phstmt,
                                    SQLUSMALLINT   hCol,
                                    SQLUSMALLINT   hOption,
                                    SQLPOINTER     pcValue,
                                    SQLSMALLINT    cbLen,
                                    SQLSMALLINT    *pcbLen,
                                    SQLLEN         *plValue)
{
    SQLRETURN rc;
    SQLUSMALLINT hFieldIdentifier = mapColAttributesToColAttributeIdentifier(hOption);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLColAttributes(FUNC_CALL, 0, phstmt, hCol, hFieldIdentifier, pcValue, cbLen, pcbLen, plValue);

    rc = RS_STMT_INFO::RS_SQLColAttribute(phstmt, hCol, hFieldIdentifier, pcValue, cbLen, pcbLen, plValue);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLColAttributes(FUNC_RETURN, rc, phstmt, hCol, hFieldIdentifier, pcValue, cbLen, pcbLen, plValue);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Unicode version of SQLColAttributes.
//
SQLRETURN SQL_API SQLColAttributesW(SQLHSTMT     phstmt,
                                    SQLUSMALLINT hCol, 
                                    SQLUSMALLINT hOption,
                                    SQLPOINTER   pwValue, 
                                    SQLSMALLINT  cbLen,
                                    SQLSMALLINT *pcbLen, 
                                    SQLLEN        *plValue)
{
    SQLRETURN rc;
    SQLUSMALLINT hFieldIdentifier = mapColAttributesToColAttributeIdentifier(hOption);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLColAttributesW(FUNC_CALL, 0, phstmt, hCol, hFieldIdentifier, pwValue, cbLen, pcbLen, plValue);
    size_t copiedChars = 0;
    rc = RS_STMT_INFO::RS_SQLColAttributeW(phstmt, hCol, hFieldIdentifier, pwValue, cbLen, pcbLen, plValue, &copiedChars);

    if(IS_TRACE_LEVEL_API_CALL()) {
        TraceSQLColAttributesW(FUNC_RETURN, rc, phstmt, hCol, hFieldIdentifier, pwValue, copiedChars * sizeofSQLWCHAR(), pcbLen, plValue);
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLBindCol binds application data buffers to columns in the result set.
//
SQLRETURN  SQL_API SQLBindCol(SQLHSTMT phstmt,
                                SQLUSMALLINT hCol, 
                                SQLSMALLINT hType,
                                SQLPOINTER pValue, 
                                SQLLEN cbLen, 
                                SQLLEN *pcbLenInd)
{
    SQLRETURN rc = SQL_SUCCESS;
    
    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLBindCol(FUNC_CALL, 0, phstmt, hCol, hType, pValue, cbLen, pcbLenInd);

    rc = RS_STMT_INFO::RS_SQLBindCol(phstmt, hCol, hType, pValue, cbLen, pcbLenInd);
    
    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLBindCol(FUNC_RETURN, rc, phstmt, hCol, hType, pValue, cbLen, pcbLenInd);

    return rc;
}

SQLRETURN  SQL_API RS_STMT_INFO::RS_SQLBindCol(SQLHSTMT phstmt,
                                SQLUSMALLINT hCol, 
                                SQLSMALLINT hType,
                                SQLPOINTER pValue, 
                                SQLLEN cbLen, 
                                SQLLEN *pcbLenInd){

    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
    RS_DESC_REC *pDescRec;

    if(!VALID_HSTMT(phstmt))
    {
        return SQL_INVALID_HANDLE;
    }

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);

    if(hCol <= 0)
    {
        addError(&pStmt->pErrorList,"HY000", "SQLBindCol: Invalid column number", 0, NULL);
        return SQL_ERROR; 
    }

    // BufferLength becomes the int column-wise array stride for SQL_C_BINARY, so reject
    // values that are negative or don't fit in an int instead of narrowing them. It's only
    // used when there's a data buffer, so unbinding (both pointers NULL) and indicator-only
    // bindings ignore it, as the spec says.
    if (hType == SQL_C_BINARY && pValue != NULL &&
        (cbLen < 0 || cbLen > (std::numeric_limits<int>::max)())) {
        addError(&pStmt->pErrorList,"HY090", "Invalid string or buffer length", 0, NULL);
        return SQL_ERROR;
    }

    if(pValue == NULL && pcbLenInd == NULL)
    {
        // Unbind it
        releaseDescriptorRecByNum(pStmt->pStmtAttr->pARD, hCol);
    }
    else
    {
        // Find if binding already exist, then it's re-bind.
        pDescRec = checkAndAddDescRec(pStmt->pStmtAttr->pARD, hCol, FALSE, NULL);
        if(pDescRec == NULL)
        {
            addError(&pStmt->pErrorList,"HY001", "Memory allocation error", 0, NULL);
            return SQL_ERROR;
        }

        if(pDescRec)
        {
            // Store app values
            pDescRec->hRecNumber = hCol;
            syncFieldsFromConciseType(pDescRec, hType);
            pDescRec->pValue    = pValue;
            pDescRec->cbLen        = cbLen;
            pDescRec->pcbLenInd = pcbLenInd;

            pDescRec->iOctetLen = getOctetLenUsingCType(hType, (int)cbLen);
        }
    }

    return SQL_SUCCESS;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLFetch fetches the next rowset of data from the result set and returns data for all bound columns.
//
// Page 652 for IRD/ARD.
SQLRETURN  SQL_API SQLFetch(SQLHSTMT phstmt)
{
    SQLRETURN rc;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFetch(FUNC_CALL, 0, phstmt);

    int const iHadPortal = VALID_HSTMT(phstmt) ? static_cast<int>(((RS_STMT_INFO *)phstmt)->iPortalActive) : FALSE;
    rc = RS_STMT_INFO::RS_SQLFetchScroll(phstmt, SQL_FETCH_NEXT, 0);
    if(VALID_HSTMT(phstmt))
    {
        releaseConnectionAfterFetch((RS_STMT_INFO *)phstmt, rc, iHadPortal);
    }

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFetch(FUNC_RETURN, rc, phstmt);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLMoreResults determines whether more results are available on a statement containing SELECT, UPDATE, INSERT, 
// or DELETE statements and, if so, initializes processing for those results.
//
SQLRETURN SQL_API SQLMoreResults(SQLHSTMT    phstmt)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
    RS_RESULT_INFO *pResult;
    int iNewClaim = FALSE;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLMoreResults(FUNC_CALL, 0, phstmt);

    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);
    pResult = pStmt->pResultHead;

    if(pResult)
    {
        int currentExecuteNumber = pgGetExecuteNumberCsc(pResult->pgResult);
		int iStreamingCursor = FALSE;

        // A UseDeclareFetch cursor has one result: moving past it ends the
        // cursor, so close it and its transaction.
        if(pStmt->iPortalActive)
        {
            libpqPortalClose(pStmt, TRUE);
        }

        // Wait for next result, if any. 
        pgWaitForCscNextResult(pStmt->pCscStatementContext,pResult->pgResult, currentExecuteNumber);

        // EnforceSingleStatement: claim the connection, as an execute does,
        // when the next result is read from the wire. A result already in
        // memory needs no claim.
        if(doesNextResultNeedConnection(pStmt)
            && !claimConnectionForStatement(pStmt, &iNewClaim))
        {
            rc = SQL_ERROR;
            addStatementInProgressError(pStmt);
            goto error;
        }

        // Move to next Result; 
        pStmt->pResultHead = pStmt->pResultHead->pNext;

        // Free current result
        releaseResult(pResult, TRUE, pStmt);

        // Get next result
        pResult = pStmt->pResultHead;

		if(!pResult
			&& pStmt->pCscStatementContext 
			&& isStreamingCursorMode(pStmt)
			&& !(libpqIsEndOfStreamingCursorQuery(pStmt))
		)
		{
			// Read Next Result from socket
			rc = libpqReadNextResultOfStreamingCursor(pStmt, pStmt->pCscStatementContext, pStmt->phdbc->pgConn, TRUE);
            if(rc == SQL_ERROR) {
                RS_LOG_ERROR("STRIO", "Streaming cursor: failed to read next result set");
                // Retire the dead stream, as SQLFetch's streaming read error
                // does, so it stops counting as data on the wire and the
                // error path below gives the connection back.
                libpqSetEndOfStreamingCursorQuery(pStmt, TRUE);
                goto error;
            }

			iStreamingCursor = TRUE;

			// Get next result
			pResult = pStmt->pResultHead;
		}


        if(!pResult)
		{
            rc = SQL_NO_DATA_FOUND;
		}
        else
        {
			if(!iStreamingCursor)
			{
				// Copy IRD recs.
				copyIRDRecsFromResult(pStmt->pResultHead, pStmt->pIRD);
			}
        }
    }
    else
    {
        // ODBC spec Appendix B state transition table: SQLMoreResults always
        // returns SQL_NO_DATA in states S1 (allocated), S2-S3 (prepared), and
        // S4 (executed, last result). HY010 for SQLMoreResults is exclusively
        // a Driver Manager responsibility (async/need-data scenarios per "(DM)"
        // prefix in the diagnostics table). Simba 1.x also returns SQL_NO_DATA here.
        rc = SQL_NO_DATA_FOUND;
    }

error:

    // releaseConnectionIfStatementDone keeps the connection for a statement
    // waiting for data-at-execution.
    if(VALID_HSTMT(phstmt))
    {
        releaseConnectionIfStatementDone(pStmt, rc);
    }

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLMoreResults(FUNC_RETURN, rc, phstmt);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLExtendedFetch fetches the specified rowset of data from the result set and returns data for all bound columns.
//
SQLRETURN SQL_API SQLExtendedFetch(SQLHSTMT  phstmt,
                                    SQLUSMALLINT    hFetchOrientation,
                                    SQLLEN          iFetchOffset,
                                    SQLULEN         *piRowCount,
                                    SQLUSMALLINT    *phRowStatus)
{
    SQLRETURN rc;
    SQLRETURN rc1;
    void *pSavRowsFetchedPtr = NULL;
    void *pSavRowStatusPtr = NULL;
    RS_ERROR_INFO *pSavedErrorList = NULL;
    int iHadPortal = FALSE;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLExtendedFetch(FUNC_CALL, 0, phstmt, hFetchOrientation, iFetchOffset, piRowCount, phRowStatus);

    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    if(piRowCount)
    {
        rc = RsOptions::RS_SQLGetStmtAttr(phstmt, SQL_ATTR_ROWS_FETCHED_PTR,&pSavRowsFetchedPtr,sizeof(void *),NULL);

        if(rc != SQL_SUCCESS)
            goto error;

        *piRowCount = 0;

        rc = RsOptions::RS_SQLSetStmtAttr(phstmt, SQL_ATTR_ROWS_FETCHED_PTR, piRowCount, sizeof(void *));

        if(rc != SQL_SUCCESS)
            goto error;
    }

    if(phRowStatus)
    {
        rc = RsOptions::RS_SQLGetStmtAttr(phstmt, SQL_ATTR_ROW_STATUS_PTR,&pSavRowStatusPtr,sizeof(void *),NULL);

        if(rc != SQL_SUCCESS)
            goto error;

        rc = RsOptions::RS_SQLSetStmtAttr(phstmt, SQL_ATTR_ROW_STATUS_PTR, phRowStatus, sizeof(void *));

        if(rc != SQL_SUCCESS)
            goto error;
    }

    iHadPortal = ((RS_STMT_INFO *)phstmt)->iPortalActive;
    rc = RS_STMT_INFO::RS_SQLFetchScroll(phstmt, hFetchOrientation, iFetchOffset);
    if(VALID_HSTMT(phstmt))
    {
        releaseConnectionAfterFetch((RS_STMT_INFO *)phstmt, rc, iHadPortal);
    }

    // Save error state if fetch failed to prevent error list getting clear in
    // following internal API called
    if (rc != SQL_SUCCESS) {
        RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
        pSavedErrorList = pStmt->pErrorList;
        pStmt->pErrorList = NULL;
    }

    // Reset user pointers
    if(piRowCount)
    {
        rc1 = RsOptions::RS_SQLSetStmtAttr(phstmt, SQL_ATTR_ROWS_FETCHED_PTR, pSavRowsFetchedPtr, sizeof(void *));

        if(rc1 != SQL_SUCCESS)
        {
            rc = rc1;
            goto error;
        }
    }

    if(phRowStatus)
    {
        rc1 = RsOptions::RS_SQLSetStmtAttr(phstmt, SQL_ATTR_ROW_STATUS_PTR, pSavRowStatusPtr, sizeof(void *));

        if(rc1 != SQL_SUCCESS)
        {
            rc = rc1;
            goto error;
        }
    }

error:
    // Restore error state if it was saved
    if (pSavedErrorList) {
        RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
        pStmt->pErrorList = clearErrorList(pStmt->pErrorList);
        pStmt->pErrorList = pSavedErrorList;
    }

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLExtendedFetch(FUNC_RETURN, rc, phstmt, hFetchOrientation, iFetchOffset, piRowCount, phRowStatus);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLGetData retrieves data for a single column in the result set.
//
// SQL_ARD_TYPE
SQLRETURN  SQL_API SQLGetData(SQLHSTMT phstmt,
                                  SQLUSMALLINT hCol, 
                                  SQLSMALLINT hType,
                                  SQLPOINTER pValue, 
                                  SQLLEN cbLen,
                                  SQLLEN *pcbLenInd)
{
    SQLRETURN rc;
    /*
    We use an additional internal variable (pcbLenIndInternal) because:

    1- We could use its value for other internal purposes
    and NULL pcbLenInd will not be useful. This variable is used to safeguard
    TraceSQLGetData(FUNC_RETURN) against attempting to print uninitialized
    pValue buffer.

    2- In RS_SQLGetData function, in certain conditions NULL pcbLenInd is useful
    to trigger an error.

    So for one some case, we can't afford to have NULL, and for other
    another usecase, NULL is a trigger to do something necessary. Therefore we
    simply introduced another variable.
    */
    SQLLEN pcbLenIndInternal = (std::numeric_limits<SQLLEN>::min)();

    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLGetData(FUNC_CALL, 0, phstmt, hCol, hType, pValue, cbLen, pcbLenInd);

    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    rc = RS_STMT_INFO::RS_SQLGetData(pStmt, hCol, hType, pValue, cbLen,
                                     pcbLenInd, FALSE, pcbLenIndInternal);
    if (pcbLenInd &&
        pcbLenIndInternal != (std::numeric_limits<SQLLEN>::min)()) {
        *pcbLenInd = pcbLenIndInternal;
    }

error:
    if (IS_TRACE_LEVEL_API_CALL()) {
        TraceSQLGetData(FUNC_RETURN, rc, phstmt, hCol, hType, pValue,
                        cbLen, pcbLenInd);
    }
    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLGetData and SQLFetchScroll.
//
SQLRETURN  SQL_API RS_STMT_INFO::RS_SQLGetData(RS_STMT_INFO *pStmt,
                                  SQLUSMALLINT hCol, 
                                  SQLSMALLINT hType,
                                  SQLPOINTER pValue, 
                                  SQLLEN cbLen,
                                  SQLLEN *pcbLenInd,
                                  int iInternal,
                                  SQLLEN &pcbLenIndInternal)

{

    if (!VALID_HSTMT(pStmt)) {
        RS_LOG_ERROR("RS_SQLGetData", "Invalid statement handle");
        return SQL_INVALID_HANDLE;
    }

    SQLRETURN rc = SQL_SUCCESS;

    RS_RESULT_INFO *pResult = pStmt->pResultHead;
    SQLSMALLINT actualCType = hType;

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);

    if(pcbLenInd)
        *pcbLenInd = 0L;
    /*
    We use an additional internal variable because:
    1- We could use its value for other internal purposes (in trace functions)
    and NULL pcbLenInd will not be useful.
    2- In this function, in certain conditions NULL pcbLenInd should emit an
    error So for one some case, we can't afford to have NULL, and for other
    another usecase, NULL is a trigger to do something necessary. Therefore we
    simply introduced another variable
    */
    pcbLenIndInternal = 0;

    // Buffer length validation
    if (cbLen < 0) {
        addError(&pStmt->pErrorList, "HY090", "Invalid string or buffer length", 0, NULL);
        return SQL_ERROR;
    }

    // Validate TargetValuePtr - cannot be NULL per ODBC spec
    // Exception: internal calls from SQLFetchScroll may pass NULL for unbound columns
    if (!iInternal && pValue == NULL) {
        addError(&pStmt->pErrorList, "HY009", "Invalid use of null pointer", 0, NULL);
        return SQL_ERROR;
    }

    // Check for result set existence
    if (!pResult)
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"24000", "Invalid cursor state", 0, NULL);
        goto error;
    }

    // Handle SQL_ARD_TYPE - must have valid ARD record or return error
    if (hType == SQL_ARD_TYPE) {
        // Find existing ARD record (read-only, don't create)
        RS_DESC_REC *pARDRec =
            (pStmt->pStmtAttr && pStmt->pStmtAttr->pARD)
                ? checkAndAddDescRec(pStmt->pStmtAttr->pARD, hCol, FALSE, NULL)
                : NULL;

        if (!pARDRec) {
            rc = SQL_ERROR;
            addError(&pStmt->pErrorList, "07009", "Invalid descriptor index", 0,
                     NULL);
            goto error;
        }

        actualCType = pARDRec->hType;
    }

    if(pResult)
    {
        if(pResult->iNumberOfCols && pStmt->pIRD->pDescRecHead)
        {

			if(!iInternal && hCol == 0) {
                rc = SQL_ERROR;
                // Per ODBC spec, 07009 (Invalid descriptor index) is the
                // correct SQLSTATE when bookmarks are not supported.
                addError(&pStmt->pErrorList,"07009", "SQLGetData: Bookmark column is not supported", 0, NULL);
                goto error;
            }
			if(!iInternal && (hCol == pResult->iPrevhCol))
			{
				rc = SQL_NO_DATA;
				goto error;
			}

            if(hCol > 0 && hCol <= pResult->iNumberOfCols)
            {
                int  iDataLen = 0;
				int format = 0;
                char *pData = libpqGetData(pResult, hCol - 1, &iDataLen, &format);
                RS_DESC_REC *pDescRec = &pStmt->pIRD->pDescRecHead[hCol - 1];

                if(pcbLenInd)
                {
                    *pcbLenInd = 0;
                    *pcbLenInd = iDataLen;
                }
                pcbLenIndInternal = iDataLen;
                if (pValue && pData && (iDataLen != SQL_NULL_DATA)) {
                  rc = convertSQLDataToCData(
                      pStmt, pData, iDataLen, pDescRec->hConciseType, pValue, cbLen,
                      &(pResult->getColumnReadOffset(hCol)), &pcbLenIndInternal, actualCType,
                      pDescRec->hRsSpecialType, format, pDescRec);
                      if(pcbLenInd) {
                        *pcbLenInd = pcbLenIndInternal;
                      }

                } else if (iDataLen == SQL_NULL_DATA) {
                  if (pValue && (cbLen > 0)) *(char *)pValue = '\0';
                    pcbLenIndInternal = SQL_NULL_DATA;
                    if(!pcbLenInd)
                    {
                        rc = SQL_ERROR;
                        addError(&pStmt->pErrorList,"22002", "Indicator variable required but not supplied", 0, NULL);
                        goto error; 
                    }
                    else
                        *pcbLenInd = SQL_NULL_DATA;
                }

				if(!iInternal && (rc != SQL_SUCCESS_WITH_INFO))
					pResult->iPrevhCol = hCol;
            }
            else
            {
                rc = SQL_ERROR;
                addError(&pStmt->pErrorList,"07009", "Invalid descriptor index", 0, NULL);
                goto error;
            }
        }
        else
        {
            rc = SQL_ERROR;
            addError(&pStmt->pErrorList,"24000", "Invalid cursor state", 0, NULL);
            goto error;
        }
    } else {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY000", "No result found", 0, NULL);
        goto error;
    }

error:

	if(pResult && !iInternal && (rc == SQL_ERROR))
		pResult->iPrevhCol = hCol;

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLRowCount returns the number of rows affected by an UPDATE, INSERT, or DELETE statement.
//
// IRD: SQL_DIAG_ROW_COUNT
SQLRETURN  SQL_API SQLRowCount(SQLHSTMT phstmt, SQLLEN* pRowCount)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
    RS_RESULT_INFO *pResult;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLRowCount(FUNC_CALL, 0, phstmt, pRowCount);

    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);

    if(pRowCount == NULL)
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY009", "Invalid use of null pointer", 0, NULL);
        goto error; 
    }

    *pRowCount = -1L;
    pResult = pStmt->pResultHead;

    // If it's INSERT/UPDATE/DELETE then return the count otherwise return -1.
    if(pResult && (pResult->iNumberOfCols == 0))
        *pRowCount = pResult->lRowsUpdated;
	else
	if (pResult && (pResult->iNumberOfCols > 0))
	{
		if (libpqIsPortalResult(pStmt)) {
			// Read in batches through a portal: only one batch is ever in
			// memory, so the total is unknown, also after the portal closes.
			*pRowCount = -1;
		} else
		if (pStmt->pCscStatementContext
			&& isStreamingCursorMode(pStmt)
			&& (libpqIsEndOfStreamingCursor(pStmt))
			)
			*pRowCount = pResult->iNumberOfRowsInMem; 
		else
		if(!isStreamingCursorMode(pStmt))
			*pRowCount = pResult->iNumberOfRowsInMem; // All rows in memory
	}

error:

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLRowCount(FUNC_RETURN, rc, phstmt, pRowCount);

    return rc;
}


/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLSetPos sets the cursor position in a rowset and allows an application to refresh data in the rowset or 
// to update or delete data in the result set.
//
SQLRETURN SQL_API SQLSetPos(SQLHSTMT  phstmt,
                            SQLSETPOSIROW  iRow,
                            SQLUSMALLINT   hOperation,
                            SQLUSMALLINT   hLockType)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
    RS_RESULT_INFO *pResult;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLSetPos(FUNC_CALL, 0, phstmt, iRow, hOperation, hLockType);

    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);

    if(hOperation == SQL_REFRESH
        || hOperation == SQL_UPDATE
        || hOperation == SQL_DELETE
        || hOperation != SQL_POSITION)
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HYC00", "Optional feature not implemented: hOperation", 0, NULL);
        goto error; 
    }
    else
    if(hOperation == SQL_POSITION && hLockType != SQL_LOCK_NO_CHANGE)
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HYC00", "Optional feature not implemented-SQL_POSITION", 0, NULL);
        goto error; 
    }
    else
    if(!isScrollableCursor(pStmt))
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY106", "Cursor is forward only or non-scrollable", 0, NULL);
        goto error; 
    }

    // Position operation without lock change
    pResult = pStmt->pResultHead;

    if(pResult)
    {
        if((iRow > 0) && (iRow <= pResult->iNumberOfRowsInMem))
        {
            // Position the cursor at specified row.
            pResult->iCurRow = (int)(iRow - 1);
        }
        else
        {
            rc = SQL_ERROR;
            addError(&pStmt->pErrorList,"HY107", "Row value out of range", 0, NULL);
            goto error; 
        }
    }
    else
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"24000", "Invalid cursor state", 0, NULL);
        goto error; 
    }

error:

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLSetPos(FUNC_RETURN, rc, phstmt, iRow, hOperation, hLockType);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Unicode version of SQLColAttribute.
//
SQLRETURN  SQL_API SQLColAttributeW(SQLHSTMT     phstmt,
                                    SQLUSMALLINT hCol, 
                                    SQLUSMALLINT hFieldIdentifier,
                                    SQLPOINTER   pwValue, 
                                    SQLSMALLINT  cbLen,
                                    SQLSMALLINT *pcbLen, 
                                    SQLLEN_POINTER       plValue)
{
    SQLRETURN rc;

    if (IS_TRACE_LEVEL_API_CALL()) {
        TraceSQLColAttributeW(FUNC_CALL, 0, phstmt, hCol, hFieldIdentifier,
                              pwValue, cbLen, pcbLen, plValue);
    }

    size_t copiedChars = 0;
    rc = RS_STMT_INFO::RS_SQLColAttributeW(phstmt, hCol, hFieldIdentifier,
                                           pwValue, cbLen, pcbLen, plValue,
                                           &copiedChars);

    if (IS_TRACE_LEVEL_API_CALL()) {
        TraceSQLColAttributeW(FUNC_RETURN, rc, phstmt, hCol, hFieldIdentifier,
                              pwValue, copiedChars * sizeofSQLWCHAR(), pcbLen,
                              plValue);
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLColAttributeW and SQLColAttributesW.
//
SQLRETURN SQL_API RS_STMT_INFO::RS_SQLColAttributeW(
    SQLHSTMT     phstmt,
    SQLUSMALLINT hCol,
    SQLUSMALLINT hFieldIdentifier,
    SQLPOINTER   pwValue,     ///< Destination (client SQLWCHAR*)
    SQLSMALLINT  cbLen,       ///< Buffer length in BYTES
    SQLSMALLINT *pcbLen,      ///< OUT: bytes required
    SQLLEN      *plValue,     ///< Numeric attr out (for non-string fields)
    size_t      *pCopiedChars ///< OUT: number of characters copied
) {
    SQLRETURN rc;
    size_t totalCharsNeeded = 0;

    const SQLSMALLINT ansiBufLen =
        (std::numeric_limits<SQLSMALLINT>::max)(); // 32767
    // +1 for NUL
    std::vector<char> utf8Buf(static_cast<size_t>(ansiBufLen) + 1, 0);
    char *pValue = utf8Buf.data(); // UTF-8 temp for string attrs

    const size_t charSize = sizeofSQLWCHAR();
    SQLSMALLINT cchLen = 0; // client capacity in CHARACTERS
    const bool isStringAttribute = isStrFieldIdentifier(hFieldIdentifier) != 0;
    SQLWCHAR *tempW = nullptr;

    // Pre-clear pcbLen per ODBC convention.
    if (pcbLen) {
        *pcbLen = 0;
    }

    // Convert cbLen (bytes) -> cchLen (characters).
    if (isStringAttribute) {
        if (cbLen < 0) {
            cbLen = 0;
        }
        cchLen = (cbLen >= static_cast<SQLSMALLINT>(charSize))
                     ? static_cast<SQLSMALLINT>(cbLen / charSize)
                     : 0;
    }

    // Call ANSI/UTF-8 core. For string fields, hand it our UTF-8 buffer
    // when caller wants data or length.
    rc = RS_STMT_INFO::RS_SQLColAttribute(
        phstmt, hCol, hFieldIdentifier,
        isStringAttribute ? ((pwValue || pcbLen) ? pValue : nullptr) : pwValue,
        isStringAttribute ? ansiBufLen : cbLen,
        nullptr, // we compute pcbLen ourselves below
        plValue);

    if (!SQL_SUCCEEDED(rc) || !isStringAttribute) {
        // Non-string attr or error: return as-is.
        return rc;
    }

    // STRING ATTRIBUTE handling
    // Compute required CHAR count from the UTF-8 we got.
    totalCharsNeeded = utf8_to_sqlwchar_strlen(pValue, SQL_NTS);

    // Lambda to handle return with null terminator check
    auto returnWithCheck = [&](SQLRETURN retCode) -> SQLRETURN {
        if (retCode == SQL_SUCCESS_WITH_INFO) {
            if (!VALID_HSTMT(phstmt) || !((RS_STMT_INFO *)phstmt)) {
                RS_LOG_ERROR("RS_SQLColAttributeW",
                             "Truncation happened without issuing SQLSTATE");
            } else {
                RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
                addError(&pStmt->pErrorList, "01004", "String truncated.", 0,
                         NULL);
                RS_LOG_ERROR("RS_SQLColAttributeW", "Truncation happened.");
            }
        }
        tempW = (SQLWCHAR *)rs_free(tempW);
        return retCode;
    };

    // Report required BYTES (no NUL) as per ODBC (clamp to SQLSMALLINT).
    if (pcbLen) {
        const size_t reqBytes = totalCharsNeeded * charSize;
        const SQLSMALLINT maxSm = (std::numeric_limits<SQLSMALLINT>::max)();
        *pcbLen = (reqBytes > static_cast<size_t>(maxSm))
                      ? maxSm
                      : static_cast<SQLSMALLINT>(reqBytes);
    }

    // If caller provided no buffer, this is a length inquiry only.
    if (!pwValue) {
        return returnWithCheck(SQL_SUCCESS);
    }

    // Caller provided a buffer, but with < 1 character of space.
    if (cchLen == 0) {
        return returnWithCheck(SQL_SUCCESS_WITH_INFO);
    }

    // Handle empty string specially - just set null terminator
    if (totalCharsNeeded == 0) {
        setFirstSqlwcharNull(pwValue);
        return returnWithCheck(SQL_SUCCESS);
    }
    
    // Convert to client SQLWCHAR width only if we actually need to copy.
    const size_t convChars = utf8_to_sqlwchar_alloc(pValue, SQL_NTS, &tempW);

    if (!tempW) {
        // Conversion failure → error; ensure dest is safe for tracing.
        if (VALID_HSTMT(phstmt) && ((RS_STMT_INFO *)phstmt)) {
            RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
            addError(&pStmt->pErrorList, "22021",
                     "Character conversion failure.", 0, NULL);
        }
        RS_LOG_ERROR("SQLColAttributeW", "Character conversion failure.");
        return returnWithCheck(SQL_ERROR);
    }

    // Copy + terminate using shared helper, and get actual copied count.

    const SQLRETURN copyRc = copySqlwForClient(
        /* dst           */ pwValue,
        /* src           */ tempW,
        /* needed chars  */ convChars,
        /* cchLen (chars)*/ static_cast<size_t>(cchLen),
        /* pcbLen (bytes)*/ nullptr, // already set above
        /* copiedChars   */ pCopiedChars,
        /* charSize      */ charSize);

    // Prefer truncation info from copy helper if it occurred.
    return returnWithCheck(copyRc);
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLColAttribute returns descriptor information for a column in a result set. Descriptor information is returned 
// as a character string, a descriptor-dependent value, or an integer value.
//
SQLRETURN  SQL_API SQLColAttribute(SQLHSTMT        phstmt,
                                   SQLUSMALLINT hCol, 
                                   SQLUSMALLINT hFieldIdentifier,
                                   SQLPOINTER    pcValue, 
                                   SQLSMALLINT    cbLen,
                                   SQLSMALLINT *pcbLen, 
                                   SQLLEN_POINTER   plValue)
{
    SQLRETURN rc;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLColAttribute(FUNC_CALL, 0, phstmt, hCol, hFieldIdentifier, pcValue, cbLen, pcbLen, plValue);

    rc = RS_STMT_INFO::RS_SQLColAttribute(phstmt, hCol, hFieldIdentifier, pcValue, cbLen, pcbLen, plValue);

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLColAttribute(FUNC_RETURN, rc, phstmt, hCol, hFieldIdentifier, pcValue, cbLen, pcbLen, plValue);

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLColAttribute and SQLColAttributeW.
//
SQLRETURN  SQL_API RS_STMT_INFO::RS_SQLColAttribute(SQLHSTMT        phstmt,
                                       SQLUSMALLINT hCol, 
                                       SQLUSMALLINT hFieldIdentifier,
                                       SQLPOINTER    pcValue, 
                                       SQLSMALLINT    cbLen,
                                       SQLSMALLINT *pcbLen, 
                                       SQLLEN       *plValue)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
    RS_RESULT_INFO *pResult;
    int isCharIdentifier;
    RS_DESC_REC *pDescRecHead = NULL;

    // Check stmt handle
    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);

    // Check whether field identifier is char or integer type
    isCharIdentifier = isStrFieldIdentifier(hFieldIdentifier);

    // Is buffer valid?
    // Per ODBC spec, SQL_ERROR (HY090) should only be returned when
    // CharacterAttributePtr is a character string AND BufferLength < 0 (not equal to SQL_NTS).
    // Passing NULL with BufferLength=0 should return SQL_SUCCESS.
    if(isCharIdentifier && (cbLen < 0 && cbLen != SQL_NTS))
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY090", "Invalid string or buffer length", 0, NULL);
        RS_LOG_ERROR("RS_SQLColAttribute", "Invalid string or buffer length");
        goto error; 
    }
    
    pResult = pStmt->pResultHead;

    if(!pResult)
    {
        if(pStmt->pPrepareHead && pStmt->pPrepareHead->pResultForDescribeCol && pStmt->iStatus == RS_PREPARE_STMT)
        {
            pResult = pStmt->pPrepareHead->pResultForDescribeCol;
            if(pResult)
                pDescRecHead = pResult->pIRDRecs;
        }
    }
    else
        pDescRecHead = pStmt->pIRD->pDescRecHead;

    if(pResult)
    {
        if(hFieldIdentifier == SQL_DESC_COUNT)
        {
            if (plValue) {
                *plValue = pResult->iNumberOfCols;
            }
        }
        else
        {
            if(pResult->iNumberOfCols && pDescRecHead)
            {
                if(hCol > 0 && hCol <= pResult->iNumberOfCols)
                {
                    RS_DESC_REC *pDescRec = &pDescRecHead[hCol - 1];

                    switch(hFieldIdentifier)
                    {
                        case SQL_DESC_AUTO_UNIQUE_VALUE:
                        {
                            if (plValue) {
                                *plValue = pDescRec->cAutoInc;
                            }
                            break;
                        }

                        case SQL_DESC_BASE_COLUMN_NAME:
                        {
                            rc = copyStrDataSmallLen(pDescRec->szBaseColumnName, SQL_NTS, (char *)pcValue, cbLen, pcbLen, &pStmt->pErrorList);
                            break;
                        }

                        case SQL_DESC_LABEL:
                        case SQL_DESC_NAME:
                        {
                            rc = copyStrDataSmallLen(pDescRec->szName, SQL_NTS, (char *)pcValue, cbLen, pcbLen, &pStmt->pErrorList);
                            break;
                        }

                        case SQL_DESC_BASE_TABLE_NAME:
                        case SQL_DESC_TABLE_NAME:
                        {
                            rc = copyStrDataSmallLen(pDescRec->szTableName, SQL_NTS, (char *)pcValue, cbLen, pcbLen, &pStmt->pErrorList);
                            break;
                        }

                        case SQL_DESC_CASE_SENSITIVE:
                        {
                            if (plValue) {
                                *plValue = pDescRec->cCaseSensitive;
                            }
                            break;
                        }

                        case SQL_DESC_CATALOG_NAME:
                        {
                            rc = copyStrDataSmallLen(pDescRec->szCatalogName, SQL_NTS, (char *)pcValue, cbLen, pcbLen, &pStmt->pErrorList);
                            break;
                        }

                        case SQL_DESC_CONCISE_TYPE:
                        {
                            if (plValue) {
                                *plValue = pDescRec->hConciseType;
                            }
                            break;
                        }

                        case SQL_DESC_TYPE: {
                            if(plValue) {
                                // Return verbose data type per ODBC spec
                                *plValue = pDescRec->hType;

                                // Convert to ODBC2 type, if needed
                                CONVERT_TO_ODBC2_SQL_DATE_TYPES(pStmt, plValue);
                            }
                            break;
                        }

                        case SQL_DESC_DISPLAY_SIZE:
                        {
                            if (plValue) {
                                *plValue = pDescRec->iDisplaySize;
                            }
                            break;
                        }

                        case SQL_DESC_FIXED_PREC_SCALE:
                        {
                            if (plValue) {
                                *plValue = pDescRec->cFixedPrecScale;
                            }
                            break;
                        }

                        case SQL_DESC_LENGTH:
                        case SQL_COLUMN_LENGTH:
                        {
                            if (plValue) {
                                *plValue = getSize(pDescRec->hConciseType, pDescRec->iSize);
                            }
                            break;
                        }

                        case SQL_DESC_LITERAL_PREFIX:
                        {
                            rc = copyStrDataSmallLen(pDescRec->szLiteralPrefix, SQL_NTS, (char *)pcValue, cbLen, pcbLen, &pStmt->pErrorList);
                            break;
                        }

                        case SQL_DESC_LITERAL_SUFFIX:
                        {
                            rc = copyStrDataSmallLen(pDescRec->szLiteralSuffix, SQL_NTS, (char *)pcValue, cbLen, pcbLen, &pStmt->pErrorList);
                            break;
                        }

                        case SQL_DESC_LOCAL_TYPE_NAME:
                        case SQL_DESC_TYPE_NAME:
                        {
                            rc = copyStrDataSmallLen(pDescRec->szTypeName, SQL_NTS, (char *)pcValue, cbLen, pcbLen, &pStmt->pErrorList);
                            break;
                        }

                        case SQL_DESC_NULLABLE:
                        {
                            if (plValue) {
                                *plValue = pDescRec->hNullable;
                            }
                            break;
                        }

                        case SQL_DESC_NUM_PREC_RADIX:
                        {
                            if (plValue) {
                                *plValue = pDescRec->iNumPrecRadix;
                            }
                            break;
                        }

                        case SQL_DESC_OCTET_LENGTH:
                        {
                            if (plValue) {
                                *plValue = pDescRec->iOctetLen;
                            }
                            break;
                        }

                        case SQL_DESC_PRECISION:
                        case SQL_COLUMN_PRECISION:
                        {
                            if (plValue) {
                                *plValue = pDescRec->iPrecision;
                            }
                            break;
                        }

                        case SQL_DESC_SCALE:
                        case SQL_COLUMN_SCALE:
                        {
                            if (plValue) {
                                *plValue = getScale(pDescRec->hConciseType, pDescRec->hScale);
                            }
                            break;
                        }

                        case SQL_DESC_SCHEMA_NAME:
                        {
                            rc = copyStrDataSmallLen(pDescRec->szSchemaName, SQL_NTS, (char *)pcValue, cbLen, pcbLen, &pStmt->pErrorList);
                            break;
                        }

                        case SQL_DESC_SEARCHABLE:
                        {
                            if (plValue) {
                                *plValue = pDescRec->iSearchable;
                            }
                            break;
                        }

                        case SQL_DESC_UNNAMED:
                        {
                            if (plValue) {
                                *plValue = pDescRec->iUnNamed;
                            }
                            break;
                        }

                        case SQL_DESC_UNSIGNED:
                        {
                            if (plValue) {
                                *plValue = pDescRec->cUnsigned;
                            }
                            break;
                        }

                        case SQL_DESC_UPDATABLE:
                        {
                            if (plValue) {
                                *plValue = pDescRec->iUpdatable;
                            }
                            break;
                        }

                        default:
                        {
                            rc = SQL_ERROR;
                            addError(&pStmt->pErrorList,"HY091", "Invalid descriptor field identifier", 0, NULL);
                            goto error; 
                        }
                    } // Switch
                }
                else
                {
                    rc = SQL_ERROR;
                    addError(&pStmt->pErrorList,"07009", "SQLColAttribute: Invalid column number", 0, NULL);
                    goto error; 
                }
            }
            else
            {
                rc = SQL_ERROR;
                addError(&pStmt->pErrorList,"07005", "No columns found", 0, NULL);
                goto error; 
            }
        } // SQL_DESC_COUNT
    }
    else
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY000", "No result found", 0, NULL);
        goto error; 
    }

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// SQLFetchScroll fetches the specified rowset of data from the result set and returns data for all bound columns. 
// Rowsets can be specified at an absolute or relative position or by bookmark.
//
SQLRETURN  SQL_API SQLFetchScroll(SQLHSTMT phstmt, 
                                    SQLSMALLINT hFetchOrientation,
                                    SQLLEN iFetchOffset)

{
    SQLRETURN rc;

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFetchScroll(FUNC_CALL, 0, phstmt, hFetchOrientation, iFetchOffset);

    int const iHadPortal = VALID_HSTMT(phstmt) ? static_cast<int>(((RS_STMT_INFO *)phstmt)->iPortalActive) : FALSE;
    rc = RS_STMT_INFO::RS_SQLFetchScroll(phstmt, hFetchOrientation, iFetchOffset);
    if(VALID_HSTMT(phstmt))
    {
        releaseConnectionAfterFetch((RS_STMT_INFO *)phstmt, rc, iHadPortal);
    }

    if(IS_TRACE_LEVEL_API_CALL())
        TraceSQLFetchScroll(FUNC_RETURN, rc, phstmt, hFetchOrientation, iFetchOffset);

    return rc;
}

/*====================================================================================================================================================*/

// Helper: format and report a cursor I/O error with optional libpq detail.
//
static void addCursorIOError(RS_STMT_INFO *pStmt, RS_RESULT_INFO *pResult,
                             const char *cursorKind, const char *logPrefix,
                             const char *sqlState)
{
    char *connErr = (pStmt->phdbc) ? libpqErrorMsg(pStmt->phdbc) : NULL;
    char errBuf[1024];

    if (connErr && connErr[0])
    {
        // Copy immediately — libpqErrorMsg returns a pointer into conn->errorMessage.data
        // which is a shared buffer that could be overwritten by a subsequent libpq call.
        char connErrCopy[512];
        rs_strncpy(connErrCopy, connErr, sizeof(connErrCopy));

        snprintf(errBuf, sizeof(errBuf),
            "An I/O error occurred while reading %s. Detail: %.900s",
            cursorKind, connErrCopy);

        // Strip trailing newlines from libpq error message.
        size_t len = strlen(errBuf);
        while (len > 0 && (errBuf[len - 1] == '\n' || errBuf[len - 1] == '\r'))
            errBuf[--len] = '\0';
    }
    else
    {
        snprintf(errBuf, sizeof(errBuf),
            "An I/O error occurred while reading %s.", cursorKind);
    }

    // The row position stays out of the application facing message; the
    // driver log below records it for failure forensics.
    RS_LOG_ERROR("STRIO", "%s at rowOffset=%d curRow=%d rowsInMem=%d: %s",
        logPrefix, pResult->iRowOffset, pResult->iCurRow, pResult->iNumberOfRowsInMem, errBuf);
    addError(&pStmt->pErrorList, (char *)sqlState, errBuf, 0, NULL);
}

//---------------------------------------------------------------------------------------------------------igarish
// Common function for SQLFetchScroll, SQLFetch and SQLExtendedFetch.
//
SQLRETURN  SQL_API RS_STMT_INFO::RS_SQLFetchScroll(SQLHSTMT phstmt,
                                      SQLSMALLINT hFetchOrientation,
                                      SQLLEN iFetchOffset)
{
    SQLRETURN rc = SQL_SUCCESS;
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)phstmt;
    RS_RESULT_INFO *pResult;

    if(!VALID_HSTMT(phstmt))
    {
        rc = SQL_INVALID_HANDLE;
        goto error;
    }

    // Clear error list
    pStmt->pErrorList = clearErrorList(pStmt->pErrorList);

    if(!isScrollableCursor(pStmt)
        && (hFetchOrientation != SQL_FETCH_NEXT))
    {
        rc = SQL_ERROR;
        addError(&pStmt->pErrorList,"HY106", "Fetch type out of range", 0, NULL);
        goto error; 
    }

    pResult = pStmt->pResultHead;

    if(pResult)
    {
        RS_DESC_HEADER &pIRDDescHeader = pStmt->pIRD->pDescHeader;
        RS_DESC_HEADER &pARDDescHeader = pStmt->pStmtAttr->pARD->pDescHeader;

        // Fetch array/single row
        long lRowsToFetch = (pARDDescHeader.lArraySize <= 0) ? 1 : pARDDescHeader.lArraySize;
        long lRowFetched = 0;
        int  iBlockCursor = (lRowsToFetch > 1);
        SQLLEN  iBindOffset = (pARDDescHeader.plBindOffsetPtr) ? *(pARDDescHeader.plBindOffsetPtr) : 0;

		// Reset previous hCol for SQLGetData
		pResult->iPrevhCol = 0;

        // Tracks if any row had SQL_SUCCESS_WITH_INFO to decide the final rc
        bool anyRowInfo = false;
        int numErrorRows = 0; // Tracks the number of rows with SQL_ERROR

        // Loop for block cursor
        for(lRowFetched = 0; lRowFetched < lRowsToFetch; lRowFetched++)
        {
            // Find new position of the cursor
            switch(hFetchOrientation)
            {
                case SQL_FETCH_NEXT:
                {
                    int iMaxRowsReached;

                    // Do we need to read from CSC?
                    if((pResult->iCurRow + 1) >= pResult->iNumberOfRowsInMem)
                    {
                        iMaxRowsReached = ((pStmt->pStmtAttr->iMaxRows > 0) 
                                                && ((pResult->iCurRow + pResult->iRowOffset + 1) >= pStmt->pStmtAttr->iMaxRows));

                        // SQL_ATTR_MAX_ROWS ends a UseDeclareFetch cursor: the
                        // rows left on the server are never read, so close it
                        // and its transaction at this point.
                        if(iMaxRowsReached && pStmt->iPortalActive)
                        {
                            libpqPortalClose(pStmt, TRUE);
                        }

                        if(!iMaxRowsReached)
                        {
                            // Check for client side cursor
                            if(pgIsFileCreatedCsc(pResult->pgResult))
                            {
                                int iCscError = 0;
                                int gotRowsFromCsc = pgReadNextBatchOfRowsCsc(pResult->pgResult,&iCscError);

                                if(gotRowsFromCsc)
                                {
                                    pResult->iRowOffset += pResult->iNumberOfRowsInMem; // We are discarding some data.
                                    pResult->iCurRow = -1; // We increment below
                                    // New #of rows in memory
                                    pResult->iNumberOfRowsInMem = PQntuples(pResult->pgResult);
                                }

                                if(iCscError)
                                {
                                    rc = SQL_ERROR;
                                    addCursorIOError(pStmt, pResult, "client side cursor", "CSC read error", "HY000");
                                    goto error; 
                                }
                            }
							else
							if(pStmt->iPortalActive && pStmt->iPortalSuspended)
							{
								int iNumberOfRowsInMem = pResult->iNumberOfRowsInMem;

								// Fetch next batch from the open portal
								long nNewRows = libpqPortalFetchNextBatch(pStmt);

								if(nNewRows > 0)
								{
									pResult->iRowOffset += iNumberOfRowsInMem;
									pResult->iCurRow = -1;
									pResult->iNumberOfRowsInMem = (int)nNewRows;
								}
								else if(nNewRows < 0)
								{
									rc = SQL_ERROR;
									goto error;
								}
							}
							else
							if(pStmt->iPortalCancelRequested)
							{
								// SQLCancel closed the cursor between batches
								// (libpqCancelPortal). The rows already read were
								// returned; report the cancel instead of a
								// normal end of the result set.
								pStmt->iPortalCancelRequested = 0;
								addError(&pStmt->pErrorList, "HY008", "Operation canceled", 0, NULL);
								rc = SQL_ERROR;
								goto error;
							}
							else
							if(pStmt->iPortalEndedByTransaction)
							{
								// The application's COMMIT or ROLLBACK ended this
								// cursor while it still had rows on the server
								// (endApplicationTransactionPortals). The rows already
								// read were returned; the rest no longer exist.
								pStmt->iPortalEndedByTransaction = 0;
								addError(&pStmt->pErrorList, "24000",
										 "Invalid cursor state: the transaction that held this UseDeclareFetch cursor ended", 0, NULL);
								rc = SQL_ERROR;
								goto error;
							}
							else
							if(pStmt->pCscStatementContext 
								&& isStreamingCursorMode(pStmt)
								&& !(libpqIsEndOfStreamingCursor(pStmt))
							)
							{
								int iNumberOfRowsInMem = pResult->iNumberOfRowsInMem;
                                int iError = 0;

								// Read more rows from socket
								libpqReadNextBatchOfStreamingRows(pStmt, pStmt->pCscStatementContext, pResult->pgResult, pStmt->phdbc->pgConn,&iError, FALSE);

                                if(iError
                                    || pqIsConnectionResultReplaced(pStmt->phdbc->pgConn, pResult->pgResult))
                                {
                                    // Any libpq error during the batch read (socket
                                    // failure, server error message, protocol sync
                                    // loss) frees the shared PGresult
                                    // (pqSaveErrorResult -> pqClearAsyncResult ->
                                    // PQclear(conn->result)) and installs a
                                    // replacement error result. pResult->pgResult is
                                    // dangling here, so it must not be dereferenced
                                    // or freed again. A socket failure sets iError;
                                    // a server error only replaces the result, which
                                    // pqIsConnectionResultReplaced detects.
                                    //
                                    // SQLSTATE: a server error carries its own state
                                    // (e.g. 22012), captured before the replacement
                                    // result is released. Socket failures, and the
                                    // remaining replacement causes (protocol sync
                                    // loss, truncated stream) with no server state,
                                    // are link level failures: 08S01.
                                    char szSqlState[6] = "08S01";
                                    if(!iError)
                                    {
                                        char *pNativeState = libpqGetNativeSqlState(pStmt->phdbc);
                                        if(pNativeState && pNativeState[0])
                                            rs_strncpy(szSqlState, pNativeState, sizeof(szSqlState));
                                    }

                                    pResult->pgResult = NULL;
                                    pResult->iNumberOfRowsInMem = 0;
                                    pqClearAsyncResult(pStmt->phdbc->pgConn);

                                    // Retire the streaming cursor: the stream is
                                    // dead, so this statement must stop counting as
                                    // the connection's active streaming cursor
                                    // (doesAnyOtherStreamingCursorOpen). Without
                                    // this, every later statement on the connection
                                    // is refused with "Invalid streaming cursor
                                    // state" until the application closes this
                                    // statement, which some applications never do.
                                    libpqSetEndOfStreamingCursorQuery(pStmt, TRUE);

                                    // EnforceSingleStatement: nothing of this
                                    // statement is left on the wire, so it
                                    // gives the connection back.
                                    releaseConnectionIfStatementDone(pStmt, SQL_ERROR);

                                    rc = SQL_ERROR;
                                    addCursorIOError(pStmt, pResult, "streaming cursor", "Streaming cursor read error", szSqlState);
                                    goto error;
                                }

								// Set pResult parameters
                                // New #of rows in memory
                                pResult->iNumberOfRowsInMem = PQntuples(pResult->pgResult);

                                if(pResult->iNumberOfRowsInMem == 0) {
                                    RS_LOG_WARN("STRIO", "Streaming cursor: batch read returned 0 rows, rowOffset=%lld",
                                        (long long)pResult->iRowOffset);
                                }

								if(pResult->iNumberOfRowsInMem > 0)
								{
                                    pResult->iRowOffset += iNumberOfRowsInMem; // We are discarding some data.
                                    pResult->iCurRow = -1; // We increment below
								}
							}
                        } // !Max limit
                    } // !Last row in memory

                    // In memory cursor 
                    if((pResult->iCurRow >= -1) && (pResult->iCurRow <= (pResult->iNumberOfRowsInMem - 1)))
                    {
                        iMaxRowsReached = ((pStmt->pStmtAttr->iMaxRows > 0) 
                                                && ((pResult->iCurRow + pResult->iRowOffset + 1) >= pStmt->pStmtAttr->iMaxRows));

                        // SQL_ATTR_MAX_ROWS ends a UseDeclareFetch cursor: the
                        // rows left on the server are never read, so close it
                        // and its transaction at this point.
                        if(iMaxRowsReached && pStmt->iPortalActive)
                        {
                            libpqPortalClose(pStmt, TRUE);
                        }

                        if(!iMaxRowsReached)
                        {
                            (pResult->iCurRow)++;

                            if(pResult->iCurRow >= pResult->iNumberOfRowsInMem)
                                rc = SQL_NO_DATA;
                        }
                        else
                        {
                            rc = SQL_NO_DATA;
                            // EnforceSingleStatement: the rows past the limit
                            // are still on the wire; read them off so the
                            // connection can be given back.
                            if(finishResultAtRowLimit(pStmt, pResult))
                            {
                                // The stream failed while it was read off: the
                                // result is gone, as after a failed batch read
                                // above, so retire the stream and report it.
                                pResult->pgResult = NULL;
                                pResult->iNumberOfRowsInMem = 0;
                                pqClearAsyncResult(pStmt->phdbc->pgConn);
                                libpqSetEndOfStreamingCursorQuery(pStmt, TRUE);
                                releaseConnectionIfStatementDone(pStmt, SQL_ERROR);

                                rc = SQL_ERROR;
                                addCursorIOError(pStmt, pResult, "streaming cursor", "Streaming cursor read error", "08S01");
                                goto error;
                            }
                        }
                    }
                    else
                        rc = SQL_NO_DATA;

                    break;
                }

                case SQL_FETCH_PRIOR:
                {
                    // Do we need to read from CSC?
                    if((pResult->iCurRow -1) < 0)
                    {
                        // Check for client side cursor
                        if(pgIsFileCreatedCsc(pResult->pgResult))
                        {
                            int iCscError = 0;
                            int gotRowsFromCsc = pgReadPreviousBatchOfRowsCsc(pResult->pgResult,&iCscError);

                            if(gotRowsFromCsc)
                            {
                                // New #of rows in memory
                                pResult->iNumberOfRowsInMem = PQntuples(pResult->pgResult);
                                pResult->iRowOffset -= pResult->iNumberOfRowsInMem; // Point to zeroth row in current batch w.r.t. overall result.
                                pResult->iCurRow = pResult->iNumberOfRowsInMem; // We decrement below
                            }

                            if(iCscError)
                            {
                                rc = SQL_ERROR;
                                addError(&pStmt->pErrorList,"24000", "An I/O error occurred while reading client side cursor.", 0, NULL);
                                goto error; 
                            }
                        }
                    }

                    // In memory cursor
                    if((pResult->iCurRow >= 0) && (pResult->iCurRow <= pResult->iNumberOfRowsInMem))
                    {
                        (pResult->iCurRow)--;
                        if(pResult->iCurRow <= -1)
                            rc = SQL_NO_DATA;
                    }
                    else
                        rc = SQL_NO_DATA;

                    break;

                }

                case SQL_FETCH_FIRST:
                {
                    if(pResult->iNumberOfRowsInMem > 0)
                    {
                        rc = RS_RESULT_INFO::setFetchAtFirstRow(pStmt, pResult);
                        if(rc == SQL_ERROR)
                            goto error;

                        // In memory cursor
                        pResult->iCurRow = 0;

                        if(iBlockCursor)
                            hFetchOrientation = SQL_FETCH_NEXT;
                    }
                    else
                        rc = SQL_NO_DATA;

                    break;
                }

                case SQL_FETCH_LAST:
                {
                    if(pResult->iNumberOfRowsInMem > 0)
                    {
                        rc = RS_RESULT_INFO::setFetchAtLastRow(pStmt, pResult);
                        if(rc == SQL_ERROR)
                            goto error;

                        // In memory cursor
                        if((pStmt->pStmtAttr->iMaxRows > 0) && (pStmt->pStmtAttr->iMaxRows < (pResult->iRowOffset + pResult->iNumberOfRowsInMem)))
                        {
                            pResult->iCurRow = (pStmt->pStmtAttr->iMaxRows > pResult->iRowOffset) 
                                                    ? pStmt->pStmtAttr->iMaxRows - pResult->iRowOffset - 1
                                                    : 0; // This shouldn't happen.
                        }
                        else
                            pResult->iCurRow = pResult->iNumberOfRowsInMem - 1;

                        if(iBlockCursor)
                            hFetchOrientation = SQL_FETCH_NEXT;
                    }
                    else
                        rc = SQL_NO_DATA;

                    break;
                }

                case SQL_FETCH_ABSOLUTE:
                {
                    rc = RS_RESULT_INFO::setAbsolute(pStmt, pResult, iFetchOffset);
                    if(rc == SQL_ERROR)
                        goto error;

                    if(iBlockCursor && rc == SQL_SUCCESS)
                        hFetchOrientation = SQL_FETCH_NEXT;

                    break;
                }

                case SQL_FETCH_RELATIVE:
                {
                    if(iFetchOffset == 0)
                    {
                        // Valid but no change in cursor position
                        if(pResult->iNumberOfRowsInMem == 0)
                        {
                            rc = SQL_NO_DATA;
                        }
                        else
                        if(RS_RESULT_INFO::isBeforeFirstRow(pStmt, pResult) || RS_RESULT_INFO::isAfterLastRow(pStmt, pResult)) // before first or after last
                        {
                            rc = SQL_NO_DATA;
                        }
                        else
                        {
                            rc = SQL_SUCCESS;
                        }
                    }
                    else
                    {
                        //have to add 1 since absolute expects a 1-based index
                        SQLLEN index = pResult->iCurRow + 1 + iFetchOffset;

                        // Check for client side cursor
                        if(pgIsFileCreatedCsc(pResult->pgResult))
                        {
                            // Index should be from row_offset.
                            index += pResult->iRowOffset;
                        }
                        
                        if (index < 0)
                        {
                            // Absolute -ve and relative -ve are different. Here -ve means before first row.

                            // Set at first in CSC
                            rc = RS_RESULT_INFO::setFetchAtFirstRow(pStmt, pResult);
                            if(rc == SQL_ERROR)
                                goto error;

                            // Before first
                            pResult->iCurRow = -1;
                            rc = SQL_NO_DATA;
                        }
                        else
                        {
                            rc = RS_RESULT_INFO::setAbsolute(pStmt, pResult, index);
                        }
                    }

                    if(rc == SQL_ERROR)
                        goto error;

                    if(iBlockCursor && rc == SQL_SUCCESS)
                        hFetchOrientation = SQL_FETCH_NEXT;

                    break;
                }

                case SQL_FETCH_BOOKMARK:
                {
                    rc = SQL_ERROR;
                    RS_LOG_ERROR("RSRES", "RS_SQLFetchScroll: Unsupported hOperation=%d", hFetchOrientation);
                    addError(&pStmt->pErrorList,"HYC00", "Optional feature not implemented: SQL_FETCH_BOOKMARK", 0, NULL);
                    goto error; 
                }

                default:
                {
                    rc = SQL_ERROR;
                    addError(&pStmt->pErrorList,"HY106", "Fetch type out of range", 0, NULL);
                    goto error; 
                }

            } // Switch

            SQLUSMALLINT rowStatus = SQL_ROW_SUCCESS;
            if(rc == SQL_SUCCESS)
            {
                if(pStmt->pStmtAttr->iRetrieveData == SQL_RD_ON)
                {
                    RS_DESC_REC *pDescRec;
                    SQLRETURN colStatus; // Tracks the return status of SQLGetData for the current column

                    // Put data in bind buffers, if any
                    for(pDescRec = pStmt->pStmtAttr->pARD->pDescRecHead; pDescRec != NULL; pDescRec = pDescRec->pNext)
                    {
                        SQLLEN iValOffset = 0;
                        SQLLEN *pcbLenInd = NULL;

                        if(iBlockCursor)
                        {
                            if(pARDDescHeader.lBindType == SQL_BIND_BY_COLUMN)
                            {
                                // Column wise binding
                                iValOffset = pDescRec->iOctetLen;

                                // The stride only applies to the data buffer, so an
                                // indicator-only binding (NULL data pointer) doesn't need one,
                                // and SQL_C_BINARY with BufferLength 0 never writes to it.
                                bool noDataWritten = !pDescRec->pValue ||
                                    (pDescRec->hConciseType == SQL_C_BINARY && pDescRec->cbLen == 0);
                                if (!iValOffset && !noDataWritten) {
                                    rc = SQL_ERROR;
                                    addError(&pStmt->pErrorList,"HY000", "Array element length is zero.", 0, NULL);
                                    goto error;
                                }

                                pcbLenInd  = (pDescRec->pcbLenInd) ? pDescRec->pcbLenInd + lRowFetched  : NULL;
                            }
                            else
                            {
                                // Row wise binding
                                iValOffset = pARDDescHeader.lBindType;

                                if(pDescRec->plOctetLen == NULL)
                                {
                                    // Same structure should have length indicator
                                    SQLLEN lIndOffset = 0;
                                    if (pDescRec->pcbLenInd && !computeArrayElementOffset(lRowFetched, iValOffset, 0, &lIndOffset)) {
                                        rc = SQL_ERROR;
                                        addError(&pStmt->pErrorList,"HY000", "Array element offset is out of range.", 0, NULL);
                                        goto error;
                                    }
                                    pcbLenInd  = (pDescRec->pcbLenInd) ? (SQLLEN *)(((char *)pDescRec->pcbLenInd) + lIndOffset)  : NULL;
                                }
                                else
                                {
                                    // Different array should have length indicator
                                    pcbLenInd = (pDescRec->pcbLenInd) ? pDescRec->pcbLenInd + lRowFetched  : NULL;
                                }
                            }
                        }
                        else
                            pcbLenInd = (pDescRec->pcbLenInd) ? pDescRec->pcbLenInd + lRowFetched  : NULL;
                        // Get data 
                        // Keep a NULL data pointer NULL (indicator-only binding); offsetting it
                        // would produce a wild pointer that the copy routines write through.
                        // Compute the element offset in pointer-width arithmetic so a large row index
                        // or stride can't overflow (long and int are 32-bit on Win64).
                        char* pValueCharPtr_ = (char *) pDescRec->pValue;
                        if (pValueCharPtr_) {
                            SQLLEN lValOffset = 0;
                            if (!computeArrayElementOffset(lRowFetched, iValOffset, iBindOffset, &lValOffset)) {
                                rc = SQL_ERROR;
                                addError(&pStmt->pErrorList,"HY000", "Array element offset is out of range.", 0, NULL);
                                goto error;
                            }
                            pValueCharPtr_ += lValOffset;
                        }
                        pcbLenInd = (SQLLEN *)(pcbLenInd ? ((char *)pcbLenInd + iBindOffset) : NULL);
                        SQLLEN pcbLenIndInternal = (std::numeric_limits<SQLLEN>::min)();
                        colStatus = RS_STMT_INFO::RS_SQLGetData(
                            pStmt, pDescRec->hRecNumber, pDescRec->hConciseType,
                            (SQLPOINTER)pValueCharPtr_, pDescRec->cbLen,
                            pcbLenInd, TRUE, pcbLenIndInternal);

                        pStmt->pResultHead->getColumnReadOffset(pDescRec->hRecNumber) = 0;
                        if (colStatus == SQL_ERROR) {
                            rowStatus = SQL_ROW_ERROR;
                            break; // stop processing this row, break from the column loop
                        } else if (colStatus == SQL_SUCCESS_WITH_INFO){
                            rowStatus = SQL_ROW_SUCCESS_WITH_INFO;
                        }
                        // else: SQL_SUCCESS, rowStatus remains SQL_ROW_SUCCESS
                    } // End of Column loop

                    // Finalize row status after column loop
                    if (pIRDDescHeader.valid && pIRDDescHeader.phArrayStatusPtr) {
                        *(pIRDDescHeader.phArrayStatusPtr + lRowFetched) = rowStatus;
                    }
                    anyRowInfo = (rowStatus == SQL_ROW_SUCCESS_WITH_INFO) ? true : anyRowInfo;
                    // Update error rows
                    if (rowStatus == SQL_ROW_ERROR) {
                        numErrorRows++;
                    }
                } // SQL_RD_ON
            } // end of rc == SQL_SUCCESS
            else
            {
                if(rc == SQL_NO_DATA)
                {
                    // The rowset can still return SQL_SUCCESS for the rows
                    // it got, so the end of the result is recorded here.
                    if(hFetchOrientation == SQL_FETCH_NEXT)
                    {
                        pResult->iFetchedToEnd = 1;
                    }

                    // Put the row status of last row as SQL_ROW_NOROW
                    if(pStmt->pStmtAttr->iRetrieveData == SQL_RD_ON)
                    {
                        if (pIRDDescHeader.valid &&
                            pIRDDescHeader.phArrayStatusPtr) {
                            *(pIRDDescHeader.phArrayStatusPtr + lRowFetched) =
                                SQL_ROW_NOROW;
                        }
                    } // SQL_RD_ON
                } // SQL_NO_DATA

                break; // break from the row loop
            }
        } // End of rows loop

        // Set number of successfully processed rows
        if (pIRDDescHeader.valid && pIRDDescHeader.plRowsProcessedPtr) {
            *(pIRDDescHeader.plRowsProcessedPtr) = lRowFetched;
        }

        // Decide final return code based on rows processed
        // According to ODBC spec: SQLFetch/SQLFetchScroll continues fetching rows until it has
        // fetched all the rows in the rowset. It returns SQL_SUCCESS_WITH_INFO
        // unless an error occurs in every row of the rowset (not including rows
        // with status SQL_ROW_NOROW), in which case it returns SQL_ERROR. In
        // particular, if the rowset size is 1 and an error occurs in that row,
        // SQLFetch returns SQL_ERROR.
        if (lRowFetched == 0) {
            return SQL_NO_DATA;
        } else if (lRowFetched == numErrorRows) {
            return SQL_ERROR;
        } else if (anyRowInfo || numErrorRows > 0) {
            return SQL_SUCCESS_WITH_INFO;
        }
        return SQL_SUCCESS;
    }
    else
    {
        rc = SQL_ERROR;
        // SQLFetch on idle statement should return HY010
        if(pStmt->iStatus == RS_CLOSE_STMT) {
            rc = SQL_ERROR;
            addError(&pStmt->pErrorList,"HY010", "Function sequence error", 0, NULL);
            goto error;
        }
        addError(&pStmt->pErrorList,"24000", "Invalid cursor state", 0, NULL);
        goto error;
    }

error:

    return rc;
}


/*=====================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Set the cursor at first batch
//

SQLRETURN RS_RESULT_INFO::setFetchAtFirstRow(RS_STMT_INFO *pStmt, RS_RESULT_INFO *pResult)
{
    SQLRETURN rc = SQL_SUCCESS;

    if(pResult->iNumberOfRowsInMem > 0)
    {
        // Check for client side cursor and set at the first batch
        if(pgIsFileCreatedCsc(pResult->pgResult))
        {
            int iCscError = 0;
            int gotRowsFromCsc = pgReadFirstBatchOfRowsCsc(pResult->pgResult,&iCscError);

            if(gotRowsFromCsc)
            {
                // New #of rows in memory
                pResult->iNumberOfRowsInMem = PQntuples(pResult->pgResult);
                pResult->iRowOffset = pgGetFirstRowIndexCsc(pResult->pgResult); 
                pResult->iCurRow = 0; 
            }

            if(iCscError)
            {
                rc = SQL_ERROR;
                addError(&pStmt->pErrorList,"24000", "An I/O error occurred while reading client side cursor.", 0, NULL);
                goto error; 
            }
        }
    }

error:

    return rc;
}

/*=====================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Set the cursor at last batch
//

SQLRETURN RS_RESULT_INFO::setFetchAtLastRow(RS_STMT_INFO *pStmt, RS_RESULT_INFO *pResult)
{
    SQLRETURN rc = SQL_SUCCESS;

    // Check for client side cursor
    if(pgIsFileCreatedCsc(pResult->pgResult))
    {
        int iCscError = 0;
        int gotRowsFromCsc = pgReadLastBatchOfRowsCsc(pResult->pgResult,&iCscError);

        if(gotRowsFromCsc)
        {
            // New #of rows in memory
            pResult->iNumberOfRowsInMem = PQntuples(pResult->pgResult);
            pResult->iRowOffset = pgGetFirstRowIndexCsc(pResult->pgResult); 
            pResult->iCurRow = pResult->iNumberOfRowsInMem - 1; 
        }

        if(iCscError)
        {
            rc = SQL_ERROR;
            addError(&pStmt->pErrorList,"24000", "An I/O error occurred while reading client side cursor.", 0, NULL);
            goto error; 
        }
    }

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Set absolute row position in the result cursor.
//
SQLRETURN RS_RESULT_INFO::setAbsolute(RS_STMT_INFO *pStmt, RS_RESULT_INFO *pResult, SQLLEN iFetchOffset)
{
    SQLRETURN rc = SQL_SUCCESS;

    // index is 1-based, but internally we use 0-based indices
    int internalIndex = 0;

    if(iFetchOffset == 0)
    {
        // Set at first in CSC
        rc = RS_RESULT_INFO::setFetchAtFirstRow(pStmt, pResult);
        if(rc == SQL_ERROR)
            goto error;

        // Before first
        pResult->iCurRow = -1;
        rc = SQL_NO_DATA;

        return rc;
    }
    
    // Check for client side cursor
    if(pgIsFileCreatedCsc(pResult->pgResult))
    {
        int iCscError = 0;
        int iNewIndex = (int) iFetchOffset;
        int gotRowsFromCsc = pgReadAbsoluteBatchOfRowsCsc(pResult->pgResult,&iCscError,&iNewIndex);

        if(gotRowsFromCsc)
        {
            // New #of rows in memory
            pResult->iNumberOfRowsInMem = PQntuples(pResult->pgResult);
            pResult->iRowOffset = pgGetFirstRowIndexCsc(pResult->pgResult); 
        }

        // Adjust the index in current memory batch
        iFetchOffset = iNewIndex;

        if(iCscError)
        {
            rc = SQL_ERROR;
            addError(&pStmt->pErrorList,"24000", "An I/O error occurred while reading client side cursor.", 0, NULL);
            goto error; 
        }
    }

    if(iFetchOffset < 0)
    {
        //if iFetchOffset<0, count from the end of the result set, but check
        //to be sure that it is not beyond the first index
        if (iFetchOffset >= -(pResult->iNumberOfRowsInMem))
            internalIndex = (int)(pResult->iNumberOfRowsInMem + iFetchOffset);
        else
        {
            // Set at first in CSC
            rc = RS_RESULT_INFO::setFetchAtFirstRow(pStmt, pResult);
            if(rc == SQL_ERROR)
                goto error;

            // Before first
            pResult->iCurRow = -1;
            rc = SQL_NO_DATA;

            return rc;
        }
    }
    else
    {
        //must be the case that iFetchOffset>0,
        //find the correct place, assuming that
        //the index is not too large
        if (iFetchOffset <= pResult->iNumberOfRowsInMem)
            internalIndex = (int)(iFetchOffset - 1);
        else
        {
            // Set at last in CSC
            rc = RS_RESULT_INFO::setFetchAtLastRow(pStmt, pResult);
            if(rc == SQL_ERROR)
                goto error;

            // After last
            pResult->iCurRow = pResult->iNumberOfRowsInMem;
            rc = SQL_NO_DATA;

            return rc;
        }
    }

    // Set in memory index
    pResult->iCurRow = internalIndex;

error:

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Return TRUE if it's before first row
//
int RS_RESULT_INFO::isBeforeFirstRow(RS_STMT_INFO *pStmt, RS_RESULT_INFO *pResult)
{
    int rc = ((pResult->iRowOffset + pResult->iCurRow) < 0 && pResult->iNumberOfRowsInMem > 0);

    // Check for client side cursor
    if(rc && pgIsFileCreatedCsc(pResult->pgResult))
    {
        // Are we on first batch in file cursor? We already reach at before first in memory cursor.
        // So first batch in file and before first row in memory will conclude it's at before first row.
        rc = pgIsFirstBatchCsc(pResult->pgResult);
    }

    return rc;
}

/*====================================================================================================================================================*/

//---------------------------------------------------------------------------------------------------------igarish
// Return TRUE if it's before first row
//
int RS_RESULT_INFO::isAfterLastRow(RS_STMT_INFO *pStmt, RS_RESULT_INFO *pResult)
{
    int rows_size = pResult->iNumberOfRowsInMem;
    int rc = (pResult->iCurRow >= rows_size && rows_size > 0);
    
    // Check for client side cursor
    if(rc  && pgIsFileCreatedCsc(pResult->pgResult))
    {
        // Are we on last batch in file cursor? We already reach after last in memory cursor.
        // So last batch in file and after last row in memory will conclude it's at after last row.
        rc = pgIsLastBatchCsc(pResult->pgResult);
    }

    return rc;
}
