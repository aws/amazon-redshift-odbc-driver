#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <typeinfo>
#include <utility>
#include <vector>

#include <cerrno>
#include <cstring>
#include <string>

#include "rslog.h"

#include <aws/core/Aws.h>
#include <aws/core/platform/FileSystem.h>  // CreateDirectoryIfNotExists
#include <aws/core/utils/FileSystemUtils.h>
#include <aws/core/utils/logging/AWSLogging.h>
#include <aws/core/utils/logging/DefaultLogSystem.h>
#include <aws/core/utils/logging/FormattedLogSystem.h>
#include <aws/core/utils/logging/LogMacros.h>
#include <aws/core/utils/logging/LogSystemInterface.h>
#include <aws/core/utils/memory/stl/AWSString.h>

namespace AwsLogging = Aws::Utils::Logging;
namespace internal {
    
static std::shared_ptr<RS_LOG_VARS> gRslogSettings;
static RS_LOG_VARS *gRslogSettingsPtr = nullptr;

// Cache PID to avoid repeated getpid() calls
static const pid_t cachedPid = getpid();

void resetGlobalLogVars() {
    gRslogSettings.reset();
    gRslogSettingsPtr = nullptr;
}

RS_LOG_VARS *getGlobalLogVars() {
    if (!gRslogSettingsPtr) {
        gRslogSettings = std::make_shared<RS_LOG_VARS>();
        gRslogSettings->iTraceLevel = 0;
        gRslogSettings->szTraceFile[0] = '\0';
        gRslogSettings->isInitialized = 0;
        gRslogSettingsPtr = gRslogSettings.get();
    }
    return gRslogSettingsPtr;
}

// Creates `dir` and any missing parents, one level at a time. Both separators
// count on Windows, where a LogPath may use either.
static void CreateLogDirTree(const Aws::String &dir) {
    for (size_t end = 1; end <= dir.size(); ++end) {
        if (end != dir.size() && dir[end] != '/'
#ifdef _WIN32
            && dir[end] != '\\'
#endif
        ) {
            continue;
        }
        const Aws::String sub = dir.substr(0, end);
#ifdef _WIN32
        // Skip a bare drive root such as "C:".
        if (sub.size() == 2 && sub[1] == ':') {
            continue;
        }
#endif
        // Mode follows the host umask.
        (void)Aws::FileSystem::CreateDirectoryIfNotExists(sub.c_str());
    }
}

// Thread-safe strerror: std::strerror returns a pointer into a static buffer
// shared by the whole process, so each branch below formats into its own.
static std::string safeStrerror(int err) {
    char buf[256] = {0};
#ifdef _WIN32
    return strerror_s(buf, sizeof(buf), err) == 0 ? std::string(buf)
                                                  : std::string("unknown error");
#elif defined(_GNU_SOURCE)
    // GNU strerror_r returns the text, which may not be `buf`.
    const char *msg = strerror_r(err, buf, sizeof(buf));
    return msg ? std::string(msg) : std::string("unknown error");
#else
    // XSI strerror_r returns 0 on success and fills `buf`.
    return strerror_r(err, buf, sizeof(buf)) == 0 ? std::string(buf)
                                                  : std::string("unknown error");
#endif
}

// No-op log system for level OFF and for an unusable path. DefaultLogSystem
// would start a writer thread for lines it then discards.
class NullLogSystem : public AwsLogging::LogSystemInterface {
  public:
    AwsLogging::LogLevel GetLogLevel() const override {
        return AwsLogging::LogLevel::Off;
    }
    void Log(AwsLogging::LogLevel, const char *, const char *, ...) override {}
    void vaLog(AwsLogging::LogLevel, const char *, const char *,
               va_list) override {}
    void LogStream(AwsLogging::LogLevel, const char *,
                   const Aws::OStringStream &) override {}
    void Flush() override {}
};

// The file logger. Lines already formatted, such as those a capture kept, can
// be queued to it, so they reach the file through its own writer.
class RsFileLogSystem : public AwsLogging::DefaultLogSystem {
  public:
    using AwsLogging::DefaultLogSystem::DefaultLogSystem;

    void writeFormatted(Aws::String &&statement) {
        ProcessFormattedStatement(std::move(statement));
    }
};

// Keeps the lines logged before the first connect in memory, formatted as a
// file logger would write them, so that connect can write them into its log.
// Lines at or below the level of the logger it replaced still go to that
// logger, so the global log is unchanged.
class CaptureLogSystem : public AwsLogging::FormattedLogSystem {
  public:
    CaptureLogSystem(std::shared_ptr<AwsLogging::LogSystemInterface> const &inner,
                     AwsLogging::LogLevel level)
        : FormattedLogSystem(level), m_inner(inner) {}

    void LogStream(AwsLogging::LogLevel logLevel, const char *tag,
                   const Aws::OStringStream &messageStream) override {
        if (m_inner != nullptr && logLevel <= m_inner->GetLogLevel()) {
            m_inner->LogStream(logLevel, tag, messageStream);
        }
        FormattedLogSystem::LogStream(logLevel, tag, messageStream);
    }

    void Flush() override {
        if (m_inner != nullptr) {
            m_inner->Flush();
        }
    }

    // The logger this capture replaced; null if logging was off.
    std::shared_ptr<AwsLogging::LogSystemInterface> const &inner() const {
        return m_inner;
    }

    // Returns the kept lines, oldest first, and keeps no more.
    std::vector<std::pair<int, std::string>> take() {
        std::lock_guard<std::mutex> lk(m_mtx);
        std::vector<std::pair<int, std::string>> lines;
        lines.swap(m_lines);
        m_bytes = 0;
        return lines;
    }

  protected:
    void ProcessFormattedStatement(Aws::String &&statement) override {
        try {
            std::lock_guard<std::mutex> lk(m_mtx);
            if (m_lines.size() >= kMaxLines ||
                m_bytes + statement.size() > kMaxBytes) {
                return;
            }
            m_bytes += statement.size();
            m_lines.emplace_back(levelOf(statement),
                                 std::string(statement.c_str(), statement.size()));
        } catch (std::exception const &) {
            // A line that cannot be kept is dropped.
        }
    }

  private:
    // The level a line was logged at, from the "[LEVEL]" that starts it.
    static int levelOf(Aws::String const &statement) {
        static std::pair<char const *, int> const kNames[]{
            {"[FATAL]", LOG_LEVEL_FATAL}, {"[ERROR]", LOG_LEVEL_ERROR},
            {"[WARN]", LOG_LEVEL_WARN},   {"[INFO]", LOG_LEVEL_INFO},
            {"[DEBUG]", LOG_LEVEL_DEBUG}, {"[TRACE]", LOG_LEVEL_TRACE}};
        for (auto const &name : kNames) {
            if (statement.compare(0, strlen(name.first), name.first) == 0) {
                return name.second;
            }
        }
        return LOG_LEVEL_TRACE;
    }

    static constexpr size_t kMaxLines{1000};
    static constexpr size_t kMaxBytes{512 * 1024};
    std::shared_ptr<AwsLogging::LogSystemInterface> const m_inner;
    std::mutex m_mtx;
    std::vector<std::pair<int, std::string>> m_lines;
    size_t m_bytes{0};
};

// Logger system manager. Its scope is local to ODBC log lines only.
struct RsLogManager {
    typedef std::shared_ptr<AwsLogging::LogSystemInterface> LogInterfacePtr;

  private:
    LogInterfacePtr logSystem = nullptr;
    // Guards logSystem. Held only for a pointer copy or swap, never file I/O.
    std::mutex logMtx;
    // Lock-free level for the hot gate, so RS_LOG_* takes no lock per row.
    std::atomic<int> cachedLevel{(int)LOG_LEVEL_OFF};

  protected:
    RS_LOG_VARS *rsLogVars = nullptr;
    // Override filename and stream creation of the Logger.
    // The original logic we are overriding is in AWS SDK.
    std::shared_ptr<Aws::OFStream>
    MakeDefaultLogFile(const Aws::String &filename) {

        // Directory part of <LogPath>/redshift_odbc.log; empty if none.
        // Backslash counts only on Windows; on POSIX it is a filename byte.
        auto parentDirOf = [](const Aws::String &path) -> Aws::String {
            auto const pos{path.find_last_of(
#ifdef _WIN32
                "/\\"
#else
                "/"
#endif
                )};
            return (pos == Aws::String::npos) ? Aws::String{}
                                              : path.substr(0, pos);
        };

        // Create the LogPath dir; the open below reports any real failure.
        const Aws::String parentDir{parentDirOf(filename)};
        if (!parentDir.empty()) {
            CreateLogDirTree(parentDir);
        }

        // Clear errno so the diagnostic reports the open, not the mkdir.
        errno = 0;
        auto res = Aws::MakeShared<Aws::OFStream>(
            "DefaultLogSystem", filename.c_str(),
            Aws::OFStream::out | Aws::OFStream::app);
        if (res && res->good()) {
            return res;
        }
        // ofstream need not set errno, so only append strerror when it did.
        const int openErrno = errno;
        std::cerr << "Failed to open log file '" << filename << "'";
        if (openErrno != 0) {
            std::cerr << " (" << safeStrerror(openErrno) << ")";
        }
        std::cerr << ". Logging is disabled." << std::endl;
        return res;
    }
    // OFF yields a no-op logger; nullptr if there is no usable path.
    LogInterfacePtr initLogInterface(int iTraceLevel, const char *szTraceFile) {
        if (iTraceLevel <= LOG_LEVEL_OFF) {
            return Aws::MakeShared<NullLogSystem>("ODBC2LOG");
        }
        const Aws::String file(szTraceFile ? szTraceFile : "");
        if (file.empty()) {
            // Name the real problem rather than failing to open "".
            std::cerr << "Logging is enabled but no LogPath is configured. "
                         "Logging is disabled."
                      << std::endl;
            return nullptr;
        }
        auto stream = MakeDefaultLogFile(file);
        if (!(stream && stream->good())) {
            return nullptr;
        }
        return Aws::MakeShared<RsFileLogSystem>(
            "ODBC2LOG", (AwsLogging::LogLevel)(iTraceLevel), stream);
    }

  public:
    RsLogManager() { rsLogVars = getGlobalLogVars(); }

    /**
     * @brief Builds a logger from the given settings and makes it the active
     *        one. The logger is built outside the lock and swapped in under
     *        it. The previous logger is destroyed after the lock is released,
     *        because its destructor waits for its writer thread to finish.
     * @param rsLogVars_ The settings to build from; nullptr uses rsLogVars.
     * @return true if the logger built from the settings is now active; false
     *         if there are no settings or the logger could not be built, in
     *         which case the previous logger stays active.
     */
    virtual bool initializeAWSLogging(RS_LOG_VARS *rsLogVars_ = nullptr) {
        rsLogVars_ = rsLogVars_ ? rsLogVars_ : rsLogVars;
        if (!rsLogVars_) {
            return false;
        }
        LogInterfacePtr next =
            initLogInterface(rsLogVars_->iTraceLevel, rsLogVars_->szTraceFile);
        LogInterfacePtr old;
        {
            std::lock_guard<std::mutex> lk(logMtx);
            if (next) {
                old = std::move(logSystem);
                logSystem = next;  // swap only on success
            } else if (!logSystem) {
                // Keep it non-null: callers get a logger that discards.
                logSystem = Aws::MakeShared<NullLogSystem>("ODBC2LOG");
            }
            cachedLevel.store(logSystem ? (int)logSystem->GetLogLevel()
                                        : (int)LOG_LEVEL_OFF,
                              std::memory_order_relaxed);
        }
        return next != nullptr;
    }

    /**
     * @brief Builds a logger from the given settings; nothing is swapped.
     * @return The logger, or nullptr if it could not be built.
     */
    LogInterfacePtr buildLogInterface(RS_LOG_VARS const &vars) {
        return initLogInterface(vars.iTraceLevel, vars.szTraceFile);
    }

    /**
     * @brief Makes next the active logger.
     * @return The previous logger, for the caller to drop outside its locks.
     */
    LogInterfacePtr swapInLogInterface(LogInterfacePtr const &next) {
        LogInterfacePtr old;
        std::lock_guard<std::mutex> lk(logMtx);
        old = std::move(logSystem);
        logSystem = next;
        cachedLevel.store((int)logSystem->GetLogLevel(),
                          std::memory_order_relaxed);
        return old;
    }

    /**
     * @brief Makes next the active logger if expected is the active one.
     * @return The previous logger, or nullptr if expected was not active.
     */
    LogInterfacePtr replaceIfActive(LogInterfacePtr const &expected,
                                    LogInterfacePtr const &next) {
        LogInterfacePtr old;
        std::lock_guard<std::mutex> lk(logMtx);
        if (logSystem != expected) {
            return nullptr;
        }
        old = std::move(logSystem);
        logSystem = next;
        cachedLevel.store((int)logSystem->GetLogLevel(),
                          std::memory_order_relaxed);
        return old;
    }

    virtual void ShutdownAWSLogging() {
        LogInterfacePtr old;
        {
            std::lock_guard<std::mutex> lk(logMtx);
            old = std::move(logSystem);
            logSystem.reset();
            cachedLevel.store((int)LOG_LEVEL_OFF, std::memory_order_relaxed);
        }
    }
    // Lock-free current level for the hot gate (RS_LOG_*/IS_TRACE_*).
    int GetCachedLevel() const {
        return cachedLevel.load(std::memory_order_relaxed);
    }
    // Shared owner, so a concurrent swap cannot free it mid-write.
    LogInterfacePtr GetLogSystemShared() {
        std::lock_guard<std::mutex> lk(logMtx);
        return logSystem;
    }
};

// Use this if you'd like to connect to universal AWSLogsystem
struct AwsLogManager : public RsLogManager {
    /**
     * @brief Passes a logger built from the given settings to the AWS SDK.
     * @param rsLogVars_ The settings to build from; nullptr uses rsLogVars.
     * @return false if there are no settings, true otherwise.
     */
    virtual bool initializeAWSLogging(RS_LOG_VARS *rsLogVars_ = nullptr) {
        rsLogVars_ = rsLogVars_ ? rsLogVars_ : rsLogVars;
        if (!rsLogVars_) {
            return false;
        }
        AwsLogging::InitializeAWSLogging(
            initLogInterface(rsLogVars_->iTraceLevel, rsLogVars_->szTraceFile));
        return true;
    }

    virtual void ShutdownAWSLogging() { AwsLogging::ShutdownAWSLogging(); }
};

typedef RsLogManager LogManagerType;
static LogManagerType rsLogManager;

/**
 * @brief Logs a warning when the active logger records DEBUG or more, which
 *        can include sensitive data.
 */
void warnIfSensitiveLogLevel() {
    auto logSystem = rsLogManager.GetLogSystemShared();  // hold a shared owner
    if (logSystem == nullptr) {
        // Logging is disabled; there is no logger to inspect.
        return;
    }

    // Check log level
    auto logLevel = logSystem->GetLogLevel();
    if (logLevel >= AwsLogging::LogLevel::Debug) {
        RS_LOG_WARN("RSLOG",
                    "\n"
                    "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!"
                    "!!!! WARNING "
                    "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!"
                    "!!!!!!!\n"
                    "**********************************************************"
                    "**********************************************************"
                    "********************\n"
                    "*                                                         "
                    "                                                          "
                    "                   *\n"
                    "*  Log level (%d) is enabled!                             "
                    "                                                          "
                    "                    *\n"
                    "*  WARNING: Log level Debug (level 5) or higher captures "
                    "ALL data which may include sensitive information.         "
                    "                    *\n"
                    "*                                                         "
                    "                                                          "
                    "                   *\n"
                    "*  IMPORTANT: Before sharing logs with support or any "
                    "third party, ensure all sensitive information is "
                    "redacted/removed from the logs  *\n"
                    "**********************************************************"
                    "**********************************************************"
                    "********************\n",
                    static_cast<int>(logLevel));
    }
}

/*
Initialize the logging system. Logs can be wrrtten to the file after successful
completion of this command
*/
void initializeAWSLogging() {
    rsLogManager.initializeAWSLogging();
    warnIfSensitiveLogLevel();
}

/**
 * @brief Builds a logger from rsLogVars and makes it the active one.
 * @param rsLogVars The settings to build it from.
 * @return true if the logger built from rsLogVars is now active; false if it
 *         could not be built and the active logger is unchanged.
 */
bool initializeLoggingWithGlobalLogVars(RS_LOG_VARS *rsLogVars) {
    if (!rsLogManager.initializeAWSLogging(rsLogVars)) {
        return false;
    }
    ::warnIfSensitiveLogLevelBestEffort(nullptr);
    return true;
}

/*
Finalize the logging system. No more Logs can be wrrtten to the file after this
step
*/
void ShutdownAWSLogging() { rsLogManager.ShutdownAWSLogging(); }

// Shared owner: hold across a log write so a re-init cannot free it.
std::shared_ptr<AwsLogging::LogSystemInterface> GetLogSystemShared() {
    return rsLogManager.GetLogSystemShared();
}

// Lock-free current level for the hot log-level gate.
int GetCachedLevel() { return rsLogManager.GetCachedLevel(); }

void processLogLine(AwsLogging::LogLevel level, const char *filename,
                    const int line, const char *func, const char *tag1,
                    const char *msg) {
    auto logSystem = GetLogSystemShared();
    if (!logSystem) {
        return; // Log system not initialized, silently return
    }

    std::string filenameStr =
        filename ? Aws::Utils::PathUtils::GetFileNameFromPathWithExt(filename)
                       .c_str()
                 : "<null>";

    const std::string locationTag = "[" + std::string(tag1 ? tag1 : "<null>") +
                                    ":" + filenameStr + ":" +
                                    std::to_string(line) + "]";

    // Only include PID in log lines for DEBUG level and above
    std::string fullMessage;
    if (level >= AwsLogging::LogLevel::Debug) {
        fullMessage = "[pid:" + std::to_string(cachedPid) + "] " + 
            std::string(msg ? msg : "<null>");
    } else {
        fullMessage = std::string(msg ? msg : "<null>");
    }
    
    const Aws::OStringStream messageStream(fullMessage.c_str());
    logSystem->LogStream(level, locationTag.c_str(), messageStream);
    logSystem->Flush();
}
} // namespace internal

struct RsBuiltLogger {
    std::shared_ptr<AwsLogging::LogSystemInterface> logSystem;
};

std::shared_ptr<RsBuiltLogger> buildLogger(RS_LOG_VARS const &rsLogVars) {
    try {
        std::shared_ptr<AwsLogging::LogSystemInterface> const logSystem{
            internal::rsLogManager.buildLogInterface(rsLogVars)};
        if (logSystem == nullptr) {
            return nullptr;
        }
        return std::make_shared<RsBuiltLogger>(RsBuiltLogger{logSystem});
    } catch (std::exception const &) {
        // Starting the writer thread or opening the file can throw.
        return nullptr;
    }
}

std::shared_ptr<RsBuiltLogger>
swapInLogger(std::shared_ptr<RsBuiltLogger> const &logger) {
    // Made first, so nothing can fail after the swap.
    std::shared_ptr<RsBuiltLogger> const previous{
        std::make_shared<RsBuiltLogger>()};
    previous->logSystem =
        internal::rsLogManager.swapInLogInterface(logger->logSystem);
    return previous;
}

int queueCapturedLines(std::shared_ptr<RsBuiltLogger> const &logger,
                       std::vector<std::pair<int, std::string>> const &lines,
                       int alreadyWritten) {
    try {
        auto const file{std::dynamic_pointer_cast<internal::RsFileLogSystem>(
            (logger != nullptr) ? logger->logSystem : nullptr)};
        if (file == nullptr) {
            return 0;
        }
        int const level{(int)file->GetLogLevel()};
        int queued{0};
        for (auto const &line : lines) {
            if (line.first <= level && line.first > alreadyWritten) {
                Aws::String statement(line.second.c_str(), line.second.size());
                if (statement.empty() || statement.back() != '\n') {
                    statement += '\n';
                }
                file->writeFormatted(std::move(statement));
                ++queued;
            }
        }
        return (queued > 0) ? 1 : 0;
    } catch (std::exception const &) {
        return 0;
    }
}

bool warnIfSensitiveLogLevelBestEffort(void (*warn)()) {
    try {
        if (warn != nullptr) {
            warn();
        } else {
            internal::warnIfSensitiveLogLevel();
        }
        return true;
    } catch (std::exception const &) {
        // The logger change the warning follows is already in use.
        return false;
    }
}

namespace {
// The capture started at driver load; null once the first connect ended it.
std::shared_ptr<internal::CaptureLogSystem> gPreConnectCapture;
std::mutex gPreConnectCaptureMtx;
// True while a capture is on, so a connect without one takes no lock.
std::atomic<bool> gPreConnectCaptureOn{false};
} // namespace

void startPreConnectCapture(int level) {
    try {
        std::shared_ptr<AwsLogging::LogSystemInterface> previous;
        std::lock_guard<std::mutex> lk(gPreConnectCaptureMtx);
        if (gPreConnectCapture != nullptr) {
            return;
        }
        auto const capture{Aws::MakeShared<internal::CaptureLogSystem>(
            "ODBC2LOG", internal::rsLogManager.GetLogSystemShared(),
            (AwsLogging::LogLevel)(std::min)((std::max)(level, LOG_LEVEL_FATAL),
                                             LOG_LEVEL_TRACE))};
        gPreConnectCapture = capture;
        previous = internal::rsLogManager.swapInLogInterface(capture);
        gPreConnectCaptureOn.store(true);
    } catch (std::exception const &) {
        // Without a capture, logging stays off as it was.
    }
}

std::vector<std::pair<int, std::string>> endPreConnectCapture(
    int *pInnerLevel, std::shared_ptr<void> *pRelease) {
    if (pInnerLevel != nullptr) {
        *pInnerLevel = LOG_LEVEL_OFF;
    }
    if (!gPreConnectCaptureOn.load()) {
        return {};
    }
    try {
        // Declared before the lock, so the loggers they hold last are dropped
        // after the lock is released.
        std::shared_ptr<AwsLogging::LogSystemInterface> previous;
        std::shared_ptr<AwsLogging::LogSystemInterface> back;
        std::shared_ptr<internal::CaptureLogSystem> capture;
        std::lock_guard<std::mutex> lk(gPreConnectCaptureMtx);
        if (gPreConnectCapture == nullptr) {
            return {};
        }
        auto const held{std::make_shared<
            std::vector<std::shared_ptr<AwsLogging::LogSystemInterface>>>()};
        held->reserve(3);
        // Logging goes back to the logger the capture replaced, unless another
        // logger has replaced the capture already. A throw before the capture
        // is cleared leaves it on for the next connect to end.
        back = (gPreConnectCapture->inner() != nullptr)
                   ? gPreConnectCapture->inner()
                   : Aws::MakeShared<internal::NullLogSystem>("ODBC2LOG");
        previous = internal::rsLogManager.replaceIfActive(gPreConnectCapture,
                                                          back);
        capture = std::move(gPreConnectCapture);
        gPreConnectCapture = nullptr;
        gPreConnectCaptureOn.store(false);
        if (pInnerLevel != nullptr) {
            *pInnerLevel = (int)back->GetLogLevel();
        }
        std::vector<std::pair<int, std::string>> lines{capture->take()};
        if (pRelease != nullptr) {
            held->push_back(std::move(previous));
            held->push_back(std::move(back));
            held->push_back(std::move(capture));
            *pRelease = held;
        }
        return lines;
    } catch (std::exception const &) {
        return {};
    }
}

#define RS_LOG_MACRO(LEVEL)                                                    \
    if (internal::GetCachedLevel() < (int)(LEVEL))                             \
        return;                                                                \
    va_list args;                                                              \
    va_start(args, fmt);                                                       \
    va_list args_copy;                                                         \
    va_copy(args_copy, args);                                                  \
    const auto size = std::vsnprintf(nullptr, 0, fmt, args_copy) + 1;          \
    va_end(args_copy);                                                         \
    std::string buffer(size, ' ');                                             \
    vsnprintf(&buffer[0], size, fmt, args);                                    \
    buffer.pop_back();                                                         \
    va_end(args);                                                              \
    internal::processLogLine(LEVEL, file, line, func, tag, buffer.c_str());

void RS_LOG_FATAL_(const char *file, const int line, const char *func,
                   const char *tag, const char *fmt, ...) {
    RS_LOG_MACRO(AwsLogging::LogLevel::Fatal);
}

void RS_LOG_ERROR_(const char *file, const int line, const char *func,
                   const char *tag, const char *fmt, ...) {
    RS_LOG_MACRO(AwsLogging::LogLevel::Error);
}

void RS_LOG_WARN_(const char *file, const int line, const char *func,
                  const char *tag, const char *fmt, ...) {
    RS_LOG_MACRO(AwsLogging::LogLevel::Warn);
}

void RS_LOG_INFO_(const char *file, const int line, const char *func,
                  const char *tag, const char *fmt, ...) {
    RS_LOG_MACRO(AwsLogging::LogLevel::Info);
}

void RS_LOG_DEBUG_(const char *file, const int line, const char *func,
                   const char *tag, const char *fmt, ...) {
    RS_LOG_MACRO(AwsLogging::LogLevel::Debug);
}

void RS_LOG_TRACE_(const char *file, const int line, const char *func,
                   const char *tag, const char *fmt, ...) {
    RS_LOG_MACRO(AwsLogging::LogLevel::Trace);
}

void RS_STREAM_LOG_TRACE_(const char *file, const int line, const char *func,
                          const char *tag, const char *s, long long len) {
    // Avoid noisy data
    if (typeid(internal::rsLogManager) == typeid(internal::RsLogManager)) {
        return;
    }
    auto logSystem = internal::GetLogSystemShared();
    if (logSystem && logSystem->GetLogLevel() >= AwsLogging::LogLevel::Trace) {
        Aws::OStringStream logStream;
        if (len < 0) {
            len = strlen(s);
        }
        while (len-- > 0) {
            logStream << *s++;
        }
        logSystem->LogStream(AwsLogging::LogLevel::Trace, tag, logStream);
        logSystem->Flush();
    }
}

RS_LOG_VARS *getGlobalLogVars() {
    return internal::getGlobalLogVars();
}

void initializeLogging() { internal::initializeAWSLogging(); }

int initializeLoggingWithGlobalLogVars(RS_LOG_VARS *rsLogVars) {
    return internal::initializeLoggingWithGlobalLogVars(rsLogVars) ? 1 : 0;
}

void shutdownLogging() {
    // A capture that no connect ended still owns the logger it replaced.
    endPreConnectCapture();
    internal::ShutdownAWSLogging();
}

// Legacy mapping
int getRsLoglevel() {
    return internal::GetCachedLevel();
}
