#pragma once
///@file

#include "nix/util/logging.hh"
#include "nix/util/serialise.hh"
#include "nix/util/fun.hh"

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

} // namespace nix
