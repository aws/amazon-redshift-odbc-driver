#ifndef RS_LOGGER_H
#define RS_LOGGER_H
#pragma once
#include <stdio.h> // FILE*
#include <stdarg.h> // __VA_ARGS__

#include <string.h>

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#ifndef _PID_T_DEFINED
typedef int pid_t;
#define _PID_T_DEFINED
#endif
#else
#include <unistd.h>
#endif

// Size of RS_LOG_VARS::szTraceFile, including the terminating null.
#define RS_MAX_TRACE_FILE_LEN 300

/*
 * Global log state.
 * Important for producing/consuming settings across modules
 */
struct RS_LOG_VARS {
    int iTraceLevel;                // Trace level
    char szTraceFile[RS_MAX_TRACE_FILE_LEN]; // Trace file name
    int isInitialized;
    //Deprecated
    FILE *fpTrace;                  // Trace file handle
};

// Public C-Style interface
#ifdef __cplusplus
extern "C" {
#endif
void initializeLogging();
/**
 * @brief Builds a logger from rsLogVars and makes it the active one.
 * @param rsLogVars The settings to build it from.
 * @return 1 if the logger built from rsLogVars is now active; 0 if it could
 *         not be built (for example, the log file cannot be opened) and the
 *         active logger is unchanged.
 */
int initializeLoggingWithGlobalLogVars(struct RS_LOG_VARS *rsLogVars);
void shutdownLogging();
int getRsLoglevel();
void setRsLogLevel(int level);
struct RS_LOG_VARS *getGlobalLogVars();
/**
 * @brief Keeps the lines logged at or below level from now until the first
 *        connect in memory, so that connect can write them into its own log.
 *        Called at driver load when a DSN sets a LogLevel above the global
 *        one, or sets its own LogPath. Does not throw.
 * @param level The highest level kept, such as the highest DSN LogLevel.
 */
void startPreConnectCapture(int level);


#if defined(__GNUC__) || defined(__clang__)
#define RS_LOG_PRINTF_ATTR __attribute__((format(printf, 5, 6)))
#else
#define RS_LOG_PRINTF_ATTR
#endif

void RS_LOG_FATAL_(const char* file, const int line, const char* func, const char *tag, const char *fmt, ...) RS_LOG_PRINTF_ATTR;
void RS_LOG_ERROR_(const char* file, const int line, const char* func, const char *tag, const char *fmt, ...) RS_LOG_PRINTF_ATTR;
void RS_LOG_WARN_(const char* file, const int line, const char* func, const char *tag, const char *fmt, ...) RS_LOG_PRINTF_ATTR;
void RS_LOG_INFO_(const char* file, const int line, const char* func, const char *tag, const char *fmt, ...) RS_LOG_PRINTF_ATTR;
void RS_LOG_DEBUG_(const char* file, const int line, const char* func, const char *tag, const char *fmt, ...) RS_LOG_PRINTF_ATTR;
void RS_LOG_TRACE_(const char* file, const int line, const char* func, const char *tag, const char *fmt, ...) RS_LOG_PRINTF_ATTR;
void RS_STREAM_LOG_TRACE_(const char* file, const int line, const char* func, const char *tag, const char *s, long long len);

#define RS_LOG_FATAL(...) RS_LOG_FATAL_(__FILE__, __LINE__, __FUNCTION__, __VA_ARGS__) 
#define RS_LOG_ERROR(...) RS_LOG_ERROR_(__FILE__, __LINE__, __FUNCTION__, __VA_ARGS__) 
#define RS_LOG_WARN(...) RS_LOG_WARN_(__FILE__, __LINE__, __FUNCTION__, __VA_ARGS__) 
#define RS_LOG_INFO(...) RS_LOG_INFO_(__FILE__, __LINE__, __FUNCTION__, __VA_ARGS__) 
#define RS_LOG_DEBUG(...) RS_LOG_DEBUG_(__FILE__, __LINE__, __FUNCTION__, __VA_ARGS__) 
#define RS_LOG_TRACE(...) RS_LOG_TRACE_(__FILE__, __LINE__, __FUNCTION__, __VA_ARGS__)
/*
Traces the streams with encodings that have problem with size aware print formats like %.*s.
This function is only provided for backward compatibility. It is expensive and therefore 
, for now, is hard-coded for trace level only.
*/
#define RS_STREAM_LOG_TRACE(...) RS_STREAM_LOG_TRACE_(__FILE__, __LINE__, __FUNCTION__, __VA_ARGS__);
#ifdef __cplusplus
}

#include <memory>
#include <string>
#include <utility>
#include <vector>

/*
A logger built from settings but not yet in use, so a caller can build it
without holding its own lock (opening the log file can be slow) and swap it in
under the lock.
*/
struct RsBuiltLogger;

/**
 * @brief Builds a logger from rsLogVars. Does not throw.
 * @return The logger, or nullptr if it could not be built.
 */
std::shared_ptr<RsBuiltLogger> buildLogger(RS_LOG_VARS const &rsLogVars);

/**
 * @brief Makes logger the active one. Can throw only before the active logger
 *        changes.
 * @return The logger that was active. Drop it after releasing any lock: its
 *         destructor waits for its writer thread to finish.
 */
std::shared_ptr<RsBuiltLogger> swapInLogger(std::shared_ptr<RsBuiltLogger> const &logger);

/**
 * @brief Warns if the active logger's level can capture sensitive data. Call
 *        it after the logger and its RS_LOG_VARS are in use: a failure in the
 *        warning is ignored. Does not throw.
 * @param warn The warning step; nullptr runs the driver's warning.
 * @return true if the warning step finished, false if it threw.
 */
bool warnIfSensitiveLogLevelBestEffort(void (*warn)());

/**
 * @brief Ends the capture started by startPreConnectCapture, so logging goes
 *        back to the logger it replaced. Does not throw.
 * @param pInnerLevel If not nullptr, receives the level of the logger the
 *        capture replaced, so the caller knows which lines that logger wrote;
 *        LOG_LEVEL_OFF if there was none.
 * @param pRelease If not nullptr, receives the loggers the capture held, so a
 *        caller holding a lock can drop them after releasing it.
 * @return The lines logged during the capture, oldest first, each with the
 *         level it was logged at; empty if there was no capture.
 */
std::vector<std::pair<int, std::string>> endPreConnectCapture(
    int *pInnerLevel = nullptr, std::shared_ptr<void> *pRelease = nullptr);

/**
 * @brief Queues lines a capture kept to logger, ahead of anything it logs
 *        later, so they reach its file through its own writer. Call it before
 *        the logger is swapped in. Only lines at or below the logger's level
 *        and above alreadyWritten are queued. Does not throw.
 * @param logger A logger from buildLogger; one that writes no file queues
 *        nothing.
 * @param lines The lines endPreConnectCapture returned.
 * @param alreadyWritten The level up to which the lines are in the file
 *        already; LOG_LEVEL_OFF for none.
 * @return 1 if any line was queued, 0 otherwise.
 */
int queueCapturedLines(std::shared_ptr<RsBuiltLogger> const &logger,
                       std::vector<std::pair<int, std::string>> const &lines,
                       int alreadyWritten);
#endif

// Recognized log levels
#define LOG_LEVEL_OFF 0
#define LOG_LEVEL_FATAL 1
#define LOG_LEVEL_ERROR 2
#define LOG_LEVEL_WARN 3
#define LOG_LEVEL_INFO 4
#define LOG_LEVEL_DEBUG 5
#define LOG_LEVEL_TRACE 6


// Legacy macros and mapping
#define DEFAULT_TRACE_LEVEL LOG_LEVEL_OFF
#define TRACE_FILE_NAME "redshift_odbc.log"
#define IS_TRACE_ON() (getRsLoglevel() > LOG_LEVEL_OFF)
#define IS_TRACE_LEVEL_ERROR() (getRsLoglevel() >= LOG_LEVEL_ERROR)
#define IS_TRACE_LEVEL_API_CALL() (getRsLoglevel() >= LOG_LEVEL_INFO)
#define IS_TRACE_LEVEL_INFO() (getRsLoglevel() >= LOG_LEVEL_INFO)
#define IS_TRACE_LEVEL_MSG_PROTOCOL() (getRsLoglevel() >= LOG_LEVEL_DEBUG)
#define IS_TRACE_LEVEL_DEBUG() (getRsLoglevel() >= LOG_LEVEL_DEBUG)
#define IS_TRACE_LEVEL_DEBUG_APPEND() (getRsLoglevel() >= LOG_LEVEL_TRACE)

// previous log level macros (for reference only)
/* legacy log levels:
    #define TRACE_OFF               0
    #define TRACE_ERROR             1
    #define TRACE_API_CALL          2
    #define TRACE_INFO              3
    #define TRACE_MSG_PROTOCOL      4
    #define TRACE_DEBUG             5
    #define TRACE_DEBUG_APPEND_MODE 6
*/

#endif //RS_LOGGER_H