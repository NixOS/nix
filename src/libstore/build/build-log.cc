#include "nix/store/build/build-log.hh"
#include "nix/store/build/goal.hh"
#include "nix/util/system-error.hh"

#include <boost/asio/as_tuple.hpp>

#include <array>

#include <nlohmann/json.hpp>

namespace nix {

LineSink::LineSink(fun<void(std::string_view line)> onLine)
    : onLine(std::move(onLine))
{
}

LineSink::~LineSink() = default;

void LineSink::operator()(std::string_view data)
{
    for (auto c : data) {
        /* Only let a '\r' reset the column if it isn't followed by '\n', so
           "\r\n" acts as a line terminator; defer a char to handle split chunks. */
        if (pendingCR) {
            pendingCR = false;
            if (c != '\n')
                pos = 0;
        }
        if (c == '\r')
            pendingCR = true;
        else if (c == '\n') {
            // Truncate to actual content (pos may be less than size due to \r)
            line.resize(pos);
            onLine(line);
            line.clear();
            pos = 0;
        } else {
            if (pos >= line.size())
                line.resize(pos + 1);
            line[pos++] = c;
        }
    }
}

void LineSink::flush()
{
    if (!line.empty())
        (*this)("\n");
}

BuildLog::BuildLog(size_t maxTailLines, std::unique_ptr<Activity> act)
    : LineSink([this](std::string_view line) { onLine(line); })
    , maxTailLines(maxTailLines)
    , act(std::move(act))
{
}

BuildLog::~BuildLog() = default;

void BuildLog::onLine(std::string_view line)
{
    if (!handleJSONLogMessage(line, *act, builderActivities, "the derivation builder", false)) {
        // Line was not handled as JSON, emit and add to tail
        act->result(resBuildLogLine, std::string{line});
        logTail.emplace_back(line);
        if (logTail.size() > maxTailLines)
            logTail.pop_front();
    }
}

namespace build_log {

/**
 * Whether a read error means that the child has closed its end.
 */
static bool isChildEOF(const boost::system::error_code & ec)
{
    if (ec == asio::error::eof)
        return true;
    return ec
           == boost::system::error_code(
#ifndef _WIN32
               /* Reading the master side of a pseudoterminal fails with EIO once
                  the child has closed the slave side. */
               EIO,
#else
               ERROR_BROKEN_PIPE,
#endif
               boost::system::system_category());
}

} // namespace build_log

/**
 * Read some output from one of a child process's pipes into `buf`,
 * returning its size, or zero if the child has closed its end. Throws
 * @ref TimedOut if one of `timeouts` passes first; the timeout is part
 * of the read's completion token, see @ref Timeout.
 */
asio::awaitable<size_t> readChild(AutoCloseStreamFD & stream, asio::mutable_buffer buf, ChildTimeouts * timeouts)
{
    const auto token = asio::as_tuple(asio::use_awaitable);
    auto deadline = timeouts ? timeouts->deadline() : std::nullopt;

    /* Check explicitly, since a child that never stops writing would
       otherwise always win the race against the timer. No deadline is
       never reached. */
    if (Timeout::Clock::now() >= deadline.transform([](auto & d) { return d.first; }))
        throw TimedOut(deadline->second.count());

    if (deadline)
        timeouts->timeout.expiresAt(deadline->first);
    auto [ec, n] = co_await (
        deadline ? stream.async_read_some(buf, timeouts->timeout(token)) : stream.async_read_some(buf, token));

    if (n) {
        if (timeouts)
            timeouts->lastOutput = Timeout::Clock::now();
        co_return n;
    }

    if (ec == asio::error::operation_aborted) {
        if (deadline && timeouts->timeout.expired())
            throw TimedOut(deadline->second.count());
        throw boost::system::system_error(ec);
    }

    if (build_log::isChildEOF(ec))
        co_return 0;

    throw SystemError(ec, "reading from child process");
}

/**
 * Read a builder's log (its merged standard output and error) until it
 * ends. Throws @ref TimedOut, or a log-limit error naming `name` if the
 * log gets larger than `maxLogSize`.
 */
asio::awaitable<void> readBuilderLog(
    AutoCloseStreamFD & stream,
    ChildTimeouts * timeouts,
    uint64_t maxLogSize,
    BuildLog & buildLog,
    Sink * logFile,
    std::string_view name)
{
    std::array<char, 4096> buf;
    uint64_t logSize = 0;
    while (auto n = co_await readChild(stream, asio::buffer(buf), timeouts)) {
        std::string_view data(buf.data(), n);
        logSize += n;
        if (maxLogSize && logSize > maxLogSize)
            throw BuildError(
                BuildResult::Failure::LogLimitExceeded,
                "%s killed after writing more than %d bytes of log output",
                name,
                maxLogSize);
        buildLog(data);
        if (logFile)
            (*logFile)(data);
    }
}

/**
 * Handle a line of the build hook's own output, which is a JSON log
 * message (anything else is ignored) for `act`. The log lines and phase
 * changes of the build itself are also written to `logFile`, as they
 * come this way rather than through the builder's output when building
 * with `ssh-ng://`.
 */
void handleHookLogLine(
    std::string_view line, const Activity & act, std::map<ActivityId, Activity> & activities, Sink * logFile)
{
    auto json = parseJSONMessage(line, "the derivation builder");
    if (!json)
        return;
    auto s = handleJSONLogMessage(*json, act, activities, "the derivation builder", true);
    // ensure that logs from a builder using `ssh-ng://` as protocol
    // are also available to `nix log`.
    if (!s || !logFile)
        return;
    const auto type = (*json)["type"];
    const auto fields = (*json)["fields"];
    if (type == resBuildLogLine) {
        (*logFile)((fields.size() > 0 ? fields[0].get<std::string>() : "") + "\n");
    } else if (type == resSetPhase && !fields.is_null()) {
        const auto phase = fields[0];
        if (!phase.is_null()) {
            // nixpkgs' stdenv produces lines in the log to signal
            // phase changes.
            // We want to get the same lines in case of remote builds.
            // The format is:
            //   @nix { "action": "setPhase", "phase": "$curPhase" }
            const auto logLine = nlohmann::json::object({{"action", "setPhase"}, {"phase", phase}});
            (*logFile)("@nix " + logLine.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n");
        }
    }
}
} // namespace nix
