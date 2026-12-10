#pragma once
///@file

#include "nix/util/logging.hh"
#include "nix/util/serialise.hh"
#include "nix/util/fun.hh"
#include "nix/util/with-top.hh"
#include "nix/util/async/timeout.hh"
#include "nix/util/async/stream-descriptor.hh"
#include "nix/store/build-result.hh"

#include <list>
#include <map>
#include <string>

namespace nix {

/**
 * Splits what it is given into lines, handing each to `onLine`. As on a
 * terminal, a '\r' that is not followed by '\n' returns to the start of
 * the line.
 */
struct LineSink : Sink
{
    LineSink(fun<void(std::string_view line)> onLine);

    ~LineSink() override;

    void operator()(std::string_view data) override;

    /**
     * Hand over what there is of an unterminated last line, if anything.
     * Call this when the output has ended.
     */
    void flush();

    /**
     * Check if there's an incomplete line buffered.
     */
    bool hasPartialLine() const
    {
        return !line.empty();
    }

private:
    fun<void(std::string_view line)> onLine;
    std::string line;
    size_t pos = 0;         // to handle carriage return
    bool pendingCR = false; // defer '\r' so "\r\n" is treated as a line terminator
};

/**
 * @brief Line buffering and log tracking for build output.
 *
 * This class handles:
 * - Owning the build Activity for logging
 * - Splitting the output into lines, as a `LineSink`
 * - Maintaining a tail of recent log lines (for error messages)
 * - Processing JSON log messages via handleJSONLogMessage
 *
 * Implements Sink so it can be used as a data destination.
 * I/O is handled separately by the caller.
 */
struct BuildLog : LineSink
{
private:
    size_t maxTailLines;

    std::list<std::string> logTail;

    void onLine(std::string_view line);

public:
    /**
     * The build activity. Owned by BuildLog.
     */
    std::unique_ptr<Activity> act;

    /**
     * Map for tracking nested activities from JSON messages.
     */
    std::map<ActivityId, Activity> builderActivities;

    /**
     * @param maxTailLines Maximum number of tail lines to keep
     * @param act Activity for this build
     */
    BuildLog(size_t maxTailLines, std::unique_ptr<Activity> act);

    /* `LineSink` hands lines to this object, so it must stay put. */
    BuildLog(BuildLog &&) = delete;

    ~BuildLog() override;

    /**
     * Get the most recent log lines.
     * Used for including in error messages.
     */
    const std::list<std::string> & getTail() const
    {
        return logTail;
    }
};

/**
 * The timeouts to enforce while reading a child's output: every read
 * done through @ref readChild is given the nearest deadline, and is
 * cancelled when that passes. Zero means no limit.
 */
class ChildTimeouts
{
    using Clock = Timeout::Clock;

    std::chrono::seconds maxSilentTime;
    std::chrono::seconds buildTimeout;
    Timeout timeout;
    Clock::time_point timeStarted = Clock::now();
    Clock::time_point lastOutput = timeStarted;

    friend asio::awaitable<size_t> readChild(AutoCloseStreamFD &, asio::mutable_buffer, ChildTimeouts *);

    /**
     * A deadline, paired with the limit that produced it. Empty when there
     * is no limit, which sorts after every real deadline.
     */
    using Deadline = WithTop<std::pair<Clock::time_point, std::chrono::seconds>>;

    /**
     * The nearest timeout deadline.
     */
    Deadline deadline() const
    {
        auto at = [](std::chrono::seconds limit, Clock::time_point from) -> Deadline {
            if (limit == std::chrono::seconds::zero())
                return std::nullopt;
            return std::pair{from + limit, limit};
        };
        return std::min(at(maxSilentTime, lastOutput), at(buildTimeout, timeStarted));
    }

public:
    ChildTimeouts(asio::any_io_executor ex, std::chrono::seconds maxSilentTime, std::chrono::seconds buildTimeout)
        : maxSilentTime(maxSilentTime)
        , buildTimeout(buildTimeout)
        , timeout(ex)
    {
    }
};

/**
 * Read some output from one of a child process's pipes into `buf`,
 * returning its size, or zero if the child has closed its end. Throws
 * @ref build_error::TimedOut if one of `timeouts` passes first; the timeout is part
 * of the read's completion token, see @ref Timeout.
 */
asio::awaitable<size_t>
readChild(AutoCloseStreamFD & stream, asio::mutable_buffer buf, ChildTimeouts * timeouts = nullptr);

/**
 * Read a builder's log (its merged standard output and error) until it
 * ends. Throws @ref build_error::TimedOut, or a log-limit error naming `name` if the
 * log gets larger than `maxLogSize`.
 */
asio::awaitable<void> readBuilderLog(
    AutoCloseStreamFD & stream,
    ChildTimeouts * timeouts,
    uint64_t maxLogSize,
    BuildLog & buildLog,
    Sink * logFile,
    std::string_view name);

/**
 * Handle a line of the build hook's own output, which is a JSON log
 * message (anything else is ignored) for `act`. The log lines and phase
 * changes of the build itself are also written to `logFile`, as they
 * come this way rather than through the builder's output when building
 * with `ssh-ng://`.
 */
void handleHookLogLine(
    std::string_view line, const Activity & act, std::map<ActivityId, Activity> & activities, Sink * logFile);
} // namespace nix
