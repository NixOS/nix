#include <gtest/gtest.h>

#include "nix/store/build/build-log.hh"
#include "nix/store/build/goal.hh"
#include "nix/util/file-descriptor.hh"
#include "nix/util/terminal.hh"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>

namespace nix {

/* Splitting into lines */

static std::vector<std::string> splitLines(std::vector<std::string_view> chunks, bool flush = true)
{
    std::vector<std::string> lines;
    LineSink sink{[&](std::string_view line) { lines.emplace_back(line); }};
    for (auto chunk : chunks)
        sink(chunk);
    if (flush)
        sink.flush();
    return lines;
}

TEST(LineSink, splitsOnNewlines)
{
    EXPECT_EQ(splitLines({"a\nb\n"}), (std::vector<std::string>{"a", "b"}));
}

TEST(LineSink, joinsChunks)
{
    EXPECT_EQ(splitLines({"he", "llo\nwor", "ld\n"}), (std::vector<std::string>{"hello", "world"}));
}

TEST(LineSink, flushHandsOverUnterminatedLine)
{
    EXPECT_EQ(splitLines({"a\nb"}, false), (std::vector<std::string>{"a"}));
    EXPECT_EQ(splitLines({"a\nb"}), (std::vector<std::string>{"a", "b"}));
}

TEST(LineSink, carriageReturnRewritesLine)
{
    EXPECT_EQ(splitLines({"10%\r50%\r100%\n"}), (std::vector<std::string>{"100%"}));
    /* The line ends where the cursor is, dropping what was after it. */
    EXPECT_EQ(splitLines({"abcdef\rXY\n"}), (std::vector<std::string>{"XY"}));
}

TEST(LineSink, carriageReturnNewlineEndsLine)
{
    EXPECT_EQ(splitLines({"a\r\nb\r\n"}), (std::vector<std::string>{"a", "b"}));
    /* Also when split between chunks. */
    EXPECT_EQ(splitLines({"a\r", "\nb\n"}), (std::vector<std::string>{"a", "b"}));
}

/* The build log */

static std::unique_ptr<BuildLog> makeBuildLog(size_t maxTailLines)
{
    return std::make_unique<BuildLog>(
        maxTailLines, std::make_unique<Activity>(*logger, lvlInfo, actBuild, "test build"));
}

TEST(BuildLog, keepsTail)
{
    auto log = makeBuildLog(2);
    (*log)("one\ntwo\nthree\n");
    EXPECT_EQ(log->getTail(), (std::list<std::string>{"two", "three"}));
}

TEST(BuildLog, jsonMessagesAreNotInTail)
{
    auto log = makeBuildLog(10);
    (*log)("before\n@nix {\"action\":\"msg\",\"level\":5,\"msg\":\"hidden\"}\nafter\n");
    EXPECT_EQ(log->getTail(), (std::list<std::string>{"before", "after"}));
}

/* Reading a builder's log from a pipe, as for a local build or one with
   `ssh://`, where the builder's output comes through as is. */

struct ReadBuilderLogResult
{
    std::list<std::string> tail;
    std::string logFile;
    std::exception_ptr error;
};

static ReadBuilderLogResult readBuilderLogFrom(std::string_view output, uint64_t maxLogSize = 0)
{
    Pipe pipe;
    pipe.create();
    writeFull(pipe.writeSide.get(), output);
    pipe.writeSide.close();

    asio::io_context io;
    AutoCloseStreamFD stream(io.get_executor());
    stream = pipe.readSide;

    auto log = makeBuildLog(10);
    StringSink logFile;
    ReadBuilderLogResult res;
    asio::co_spawn(
        io, readBuilderLog(stream, nullptr, maxLogSize, *log, &logFile, "the build"), [&](std::exception_ptr e) {
            res.error = e;
        });
    io.run();
    log->flush();

    res.tail = log->getTail();
    res.logFile = std::move(logFile.s);
    return res;
}

TEST(readBuilderLog, linesGoToTailAndBytesToLogFile)
{
    auto res = readBuilderLogFrom("building\n@nix {\"action\":\"setPhase\",\"phase\":\"buildPhase\"}\ndone");
    EXPECT_FALSE(res.error);
    EXPECT_EQ(res.tail, (std::list<std::string>{"building", "done"}));
    /* The log file gets everything, as is. */
    EXPECT_EQ(res.logFile, "building\n@nix {\"action\":\"setPhase\",\"phase\":\"buildPhase\"}\ndone");
}

TEST(readBuilderLog, logLimit)
{
    auto res = readBuilderLogFrom("0123456789\n", 5);
    ASSERT_TRUE(res.error);
    try {
        std::rethrow_exception(res.error);
    } catch (BuildError & e) {
        EXPECT_EQ(e.status, BuildResult::Failure::LogLimitExceeded);
        EXPECT_EQ(
            filterANSIEscapes(e.msg(), true), "error: the build killed after writing more than 5 bytes of log output");
    }
}

/* The build hook's own messages, through which the log of a build with
   `ssh-ng://` comes. */

TEST(handleHookLogLine, buildLogLinesGoToLogFile)
{
    Activity act(*logger, lvlInfo, actBuild, "test build");
    std::map<ActivityId, Activity> activities;
    StringSink logFile;

    handleHookLogLine(
        fmt("@nix {\"action\":\"result\",\"id\":1,\"type\":%d,\"fields\":[\"hello\"]}", resBuildLogLine),
        act,
        activities,
        &logFile);
    handleHookLogLine(
        fmt("@nix {\"action\":\"result\",\"id\":1,\"type\":%d,\"fields\":[\"buildPhase\"]}", resSetPhase),
        act,
        activities,
        &logFile);
    /* Not a JSON message, so ignored. */
    handleHookLogLine("plain", act, activities, &logFile);

    EXPECT_EQ(logFile.s, "hello\n@nix {\"action\":\"setPhase\",\"phase\":\"buildPhase\"}\n");
}

} // namespace nix
