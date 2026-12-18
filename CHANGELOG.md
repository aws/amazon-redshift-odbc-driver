Changelog
=========

v2.3.2 (2026-12-18)
---------------------
1. Behavior Change: Changed DML statements that affect zero rows to return SQL_SUCCESS instead of SQL_NO_DATA for ODBC 2.x applications, matching the ODBC 2.x specification.
2. Added the UseSystemTrustStore, AllowSelfSignedServerCert, and CheckCertRevocation connection options for Windows. UseSystemTrustStore (on by default) validates server certificates against the Windows trusted root stores when the root CA isn't in the bundled or configured CA file. AllowSelfSignedServerCert (off by default) accepts self-signed server certificates for development and test servers, and the driver logs a warning when it does. CheckCertRevocation (off by default) checks the server certificate chain for revocation and fails the connection if a certificate is revoked or its status can't be determined.
3. Added the EnforceSingleStatement connection option. SQLDisconnect now also frees all statements on the connection.
4. Added support for UseDeclareFetch with prepared statements and bound parameters.
5. Added the EnablePersistentCache connection option (off by default) for the BrowserSAML and BrowserIdc plugins on Windows. When you enable it, sign-ins are reused across processes, so the browser doesn't open for every new connection.
6. Improved the performance of wide-character (UTF-16) result conversion.
7. Hardened the IAM credential cache to scope cached credentials to each connection's full credential context.
8. Fixed an issue where the driver ignored LogLevel and LogPath settings configured for a DSN.
9. Improved validation of compression control messages received from the server.
10. Fixed handling of DataRow messages whose lengths don't fit the message, and removed a busy-wait.
11. Updated the bundled CA store (root.crt): removed the eMudhra root certificates and added the latest roots from the curl.se CA bundle. Server, identity provider, or proxy certificates that chain to a removed root are no longer trusted; use CaFile or CaPath to supply your own CA file if you depend on one.

v2.3.1 (2026-11-19)
---------------------
1. Behavior Change: Changed the sslmode values require, prefer, and allow to validate the server certificate only when a CA file is configured or found (TrustStore, CaFile, CaPath, PGSSLROOTCERT, or the user's default root.crt), matching libpq behavior. Without a CA file, these modes encrypt the connection but don't validate the certificate.
2. Behavior Change: Changed the Min_TLS and root certificate settings to apply separately to each connection. This stops one connection's TLS settings from affecting another and fixes crashes during concurrent SSL connections.
3. Added the allow and prefer SSL modes to the Windows DSN setup dialog.
4. Fixed an issue where multi-row fetches of SQL_C_BINARY columns (for example, VARBYTE) with SQL_ATTR_ROW_ARRAY_SIZE greater than 1 could fail with "Array element length is zero."
5. Fixed SQLGetTypeInfo(SQL_TINYINT) to return an empty result set instead of reporting an invalid data type error.
6. Fixed an issue where Unicode data could be sent as Latin-1 when using the DataDirect driver manager. The driver now rejects the SQL_ATTR_IGNORE_UNICODE_FUNCTIONS attribute.
7. Fixed intermittent hangs and crashes on Windows when driver logging was enabled.
8. Fixed the license declaration in the Linux RPM package and added the LICENSE, NOTICE, and THIRD_PARTY_LICENSES files to all installers.
9. Updated bundled c-ares from 1.25.0 to 1.34.8 on macOS and Linux to address CVE-2026-69184.
10. Updated bundled libraries on macOS: curl from 8.22.0 to 8.23.0 and AWS-LC from 5.11.0 to 5.12.0.
11. Updated bundled libraries on Windows: AWS-LC from 5.11.0 to 5.14.0, AWS SDK for C++ from 1.11.911 to 1.11.929, c-ares from 1.34.8 to 1.34.9, curl to 8.23.1, zlib to 1.4, and krb5 to 1.23.0.

v2.3.0 (2026-10-19)
---------------------
1. Behavior Change: Changed the default value of sslmode from verify-ca to verify-full. In addition to validating the certificate chain, the driver now checks that the server certificate matches the host name it connected to. If sslmode is not set and the host name doesn't match, the driver logs a warning and still connects, so existing connections keep working while you migrate. If sslmode=verify-full is set explicitly, a mismatch still fails the connection. A future release will fail the connection on a mismatch in both cases.
2. Behavior Change: Changed SQLDriverConnect and SQLDriverConnectW to return the supplied input connection string unchanged as the completed connection string when called with SQL_DRIVER_NOPROMPT.
3. Behavior Change: Changed implicitly generated cursor names to begin with the ODBC required SQL_CUR prefix on all supported platforms, replacing the lowercase sql_cur prefix previously used on Linux and macOS.
4. Improved connection times outside Amazon EC2 for IAM, federated, and IAM Identity Center authentication by preventing unnecessary EC2 instance metadata requests for Region discovery.
5. Added Server Name Indication (SNI) to the TLS handshake for connections that use a host name. Connections that use an IP address do not send SNI.
6. Fixed a stack buffer overflow that could occur when reading fractional seconds from interval and timestamp values sent by the server.
7. Removed unused generation and handling of the secondary libpq connection trace file (redshift_odbc.log.1) for debug and trace logging.

v2.2.4 (2026-09-28)
---------------------
1. Improved SQLTables, SQLColumns, and SQLTablePrivileges performance by running their SHOW commands over the unnamed prepared-statement protocol, removing a redundant per-call server-side prepare.
2. Fixed IAM authentication to pass the default CA file path to libcurl as UTF-8, resolving connection failures on Linux and macOS when CaFile is not set.
3. Fixed ODBC escape-clause parsing to accept date/time/timestamp literals with no space after the keyword (for example {ts'2026-07-08 07:45:00'}) and fixed a use-after-free on malformed clauses.
4. Fixed JWT/OAuth authentication to honor connection-level StsConnectionTimeout and StsEndpointUrl on the STS call.
5. Further improved metadata query performance by skipping redundant match-all (%) filters.

v2.2.3 (2026-09-10)
---------------------
1. Added UseDeclareFetch connection option (default off; short alias UDF) to enable Declare/Fetch mode, which fetches large forward-only result sets in server-side batches over the Extended Query Protocol to reduce client memory usage.
2. Added batch metadata retrieval using SHOW commands (SHOW TABLES / SHOW COLUMNS / SHOW GRANTS ON TABLES FROM DATABASE) to improve the performance of the SQLTables, SQLColumns, and SQLTablePrivileges metadata APIs.
3. Fixed SQLDriverConnect to preserve the full password instead of truncating it to 1024 bytes (so long IAM temporary passwords authenticate correctly) and to omit authentication-resolved credentials from the returned connection string, so resolved identities are no longer echoed back to the application.
4. Fixed JWT/OAuth authentication to honor the connection-level autocreate setting instead of forcing user auto-creation.
5. Fixed streaming cursor mode to end the cursor cleanly when an error occurs mid-stream.
6. Fixed logging to create the configured LogPath directory (including missing parents) rather than silently using a temp path, and to print a diagnostic and disable logging when it can't.

v2.2.2 (2026-08-28)
---------------------
1. Behavior Change: Mapped the TEXT type to SQL_VARCHAR with a column size of 256 by default in metadata APIs
2. Behavior Change: Mapped HLLSKETCH columns to binary (SQL_LONGVARBINARY), allowing applications to read and bind them as binary data
3. Added support for Identity Enhanced Credentials authentication via IdpTokenAuthPlugin
4. Hardened string handling in the utility path by replacing legacy strncpy with rs_strncpy_safe
5. Improved the Windows build to run the unit test suite and fail on any unit test failure
6. Fixed ODBC interval qualifier substitution so it applies only within {ivl} escape clauses
7. Fixed a use-after-free crash on mid-stream batch refill failure in streaming cursor mode

v2.2.1 (2026-07-30)
---------------------
1. Migrated the TLS and cryptographic provider from OpenSSL to AWS-LC
2. Fixed SQLCancel to no-op when result set has already been fully drained via SQLMoreResults
3. Added EnableTableTypes connection option to generalize SQLTables table types to TABLE/VIEW when disabled
4. Added BoolsAsChar connection option to report BOOLEAN as SQL_VARCHAR instead of SQL_BIT for BI tool compatibility

v2.2.0 (2026-06-16)
---------------------
1. Behavior Change: UPDATE, INSERT, and DELETE statements that affect zero rows now return SQL_NO_DATA instead of SQL_SUCCESS, aligning with the ODBC specification
2. Behavior Change: Overhauled SQL-to-C and C-to-SQL data type conversion to be fully ODBC-compliant, adding numeric range checking, fractional-truncation detection, and specific SQLSTATE codes (07006, 22001, 22003, 22007, 22008, 22015, 22018, 01004, 01S07); conversions that previously succeeded silently or returned a generic error may now return a specific warning or error, and converting SQL_TIME to a C timestamp now fills the current date instead of zeroes.
3. Behavior Change: Changed INTERVAL YEAR TO MONTH and INTERVAL DAY TO SECOND output to a unified SQL-standard string format and corrected interval metadata; SQL_C_BINARY retrieval of intervals now returns the full SQL_INTERVAL_STRUCT.
4. Behavior Change: Removed unsupported SQL_ATTR_SIMULATE_CURSOR statement attribute, which now returns HYC00 ("Optional feature not implemented") instead of succeeding silently.
5. Behavior Change: Enforced ODBC 3.x attribute scoping so statement attributes can no longer be set on the connection via SQLSetConnectAttr (now returns HY092); the dual-purpose SQL_ATTR_METADATA_ID and SQL_ATTR_ASYNC_ENABLE remain allowed, and ODBC 2.x behavior is unchanged.
6. Behavior Change: Corrected SQLColAttribute precision, scale, type, display size, and radix values for DATE, TIME, REAL, DOUBLE, binary, and geometry columns, and now returns 07009 for invalid column numbers.
7. Behavior Change: Fixed SQLDescribeParam to report the correct concise SQL type for datetime and interval parameters (e.g., SQL_TYPE_TIMESTAMP instead of the verbose SQL_DATETIME).
8. Behavior Change: Changed SQLCancel in ODBC 2.x mode to behave like SQLFreeStmt(SQL_CLOSE), mapped server-side cancel (57014) to HY008, and SQLFetch on a closed statement now returns HY010.
9. Behavior Change: SQLGetStmtAttr and SQLGetDescField now write the full SQLULEN/SQLLEN width (8 bytes on 64-bit), where some attributes previously returned only 4 bytes, and SQL_ATTR_ROW_NUMBER now returns the actual current row number.
10. Added Debian (.deb) package support
11. Added driver_discovery_version parameter to the startup packet, enabling SHOW SCHEMAS to return pg_catalog in its results.
12. Added missing SQL_C_BINARY conversion support for all SQL types
13. Added SQL_CONVERT_GUID and corrected SQL_CONVERT_BINARY reporting in SQLGetInfo
14. Enabled native installation of the macOS package on Apple Silicon (arm64) without requiring Rosetta 2.
15. Improved SQLGetData error handling with proper SQLSTATE codes for NULL target pointers (HY009), negative buffer lengths (HY090), invalid columns (07009), and invalid cursor state (24000), added SQL_ARD_TYPE support, and corrected error-list lifetime so it is also cleared on the SQLFetchScroll path.
16. Improved SQLSetStmtAttr to reject invalid attribute identifiers (HY092) and implicitly set SQL_ATTR_CURSOR_SCROLLABLE to SQL_SCROLLABLE when a static cursor is requested
17. Improved SQLSetConnectAttr ODBC 3.x compliance with connection/statement attribute classification and string-length validation (HY090)
18. Improved SQLColAttribute to allow NULL output pointers per spec
19. Added proper SQLSTATE diagnostics to SQLDriverConnect (08002, HY110, HY090, 01004) and SQLBrowseConnect (08002, HY090), replacing generic HY000 errors.
20. Added statement cursor-state validation to the metadata APIs so they return SQLSTATE 24000 (invalid cursor state) when called with an open cursor
21. Improved descriptor handling: corrected returned length/width for descriptor attributes on 64-bit systems, synchronized interdependent descriptor fields (TYPE, CONCISE_TYPE, DATETIME_INTERVAL_CODE) with HY021/HY016 validation, and added NULL length-indicator handling in numeric conversion.
22. Fixed SQLGetCursorName to lazily generate an implicit cursor name and return SQL_SUCCESS in ODBC 3.x mode instead of HY015
23. Fixed SQLGetInfo to return HY096 for unrecognized information types
24. Fixed SQLSetCursorName to stop returning incorrect invalid-cursor errors after SQLPrepare and to reject application names using the reserved SQLCUR prefix (34000)
25. Fixed SQLSpecialColumns to return an empty result set with SQL_SUCCESS for the rowversion identifier type (unsupported by Redshift), resolving Microsoft Access linked-table setup failures.
26. Fixed a format-string vulnerability in the trace logging subsystem where user-controlled data could crash the driver or leak process memory to the log, and hardened logging macros tree-wide to prevent regressions.
27. Fixed a 4-byte stack overwrite in SQLGetDiagField caused by a type size mismatch
28. Added backslash escaping in the metadata filter condition to prevent SQL injection through catalog, schema, and table-name parameters
29. Fixed a heap buffer overflow by increasing the ODBC escape-clause replacement buffer from 20 to 256 bytes
30. Fixed a crash with SQL Server Linked Server parameterized JOIN queries
31. Fixed an out-of-bounds read in numeric string conversion that produced incorrect results on aarch64/ARM platforms
32. Fixed a segfault in SQLDescribeColW when the length output pointer was NULL
33. Fixed per-row return-code reporting in SQLFetchScroll so the row status is correctly derived from each column's result
34. Fixed the DSN setup dialog to show endpoint fields for the AWS Profile and JWT IAM authentication plugins
35. Fixed RPM installation on FIPS-enabled systems

v2.1.17 (2026-04-28)
---------------------
1. Added support for pg_catalog internal data types in the SQLProcedureColumns and SQLProcedureColumnsW metadata APIs
2. Fixed a buffer over-read in metadata result set functions that could occur when data is truncated.
3. Fixed an issue where the driver did not attempt to connect to alternate addresses when the first resolved address was unreachable. The connection timeout now applies to each address individually, allowing the driver to fail over to the next available address.

v2.1.16 (2026-04-21)
---------------------
1. Added Servername as an alias for the HostName connection option.
2. Added MaxVarcharSize and MaxLongVarcharSize connection parameters for MSDASQL/OLE DB compatibility. VARCHAR and CHAR columns exceeding MaxVarcharSize (default 255) are promoted to SQL_LONGVARCHAR or SQL_WLONGVARCHAR, and MaxLongVarcharSize (default 65535) caps the reported column size.
3. Added credential_source support in IAM profile authentication.
4. Fixed an issue where EC2 Instance Profile authentication failed because credential provider factories were returning null instances.
5. Improved logging and diagnostics for streaming cursor and client-side cursor operations.
6. Fixed an issue where SQLColumns metadata API did not correctly handle mixed-case AWS Glue data types.
7. Improved logging of HTTP response codes and SAML content validation in the WinHttp client implementation.


v2.1.15 (2026-03-25)
---------------------
1. Added new UseUnicode connection parameter to control SQL character data type behavior, enabling applications to receive wide character types (SQL_WCHAR, SQL_WVARCHAR, SQL_WLONGVARCHAR) instead of narrow types (SQL_CHAR, SQL_VARCHAR, SQL_LONGVARCHAR)
2. Fixed SQLBrowseConnect to reset connection state on SQLDisconnect
3. Fixed numeric overflow in SQLColumns and SQLProcedureColumns APIs for varchar columns exceeding smallint range

v2.1.14 (2026-03-09)
---------------------
1. Added logging of connection options and parameter status messages from the server to help diagnose connection issues and provide visibility into server-side configuration
2. Updated root.crt with the latest CA certificate bundle from curl.se 
3. Fixed metadata retrieval to sanitize invalid negative and null values
4. Added Subject Alternative Name (SAN) validation for SSL verify-full mode with Serverless
5. Added support for Identity Enhanced Credentials authentication 

v2.1.13 (2026-02-12)
---------------------
1. Improved error handling and SQL state reporting across SQLGetData, SQLPutData, SQLExtendedFetch, and SQLSetCursorName APIs
2. Fixed SQLGetTypeInfo to dynamically return column names based on the application's ODBC version
3. Added SQL_DESC_CONCISE_TYPE synchronization to comply with ODBC specification
4. Corrected default values for ARD, APD, and IPD descriptors as per ODBC specification
5. Added proper error messages when accessing non-readable or non-writable descriptor fields
6. Added length indicators for non-string data types to comply with ODBC specification
7. Enhanced escape clause handling by addressing gaps in existing implementation and adding support for previously missing functions
8. Improved logging in IAMJwtPluginCredentialsProvider
9. Fixed IdC Browser authentication plugin to respect configured HTTPS proxy settings, resolving authentication failures for users behind corporate proxies
10. Prioritized configured region over DNS lookup for CNAME connections, resolving authentication issues when using custom domains with IAM authentication
11. Fixed SQLGetData to return correct octet length for numeric types by using sizeof(SQL_NUMERIC_STRUCT)
12. Fixed macOS build by converting std::string to C-string for snprintf compatibility

v2.1.12 (2025-12-18)
---------------------
1. Added apple macOS support with ARM64 and x86_64 architecture compatibility
2. Added support for both iODBC and unixODBC driver managers on apple macOS
3. Added UTF-32 encoding support on macOS complementing the existing UTF-16 support
4. Extended SQLSetEnvAttr and SQLSetConnectAttr to support SQL_ATTR_APP_UNICODE_TYPE, SQL_ATTR_APP_WCHAR_TYPE, and SQL_ATTR_DRIVER_UNICODE_TYPE attributes
5. Enhanced all ODBC wide character APIs with improved Unicode conversions, comprehensive input and buffer validations, robust error handling, and ODBC specification-compliant return codes (SQL_SUCCESS, SQL_SUCCESS_WITH_INFO)

v2.1.11 (2025-11-20)
---------------------
1. Added the idp_partition parameter which allows users to authenticate against Azure Active Directory across different Microsoft cloud environments (e.g., Global, US Gov, China).
2. Enhanced SQLTables and SQLColumns metadata APIs to support uppercase column names in server responses.
3. Added warning messages when DEBUG or TRACE log levels are enabled.
4. Removed unsupported PostgreSQL replication features.
5. Added native ARM64 support for RPM-based Linux distributions.
6. Enhanced database metadata retrieval logic in SQLTables(), SQLColumns(), SQLPrimaryKeys(), SQLForeignKeys(), SQLSpecialColumns(), SQLColumnPrivileges(), SQLTablePrivileges(), SQLProcedures(), and SQLProcedureColumns() API methods to enable data sharing capabilities while maintaining ODBC specification compliance.
7. Fixed IDC authentication redirect URL for China regions.

v2.1.10 (2025-10-14)
---------------------
1. Standardized logging output to conform with ODBC logger format specifications.
2. Updated SQLGetInfo to reflect existing String and Date/Time function support.
3. Removed unsupported client/stdin Copy and Unload feature implementation that was no longer maintained or supported.
4. Fixed SQLGetConnectAttr API to correctly return StringLengthPtr for NULL ValuePtr in string attribute scenarios.
5. Fixed buffer length validation for integer attributes in SQLGetConnectAttr.
6. Improvements for logging.

v2.1.9 (2025-08-14)
---------------------
1. Fixed row-wise parameter binding in SQLBindParameter by implementing correct length indicator pointer and stride calculations.

v2.1.8 (2025-07-01)
---------------------
1. Added support to change the connection to read-write using mode SQL_ATTR_ACCESS_MODE after the connection was established.
2. Fixed the return data type for Date/Time columns in SQLColumns API to match the configured ODBC version set via SQL_ATTR_ODBC_VERSION.
3. Fixed incorrect streaming cursor state handling after SQLTables API catalog list retrieval. 
4. Fixed an issue where the driver incorrectly treated NULL parameters as empty strings in SQLTables when using SQL_ALL_CATALOGS, which caused it to return a catalog list instead of the expected table list.
5. Removed legacy code containing unused libpq quoting functions.
6. Resolved build issues when compiling the Windows driver from GitHub source code.
7. Added support for all Glue Data type in the SQLColumns metadata API, enabling accurate column type information retrieval from AWS Glue catalogs.
8. Enhanced the ODBC driver's data retrieval functionality by implementing proper offset tracking and buffer management through SQLGetData API to correctly handle large data sets retrieved in chunks, ensuring sequential data access rather than repeated retrieval of initial data segments.
9. Fixed a memory leak issue that occurred when initializing result set fields in SQLTables and SQLColumns API calls.

v2.1.7 (2025-03-06)
---------------------
1. Fixed an issue with batch insertion parameters where SQL_ATTR_PARAMSET_SIZE updates were not being properly applied between SQLPrepare and SQLExecute calls.
2. Updated to latest OpenSSL 1.1.1.
3. Fixed SQLTables metadata API to properly include external schemas when listing all schemas in the current database.
4. Corrected SQLTables metadata API result ordering to properly sort by catalog name.
5. Added support for serverless cluster authentication via GetClusterCredentials API - connect to workgroups by prefixing “redshift-serverless” to ClusterId field (server field optional).
6. Added support for network load balancer (NLB) hostnames in server name fields.

v2.1.6 (2024-12-23)
---------------------
1. Introduced token caching support for Browser IdC Auth plugin.
2. Updated the logic for retrieving database metadata through the SQLTables() and SQLColumns() API methods.
3. Addressed security issues as detailed in CVE-2024-12746
4. Fixed an issue where data types returned for the BUFFER_LENGTH, DECIMAL_DIGITS, NUM_PREC_RADIX, and NULLABLE columns= in the SQLColumns ODBC API call result set for external schema did not conform to the ODBC specification.
5. Increased buffer size of MAX_IDEN_LEN to support connection parameter inputs up to 1024 characters.
6. Improved build system, removed prebuilt dependencies and introduced an automated script to build driver dependencies from source.

v2.1.5 (2024-11-21)
---------------------
1. This driver version has been recalled. ODBC Driver version 2.1.4 is recommended for use instead.

v2.1.4 (2024-11-12)
---------------------
1. Increased the session token buffer size from 1024 bytes to 2048 bytes to accommodate larger V2 tokens during IAM authentication processes.
2. Improved regex processing of user provided URIs in all IAM authentication workflows.
3. Improved String Manipulation Functions: stristr (Case-Insensitive String Search), strcasewhole (Whole Word Case-Insensitive Comparison), strcasestr (Custom Case-Insensitive Substring Search for windows), and findSQLClause (SQL Clause Extraction).
4. Fixed Unicode Handling in "getParamVal" for Prepared Query Processing.
5. Updated the version of aws-sdk-cpp to 1.11.336 (windows).
6. Implemented mandatory default functionality for aws-sdk-cpp's WinSyncHttpClient::DoQueryDataAvailable and WinSyncHttpClient::GetActualHttpVersionUsed methods, ensuring compliance with the AWS SDK.
7. Upgraded the c-ares library dependency for Windows to version 1.29.0
8. Upgraded the googletest library dependency for Windows to version 1.14.0
9. Updated the cmake_minimum_required version from 3.12 to 3.20
10. Migrated the Windows build process to utilize the CMake build system. To build and package for Windows, execute the build64.bat script located in the project's root directory.
11. Added support for building ODBC2.x Windows driver in both Release and Debug modes, ensuring that the required dependencies are available in their respective Debug and Release subfolders, enabling more comprehensive testing and debugging scenarios.
12. Enhanced the build scripts by removing unused build and test files, and implemented a consistent naming convention by prefixing internal CMake variables with 'RS_' for better organization and maintainability.
13. Removed the use of the -MMD, -MP, and -MF compiler options in the CMake build configuration for Linux, resolving compatibility issues with C++17 std::string_view.
14. Fixed an issue where the data types returned for the BUFFER_LENGTH, DECIMAL_DIGITS, NUM_PREC_RADIX, and NULLABLE columns in the result set of the SQLColumns ODBC API call were not conforming to the ODBC specification.
15. Updated the SQL data type representations in the rscatalog component for 'date', 'time', 'timetz', 'time with time zone', 'timestamp without time zone', 'timestamptz', and 'timestamp' to use the non-concise data type instead of the concise data type.
16. Added support to connect to Redshift via managed Virtual Private Cloud (VPC) endpoints. 

v2.1.3 (2024-07-31)
---------------------
1. Fixed an inconsistent metadata issue for Redshift type timestamptz in SQLColumns and SQLDescribeCol by changing the return value for Data type column in SQLColumns API from 2014 to SQL_TYPE_TIMESTAMP (93) and in SQLDescribeCol API from SQL_VARCHAR (12) to SQL_TYPE_TIMESTAMP (93).
2. Fixed an issue when invoking SQLBindParameter with the C type SQL_C_DEFAULT by converting SQL_C_DEFAULT to a new C type based on the SQL type. Also, added enhanced logging to provide informational and error messages related to SQL_C_DEFAULT conversions.
3. Added missing group federation checkbox in JWT IAM Auth Plugin ODBC DSN GUI in Windows.
4. Fixed an issue where an incorrect return value was generated when calling SQLGetData with the C type SQL_C_DEFAULT.
5. Added support for a new browser authentication plugin called BrowserIdcAuthPlugin to facilitate single-sign-on integration with AWS IAM Identity Center.

v2.1.2 (2024-06-05)
---------------------
1. Upgraded the deprecated minimum TLS functions in OpenSSL to more versatile TLS methods that can support multiple TLS protocol versions.
2. Updated the default minimum TLS version to the more secure and faster TLS 1.2, changed from the previous default of TLS 1.0. 
3. Added new options in the Windows ODBC DSN GUI to allow setting the minimum TLS version to any supported version.
4. Fixed a bug where the user option to provide the database username in the connection string was not working when connecting to Redshift using a database username and password.
5. Fixed an issue with querying large geometry data type using SQLGetData.
6. Fixed an issue in SQLFetch function where query buffer offset was not being reset properly, causing function execution to hang.
7. Fixed issues in unicode conversion utility methods used internally. Updated calls to these conversion methods in the SQLForeignKeysW, SQLPrimaryKeysW, SQLColumnsW and SQLDriverConnectW APIs.
8. Added missing OID mapping for Redshift Text data type.
9. Added missing invalid SQL type validation in SQLBindParameter API.
10. Fixed bug where databaseMetadataCurrentDbOnly flag was not using its default value when it is not included in DSN in Linux.
11. Updated catalog filter to use LIKE instead of = to allow filter patterns with '%' in catalog name in ODBC metadata APIs like SQLTables.
12. Fixed a bug where datatype of DECIMAL_DIGITS, NUM_PREC_RADIX, and NULLABLE columns in SQLColumns API result set were not following ODBC specification. This can impact behavior on some clients and tools.

v2.1.1 (2024-04-01)
---------------------
1. Corrected the data type of the bind offset pointer to SQLLEN from long for the plBindOffsetPtr variable in RS_DESC_HEADER to ensure compatibility
2. Modified the default value for SQL_BOOKMARK_PERSISTENCE from SQL_BP_UPDATE | SQL_BP_SCROLL to SQL_BP_DROP
3. Upgraded logging capabilities and streamlined the logging system to boost speed and transparency.
4. Expanded unicode library capabilities by introducing wchar16_to_utf8_char() to convert 16-bit wide characters to UTF-8 char array. 
5. Improved buffer safety checks in unicode function char_utf8_to_wchar_utf16() to make it more robust.
6. Enhanced unicode conversion within SQLTablesW and SQLPrepareW for improved compatibility and accuracy.
7. Resolved issues causing Power Query container crashes in Microsoft products.
8. The catalog filter was updated to use 'LIKE' instead of '+' to allow filter patterns with '%' which impacted metadata ODBC APIs like SQLTables.
9. In case the IAM authentication client cannot deduce the workgroup configuration from the serverless destination address, use the user-provided DSN setting as an alternative.
10. Invoke both cmake.find_library() and cmake.find_package() functions to locate the Gtest library, so that if one method fails to find Gtest, the other can be used as a fallback option.
11. Ensure that CaFile and CaPath connection settings are available to both IAM as well as Idp authentication plugins.
12. The TCP Proxy implementation in the DSN GUI was improved by fixing issues related to saving and loading proxy settings. Additionally, the connection handling routines in lipbq's library were enhanced to better support connections made through proxies. Specifically, the connect_using_proxy, connectDBStart, PQconnectPoll, and internal_cancel functions were updated to properly handle proxy configurations.
14. Updated the registry path that stores Windows DSN log settings for the ODBC driver, from "HKEY_CURRENT_USER\SOFTWARE\ODBC\ODBC.INI\ODBC" to "HKEY_LOCAL_MACHINE\SOFTWARE\Amazon\Amazon Redshift ODBC Driver (x64)\Driver".

**Note:** 
* Going forward, this software will use Semantic Versioning (SemVer) for version numbering. SemVer versions consist of three numbers in the MAJOR.MINOR.PATCH format. For compatibility purposes, the build id (4th number) will continue to be included only in the package name.
* Windows users should update the log settings for their DSNs to use this new registry path, if needed.

v2.1.0.0 (2024-02-28)
------------------------
1. Added support for LZ4 and ZSTD compression over wire protocol communication between Redshift server and the client/driver. Compression is turned off by default and can be set using a new connection parameter compression=off or lz4 or zstd.
2. Added support for unit-testing using Google Test framework.
3. Upgrade unixODBC dependency from v2.3.1 to v2.3.7 (Linux release).
4. Fix handling of null termination during unicode processing in SQLDescribeColW API.

v2.0.1.0 (2024-01-25)
------------------------
1. Added support for Serverless Custom Name. Upgraded windows aws-sdk-cpp to 1.11.218 accordingly. 
2. Added support for interval data types: SQL_INTERVAL_YEAR_TO_MONTH and SQL_INTERVAL_DAY_TO_SECOND. They can be retrieved as text or using the C structures SQL_YEAR_MONTH_STRUCT and SQL_DAY_SECOND_STRUCT.
3. Migrated Linux to cmake build system.
4. Build base libraries statically into librsodbc64.so including libgcc and libstdc++.
5. Fixed CaFile and CaPath connection options and default root certificate name for IAM and non-IAM connections.
6. Fixed support for group_federation connection parameter that allows customers to use getClusterCredentialsWithIAM in provisioned clusters.
7. Refactor and extend Logging system to accept options from connection string.
8. Removed ssooidc dependencies from build system.

v2.0.0.11 (2023-11-21)
------------------------
1. Upgraded openssl (v1.1.1w) and removed redundant libcURL build dependencies for Windows.
2. Removed outdated Linux build dependencies.
3. Added ability to connect to datashare databases for clusters and serverless workgroups running the PREVIEW_2023 track
4. Removed BrowserIdcAuthPlugin.

v2.0.0.10 (2023-11-01)
------------------------
1. Disabled the rudimentary check in SQLColumns, SQLStatistics and SQLSpecialColumns APIs, for equality of catalog name and database name.
2. Improved ODBC Error messages for unsupported metadata features.
3. Allowed overriding DSN config options in connection string.
4. Fixed memory issue in Statement Descriptors and Query Parameter types by using stack memory vs heap allocation.
5. Add new logging module based on aws-sdk-cpp. It has standard logging levels from FATAL to TRACE, plus OFF mode.
6. Upgraded SQLGetStmtOption  and SQLSetStmtOption APIs to be compatible with their new versions in ODBC standard 3: SQLGetStmtAttr, SQLSetStmtAttr
7. Fixed SQLSetConnectAttr to return SQL_ERROR for SQL_ATTR_ANSI_APP as per standard.
8. Minor adjustments in build scripts (windows and linux) and windows’s config page.
9. Note: This version was recalled. The changes will be available in the next version.

v2.0.0.9 (2023-09-11)
==================

1. Added Identity Center authentication support with new plugins.
2. Fixed IAM Authentication to support longer temporary passwords from 129 to 32767 characters.
3. Added automatic region detection for Custom Cluster Naming (CNAME) feature.
4. Make uniform MetaData queries to return 'TABLE' as table_type for 'EXTERNAL TABLE's too.

v2.0.0.8 (2023-08-15)
---------------------
- Fixed regular expressions used for parsing HTML Tag value responses received form for Ping IdP.[Ruei-Yang Huang]
- Added a new JWT IAM authentication plugin (JwtIamAuthPlugin) to replace BasicJwtCredentialsProvider which has been repurposed to support the new nativeIdP authentication.[Naveen Kumar]
- Revert a memory issue fix in libpq’s MesageLoopState that was resulting in crashes since v2.0.0.6.[Vahid Saber Hamishagi]
- Fixed enablement settings for Custom-Cluster Naming (CNAME) for Windows platform which was disabling CNAME permanently.[Janak Khadka]



v2.0.0.7 (2023-07-06)
---------------------
- Upgrade windows aws-sdk-cpp to 1.11.111. [Janak Khadka]
- Enable CNAME for windows. [Janak Khadka]
- Fix windows log settings.  [Vahid Saber Hamishagi]
- FAdd new pg type: NAMEARRAYOID.  [Vahid Saber Hamishagi]
- Fix NULLABLE and IS_NULLABLE definition in Metadata.  [Vahid Saber Hamishagi]
- Fix SQL_C_CHAR&SQL_C_WCHAR -> SQL_VARCHAR conversion.  [Vahid Saber Hamishagi]

v2.0.0.6 (2023-05-23)
---------------------
- Fix memory leak detected in API tests and conformance tests. [Ruei-Yang Huang]
- Add test to verify the correctness of the 'character_octect_length' column retrieved from 'SQLColumns' function [Janak Khadka]
- Support query column result larger than 2048 characters.  [Vahid Saber Hamishagi]


v2.0.0.5 (2023-03-28)
---------------------
- Minor codestyle changes. [Vahid Saber Hamishagi]
- Fix Driver insert NULL into geometry column instead of returning error. [Janak Khadka]
- Fix large column size issue in SQL_C_WCHAR->SQL_VARCHAR conversion.  [Vahid Saber Hamishagi]
- Fix user AutoCreate feature in IAM. [Janak Khadka]


v2.0.0.3 (2023-02-10)
---------------------
- Unicode Conversion Fix. [Vahid Saber Hamishagi]
- Improve parsing Connection String containing special characters. [Vahid Saber Hamishagi]
- IAM imporovements. [Vahid Saber Hamishagi]
- Fixes in plugin "Identity Provider: PingFederate". [Vahid Saber Hamishagi]
- Replace auto_ptr with unique_ptr in IAM. [Vahid Saber Hamishagi]
- ARN Fix. [Vahid Saber Hamishagi]
- Upgrade Linux build to C++17. [Vahid Saber Hamishagi]
- Upgrade windows build. [Vahid Saber Hamishagi]
- Upgrade to ssl 1.1.1. [Vahid Saber Hamishagi]
- Upgrade to aws-cpp-sdk v1.9.289. [Vahid Saber Hamishagi]
- Tracking large files(*.lib files) [Vahid Saber Hamishagi]


v2.0.0.1 (2022-07-18)
---------------------
- Fixes from security review. [ilesh Garish]
- Update README.md. [iggarish]
- Create CODEOWNERS. [iggarish]
- Update THIRD_PARTY_LICENSES. [iggarish]
- Sync with latest source code. [ilesh Garish]
- Update CONTRIBUTING.md. [iggarish]
- Create checkstyle.xml. [iggarish]
- Create ISSUE_TEMPLATE.md. [iggarish]
- Create THIRD_PARTY_LICENSES. [iggarish]
- Create PULL_REQUEST_TEMPLATE.md. [iggarish]
- Create CHANGELOG.md. [iggarish]
- Added initial content in README file. [ilesh Garish]
- Added link of open issues and close issues. [ilesh Garish]
- Initial version. [Ilesh Garish]
- Initial commit. [Amazon GitHub Automation]


