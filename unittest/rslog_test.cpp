
// Include first: winsock2.h must precede windows.h on Windows.
#include "fake_redshift_endpoint.hpp"

#include "common.h"
#include "rsutil.h"
#include <sql.h>
#include <sqlext.h>
#include "rstrace.h"
#include <rslog.h>
#include <rsversion.h>
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <regex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <process.h>  // _getpid, which rslog.h maps getpid onto
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>  // getpid
#endif
#ifdef __linux__
#include <sys/syscall.h>
#endif

int findInFile(const std::string& filename, const std::string& target) {
    int cnt = 0;
    std::ifstream file(filename);
    if (!file) {
        std::cerr << "Failed to open the file." << std::endl;
        return 1;
    }

    std::string line;
    while (std::getline(file, line)) {
        if (line.find(target.c_str()) != std::string::npos) {
            ++cnt;
        }
    }

    file.close();
    return cnt;
}

// Remove a single directory, portably.
static void rmdirPortable(const std::string& d) {
#ifdef _WIN32
    _rmdir(d.c_str());
#else
    rmdir(d.c_str());
#endif
}

// Remove the log file, then rmdir `dir` and its parents bottom-up.
static void removeDirChain(const std::string& dir) {
    std::string d = dir;
    while (!d.empty()) {
        rmdirPortable(d);
        const size_t slash = d.find_last_of("/\\");
        if (slash == std::string::npos) {
            break;
        }
        d = d.substr(0, slash);
    }
}

// RAII: a unique per-process LogPath tree (`shape` under the root), cleaned on
// entry and scope exit.
struct ScopedLogDir {
    std::string dir;
    std::string file;
    explicit ScopedLogDir(const std::string& tag, const std::string& shape = "logs") {
        const std::string root =
            "rslog_logpath_" + tag + "_" + std::to_string(getpid());
        dir = shape.empty() ? root : root + "/" + shape;
        file = dir + "/redshift_odbc.log";
        clean();
    }
    ~ScopedLogDir() { clean(); }
    void clean() {
        std::remove(file.c_str());
        removeDirChain(dir);
    }
};

// RAII: a regular file where a dir is expected, so mkdir fails ENOTDIR even
// as root; `logFile` is an uncreatable path under it.
struct ScopedBlockerFile {
    std::string path;
    std::string logFile;
    explicit ScopedBlockerFile(const std::string& tag) {
        path = "rslog_logpath_" + tag + "_" + std::to_string(getpid());
        logFile = path + "/logs/redshift_odbc.log";
        std::remove(path.c_str());
        std::ofstream(path) << "x";  // a regular file, not a directory
    }
    ~ScopedBlockerFile() { std::remove(path.c_str()); }
};

// RAII: a DSN the driver reads, in the registry on Windows and in a temp
// odbc.ini (ODBCINI) elsewhere; removed on scope exit.
struct ScopedTestDsn {
    std::string name;
    bool written{false};
#ifndef _WIN32
    std::string ini;
    std::string savedOdbcIni;
    bool hadOdbcIni{false};
#endif
    ScopedTestDsn(std::string const &dsn,
                  std::vector<std::pair<std::string, std::string>> const &keys)
        : name(dsn) {
#ifdef _WIN32
        SQLWritePrivateProfileString(name.c_str(), nullptr, nullptr, ODBC_INI);
        written = true;
        for (auto const &kv : keys) {
            written = SQLWritePrivateProfileString(name.c_str(), kv.first.c_str(),
                                                   kv.second.c_str(), ODBC_INI) &&
                      written;
        }
#else
        char const *const existing{getenv(ODBCINI_ENV_VAR)};
        hadOdbcIni = existing != nullptr;
        if (hadOdbcIni) {
            savedOdbcIni = existing;
        }
        ini = "rslog_dsn_" + name + "_" + std::to_string(getpid()) + ".ini";
        std::ofstream out(ini);
        out << "[" << name << "]\n";
        for (auto const &kv : keys) {
            out << kv.first << "=" << kv.second << "\n";
        }
        out.close();
        written = !out.fail();
        setenv(ODBCINI_ENV_VAR, ini.c_str(), 1);
#endif
    }
    ~ScopedTestDsn() {
#ifdef _WIN32
        SQLWritePrivateProfileString(name.c_str(), nullptr, nullptr, ODBC_INI);
#else
        std::remove(ini.c_str());
        if (hadOdbcIni) {
            setenv(ODBCINI_ENV_VAR, savedOdbcIni.c_str(), 1);
        } else {
            unsetenv(ODBCINI_ENV_VAR);
        }
#endif
    }
};

// Initialize logging to `traceFile` at TRACE, emit one marker line, shut down.
// Returns whether the marker landed in `traceFile`.
static bool writeMarkerToLog(const std::string& traceFile,
                             const std::string& marker) {
    RS_LOG_VARS rsLogVars;
    rsLogVars.iTraceLevel = 6;
    snprintf(rsLogVars.szTraceFile, sizeof(rsLogVars.szTraceFile), "%s",
             traceFile.c_str());
    rsLogVars.isInitialized = 1;
    initializeLoggingWithGlobalLogVars(&rsLogVars);
    RS_LOG_INFO("RSLOGTEST", "%s", marker.c_str());
    shutdownLogging();
    // findInFile() returns 1 when the file is absent, so check existence first.
    std::ifstream check(traceFile);
    if (!check.good()) {
        return false;
    }
    check.close();
    return findInFile(traceFile, marker) >= 1;
}

// Run `fn` with std::cerr redirected, and return what it captured.
template <typename Fn>
static std::string captureCerr(Fn&& fn) {
    std::ostringstream cap;
    std::streambuf* old = std::cerr.rdbuf(cap.rdbuf());
    fn();
    std::cerr.rdbuf(old);
    return cap.str();
}

#ifdef __linux__
// Threads currently in this process, or -1 if unavailable.
static int threadCount() {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("Threads:", 0) == 0) {
            return std::atoi(line.c_str() + 8);
        }
    }
    return -1;
}
#endif

// Malformed paths the driver must never write to: the filename joined to
// "/tmp" with no separator (a drive-root path on Windows).
static bool tempFallbackArtifactExists() {
    return std::ifstream("/tmpredshift_odbc.log").good() ||
           std::ifstream("tmpredshift_odbc.log").good();
}

TEST(RSLOG_TEST_SUITE, ascii_37) {
    const std::string filename = "rslog_test.log";
    std::remove(filename.c_str());
    RS_LOG_VARS rsLogVars;
    rsLogVars.iTraceLevel = 6;
    sprintf(rsLogVars.szTraceFile, filename.c_str());
    rsLogVars.isInitialized = 1;
    initializeLoggingWithGlobalLogVars(&rsLogVars);
    std::string str="%";
    RS_LOG_DEBUG("CAT", "%s", "123");
    RS_LOG_DEBUG("CAT", "%s", "%");
    RS_LOG_DEBUG("CAT", "%s", str.c_str());
    shutdownLogging();
    ASSERT_EQ(2, findInFile(filename, "%"));
}

// Test for processLogLine function by examining the log file output
TEST(RSLOG_TEST_SUITE, ProcessLogLine) {
    // Setup - create a unique log file for this test
    const std::string filename = "rslog_processline_test_" + std::to_string(getpid()) + ".log";
    std::remove(filename.c_str());
    
    // Initialize logging with our test file
    RS_LOG_VARS rsLogVars;
    rsLogVars.iTraceLevel = 6; // Set to TRACE level to capture all logs
    sprintf(rsLogVars.szTraceFile, "%s", filename.c_str());
    rsLogVars.isInitialized = 1;
    initializeLoggingWithGlobalLogVars(&rsLogVars);
    
    // Create a unique test message that we can search for
    const std::string uniqueTestMessage = "UNIQUE_TEST_MESSAGE_FOR_PROCESSLOGLINE_TEST";
    
    // Use the RS_LOG_DEBUG macro which will call processLogLine internally
    // (PID is only included in DEBUG level and above)
    RS_LOG_DEBUG("TEST_TAG", "%s", uniqueTestMessage.c_str());
    
    // Shutdown logging to ensure the file is flushed and closed
    shutdownLogging();
    
    // Now read the log file and verify the output
    std::ifstream logFile(filename);
    ASSERT_TRUE(logFile.is_open()) << "Failed to open log file: " << filename;
    
    std::string logContent;
    std::string line;
    while (std::getline(logFile, line)) {
        logContent += line + "\\n";
    }
    logFile.close();
    
    // Verify the log contains our unique message
    ASSERT_NE(logContent.find(uniqueTestMessage), std::string::npos) 
        << "Log file does not contain our test message";
    
    // Verify the log contains the tag
    ASSERT_NE(logContent.find("TEST_TAG"), std::string::npos) 
        << "Log file does not contain the tag";
    
    // Verify the log contains the filename (rslog_test.cpp)
    ASSERT_NE(logContent.find("rslog_test.cpp"), std::string::npos) 
        << "Log file does not contain the filename";
    
    // Verify the log contains PID information with correct PID
    const int actualPid = getpid();
    std::string pidStr = "[pid:" + std::to_string(actualPid) + "]";
    ASSERT_NE(logContent.find(pidStr), std::string::npos) 
        << "Log file does not contain the correct PID: " << pidStr;
    
    // Use regex to verify the format of the log line
    // Expected format: [LEVEL] timestamp [TEST_TAG:rslog_test.cpp:line] [threadid] [pid:123] message
    std::regex formatRegex("\\[DEBUG\\].*\\[TEST_TAG:rslog_test\\.cpp:\\d+\\] \\[(0x)?[0-9a-f]+\\] \\[pid:\\d+\\]");
    ASSERT_TRUE(std::regex_search(logContent, formatRegex)) 
        << "Log format does not match expected pattern. Actual content: " << logContent;

    // Clean up the test log file
    std::remove(filename.c_str());
}

// a missing multi-level LogPath dir is created and the log written there.
TEST(RSLOG_TEST_SUITE, missing_parent_dir_is_created_and_log_written) {
    ScopedLogDir log("missing", "nested/logs");
    ASSERT_TRUE(writeMarkerToLog(log.file, "MARKER_DIR_CREATION_MARKER"))
        << log.file;
}

#ifdef _WIN32
// A LogPath may use either separator on Windows; these cover backslash
// and mixed, the shapes above are all forward-slash.
TEST(RSLOG_TEST_SUITE, windows_separator_forms_are_created) {
    const std::string root =
        "rslog_logpath_winsep_" + std::to_string(getpid());
    const std::string shapes[] = {"a\\b\\logs", "c/d\\logs", "e\\f/logs"};
    for (const std::string &shape : shapes) {
        const std::string dir = root + "\\" + shape;
        const std::string file = dir + "\\redshift_odbc.log";
        std::remove(file.c_str());
        removeDirChain(dir);

        EXPECT_TRUE(writeMarkerToLog(file, "MARKER_WINSEP"))
            << "no log written for separator shape '" << shape << "': " << file;

        std::remove(file.c_str());
        removeDirChain(dir);
    }
}
#endif

#ifndef _WIN32
// the driver sets no mode of its own, so created dirs follow the umask.
// Windows has no POSIX mode bits, so this is POSIX-only.
TEST(RSLOG_TEST_SUITE, created_dir_mode_honors_umask) {
    // A restrictive umask: a hard-coded mode would show 0755, not 0700.
    const mode_t saved = umask(077);
    struct Restore {
        mode_t m;
        ~Restore() { umask(m); }
    } restore{saved};

    ScopedLogDir log("mode", "nested/logs");
    ASSERT_TRUE(writeMarkerToLog(log.file, "MARKER_MODE")) << log.file;

    // Every level, not just the leaf.
    const std::string dir = log.file.substr(0, log.file.find_last_of('/'));
    int checked = 0;
    for (std::string d = dir;;) {
        struct stat st {};
        ASSERT_EQ(0, stat(d.c_str(), &st)) << d;
        EXPECT_EQ(0700u, st.st_mode & 07777u)
            << "created log dir level is wider than umask allows; got "
            << std::oct << (st.st_mode & 07777u) << " for " << d;
        ++checked;
        const size_t slash = d.find_last_of('/');
        if (slash == std::string::npos) {
            break;
        }
        d = d.substr(0, slash);
    }
    EXPECT_EQ(3, checked) << "expected root/nested/logs to all be checked";
}
#endif

// an uncreatable LogPath disables logging with no log and no /tmp fallback.
TEST(RSLOG_TEST_SUITE, uncreatable_path_disables_logging_and_no_fallback) {
    ScopedBlockerFile blocker("blocker");
    std::remove("/tmpredshift_odbc.log");
    std::remove("tmpredshift_odbc.log");

    EXPECT_FALSE(writeMarkerToLog(blocker.logFile, "MARKER_SHOULD_NOT_LAND"))
        << "a log line landed under an uncreatable path";
    EXPECT_FALSE(std::ifstream(blocker.logFile).good())
        << "log created under an uncreatable path: " << blocker.logFile;
    EXPECT_FALSE(tempFallbackArtifactExists())
        << "the removed /tmp fallback artifact reappeared";
}

// the failure path is loud (a stderr diagnostic), not a silent redirect.
TEST(RSLOG_TEST_SUITE, uncreatable_path_emits_stderr_diagnostic) {
    ScopedBlockerFile blocker("diag");

    const std::string err =
        captureCerr([&] { writeMarkerToLog(blocker.logFile, "MARKER_DIAG"); });

#ifndef _WIN32
    // POSIX-only: std::cerr capture cannot cross the driver's CRT on Windows.
    EXPECT_NE(err.find("Failed to open log file"), std::string::npos) << err;
    EXPECT_NE(err.find("Logging is disabled"), std::string::npos) << err;
#else
    (void)err;
#endif
}

// an existing LogPath dir is reused and appended to, not truncated.
TEST(RSLOG_TEST_SUITE, existing_dir_is_reused_and_appended) {
    ScopedLogDir log("exist", "nested/logs");

    ASSERT_TRUE(writeMarkerToLog(log.file, "MARKER_APPEND"))
        << "no log written on the first init: " << log.file;
    ASSERT_TRUE(writeMarkerToLog(log.file, "MARKER_APPEND"))
        << "no log written on the second init: " << log.file;
    EXPECT_GE(findInFile(log.file, "MARKER_APPEND"), 2)
        << "log was truncated instead of appended: " << log.file;
}

// the recursive create handles LogPath shapes from two levels deep to six.
class LogPathShapeTest : public ::testing::TestWithParam<std::string> {};

TEST_P(LogPathShapeTest, dir_is_created_and_written) {
    ScopedLogDir log("shape", GetParam());
    EXPECT_TRUE(writeMarkerToLog(log.file, "MARKER_SHAPE")) << log.file;
}

INSTANTIATE_TEST_SUITE_P(
    LogPathShapes, LogPathShapeTest,
    ::testing::Values(std::string("single"),            // 2 levels under the temp root
                      std::string("nested/logs"),       // 3 levels
                      std::string("deep/a/b/c/logs"),   // 6 levels
                      std::string("trail/logs/")));     // trailing separator

// a pre-existing dir (not driver-created) is used as-is, perms untouched.
TEST(RSLOG_TEST_SUITE, existing_dir_not_created_by_driver_is_used) {
    ScopedLogDir log("preexist", "");  // dir == root

#ifdef _WIN32
    ASSERT_EQ(0, _mkdir(log.dir.c_str()))  // dir the driver must reuse
        << "test setup could not create " << log.dir;
#else
    ASSERT_EQ(0, mkdir(log.dir.c_str(), 0750))  // dir the driver must reuse
        << "test setup could not create " << log.dir;
    // Not a umask-derived mode, so a change by the driver is detectable.
    ASSERT_EQ(0, chmod(log.dir.c_str(), 0750))  // pin perms regardless of umask
        << "test setup could not set 0750 on " << log.dir;
#endif

    EXPECT_TRUE(writeMarkerToLog(log.file, "MARKER_PREEXIST"))
        << "no log written into the pre-existing dir: " << log.file;

#ifndef _WIN32
    struct stat st{};
    ASSERT_EQ(0, stat(log.dir.c_str(), &st))
        << "pre-existing log dir disappeared: " << log.dir;
    EXPECT_EQ(0750u, (st.st_mode & 0777u))
        << "driver changed the mode of a directory it did not create";
#endif
}

// with logging OFF, no log dir or file is created.
TEST(RSLOG_TEST_SUITE, logging_off_creates_nothing) {
    ScopedLogDir log("off", "nested/logs");

    RS_LOG_VARS v;
    v.iTraceLevel = LOG_LEVEL_OFF;
    snprintf(v.szTraceFile, sizeof(v.szTraceFile), "%s", log.file.c_str());
    v.isInitialized = 1;
    initializeLoggingWithGlobalLogVars(&v);
    shutdownLogging();

    EXPECT_FALSE(std::ifstream(log.file).good())
        << "log file created even though logging is OFF";
#ifndef _WIN32
    struct stat st{};
    EXPECT_NE(0, stat(log.dir.c_str(), &st))
        << "log dir created even though logging is OFF";
#endif
}

#ifdef __linux__
// Logging OFF starts no writer thread however often it is re-initialized.
TEST(RSLOG_TEST_SUITE, logging_off_starts_no_writer_thread) {
    ScopedLogDir log("offthread", "logs");
    shutdownLogging();  // known state: no logger, no writer thread

    RS_LOG_VARS v;
    v.iTraceLevel = LOG_LEVEL_OFF;
    snprintf(v.szTraceFile, sizeof(v.szTraceFile), "%s", log.file.c_str());
    v.isInitialized = 1;

    const int before = threadCount();
    ASSERT_GT(before, 0) << "could not read the thread count";
    for (int i = 0; i < 5; ++i) {
        initializeLoggingWithGlobalLogVars(&v);
    }
    const int offThreads = threadCount();

    v.iTraceLevel = 6;
    initializeLoggingWithGlobalLogVars(&v);
    const int onThreads = threadCount();
    shutdownLogging();

    EXPECT_EQ(before, offThreads)
        << "logging OFF changed the thread count (" << before << " -> "
        << offThreads << ")";
    EXPECT_GT(onThreads, offThreads)
        << "enabled logging did not start its writer thread";
}
#endif

// Logging on with no path disables logging with a diagnostic.
TEST(RSLOG_TEST_SUITE, enabled_with_empty_path_disables_logging_with_diagnostic) {
    shutdownLogging();  // no incumbent logger: an existing one is kept by design

    RS_LOG_VARS v;
    v.iTraceLevel = 6;
    v.szTraceFile[0] = '\0';
    v.isInitialized = 1;
    const std::string err =
        captureCerr([&v] { initializeLoggingWithGlobalLogVars(&v); });
    const int level = getRsLoglevel();
    shutdownLogging();

    EXPECT_EQ((int)LOG_LEVEL_OFF, level)
        << "logging stayed enabled with no LogPath configured";
#ifndef _WIN32
    // The driver DLL has its own iostreams, so std::cerr is not capturable.
    EXPECT_NE(err.find("no LogPath is configured"), std::string::npos) << err;
#else
    (void)err;
#endif
}

// Threads logging during a re-init must not crash or break logging.
TEST(RSLOG_TEST_SUITE, concurrent_reinit_and_log_is_stable) {
    ScopedLogDir log("concur", "");

    std::atomic<bool> stop{false};
    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&stop] {
            while (!stop.load(std::memory_order_relaxed)) {
                RS_LOG_INFO("CONCUR", "%s", "info line");
                RS_LOG_ERROR("CONCUR", "%d", 7);
            }
        });
    }

    for (int i = 0; i < 200; ++i) {
        RS_LOG_VARS v;
        v.iTraceLevel = (i % 2) ? 6 : 1;  // vary the level writers race against
        snprintf(v.szTraceFile, sizeof(v.szTraceFile), "%s", log.file.c_str());
        v.isInitialized = 1;
        initializeLoggingWithGlobalLogVars(&v);
    }

    stop.store(true, std::memory_order_relaxed);
    for (auto& th : writers) {
        th.join();
    }
    shutdownLogging();

    // Surviving the churn is not enough: logging must still deliver lines.
    EXPECT_TRUE(writeMarkerToLog(log.file, "MARKER_AFTER_CONCURRENT_REINIT"))
        << "logging stopped working after concurrent re-init: " << log.file;
}

#ifdef _WIN32
// On Windows the driver's DllMain runs on DLL_THREAD_ATTACH and
// DLL_THREAD_DETACH while the OS loader lock is held. Those callbacks must
// not log: the logging path can take a lock or wait on the writer thread,
// and doing either under the loader lock can deadlock the process. Starting
// and joining a thread drives both notifications through DllMain; afterward
// logging must still work, and no thread-notification line may appear.
TEST(RSLOG_TEST_SUITE, dllmain_thread_callbacks_emit_no_log) {
    ScopedLogDir log("dllthread", "logs");

    RS_LOG_VARS v;
    v.iTraceLevel = 6;  // TRACE: the most permissive level, logs everything
    snprintf(v.szTraceFile, sizeof(v.szTraceFile), "%s", log.file.c_str());
    v.isInitialized = 1;
    initializeLoggingWithGlobalLogVars(&v);

    RS_LOG_INFO("RSLOGTEST", "%s", "MARKER_DLLMAIN_THREAD");

    // Spawn drives DLL_THREAD_ATTACH, exit drives DLL_THREAD_DETACH.
    std::thread t([] {});
    t.join();

    shutdownLogging();

    ASSERT_TRUE(std::ifstream(log.file).good())
        << "logging produced no log file: " << log.file;
    EXPECT_GE(findInFile(log.file, "MARKER_DLLMAIN_THREAD"), 1)
        << "logging stopped working around thread attach/detach: " << log.file;
    EXPECT_EQ(0, findInFile(log.file, "DLL_THREAD_ATTACH"))
        << "DllMain logged on thread attach under the loader lock: " << log.file;
    EXPECT_EQ(0, findInFile(log.file, "DLL_THREAD_DETACH"))
        << "DllMain logged on thread detach under the loader lock: " << log.file;
}
#endif

TEST(TraceLogging, trace_connect_logs_without_secondary_file) {
    rsfake::FakeEndpoint endpoint("matching");
    ASSERT_TRUE(endpoint.started())
        << "the fake endpoint did not start: " << endpoint.startupOutput();

    rsfake::Attempt attempt =
        rsfake::connectTo(rsfake::DIRECT_DRIVER_CLAUSE, "localhost", endpoint,
                          ";SSLMode=verify-full");

    ASSERT_TRUE(SQL_SUCCEEDED(attempt.rc)) << attempt.diagnostics;
    EXPECT_TRUE(rsfake::hasConnectReturn(attempt.logText));
    EXPECT_FALSE(attempt.secondaryLogCreated);
    EXPECT_TRUE(attempt.logCleanupSucceeded);
}

// Regression tests for the format-string fix in the trace logging
// subsystem. Confirms that when user-controlled data is passed as a
// %s argument (not as the fmt), format specifiers like %n, %s, %p,
// %x embedded in the data are written to the log as literal bytes
// and are not interpreted by vsnprintf.

static void setup_log(const std::string& filename) {
    std::remove(filename.c_str());
    RS_LOG_VARS rsLogVars;
    rsLogVars.iTraceLevel = 6;
    sprintf(rsLogVars.szTraceFile, "%s", filename.c_str());
    rsLogVars.isInitialized = 1;
    initializeLoggingWithGlobalLogVars(&rsLogVars);
}

TEST(RSLOG_FORMAT_STRING_SUITE, debug_pct_n_payload_written_literally) {
    const std::string filename = "rslog_fmt_n_" + std::to_string(getpid()) + ".log";
    setup_log(filename);
    const char* payload = "malicious_%n%n%n%n_end";
    RS_LOG_DEBUG("FMTTEST", "%s", payload);
    shutdownLogging();
    ASSERT_GE(findInFile(filename, "malicious_%n%n%n%n_end"), 1);
    std::remove(filename.c_str());
}

TEST(RSLOG_FORMAT_STRING_SUITE, error_pct_s_payload_written_literally) {
    const std::string filename = "rslog_fmt_s_" + std::to_string(getpid()) + ".log";
    setup_log(filename);
    const char* payload = "boom_%s%s%s%s_end";
    RS_LOG_ERROR("FMTTEST", "%s", payload);
    shutdownLogging();
    ASSERT_GE(findInFile(filename, "boom_%s%s%s%s_end"), 1);
    std::remove(filename.c_str());
}

TEST(RSLOG_FORMAT_STRING_SUITE, info_pct_p_payload_written_literally) {
    const std::string filename = "rslog_fmt_p_" + std::to_string(getpid()) + ".log";
    setup_log(filename);
    const char* payload = "leak_%p.%p.%p.%p_end";
    RS_LOG_INFO("FMTTEST", "%s", payload);
    shutdownLogging();
    ASSERT_GE(findInFile(filename, "leak_%p.%p.%p.%p_end"), 1);
    std::remove(filename.c_str());
}

TEST(RSLOG_FORMAT_STRING_SUITE, warn_pct_x_payload_written_literally) {
    const std::string filename = "rslog_fmt_x_" + std::to_string(getpid()) + ".log";
    setup_log(filename);
    const char* payload = "leak_%08x.%08x.%08x_end";
    RS_LOG_WARN("FMTTEST", "%s", payload);
    shutdownLogging();
    ASSERT_GE(findInFile(filename, "leak_%08x.%08x.%08x_end"), 1);
    std::remove(filename.c_str());
}

TEST(RSLOG_FORMAT_STRING_SUITE, user_controlled_string_via_c_str) {
    // Verify that when a runtime std::string containing format
    // specifiers is passed as a %s data argument (rather than as the
    // fmt), the specifiers reach the log file as literal bytes.
    // This mirrors the server-error-echo path, where an error
    // message from the server may contain % characters and is then
    // logged by the driver.
    const std::string filename = "rslog_fmt_cstr_" + std::to_string(getpid()) + ".log";
    setup_log(filename);
    std::string msg = "server error: relation \"%n%n\" does not exist";
    RS_LOG_ERROR("FMTTEST", "%s", msg.c_str());
    shutdownLogging();
    ASSERT_GE(findInFile(filename, "server error: relation \"%n%n\" does not exist"), 1);
    std::remove(filename.c_str());
}

// Tests for initTraceFromConnectionString and endLogChange that build real
// loggers. Each test starts with logging off and no connect in progress.
class LogChangeTransaction : public testing::Test {
  protected:
    void SetUp() override {
        m_saved = *getGlobalLogVars();
        getGlobalLogVars()->iTraceLevel = LOG_LEVEL_OFF;
        getGlobalLogVars()->szTraceFile[0] = '\0';
        initializeLoggingWithGlobalLogVars(getGlobalLogVars());
        captureLogBaseline();
    }

    // The test's directories are fixture members, so they are removed after
    // TearDown, once their log files are closed.
    void TearDown() override { RestoreSaved(); }

    // Restores the settings and logger from before the test.
    void RestoreSaved() {
        *getGlobalLogVars() = m_saved;
        captureLogBaseline();
        initializeLoggingWithGlobalLogVars(getGlobalLogVars());
    }

    // Makes a log directory that is removed after TearDown.
    ScopedLogDir const &LogDir(std::string const &tag) {
        m_dirs.push_back(std::make_unique<ScopedLogDir>(tag));
        return *m_dirs.back();
    }

    // Makes the LogPath for tag unusable with a ScopedBlockerFile, and returns
    // it.
    std::string BlockedDir(std::string const &tag) {
        m_blockers.push_back(std::make_unique<ScopedBlockerFile>(tag));
        return m_blockers.back()->path + "/logs";
    }

    // Applies the settings of a connect that asks for TRACE logging in dir.
    static RS_LOG_CHANGE ApplyTrace(std::string const &dir) {
        RS_CONNECT_PROPS_INFO props;
        props.iLogLevel = LOG_LEVEL_TRACE;
        snprintf(props.szLogPath, sizeof(props.szLogPath), "%s", dir.c_str());
        return initTraceFromConnectionString(&props);
    }

    // Applies the settings of a connect that asks for logging off.
    static RS_LOG_CHANGE ApplyOff() {
        RS_CONNECT_PROPS_INFO props;
        props.iLogLevel = LOG_LEVEL_OFF;
        return initTraceFromConnectionString(&props);
    }

    static bool LoggingIn(std::string const &dir) {
        return getGlobalLogVars()->iTraceLevel == LOG_LEVEL_TRACE &&
               std::string(getGlobalLogVars()->szTraceFile).find(dir) !=
                   std::string::npos;
    }

    static bool LoggingOff() {
        return getGlobalLogVars()->iTraceLevel == LOG_LEVEL_OFF;
    }

    static std::string Current() {
        return std::to_string(getGlobalLogVars()->iTraceLevel) + " " +
               getGlobalLogVars()->szTraceFile;
    }

    RS_LOG_VARS m_saved{};
    std::vector<std::unique_ptr<ScopedLogDir>> m_dirs;
    std::vector<std::unique_ptr<ScopedBlockerFile>> m_blockers;
};

// A logger that cannot be built keeps the current settings, and the connect
// that asked for it changes nothing when it ends.
TEST_F(LogChangeTransaction, failed_logger_build_keeps_the_current_settings) {
    ScopedLogDir const &a{LogDir("txn_build_a")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    endLogChange(&toA, 1);

    RS_LOG_CHANGE const blocked{ApplyTrace(BlockedDir("txn_build_b"))};
    EXPECT_EQ(blocked.id, 0u) << "a connect whose logger was not built got a change";
    EXPECT_TRUE(LoggingIn(a.dir))
        << "settings changed although the logger could not be built: "
        << Current();
    endLogChange(&blocked, 1);
    EXPECT_TRUE(LoggingIn(a.dir)) << Current();
}

// A failed connect goes back to the settings in use when the previous connect
// succeeded, and logging goes back to that file.
TEST_F(LogChangeTransaction, failed_connect_goes_back_to_the_previous_settings) {
    ScopedLogDir const &a{LogDir("txn_undo_a")};
    ScopedLogDir const &b{LogDir("txn_undo_b")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    endLogChange(&toA, 1);
    RS_LOG_CHANGE const toB{ApplyTrace(b.dir)};
    ASSERT_TRUE(LoggingIn(b.dir)) << Current();

    endLogChange(&toB, 0);
    EXPECT_TRUE(LoggingIn(a.dir)) << Current();
    RS_LOG_INFO("RSLOGTEST", "%s", "MARKER_AFTER_FAILED_CONNECT");
    // Close the logger so the marker is written before the file is read.
    RestoreSaved();
    // findInFile() returns 1 when the file is absent, so check it exists.
    ASSERT_TRUE(std::ifstream(a.file).good()) << a.file;
    EXPECT_EQ(findInFile(a.file, "MARKER_AFTER_FAILED_CONNECT"), 1)
        << "logging did not go back to the previous file";
}

// An older connect that fails while a newer one is still connecting cannot
// undo the newer connect's settings, whether the newer one changed them or
// found them already in use. The newer connect then keeps them when it
// succeeds.
TEST_F(LogChangeTransaction, older_failure_does_not_undo_a_newer_connect) {
    ScopedLogDir const &a{LogDir("txn_older_a")};
    ScopedLogDir const &b{LogDir("txn_older_b")};
    for (bool const sameSettings : {false, true}) {
        SCOPED_TRACE(sameSettings ? "same settings" : "different settings");
        std::string const &newer{sameSettings ? a.dir : b.dir};
        RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
        RS_LOG_CHANGE const toB{ApplyTrace(newer)};

        endLogChange(&toA, 0);
        EXPECT_TRUE(LoggingIn(newer))
            << "an older connect's failure undid a newer connect's logging: "
            << Current();
        endLogChange(&toB, 1);
        EXPECT_TRUE(LoggingIn(newer)) << Current();
    }
}

// A applies X and B, which started later, applies Y. A succeeds while B is
// still connecting, so Y stays in use; then B fails and logging goes back to
// A's X, not to the settings from before both.
TEST_F(LogChangeTransaction, newer_failure_goes_back_to_an_older_success) {
    ScopedLogDir const &a{LogDir("txn_oldok_a")};
    ScopedLogDir const &b{LogDir("txn_oldok_b")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    RS_LOG_CHANGE const toB{ApplyTrace(b.dir)};

    endLogChange(&toA, 1);
    EXPECT_TRUE(LoggingIn(b.dir))
        << "an older success replaced a newer connect's logging: " << Current();
    endLogChange(&toB, 0);
    EXPECT_TRUE(LoggingIn(a.dir))
        << "the failed connect did not go back to the older success's settings: "
        << Current();
}

// The same with identical settings, as when a connection pool opens several
// connections with the same DSN: A succeeds, B fails, and A keeps its logging.
TEST_F(LogChangeTransaction, newer_failure_keeps_an_older_success_with_the_same_settings) {
    ScopedLogDir const &a{LogDir("txn_oldsame_a")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    RS_LOG_CHANGE const toB{ApplyTrace(a.dir)};

    endLogChange(&toA, 1);
    endLogChange(&toB, 0);
    EXPECT_TRUE(LoggingIn(a.dir))
        << "a failed connect turned off the logging of a succeeded one: "
        << Current();
}

// B fails first and logging goes back to the settings from before both; then
// A succeeds, and since no newer connect is pending, A's settings are active.
TEST_F(LogChangeTransaction, older_success_after_a_newer_failure_is_active) {
    ScopedLogDir const &a{LogDir("txn_latesucc_a")};
    ScopedLogDir const &b{LogDir("txn_latesucc_b")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    RS_LOG_CHANGE const toB{ApplyTrace(b.dir)};

    endLogChange(&toB, 0);
    ASSERT_TRUE(LoggingOff()) << Current();
    endLogChange(&toA, 1);
    EXPECT_TRUE(LoggingIn(a.dir))
        << "the succeeded connect's logging was not restored: " << Current();
}

// An older connect that succeeds after a newer one has succeeded does not
// replace the newer settings, and a later failed connect goes back to them.
TEST_F(LogChangeTransaction, older_success_does_not_replace_a_newer_success) {
    ScopedLogDir const &a{LogDir("txn_order_a")};
    ScopedLogDir const &b{LogDir("txn_order_b")};
    ScopedLogDir const &c{LogDir("txn_order_c")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    RS_LOG_CHANGE const toB{ApplyTrace(b.dir)};
    endLogChange(&toB, 1);
    endLogChange(&toA, 1);
    EXPECT_TRUE(LoggingIn(b.dir)) << Current();

    RS_LOG_CHANGE const toC{ApplyTrace(c.dir)};
    endLogChange(&toC, 0);
    EXPECT_TRUE(LoggingIn(b.dir))
        << "a failed connect went back to an older connect's settings: "
        << Current();
}

// With logging off, A turns TRACE on and B turns it off. When both fail, in
// either order, logging is off: neither failed connect's settings are kept.
TEST_F(LogChangeTransaction, two_failed_connects_go_back_to_the_previous_settings) {
    ScopedLogDir const &a{LogDir("txn_twofail_a")};
    for (bool const aFailsFirst : {true, false}) {
        SCOPED_TRACE(aFailsFirst ? "A fails first" : "B fails first");
        RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
        RS_LOG_CHANGE const toB{ApplyOff()};
        endLogChange(aFailsFirst ? &toA : &toB, 0);
        endLogChange(aFailsFirst ? &toB : &toA, 0);
        EXPECT_TRUE(LoggingOff())
            << "two failed connects left logging on: " << Current();
    }
}

// With logging off, A turns TRACE on and B asks for a LogPath whose logger
// cannot be built. A fails, then B succeeds: logging goes back to off, since B
// never applied A's settings.
TEST_F(LogChangeTransaction, failed_build_does_not_take_over_the_settings_in_use) {
    ScopedLogDir const &a{LogDir("txn_nobuild_a")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    RS_LOG_CHANGE const toB{ApplyTrace(BlockedDir("txn_nobuild_b"))};
    ASSERT_TRUE(LoggingIn(a.dir)) << Current();

    endLogChange(&toA, 0);
    endLogChange(&toB, 1);
    EXPECT_TRUE(LoggingOff())
        << "B's success kept A's settings, which B never asked for: "
        << Current();
}

// When the settings a failed connect goes back to can no longer be built,
// logging is turned off, so the failed connect's settings do not stay in use.
TEST_F(LogChangeTransaction, rollback_that_cannot_rebuild_turns_logging_off) {
    ScopedLogDir const &a{LogDir("txn_rebuild_a")};
    ScopedLogDir const &b{LogDir("txn_rebuild_b")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    endLogChange(&toA, 1);
    RS_LOG_CHANGE const toB{ApplyTrace(b.dir)};

    // Replace A's log directory with a regular file.
    m_dirs.front()->clean();
    BlockedDir("txn_rebuild_a");
    endLogChange(&toB, 0);
    EXPECT_TRUE(LoggingOff())
        << "the failed connect's logging stayed on: " << Current();
}

// A connect that moves logging to a new file logs the driver versions there,
// both when logging was off before it and when it was on in another file.
TEST_F(LogChangeTransaction, new_log_file_has_the_driver_versions) {
    ScopedLogDir const &a{LogDir("txn_versions_a")};
    ScopedLogDir const &b{LogDir("txn_versions_b")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    endLogChange(&toA, 1);
    RS_LOG_CHANGE const toB{ApplyTrace(b.dir)};
    endLogChange(&toB, 1);
    // Close the logger so the versions are written before the files are read.
    RestoreSaved();

    std::string const version{"ODBC-" + rsodbcVersion()};
    for (ScopedLogDir const *log : {&a, &b}) {
        // findInFile() returns 1 when the file is absent, so check it exists.
        ASSERT_TRUE(std::ifstream(log->file).good()) << log->file;
        EXPECT_EQ(findInFile(log->file, version), 1)
            << "the driver version is not in " << log->file;
    }
}


#ifndef _WIN32
/**
 * @brief Waits until thread tid stays blocked opening a file, as the rollback
 *        does when it opens the FIFO before a reader. Where the thread state
 *        cannot be read, waits a fixed time instead.
 * @param tid The thread, or 0 if not known.
 * @return false if the thread did not block within 10 seconds.
 */
static bool waitUntilBlockedInOpen(long tid) {
#ifdef __linux__
    std::string const path{"/proc/self/task/" + std::to_string(tid) + "/syscall"};
    auto const deadline{std::chrono::steady_clock::now() + std::chrono::seconds(10)};
    int inOpen{0};
    while (std::chrono::steady_clock::now() < deadline) {
        long nr{-1};
        std::ifstream(path) >> nr;
        // Three reads in a row, so a short open of another file does not count.
        inOpen = (nr == SYS_openat) ? inOpen + 1 : 0;
        if (inOpen == 3) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
#else
    (void)tid;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    return true;
#endif
}

// B fails while A, which started earlier, is still connecting, so B goes back
// to the settings in use before both. A succeeds while that rollback is still
// building its logger, so A's settings are the ones to keep and stay active
// when the rollback finishes. The rollback's log file is a FIFO, so building
// its logger waits until the test opens the FIFO for reading.
TEST_F(LogChangeTransaction, older_success_during_a_rollback_stays_active) {
    ScopedLogDir const &before{LogDir("txn_slow_before")};
    ScopedLogDir const &a{LogDir("txn_slow_a")};
    ScopedLogDir const &b{LogDir("txn_slow_b")};
    RS_LOG_CHANGE const toBefore{ApplyTrace(before.dir)};
    endLogChange(&toBefore, 1);
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    RS_LOG_CHANGE const toB{ApplyTrace(b.dir)};
    std::remove(before.file.c_str());
    ASSERT_EQ(mkfifo(before.file.c_str(), 0600), 0) << before.file;
    // The logger can still write to the FIFO after the test closes its reader.
    std::signal(SIGPIPE, SIG_IGN);

    std::atomic<long> tid{-1};
    std::thread failing([&tid, toB] {
#ifdef __linux__
        tid = syscall(SYS_gettid);
#else
        tid = 0;
#endif
        endLogChange(&toB, 0);
    });
    while (tid.load() < 0) {
        std::this_thread::yield();
    }
    bool const blocked{waitUntilBlockedInOpen(tid.load())};
    endLogChange(&toA, 1);
    int const reader{open(before.file.c_str(), O_RDONLY | O_NONBLOCK)};
    if (reader < 0) {
        // Nothing can let the rollback's open return, so do not wait for it.
        int const openErrno{errno};
        failing.detach();
        FAIL() << "could not open the FIFO " << before.file
               << " for reading: errno=" << openErrno;
    }
    failing.join();
    bool const aActive{LoggingIn(a.dir)};
    std::string const current{Current()};
    RestoreSaved();
    close(reader);
    EXPECT_TRUE(blocked) << "the rollback did not block opening " << before.file;
    EXPECT_TRUE(aActive)
        << "the rollback replaced the settings of a connect that succeeded: " << current;
}
#endif

// Reads a whole file; empty if it cannot be read.
static std::string readWholeFile(std::string const &path) {
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

// Applies the settings of a connect that asks for level in dir.
static RS_LOG_CHANGE ApplyLevelIn(int level, std::string const &dir) {
    RS_CONNECT_PROPS_INFO props;
    props.iLogLevel = level;
    snprintf(props.szLogPath, sizeof(props.szLogPath), "%s", dir.c_str());
    return initTraceFromConnectionString(&props);
}

#ifndef _WIN32
// A connect that sets only LogLevel builds its logger while another connect
// moves logging to a new LogPath. The first connect then applies its level
// over the new LogPath, rather than the LogPath in use when it started. Its
// log file is a FIFO, so building its logger waits until the test opens the
// FIFO for reading.
TEST_F(LogChangeTransaction, level_only_connect_keeps_a_log_path_applied_while_it_builds) {
    ScopedLogDir const &before{LogDir("txn_merge_before")};
    ScopedLogDir const &moved{LogDir("txn_merge_moved")};
    RS_LOG_CHANGE const toBefore{ApplyTrace(before.dir)};
    endLogChange(&toBefore, 1);
    std::remove(before.file.c_str());
    ASSERT_EQ(mkfifo(before.file.c_str(), 0600), 0) << before.file;
    // The logger can still write to the FIFO after the test closes its reader.
    std::signal(SIGPIPE, SIG_IGN);

    std::atomic<long> tid{-1};
    RS_LOG_CHANGE levelOnly{};
    std::thread connecting([&tid, &levelOnly] {
#ifdef __linux__
        tid = syscall(SYS_gettid);
#else
        tid = 0;
#endif
        RS_CONNECT_PROPS_INFO props;
        props.iLogLevel = LOG_LEVEL_INFO;
        levelOnly = initTraceFromConnectionString(&props);
    });
    while (tid.load() < 0) {
        std::this_thread::yield();
    }
    bool const blocked{waitUntilBlockedInOpen(tid.load())};
    RS_LOG_CHANGE const toMoved{ApplyTrace(moved.dir)};
    int const reader{open(before.file.c_str(), O_RDONLY | O_NONBLOCK)};
    if (reader < 0) {
        // Nothing can let the connect's open return, so do not wait for it.
        int const openErrno{errno};
        connecting.detach();
        FAIL() << "could not open the FIFO " << before.file
               << " for reading: errno=" << openErrno;
    }
    connecting.join();
    RS_LOG_VARS const result{*getGlobalLogVars()};
    endLogChange(&toMoved, 1);
    endLogChange(&levelOnly, 1);
    RestoreSaved();
    close(reader);

    EXPECT_TRUE(blocked) << "the connect did not block opening " << before.file;
    EXPECT_EQ(result.iTraceLevel, LOG_LEVEL_INFO)
        << "the level-only connect's LogLevel is not in use";
    EXPECT_NE(std::string(result.szTraceFile).find(moved.dir), std::string::npos)
        << "the level-only connect put back the LogPath in use when it "
           "started: "
        << result.szTraceFile;
}
#endif

// Lines logged before the first connect are written first into its log, as
// they were logged, with the location of the code that logged them.
TEST_F(LogChangeTransaction, pre_connect_lines_go_first_into_the_connects_log) {
    ScopedLogDir const &a{LogDir("txn_capture_first")};
    startPreConnectCapture(LOG_LEVEL_TRACE);
    EXPECT_EQ(getRsLoglevel(), LOG_LEVEL_TRACE) << "the capture is not on";
    RS_LOG_DEBUG("RSLOGTEST", "%s", "MARKER_BEFORE_CONNECT");
    int const markerLine{__LINE__ - 1};

    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    RS_LOG_INFO("RSLOGTEST", "%s", "MARKER_AFTER_CONNECT");
    endLogChange(&toA, 1);
    RestoreSaved();

    std::string const log{readWholeFile(a.file)};
    size_t const before{log.find("MARKER_BEFORE_CONNECT")};
    size_t const after{log.find("MARKER_AFTER_CONNECT")};
    ASSERT_NE(before, std::string::npos) << "the line from before the connect is not in " << a.file;
    ASSERT_NE(after, std::string::npos) << a.file;
    EXPECT_LT(before, after) << "the line from before the connect is not first";
    std::string const location{"[RSLOGTEST:rslog_test.cpp:" +
                               std::to_string(markerLine) + "]"};
    EXPECT_NE(log.rfind(location, before), std::string::npos)
        << "the line does not name where it was logged: " << location;
}

// A connect without log settings ends the capture: logging is off again and
// the lines are not written into a later connect's log.
TEST_F(LogChangeTransaction, pre_connect_capture_ends_at_a_connect_without_log_settings) {
    ScopedLogDir const &b{LogDir("txn_capture_dropped")};
    startPreConnectCapture(LOG_LEVEL_TRACE);
    RS_LOG_DEBUG("RSLOGTEST", "%s", "MARKER_DROPPED");

    RS_LOG_CHANGE const off{ApplyOff()};
    EXPECT_EQ(getRsLoglevel(), LOG_LEVEL_OFF) << "the capture outlived the connect";
    endLogChange(&off, 1);
    RS_LOG_CHANGE const toB{ApplyTrace(b.dir)};
    endLogChange(&toB, 1);
    RestoreSaved();

    std::string const log{readWholeFile(b.file)};
    ASSERT_FALSE(log.empty()) << b.file;
    EXPECT_EQ(log.find("MARKER_DROPPED"), std::string::npos)
        << "a later connect got the lines of an earlier one";
}

// A connect whose logger cannot be built ends the capture, so logging is off
// again, and the next connect that builds its logger gets the lines from
// before the first connect.
TEST_F(LogChangeTransaction, pre_connect_lines_survive_a_failed_logger_build) {
    ScopedLogDir const &a{LogDir("txn_capture_kept")};
    std::string const blocked{BlockedDir("txn_capture_blocked")};
    startPreConnectCapture(LOG_LEVEL_TRACE);
    RS_LOG_DEBUG("RSLOGTEST", "%s", "MARKER_KEPT_LINE");

    RS_LOG_CHANGE const failed{ApplyTrace(blocked)};
    EXPECT_EQ(failed.id, 0u) << "the logger for " << blocked << " was built";
    EXPECT_EQ(getRsLoglevel(), LOG_LEVEL_OFF) << "the capture outlived the connect";
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    endLogChange(&toA, 1);
    RestoreSaved();

    EXPECT_NE(readWholeFile(a.file).find("MARKER_KEPT_LINE"), std::string::npos)
        << "the line from before the first connect is not in " << a.file;
}

// Lines the logger in use did not write, because its file could not be
// opened, are written into the same file once a connect can open it.
TEST_F(LogChangeTransaction, pre_connect_lines_the_global_log_lost_go_into_the_same_file) {
    ScopedLogDir const &g{LogDir("txn_capture_unopened")};
    std::string const root{g.dir.substr(0, g.dir.rfind('/'))};
    { std::ofstream(root) << "x"; } // a file where the directory goes
    getGlobalLogVars()->iTraceLevel = LOG_LEVEL_ERROR;
    snprintf(getGlobalLogVars()->szTraceFile, sizeof(getGlobalLogVars()->szTraceFile),
             "%s", g.file.c_str());
    EXPECT_EQ(initializeLoggingWithGlobalLogVars(getGlobalLogVars()), 0)
        << "the global log file could be opened: " << g.file;
    captureLogBaseline();
    startPreConnectCapture(LOG_LEVEL_TRACE);
    RS_LOG_ERROR("RSLOGTEST", "%s", "MARKER_UNOPENED_ERROR");
    std::remove(root.c_str());

    RS_CONNECT_PROPS_INFO props;
    props.iLogLevel = LOG_LEVEL_TRACE;
    RS_LOG_CHANGE const toTrace{initTraceFromConnectionString(&props)};
    endLogChange(&toTrace, 1);
    RestoreSaved();

    EXPECT_NE(toTrace.id, 0u) << "the connect did not build its logger";
    EXPECT_NE(readWholeFile(g.file).find("MARKER_UNOPENED_ERROR"), std::string::npos)
        << "an ERROR line the global log never wrote is not in " << g.file;
}

// A capture keeps only the lines at or below its level, and logging runs at
// that level, not TRACE, until the first connect.
TEST_F(LogChangeTransaction, pre_connect_capture_runs_at_its_level) {
    ScopedLogDir const &a{LogDir("txn_capture_at_level")};
    startPreConnectCapture(LOG_LEVEL_INFO);
    EXPECT_EQ(getRsLoglevel(), LOG_LEVEL_INFO) << "the capture raised the log level";
    RS_LOG_INFO("RSLOGTEST", "%s", "MARKER_CAPTURED_INFO");
    RS_LOG_DEBUG("RSLOGTEST", "%s", "MARKER_NOT_CAPTURED_DEBUG");

    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    endLogChange(&toA, 1);
    RestoreSaved();

    std::string const log{readWholeFile(a.file)};
    EXPECT_NE(log.find("MARKER_CAPTURED_INFO"), std::string::npos) << a.file;
    EXPECT_EQ(log.find("MARKER_NOT_CAPTURED_DEBUG"), std::string::npos)
        << "a line above the capture's level was kept: " << a.file;
}

// Only the lines at or below the connect's level are written.
TEST_F(LogChangeTransaction, pre_connect_lines_follow_the_connects_level) {
    ScopedLogDir const &a{LogDir("txn_capture_level")};
    startPreConnectCapture(LOG_LEVEL_TRACE);
    RS_LOG_INFO("RSLOGTEST", "%s", "MARKER_INFO_LINE");
    RS_LOG_TRACE("RSLOGTEST", "%s", "MARKER_TRACE_LINE");

    RS_LOG_CHANGE const toA{ApplyLevelIn(LOG_LEVEL_DEBUG, a.dir)};
    endLogChange(&toA, 1);
    RestoreSaved();

    std::string const log{readWholeFile(a.file)};
    EXPECT_NE(log.find("MARKER_INFO_LINE"), std::string::npos) << a.file;
    EXPECT_EQ(log.find("MARKER_TRACE_LINE"), std::string::npos)
        << "a TRACE line went into a DEBUG log";
}

// The capture keeps at most 1000 lines.
TEST_F(LogChangeTransaction, pre_connect_capture_is_capped) {
    ScopedLogDir const &a{LogDir("txn_capture_cap")};
    startPreConnectCapture(LOG_LEVEL_TRACE);
    for (int i{0}; i < 1500; ++i) {
        RS_LOG_DEBUG("RSLOGTEST", "%s", "MARKER_CAPPED_LINE");
    }

    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    endLogChange(&toA, 1);
    RestoreSaved();

    std::string const log{readWholeFile(a.file)};
    size_t count{0};
    for (size_t at{log.find("MARKER_CAPPED_LINE")}; at != std::string::npos;
         at = log.find("MARKER_CAPPED_LINE", at + 1)) {
        ++count;
    }
    EXPECT_EQ(count, 1000u);
}

#ifndef _WIN32
// The highest LogLevel a DSN sets, and whether a DSN sets a LogPath; [ODBC]
// holds the global settings.
TEST(RSLOG_TEST_SUITE, highest_dsn_log_level_reads_only_dsn_sections) {
    char const *const saved{getenv(ODBCINI_ENV_VAR)};
    std::string const savedValue{saved != nullptr ? saved : ""};
    std::string const ini{"rslog_gate_" + std::to_string(getpid()) + ".ini"};
    struct Case {
        char const *body;
        int expected;
        int expectedLogPath;
    };
    Case const cases[]{
        {"[mydsn]\nHost=h\nLogLevel=6\n", 6, 0},
        {"[mydsn]\n  loglevel = 4 \n", 4, 0},
        {"[a]\nLogLevel=3\n[b]\nLogLevel=5\n[c]\nLogLevel=2\n", 5, 0},
        {"[mydsn]\nLogLevel=0\n", 0, 0},
        {"[mydsn]\nLogLevel=abc\n", 0, 0},
        {"[mydsn]\n;LogLevel=6\n", 0, 0},
        {"[ODBC]\nLogLevel=6\n[mydsn]\nHost=h\n", 0, 0},
        {"[ODBC Data Sources]\nLogLevel=6\n", 0, 0},
        {"[mydsn]\nHost=h\n", 0, 0},
        {"[mydsn]\nLogLevel=6\nLogPath=/tmp/dsn\n", 6, 1},
        {"[mydsn]\n  logpath = /tmp/dsn \n", 0, 1},
        {"[mydsn]\nLogPath=\n", 0, 0},
        {"[mydsn]\n;LogPath=/tmp/dsn\n", 0, 0},
        {"[ODBC]\nLogPath=/tmp/global\n[mydsn]\nHost=h\n", 0, 0}};
    for (Case const &c : cases) {
        {
            std::ofstream out(ini);
            out << c.body;
        }
        setenv(ODBCINI_ENV_VAR, ini.c_str(), 1);
        int anyLogPath{-1};
        EXPECT_EQ(highestDsnLogLevel(&anyLogPath), c.expected) << c.body;
        EXPECT_EQ(anyLogPath, c.expectedLogPath) << c.body;
        EXPECT_EQ(highestDsnLogLevel(nullptr), c.expected) << c.body;
    }
    setenv(ODBCINI_ENV_VAR, (std::string(ini) + ".missing").c_str(), 1);
    int anyLogPath{-1};
    EXPECT_EQ(highestDsnLogLevel(&anyLogPath), 0) << "a missing odbc.ini";
    EXPECT_EQ(anyLogPath, 0) << "a missing odbc.ini";
    std::remove(ini.c_str());
    if (saved != nullptr) {
        setenv(ODBCINI_ENV_VAR, savedValue.c_str(), 1);
    } else {
        unsetenv(ODBCINI_ENV_VAR);
    }
}
#else
// RAII: HKEY_CURRENT_USER and HKEY_LOCAL_MACHINE redirected to empty keys
// under HKEY_CURRENT_USER, so a scan sees only the DSNs the test writes.
struct ScopedRegistryRoots {
    std::string root{"Software\\rslog_test_" + std::to_string(getpid())};
    HKEY user{nullptr};
    HKEY machine{nullptr};
    bool redirected{false};
    ScopedRegistryRoots() {
        RegDeleteTreeA(HKEY_CURRENT_USER, root.c_str());
        redirected =
            RegCreateKeyExA(HKEY_CURRENT_USER, (root + "\\user").c_str(), 0, nullptr,
                            0, KEY_ALL_ACCESS, nullptr, &user, nullptr) == ERROR_SUCCESS &&
            RegCreateKeyExA(HKEY_CURRENT_USER, (root + "\\machine").c_str(), 0, nullptr,
                            0, KEY_ALL_ACCESS, nullptr, &machine, nullptr) == ERROR_SUCCESS &&
            RegOverridePredefKey(HKEY_CURRENT_USER, user) == ERROR_SUCCESS &&
            RegOverridePredefKey(HKEY_LOCAL_MACHINE, machine) == ERROR_SUCCESS;
    }
    ~ScopedRegistryRoots() {
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
        if (user != nullptr) {
            RegCloseKey(user);
        }
        if (machine != nullptr) {
            RegCloseKey(machine);
        }
        RegDeleteTreeA(HKEY_CURRENT_USER, root.c_str());
    }
    // Removes every DSN written to both roots.
    void clear() const {
        RegDeleteTreeA(user, "SOFTWARE");
        RegDeleteTreeA(machine, "SOFTWARE");
    }
};

// The highest LogLevel a DSN sets, and whether a DSN sets a LogPath, across
// user and system DSNs; the ODBC key holds the global settings.
TEST(RSLOG_TEST_SUITE, highest_dsn_log_level_reads_only_dsn_keys) {
    enum Root { User, Machine };
    struct Value {
        Root root;
        char const *key;
        char const *name;
        std::string data;
    };
    struct Case {
        char const *what;
        std::vector<Value> values;
        int expected;
        int expectedLogPath;
    };
    std::string const tooLong{"6" + std::string(MAX_NUMBER_BUF_LEN, '0')};
    Case const cases[]{
        {"user DSN", {{User, "mydsn", "LogLevel", "6"}}, 6, 0},
        {"system DSN", {{Machine, "mydsn", "LogLevel", "4"}}, 4, 0},
        {"highest of several",
         {{User, "a", "LogLevel", "3"}, {Machine, "b", "LogLevel", "5"},
          {User, "c", "LogLevel", "2"}},
         5, 0},
        {"zero", {{User, "mydsn", "LogLevel", "0"}}, 0, 0},
        {"not a number", {{User, "mydsn", "LogLevel", "abc"}}, 0, 0},
        {"too long", {{User, "mydsn", "LogLevel", tooLong}}, 0, 0},
        {"user ODBC key",
         {{User, "ODBC", "LogLevel", "6"}, {User, "mydsn", "Host", "h"}}, 0, 0},
        {"system ODBC key", {{Machine, "ODBC", "LogLevel", "6"}}, 0, 0},
        {"ODBC Data Sources key",
         {{User, "ODBC Data Sources", "LogLevel", "6"}}, 0, 0},
        {"no log keys", {{User, "mydsn", "Host", "h"}}, 0, 0},
        {"user LogPath",
         {{User, "mydsn", "LogLevel", "6"}, {User, "mydsn", "LogPath", "C:\\dsn"}},
         6, 1},
        {"system LogPath", {{Machine, "mydsn", "LogPath", "C:\\dsn"}}, 0, 1},
        {"empty LogPath", {{User, "mydsn", "LogPath", ""}}, 0, 0},
        {"ODBC key LogPath",
         {{User, "ODBC", "LogPath", "C:\\global"}, {User, "mydsn", "Host", "h"}},
         0, 0}};
    ScopedRegistryRoots const roots;
    ASSERT_TRUE(roots.redirected) << "could not redirect the registry roots";
    int anyLogPath{-1};
    EXPECT_EQ(highestDsnLogLevel(&anyLogPath), 0) << "no ODBC.INI key";
    EXPECT_EQ(anyLogPath, 0) << "no ODBC.INI key";
    for (Case const &c : cases) {
        SCOPED_TRACE(c.what);
        roots.clear();
        for (Value const &v : c.values) {
            HKEY const root{v.root == User ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE};
            std::string const key{std::string("SOFTWARE\\ODBC\\ODBC.INI\\") + v.key};
            ASSERT_EQ(RegSetKeyValueA(root, key.c_str(), v.name, REG_SZ,
                                      v.data.c_str(), (DWORD)v.data.size() + 1),
                      ERROR_SUCCESS)
                << "could not write " << key << " " << v.name;
        }
        anyLogPath = -1;
        EXPECT_EQ(highestDsnLogLevel(&anyLogPath), c.expected);
        EXPECT_EQ(anyLogPath, c.expectedLogPath);
        EXPECT_EQ(highestDsnLogLevel(nullptr), c.expected);
    }
}
#endif

#ifndef _WIN32
// An API trace names the file and line of the code that called the Trace
// function, not the trace logger.
TEST_F(LogChangeTransaction, api_trace_names_its_caller) {
    ScopedLogDir const &a{LogDir("txn_trace_caller")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    SQLHENV env{nullptr};
    TraceSQLAllocEnv(FUNC_CALL, 0, &env);
    int const callLine{__LINE__ - 1};
    endLogChange(&toA, 1);
    RestoreSaved();

    std::string const log{readWholeFile(a.file)};
    std::string const location{"[ODBCAPI:rslog_test.cpp:" +
                               std::to_string(callLine) + "]"};
    size_t const at{log.find(location)};
    ASSERT_NE(at, std::string::npos) << "no trace at " << location << " in " << a.file;
    EXPECT_NE(log.find("SQLAllocEnv(", at), std::string::npos) << a.file;
    EXPECT_EQ(log.find("[ODBCAPI:rstrace.h:"), std::string::npos)
        << "a trace still names the trace logger";
}
#endif

// The sensitive-level warning runs after the new logger and its settings are in
// use. Before, the swap warned before the settings were updated, so a warning
// that threw left the new logger active with the old settings.
TEST_F(LogChangeTransaction, sensitive_level_warning_failure_keeps_the_new_logger) {
    ScopedLogDir const &a{LogDir("txn_warn_throws")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    bool finished{true};
    EXPECT_NO_THROW(finished = warnIfSensitiveLogLevelBestEffort([]() {
        throw std::runtime_error("injected sensitive-level warning failure");
    }));
    EXPECT_FALSE(finished) << "the injected failure was not reported";
    EXPECT_EQ(getRsLoglevel(), LOG_LEVEL_TRACE) << "the new logger is not active";
    EXPECT_EQ(getGlobalLogVars()->iTraceLevel, LOG_LEVEL_TRACE)
        << "RS_LOG_VARS does not hold the new level";
    std::string const traceFile{getGlobalLogVars()->szTraceFile};
    EXPECT_EQ(traceFile.find(a.dir), 0u)
        << "RS_LOG_VARS does not hold the new file: " << traceFile;
    RS_LOG_ERROR("RSLOGTEST", "%s", "MARKER_AFTER_WARNING_FAILURE");
    endLogChange(&toA, 1);
    RestoreSaved();

    EXPECT_NE(readWholeFile(a.file).find("MARKER_AFTER_WARNING_FAILURE"),
              std::string::npos)
        << "a line logged after the failed warning is not in " << a.file;
}

// A DSN that turns logging on with a LogPath too long to use logs why the
// LogPath was ignored into the log the connect then uses.
TEST_F(LogChangeTransaction, ignored_dsn_logpath_is_reported_in_the_connects_log) {
    ScopedLogDir const &current{LogDir("txn_ignored_dsn_path")};
    SQLHENV env{SQL_NULL_HENV};
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_SUCCESS);
    ASSERT_EQ(SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)SQL_OV_ODBC3, 0),
              SQL_SUCCESS);
    // Logging is off, in a known file.
    RS_LOG_CHANGE const toCurrent{ApplyTrace(current.dir)};
    endLogChange(&toCurrent, 1);
    RS_LOG_CHANGE const toOff{ApplyOff()};
    endLogChange(&toOff, 1);
    ASSERT_TRUE(LoggingOff()) << Current();

    ScopedTestDsn const dsn{"rslog_ignored_path_dsn",
                            {{"Server", "127.0.0.1"},
                             {"Port", "1"},
                             {"Database", "dev"},
                             {"LogLevel", "6"},
                             {"LogPath", "/tmp/" + std::string(300, 'x')}}};
    ASSERT_TRUE(dsn.written) << "could not write DSN " << dsn.name;
    SQLHDBC dbc{SQL_NULL_HDBC};
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
    SQLCHAR out[1024]{};
    SQLSMALLINT outLen{0};
    SQLRETURN const browseRc{SQLBrowseConnect(
        dbc, (SQLCHAR *)"DSN=rslog_ignored_path_dsn;", SQL_NTS, out, sizeof(out), &outLen)};
    SQLDisconnect(dbc);
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);
    RestoreSaved();

    ASSERT_EQ(browseRc, SQL_NEED_DATA) << "the DSN-only browse did not need more data";
    EXPECT_NE(readWholeFile(current.file).find("Ignoring LogPath from the DSN"),
              std::string::npos)
        << "the ignored DSN LogPath is not reported in " << current.file;
}

// A browse left at SQL_NEED_DATA and freed with the driver's SQLFreeHandle,
// without SQLDisconnect, ends its log change: logging goes back to the
// confirmed settings. A driver manager refuses that free (HY010), so only an
// application linked to the driver reaches it.
TEST_F(LogChangeTransaction, freed_browse_without_disconnect_restores_the_confirmed_logger) {
    ScopedLogDir const &confirmed{LogDir("txn_browse_confirmed")};
    ScopedLogDir const &browse{LogDir("txn_browse_freed")};
    // The environment comes first, as in an application: on Linux the first
    // live environment reads the global settings again.
    SQLHENV env{SQL_NULL_HENV};
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_SUCCESS);
    ASSERT_EQ(SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)SQL_OV_ODBC3, 0),
              SQL_SUCCESS);
    RS_LOG_CHANGE const toConfirmed{ApplyTrace(confirmed.dir)};
    endLogChange(&toConfirmed, 1);
    ASSERT_TRUE(LoggingIn(confirmed.dir)) << "the confirmed settings are not in use";

    ScopedTestDsn const dsn{"rslog_browse_dsn",
                            {{"Server", "127.0.0.1"},
                             {"Port", "1"},
                             {"Database", "dev"},
                             {"LogLevel", "6"},
                             {"LogPath", browse.dir}}};
    ASSERT_TRUE(dsn.written) << "could not write DSN " << dsn.name;

    SQLHDBC dbc{SQL_NULL_HDBC};
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
    SQLCHAR out[1024]{};
    SQLSMALLINT outLen{0};
    SQLRETURN const browseRc{SQLBrowseConnect(
        dbc, (SQLCHAR *)"DSN=rslog_browse_dsn;", SQL_NTS, out, sizeof(out), &outLen)};
    bool const browseApplied{LoggingIn(browse.dir)};
    SQLRETURN const freeRc{SQLFreeHandle(SQL_HANDLE_DBC, dbc)};
    bool const backToConfirmed{LoggingIn(confirmed.dir)};
    RS_LOG_ERROR("RSLOGTEST", "%s", "MARKER_AFTER_FREED_BROWSE");
    SQLFreeHandle(SQL_HANDLE_ENV, env);
    RestoreSaved();

    ASSERT_EQ(browseRc, SQL_NEED_DATA) << "the DSN-only browse did not need more data";
    EXPECT_TRUE(browseApplied) << "the browse did not apply its DSN's log settings";
    EXPECT_EQ(freeRc, SQL_SUCCESS) << "freeing the browse connection failed";
    EXPECT_TRUE(backToConfirmed)
        << "logging did not go back to the confirmed settings: "
        << getGlobalLogVars()->szTraceFile;
    EXPECT_NE(readWholeFile(confirmed.file).find("MARKER_AFTER_FREED_BROWSE"),
              std::string::npos)
        << "a line logged after the free is not in the confirmed log " << confirmed.file;
    EXPECT_EQ(readWholeFile(browse.file).find("MARKER_AFTER_FREED_BROWSE"),
              std::string::npos)
        << "logging stayed on the freed browse's log " << browse.file;
}

// The ANSI and wide entry points take LogLevel and LogPath from the connection
// string first, then from the DSN; a connect that sets neither keeps the
// settings in use, here the global ones. Each case writes its own DSN, since
// the driver manager can cache odbc.ini.
TEST_F(LogChangeTransaction, connect_log_settings_follow_connection_string_then_dsn_then_settings_in_use) {
    ScopedLogDir const &global{LogDir("txn_order_global")};
    ScopedLogDir const &fromDsn{LogDir("txn_order_dsn")};
    ScopedLogDir const &fromConnStr{LogDir("txn_order_connstr")};
    SQLHENV env{SQL_NULL_HENV};
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_SUCCESS);
    ASSERT_EQ(SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)SQL_OV_ODBC3, 0),
              SQL_SUCCESS);
    // The global settings are in use, and each browse below goes back to them
    // when its SQLDisconnect ends it.
    RS_LOG_CHANGE const toGlobal{ApplyTrace(global.dir)};
    endLogChange(&toGlobal, 1);
    captureLogBaseline();
    ASSERT_TRUE(LoggingIn(global.dir)) << "the global settings are not in use";

    enum class Expect { Global, Dsn, ConnStr, Off };
    struct Case {
        bool dsnSetsLogging;
        std::string connStrKeys;
        Expect expect;
    };
    Case const cases[]{
        {true, "", Expect::Dsn},
        {true, "LogPath=" + fromConnStr.dir + ";", Expect::ConnStr},
        {true, "LogLevel=0;", Expect::Off},
        {false, "", Expect::Global}};
    int caseNumber{0};
    for (Case const &c : cases) {
        std::vector<std::pair<std::string, std::string>> keys{
            {"Server", "127.0.0.1"}, {"Port", "1"}, {"Database", "dev"}};
        if (c.dsnSetsLogging) {
            keys.push_back({"LogLevel", "6"});
            keys.push_back({"LogPath", fromDsn.dir});
        }
        ScopedTestDsn const dsn{"rslog_order_dsn" + std::to_string(++caseNumber), keys};
        ASSERT_TRUE(dsn.written) << "could not write DSN " << dsn.name;
        std::string const connStr{"DSN=" + dsn.name + ";" + c.connStrKeys};
        for (bool const wide : {false, true}) {
            SCOPED_TRACE(std::string(wide ? "SQLBrowseConnectW " : "SQLBrowseConnect ") +
                         connStr + (c.dsnSetsLogging ? " (DSN sets logging)" : ""));
            SQLHDBC dbc{SQL_NULL_HDBC};
            ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
            SQLRETURN rc{SQL_ERROR};
            if (wide) {
                std::vector<SQLWCHAR> in(connStr.begin(), connStr.end());
                in.push_back(0);
                SQLWCHAR out[1024]{};
                SQLSMALLINT outLen{0};
                rc = SQLBrowseConnectW(dbc, in.data(), SQL_NTS, out,
                                       sizeof(out) / sizeof(out[0]), &outLen);
            } else {
                SQLCHAR out[1024]{};
                SQLSMALLINT outLen{0};
                rc = SQLBrowseConnect(dbc, (SQLCHAR *)connStr.c_str(), SQL_NTS,
                                      out, sizeof(out), &outLen);
            }
            std::string const during{Current()};
            bool applied{false};
            switch (c.expect) {
            case Expect::Global:
                applied = LoggingIn(global.dir);
                break;
            case Expect::Dsn:
                applied = LoggingIn(fromDsn.dir);
                break;
            case Expect::ConnStr:
                applied = LoggingIn(fromConnStr.dir);
                break;
            case Expect::Off:
                applied = LoggingOff();
                break;
            }
            SQLRETURN const disconnectRc{SQLDisconnect(dbc)};
            bool const backToGlobal{LoggingIn(global.dir)};
            SQLFreeHandle(SQL_HANDLE_DBC, dbc);

            EXPECT_EQ(rc, SQL_NEED_DATA) << "the DSN-only browse did not need more data";
            EXPECT_TRUE(applied) << "logging during the browse: " << during;
            EXPECT_EQ(disconnectRc, SQL_SUCCESS) << "SQLDisconnect of the browse failed";
            EXPECT_TRUE(backToGlobal)
                << "logging did not go back to the global settings: " << Current();
        }
    }
    SQLFreeHandle(SQL_HANDLE_ENV, env);
    RestoreSaved();
}

// A connect that moves logging to TRACE still writes the sensitive-level
// warning, into its own log.
TEST_F(LogChangeTransaction, sensitive_level_warning_goes_into_the_new_log) {
    ScopedLogDir const &a{LogDir("txn_warn_written")};
    RS_LOG_CHANGE const toA{ApplyTrace(a.dir)};
    EXPECT_TRUE(warnIfSensitiveLogLevelBestEffort(nullptr));
    endLogChange(&toA, 1);
    RestoreSaved();

    std::string const log{readWholeFile(a.file)};
    size_t count{0};
    for (size_t at{log.find("Log level (6) is enabled!")}; at != std::string::npos;
         at = log.find("Log level (6) is enabled!", at + 1)) {
        ++count;
    }
    EXPECT_EQ(count, 2u) << "expected the connect's warning and the explicit one in "
                         << a.file;
}

// Global logging on at ERROR and a DSN at TRACE: the global log keeps its
// ERROR lines as they happen, and the connect's log also gets the DEBUG lines
// from before the connect.
TEST_F(LogChangeTransaction, pre_connect_capture_keeps_the_global_log) {
    ScopedLogDir const &g{LogDir("txn_tee_global")};
    ScopedLogDir const &d{LogDir("txn_tee_dsn")};
    RS_LOG_CHANGE const toG{ApplyLevelIn(LOG_LEVEL_ERROR, g.dir)};
    endLogChange(&toG, 1);
    captureLogBaseline();
    startPreConnectCapture(LOG_LEVEL_TRACE);
    RS_LOG_ERROR("RSLOGTEST", "%s", "MARKER_TEE_ERROR");
    RS_LOG_DEBUG("RSLOGTEST", "%s", "MARKER_TEE_DEBUG");

    RS_LOG_CHANGE const toD{ApplyTrace(d.dir)};
    endLogChange(&toD, 1);
    RestoreSaved();

    std::string const global{readWholeFile(g.file)};
    std::string const dsn{readWholeFile(d.file)};
    EXPECT_NE(global.find("MARKER_TEE_ERROR"), std::string::npos) << g.file;
    EXPECT_EQ(global.find("MARKER_TEE_DEBUG"), std::string::npos)
        << "a DEBUG line went into an ERROR log";
    EXPECT_NE(dsn.find("MARKER_TEE_ERROR"), std::string::npos) << d.file;
    EXPECT_NE(dsn.find("MARKER_TEE_DEBUG"), std::string::npos) << d.file;
}

// Global logging and a DSN at the same level, in different files: the global
// log keeps the lines from before the connect, and the DSN's log has them too,
// each naming where it was logged.
TEST_F(LogChangeTransaction, pre_connect_capture_at_the_same_level_fills_the_dsn_log) {
    ScopedLogDir const &g{LogDir("txn_tee_equal_global")};
    ScopedLogDir const &d{LogDir("txn_tee_equal_dsn")};
    RS_LOG_CHANGE const toG{ApplyLevelIn(LOG_LEVEL_TRACE, g.dir)};
    endLogChange(&toG, 1);
    captureLogBaseline();
    startPreConnectCapture(LOG_LEVEL_TRACE);
    RS_LOG_DEBUG("RSLOGTEST", "%s", "MARKER_EQUAL_DEBUG");
    int const logLine{__LINE__ - 1};

    RS_LOG_CHANGE const toD{ApplyTrace(d.dir)};
    endLogChange(&toD, 1);
    RestoreSaved();

    std::string const location{"[RSLOGTEST:rslog_test.cpp:" +
                               std::to_string(logLine) + "]"};
    std::string const global{readWholeFile(g.file)};
    std::string const dsn{readWholeFile(d.file)};
    EXPECT_NE(global.find("MARKER_EQUAL_DEBUG"), std::string::npos) << g.file;
    size_t const at{dsn.find(location)};
    ASSERT_NE(at, std::string::npos) << "no line at " << location << " in " << d.file;
    EXPECT_NE(dsn.find("MARKER_EQUAL_DEBUG", at), std::string::npos) << d.file;
}

// The same with the DSN logging to the global log's file: each line is in
// the file once.
TEST_F(LogChangeTransaction, pre_connect_capture_into_the_same_file_writes_each_line_once) {
    ScopedLogDir const &a{LogDir("txn_tee_same")};
    RS_LOG_CHANGE const toA{ApplyLevelIn(LOG_LEVEL_ERROR, a.dir)};
    endLogChange(&toA, 1);
    captureLogBaseline();
    startPreConnectCapture(LOG_LEVEL_TRACE);
    RS_LOG_ERROR("RSLOGTEST", "%s", "MARKER_SAME_ERROR");
    RS_LOG_DEBUG("RSLOGTEST", "%s", "MARKER_SAME_DEBUG");

    RS_LOG_CHANGE const toTrace{ApplyTrace(a.dir)};
    endLogChange(&toTrace, 1);
    RestoreSaved();

    std::string const log{readWholeFile(a.file)};
    auto const count = [&log](char const *marker) {
        size_t n{0};
        for (size_t at{log.find(marker)}; at != std::string::npos;
             at = log.find(marker, at + 1)) {
            ++n;
        }
        return n;
    };
    EXPECT_EQ(count("MARKER_SAME_ERROR"), 1u) << a.file;
    EXPECT_EQ(count("MARKER_SAME_DEBUG"), 1u) << a.file;
}

// A connect without log settings ends the capture and logging goes back to
// the global settings.
TEST_F(LogChangeTransaction, pre_connect_capture_gives_the_global_log_back) {
    ScopedLogDir const &g{LogDir("txn_tee_back")};
    RS_LOG_CHANGE const toG{ApplyLevelIn(LOG_LEVEL_ERROR, g.dir)};
    endLogChange(&toG, 1);
    captureLogBaseline();
    startPreConnectCapture(LOG_LEVEL_TRACE);
    EXPECT_EQ(getRsLoglevel(), LOG_LEVEL_TRACE);

    RS_CONNECT_PROPS_INFO props;
    RS_LOG_CHANGE const none{initTraceFromConnectionString(&props)};
    EXPECT_EQ(getRsLoglevel(), LOG_LEVEL_ERROR)
        << "logging did not go back to the global settings";
    endLogChange(&none, 1);
    RS_LOG_ERROR("RSLOGTEST", "%s", "MARKER_BACK_ERROR");
    RestoreSaved();

    EXPECT_NE(readWholeFile(g.file).find("MARKER_BACK_ERROR"), std::string::npos)
        << g.file;
}

// A connect without log settings leaves logging as it is, so a connection that
// set its own logging and is still open keeps logging there.
TEST_F(LogChangeTransaction, connect_without_log_settings_keeps_an_open_connections_logging) {
    ScopedLogDir const &first{LogDir("txn_keep_open")};
    RS_LOG_CHANGE const toFirst{ApplyTrace(first.dir)};
    endLogChange(&toFirst, 1);
    ASSERT_TRUE(LoggingIn(first.dir)) << Current();

    RS_CONNECT_PROPS_INFO props;
    RS_LOG_CHANGE const plain{initTraceFromConnectionString(&props)};
    EXPECT_TRUE(LoggingIn(first.dir))
        << "a connect without log settings changed logging: " << Current();
    endLogChange(&plain, 1);
    EXPECT_TRUE(LoggingIn(first.dir))
        << "logging changed when that connect succeeded: " << Current();
    RS_LOG_DEBUG("RSLOGTEST", "%s", "MARKER_KEEP_OPEN");
    RestoreSaved();

    EXPECT_NE(readWholeFile(first.file).find("MARKER_KEEP_OPEN"), std::string::npos)
        << "the open connection's log stopped: " << first.file;
}

// A connect without log settings that succeeds while another connect is still
// connecting does not keep that connect's settings when it then fails.
TEST_F(LogChangeTransaction, connect_without_log_settings_does_not_confirm_a_pending_connect) {
    ScopedLogDir const &pending{LogDir("txn_keyless_pending")};
    RS_LOG_CHANGE const toPending{ApplyTrace(pending.dir)};
    RS_CONNECT_PROPS_INFO props;
    RS_LOG_CHANGE const plain{initTraceFromConnectionString(&props)};
    EXPECT_EQ(plain.id, 0u) << "a connect without log settings took a change";
    endLogChange(&plain, 1);
    endLogChange(&toPending, 0);
    EXPECT_TRUE(LoggingOff())
        << "the failed connect's settings stayed in use: " << Current();
}

// A SQLBrowseConnectW that fails its argument checks drops its log settings.
TEST_F(LogChangeTransaction, browse_failing_its_argument_checks_drops_its_log_settings) {
    ScopedLogDir const &before{LogDir("txn_browse_arg_before")};
    ScopedLogDir const &browse{LogDir("txn_browse_arg")};
    ScopedLogDir const &later{LogDir("txn_browse_arg_later")};
    // The handles come first: allocating the first environment reads the
    // global log settings again.
    SQLHENV env{SQL_NULL_HENV};
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_SUCCESS);
    ASSERT_EQ(SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)SQL_OV_ODBC3, 0),
              SQL_SUCCESS);
    SQLHDBC dbc{SQL_NULL_HDBC};
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
    RS_LOG_CHANGE const toBefore{ApplyTrace(before.dir)};
    endLogChange(&toBefore, 1);
    ASSERT_TRUE(LoggingIn(before.dir)) << Current();
    std::string const connStr{"Server=127.0.0.1;Port=1;LogLevel=6;LogPath=" +
                              browse.dir + ";"};
    std::vector<SQLWCHAR> in(connStr.begin(), connStr.end());
    in.push_back(0);
    SQLWCHAR out[64]{};
    SQLSMALLINT outLen{0};
    // A negative output length fails with HY090 after the browse's settings
    // were applied.
    SQLRETURN const rc{SQLBrowseConnectW(dbc, in.data(), SQL_NTS, out, -1, &outLen)};
    bool const backBefore{LoggingIn(before.dir)};
    std::string const afterBrowse{Current()};

    // A later connect that fails goes back to the settings from before the
    // browse, not to the browse's.
    RS_LOG_CHANGE const toLater{ApplyTrace(later.dir)};
    endLogChange(&toLater, 0);
    bool const laterBackBefore{LoggingIn(before.dir)};
    std::string const afterLater{Current()};
    SQLFreeHandle(SQL_HANDLE_DBC, dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, env);

    EXPECT_EQ(rc, SQL_ERROR) << "a negative output length did not fail the browse";
    EXPECT_TRUE(backBefore) << "the failed browse's settings stayed in use: " << afterBrowse;
    EXPECT_TRUE(laterBackBefore)
        << "a failed connect went back to the failed browse's settings: " << afterLater;
}
