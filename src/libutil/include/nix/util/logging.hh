#pragma once
///@file

#include "nix/util/error.hh"
#include "nix/util/configuration.hh"
#include "nix/util/file-descriptor.hh"
#include "nix/util/finally.hh"
#include "nix/util/fun.hh"

#include <filesystem>
#include <span>
#include <type_traits>

#include <nlohmann/json_fwd.hpp>

namespace nix {

/* TODO: Make these enum classes. */

typedef enum {
    actUnknown = 0,
    actCopyPath = 100,
    actFileTransfer = 101,
    actRealise = 102,
    actCopyPaths = 103,
    actBuilds = 104,
    actBuild = 105,
    actOptimiseStore = 106,
    actVerifyPaths = 107,
    actSubstitute = 108,
    actQueryPathInfo = 109,
    actPostBuildHook = 110,
    actBuildWaiting = 111,
    actFetchTree = 112,
    /* A source path is being copied into the store, or (in dry-run mode) hashed
       to compute its store path, via `fetchToStore()`. This backs eval-time path
       coercion (`"${./file}"`, `src = ./.`), `builtins.path`, and similar. The
       activity brackets the operation. Fields:
         [0] = source path (string)
         [1] = whether the path is only being hashed in a dry run rather than
               actually copied (1 = hashing, 0 = copying) (int)
       The resulting store path is only known once the operation completes and is
       delivered via a resFetchToStore result. */
    actFetchToStore = 113,
    actLast = actFetchToStore
} ActivityType;

typedef enum {
    resFileLinked = 100,
    resBuildLogLine = 101,
    resUntrustedPath = 102,
    resCorruptedPath = 103,
    resSetPhase = 104,
    resProgress = 105,
    resSetExpected = 106,
    resPostBuildLogLine = 107,
    resFetchStatus = 108,
    /* The resulting store path of an actFetchToStore activity, emitted once the
       operation completes. Fields: [0] = store path (string). */
    resFetchToStore = 109,
    resLast = resFetchToStore,
} ResultType;

typedef uint64_t ActivityId;

class LoggerSettings : public Config
{
    void anchor() override;

public:
    Setting<bool> showTrace{
        this,
        false,
        "show-trace",
        R"(
          Whether Nix should print out a stack trace in case of Nix
          expression evaluation errors.
        )"};

    Setting<std::optional<AbsolutePath>> jsonLogPath{
        this,
        {},
        "json-log-path",
        R"(
          A file or unix socket to which JSON records of Nix's log output are
          written, in the same format as `--log-format internal-json`
          (without the `@nix ` prefixes on each line).
          Concurrent writes to the same file by multiple Nix processes are not supported and
          may result in interleaved or corrupted log records.
        )"};
};

extern LoggerSettings loggerSettings;

class Logger
{
    friend struct Activity;

public:
    /* Note that there are no members and invariants in the class itself
       inheriting is fine, because slicing won't post any issues. There are
       public constructors for implicit conversions and convenience. */
    struct Field : public std::variant<uint64_t, std::string>
    {
        Field(const std::string & s)
            : variant(s)
        {
        }

        Field(std::string && s)
            : variant(std::move(s))
        {
        }

        Field(const char * s)
            : variant(s)
        {
        }

        Field(uint64_t i)
            : variant(i)
        {
        }
    };

    virtual ~Logger();

    virtual void stop() {};

    /**
     * Guard object to resume the logger when done.
     */
    struct Suspension
    {
        Finally<fun<void()>> _finalize;
    };

    Suspension suspend();

    std::optional<Suspension> suspendIf(bool cond);

    virtual void pause() {};
    virtual void resume() {};

    // Whether the logger prints the whole build log
    virtual bool isVerbose()
    {
        return false;
    }

    /* Note: logging functions must be noexcept, since they're often
       called in contexts where exceptions cannot be handled (such as
       in completion callbacks or destructors). Implementations should
       handle failure to write the message (e.g. by ignoring it or
       disabling the logger). */
    virtual void log(Verbosity lvl, std::string_view s) noexcept = 0;

    void log(std::string_view s) noexcept
    {
        log(lvlInfo, s);
    }

    virtual void logEI(const ErrorInfo & ei) noexcept = 0;

    void logEI(Verbosity lvl, ErrorInfo ei) noexcept
    {
        ei.level = lvl;
        logEI(ei);
    }

    virtual void warn(const std::string & msg) noexcept;

    virtual void startActivity(
        ActivityId act,
        Verbosity lvl,
        ActivityType type,
        const std::string & s,
        std::span<const Field> fields,
        ActivityId parent) noexcept
    {
    }

    virtual void stopActivity(ActivityId act) noexcept {};

    virtual void result(ActivityId act, ResultType type, std::span<const Field> fields) noexcept {}

    virtual void result(ActivityId act, ResultType type, const nlohmann::json & json) noexcept {}

    virtual void writeToStdout(std::string_view s);

    template<RuntimeMessage S>
    inline void cout(const S & s)
    {
        writeToStdout(s);
    }

    template<typename... Args>
    inline void cout(FormatString<sizeof...(Args)> fs, const Args &... args)
    {
        writeToStdout(fmt(fs, args...));
    }

    /**
     * Write text styled with ANSI escape sequences to standard output,
     * dropping the sequences unless `shouldANSI(StandardOutputStream::Stdout)`.
     */
    void writeStyledToStdout(std::string_view s);

    template<RuntimeMessage S>
    inline void coutStyled(const S & s)
    {
        writeStyledToStdout(s);
    }

    template<typename... Args>
    inline void coutStyled(FormatString<sizeof...(Args)> fs, const Args &... args)
    {
        writeStyledToStdout(fmt(fs, args...));
    }

    virtual std::optional<char> ask(std::string_view s)
    {
        return {};
    }

    virtual void setPrintBuildLogs(bool printBuildLogs) {}
};

ActivityId getCurActivity();
void setCurActivity(const ActivityId activityId);

struct Activity
{
    Logger & logger;

    const ActivityId id;

    Activity(
        Logger & logger,
        Verbosity lvl,
        ActivityType type,
        const std::string & s = "",
        std::span<const Logger::Field> fields = {},
        ActivityId parent = getCurActivity());

    Activity(
        Logger & logger,
        ActivityType type,
        std::span<const Logger::Field> fields = {},
        ActivityId parent = getCurActivity())
        : Activity(logger, lvlError, type, "", fields, parent)
    {
    }

    Activity(const Activity & act) = delete;

    ~Activity();

    void progress(uint64_t done = 0, uint64_t expected = 0, uint64_t running = 0, uint64_t failed = 0) const
    {
        result(resProgress, done, expected, running, failed);
    }

    void setExpected(ActivityType type2, uint64_t expected) const
    {
        result(resSetExpected, type2, expected);
    }

    template<typename... Args>
        requires(!(std::is_constructible_v<std::span<const Logger::Field>, std::remove_cvref_t<Args>> || ...))
    void result(ResultType type, Args &&... args) const
    {
        std::array<Logger::Field, sizeof...(args)> fields = {std::forward<Args>(args)...};
        result(type, fields);
    }

    void result(ResultType type, std::span<const Logger::Field> fields) const
    {
        logger.result(id, type, fields);
    }

    friend class Logger;
};

struct PushActivity
{
    const ActivityId prevAct;

    PushActivity(ActivityId act)
        : prevAct(getCurActivity())
    {
        setCurActivity(act);
    }

    ~PushActivity()
    {
        setCurActivity(prevAct);
    }
};

extern Logger * logger;

std::unique_ptr<Logger> makeSimpleLogger(bool printBuildLogs = true);

/**
 * Create a logger that sends log messages to `mainLogger` and the
 * list of loggers in `extraLoggers`. Only `mainLogger` is used for
 * writing to stdout and getting user input, so `mainLogger` must be
 * the logger that manages stdout and stderr, such as `ProgressBar`.
 *
 * @param mainLogger The logger that shows build logs to the user.
 *
 * @return A logger that logs to all loggers and whose
 *         `isVerbose()` returns `mainLogger`'s answer.
 */
std::unique_ptr<Logger>
makeTeeLogger(std::unique_ptr<Logger> mainLogger, std::vector<std::unique_ptr<Logger>> && extraLoggers);

std::unique_ptr<Logger> makeJSONLogger(Descriptor fd, bool includeNixPrefix = true);

std::unique_ptr<Logger> makeJSONLogger(const std::filesystem::path & path, bool includeNixPrefix = true);

void applyJSONLogger();

/**
 * @param source A noun phrase describing the source of the message, e.g. "the builder".
 */
std::optional<nlohmann::json> parseJSONMessage(std::string_view msg, std::string_view source);

/**
 * @param source A noun phrase describing the source of the message, e.g. "the builder".
 */
bool handleJSONLogMessage(
    const nlohmann::json & json,
    const Activity & act,
    std::map<ActivityId, Activity> & activities,
    std::string_view source,
    bool trusted);

/**
 * @param source A noun phrase describing the source of the message, e.g. "the builder".
 */
bool handleJSONLogMessage(
    std::string_view msg,
    const Activity & act,
    std::map<ActivityId, Activity> & activities,
    std::string_view source,
    bool trusted);

inline bool handleJSONLogMessage(
    const std::string & msg,
    const Activity & act,
    std::map<ActivityId, Activity> & activities,
    std::string_view source,
    bool trusted)
{
    return handleJSONLogMessage(std::string_view(msg), act, activities, source, trusted);
}

/**
 * suppress msgs > this
 */
extern Verbosity verbosity;

/**
 * Print a message with the standard ErrorInfo format.
 * In general, use these 'log' macros for reporting problems that may require user
 * intervention or that need more explanation.  Use the 'print' macros for more
 * lightweight status messages.
 */
#define logErrorInfo(level, errorInfo...)      \
    do {                                       \
        if ((level) <= nix::verbosity) {       \
            logger->logEI((level), errorInfo); \
        }                                      \
    } while (0)

#define logError(errorInfo...) logErrorInfo(lvlError, errorInfo)
#define logWarning(errorInfo...) logErrorInfo(lvlWarn, errorInfo)

/**
 * Print a string message if the current log level is at least the specified
 * level. Note that this has to be implemented as a macro to ensure that the
 * arguments are evaluated lazily.
 */
#define printMsgUsing(loggerParam, level, args...) \
    do {                                           \
        auto __lvl = level;                        \
        if (__lvl <= nix::verbosity) {             \
            loggerParam->log(__lvl, fmt(args));    \
        }                                          \
    } while (0)
#define printMsg(level, args...) printMsgUsing(logger, level, args)

#define printError(args...) printMsg(lvlError, args)
#define notice(args...) printMsg(lvlNotice, args)
#define printInfo(args...) printMsg(lvlInfo, args)
#define printTalkative(args...) printMsg(lvlTalkative, args)
#define debug(args...) printMsg(lvlDebug, args)
#define vomit(args...) printMsg(lvlVomit, args)

/**
 * if verbosity >= lvlWarn, print a message with a yellow 'warning:' prefix.
 *
 * Formats like `fmt`: a message without arguments is printed literally.
 */
template<typename... Args>
inline void warn(FormatString<sizeof...(Args)> fs, const Args &... args)
{
    logger->warn(fmt(fs, args...));
}

#define warnOnce(haveWarned, args...) \
    if (!haveWarned) {                \
        haveWarned = true;            \
        warn(args);                   \
    }

void writeToStderr(std::string_view s) noexcept;

} // namespace nix
