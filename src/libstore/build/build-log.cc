#include "nix/store/build/build-log.hh"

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

} // namespace nix
