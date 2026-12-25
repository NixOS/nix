#include "nix/util/compression.hh"
#include "nix/util/error.hh"
#include "nix/util/system-error.hh"
#include "nix/util/config.hh"

#include <gtest/gtest.h>
#include <zstd.h>
#include <boost/context/detail/exception.hpp>

#include <random>
#include <cstdint>
#include <algorithm>

namespace nix {

/* ----------------------------------------------------------------------------
 * compress / decompress
 * --------------------------------------------------------------------------*/

TEST(compress, noneMethodDoesNothingToTheInput)
{
    auto o = compress(CompressionAlgo::none, "this-is-a-test");

    ASSERT_EQ(o, "this-is-a-test");
}

struct CompressionDecompressionTest : ::testing::WithParamInterface<CompressionAlgo>, public ::testing::Test
{
    static constexpr std::string_view dummyInput = "slfja;sljfklsa;jfklsjfkl;sdjfkl;sadjfkl;sdjf;lsdfjsadlf";
};

TEST_P(CompressionDecompressionTest, roundtrip)
{
    auto o = decompress(GetParam(), compress(GetParam(), dummyInput));
    ASSERT_EQ(o, dummyInput);
}

TEST_P(CompressionDecompressionTest, empty)
{
    auto compressed = compress(GetParam(), "");
    if (GetParam() != CompressionAlgo::none) {
        ASSERT_FALSE(compressed.empty());
    }
    auto o = decompress(GetParam(), compressed);
    ASSERT_EQ(o, "");
}

TEST_P(CompressionDecompressionTest, invalidDecompression)
{
    if (GetParam() == CompressionAlgo::none)
        GTEST_SKIP();

    ASSERT_THROW(
        decompress(GetParam(), "this is a string that does not qualify as valid compressed data"), CompressionError);
}

/* Completely empty input is treated as an empty stream rather than a
   truncated one, for every algorithm. */
TEST_P(CompressionDecompressionTest, emptyInputDecompressesToEmpty)
{
    ASSERT_EQ(decompress(GetParam(), ""), "");

    StringSink output;
    auto sink = makeDecompressionSink(GetParam(), output);
    sink->finish();
    ASSERT_EQ(output.s, "");
}

TEST_P(CompressionDecompressionTest, truncatedInputIsRejected)
{
    if (GetParam() == CompressionAlgo::none)
        GTEST_SKIP();

    auto compressed = compress(GetParam(), "hello world");
    for (size_t size : {size_t{1}, compressed.size() / 2, compressed.size() - 1}) {
        SCOPED_TRACE(size);
        auto truncated = std::string_view(compressed).substr(0, size);
        ASSERT_THROW(decompress(GetParam(), truncated), Error);

        StringSink output;
        auto sink = makeDecompressionSink(GetParam(), output);
        ASSERT_THROW(
            {
                for (size_t i = 0; i < truncated.size(); ++i)
                    (*sink)(truncated.substr(i, 1));
                sink->finish();
            },
            Error);
    }
}

TEST(decompress, brotliWaitsForInputUntilFinish)
{
    const std::string input = "hello world";
    auto compressed = compress(CompressionAlgo::brotli, input);
    for (size_t size = 1; size <= compressed.size(); ++size) {
        SCOPED_TRACE(size);
        StringSink output;
        auto sink = makeDecompressionSink(CompressionAlgo::brotli, output);
        auto buffered = dynamic_cast<BufferedSink *>(sink.get());
        ASSERT_NE(buffered, nullptr);
        for (size_t i = 0; i < size; ++i) {
            ASSERT_NO_THROW({
                (*sink)(std::string_view(compressed).substr(i, 1));
                // Deliver each byte to the decoder instead of buffering it until finish().
                buffered->flush();
            });
        }
        if (size < compressed.size()) {
            ASSERT_THROW(sink->finish(), CompressionError);
        } else {
            ASSERT_NO_THROW(sink->finish());
            ASSERT_EQ(output.s, input);
        }
    }
}

TEST_P(CompressionDecompressionTest, roundtripsWithSourceAndSink)
{
    StringSink strSink;
    auto decompressionSink = makeDecompressionSink(GetParam(), strSink);
    auto sink = makeCompressionSink(GetParam(), *decompressionSink);

    (*sink)(dummyInput);
    sink->finish();
    decompressionSink->finish();

    ASSERT_EQ(strSink.s.c_str(), dummyInput);
}

TEST(DecompressionSink, abandonCoroutine)
{
    StringSink strSink;
    auto decompressionSink = makeDecompressionSink(CompressionAlgo::bzip2, strSink);
    (*decompressionSink)("BZh");
    /* Abandon the coroutine. It will be unwound via forced_unwind. */
    decompressionSink.reset();
}

TEST_P(CompressionDecompressionTest, failingSink)
{
    /* Like a full disk: every write fails, including the ones made while the compression sink is being destroyed. */
    struct FailingSink : Sink
    {
        void operator()(std::string_view data) override
        {
            throw SysError(ENOSPC, "write of %d bytes", data.size());
        }
    };

    /* Make the input incompressible enough to produce output before finish(). */
    using Ranqd1 = std::linear_congruential_engine<
        std::uint32_t,
        /*a=*/1664525,
        /*c=*/1013904223,
        0>;

    std::string input(1024 * 1024, 0);
    Ranqd1 engine;
    std::generate_n(input.begin(), input.size(), [&]() -> unsigned char { return engine() >> 24; });

    FailingSink failingSink;
    ASSERT_THROW(
        {
            auto sink = makeCompressionSink(GetParam(), failingSink);
            (*sink)(input);
            sink->finish();
        },
        SysError);
}

TEST_P(CompressionDecompressionTest, compressionSource)
{
    auto source = sinkToSource([](Sink & sink) {
        auto compressionSink = makeCompressionSink(GetParam(), sink);
        std::mt19937 engine;
        engine.seed(13);
        for (int i = 0; i < 1024 * 1024; ++i) {
            char c = static_cast<unsigned char>(engine());
            (*compressionSink)(std::string_view(&c, 1));
        }
        compressionSink->finish();
    });

    StringSink sink;
    source->drainInto(sink);
    ASSERT_FALSE(sink.s.empty());
}

#if !NIX_ASAN_ENABLED

TEST(CompressionSink, abandonedCompressionSource)
{
    bool caught = false;
    auto source = sinkToSource([&](Sink & sink) {
        auto compressionSink = makeCompressionSink(CompressionAlgo::bzip2, sink);
        std::mt19937 engine;
        engine.seed(67);
        try {
            /* Feed just enough to emit a frame. */
            while (true) {
                char c = static_cast<unsigned char>(engine());
                (*compressionSink)(std::string_view(&c, 1));
            }
        } catch (boost::context::detail::forced_unwind & e) {
            caught = true;
            throw;
        }
        /* Will never be reached. */
        unreachable();
    });

    /* Read just the bzip2 magic. */
    std::array<char, 3> magic;
    source->read(magic.data(), magic.size());
    ASSERT_EQ(std::string_view(magic), "BZh");
    ASSERT_FALSE(caught);

    /* Drop the coroutine on the floor. */
    source.reset();
    ASSERT_TRUE(caught);
}

#endif

INSTANTIATE_TEST_SUITE_P(
    CompressionDecompression,
    CompressionDecompressionTest,
    ::testing::Values(
        CompressionAlgo::none,
        CompressionAlgo::xz,
        CompressionAlgo::bzip2,
        CompressionAlgo::brotli,
        CompressionAlgo::zstd),
    [](const ::testing::TestParamInfo<CompressionAlgo> & info) { return showCompressionAlgo(info.param); });

TEST(decompress, decompressNoneCompressed)
{
    auto str = "slfja;sljfklsa;jfklsjfkl;sdjfkl;sadjfkl;sdjf;lsdfjsadlf";
    auto o = decompress(CompressionAlgo::none, str);

    ASSERT_EQ(o, str);
}

TEST(decompress, decompressZstdCompressedParallel)
{
    auto str = "slfja;sljfklsa;jfklsjfkl;sdjfkl;sadjfkl;sdjf;lsdfjsadlf";
    auto o = decompress(CompressionAlgo::zstd, compress(CompressionAlgo::zstd, str, {.parallel = true}));

    ASSERT_EQ(o, str);
}

TEST(decompress, decompressZstdMultiFrameLargeInput)
{
    // Create input larger than the 16 MiB frame boundary to exercise
    // multi-frame emission.
    std::string str(20 * 1024 * 1024, 'x');
    for (size_t i = 0; i < str.size(); i += 997)
        str[i] = 'y'; // add some variation
    auto compressed = compress(CompressionAlgo::zstd, str);
    auto o = decompress(CompressionAlgo::zstd, compressed);

    ASSERT_EQ(o, str);
}

TEST(compress, zstdExactFrameBoundary)
{
    // Input exactly equal to the 16 MiB frame boundary should not
    // emit a trailing zero-content frame.
    std::string str(16 * 1024 * 1024, 'z');
    auto compressed = compress(CompressionAlgo::zstd, str);
    auto o = decompress(CompressionAlgo::zstd, compressed);
    ASSERT_EQ(o, str);

    // Verify there is exactly one frame by checking that
    // the first frame's compressed size equals the total size.
    size_t frameSize = ZSTD_findFrameCompressedSize(compressed.data(), compressed.size());
    ASSERT_FALSE(ZSTD_isError(frameSize));
    ASSERT_EQ(frameSize, compressed.size());
}

static size_t countZstdFrames(std::string_view compressed)
{
    size_t frames = 0;
    const char * data = compressed.data();
    size_t remaining = compressed.size();
    while (remaining > 0) {
        size_t frameSize = ZSTD_findFrameCompressedSize(data, remaining);
        EXPECT_FALSE(ZSTD_isError(frameSize));
        if (ZSTD_isError(frameSize) || frameSize == 0)
            break;
        data += frameSize;
        remaining -= frameSize;
        ++frames;
    }
    return frames;
}

TEST(compress, zstdCustomFrameSize)
{
    std::string str(2500, 'x');
    for (size_t i = 0; i < str.size(); i += 37)
        str[i] = 'y';

    auto compressed = compress(CompressionAlgo::zstd, str, {.parallel = true, .zstdFrameSize = 1000});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), str);
    ASSERT_EQ(countZstdFrames(compressed), 3u);
}

TEST(compress, zstdCustomFrameSizeExactBoundary)
{
    std::string twoFrames(2000, 'x');
    auto compressed = compress(CompressionAlgo::zstd, twoFrames, {.zstdFrameSize = 1000});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), twoFrames);
    ASSERT_EQ(countZstdFrames(compressed), 2u);

    std::string oneFrame(1000, 'x');
    compressed = compress(CompressionAlgo::zstd, oneFrame, {.zstdFrameSize = 1000});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), oneFrame);
    ASSERT_EQ(countZstdFrames(compressed), 1u);
}

TEST(compress, zstdZeroFrameSizeWritesSingleFrame)
{
    std::string str(20 * 1024 * 1024, 'x');
    for (size_t i = 0; i < str.size(); i += 997)
        str[i] = 'y';

    auto compressed = compress(CompressionAlgo::zstd, str, {.zstdFrameSize = 0});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), str);
    ASSERT_EQ(countZstdFrames(compressed), 1u);
}

TEST(compress, zstdZeroFrameSizeEmptyInput)
{
    auto compressed = compress(CompressionAlgo::zstd, "", {.zstdFrameSize = 0});
    ASSERT_FALSE(compressed.empty());
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), "");
    ASSERT_EQ(countZstdFrames(compressed), 1u);
}

TEST(compress, zstdLongDistanceMatching)
{
    std::mt19937 engine{123};
    std::string block(1024 * 1024, '\0');
    for (auto & c : block)
        c = static_cast<char>(engine());
    std::string gap(4 * 1024 * 1024, '\0');
    for (auto & c : gap)
        c = static_cast<char>(engine());
    std::string str = block + gap + block;

    auto compressed = compress(CompressionAlgo::zstd, str, {.zstdFrameSize = 0, .zstdLong = 25});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), str);

    // Long-distance matching should find the repeated block across the
    // gap that is larger than zstd's default window.
    auto withoutLong = compress(CompressionAlgo::zstd, str, {.zstdFrameSize = 0});
    ASSERT_LT(compressed.size(), withoutLong.size());

    ZSTD_frameHeader header;
    ASSERT_FALSE(ZSTD_isError(ZSTD_getFrameHeader(&header, compressed.data(), compressed.size())));
    ASSERT_EQ(header.windowSize, uint64_t{1} << 25);
}

TEST(compress, zstdLongDistanceMatchingWindowLogIsCapped)
{
    std::string str(1024 * 1024, 'x');
    auto compressed = compress(CompressionAlgo::zstd, str, {.zstdFrameSize = 0, .zstdLong = zstdMaxWindowLog + 1});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), str);

    ZSTD_frameHeader header;
    ASSERT_FALSE(ZSTD_isError(ZSTD_getFrameHeader(&header, compressed.data(), compressed.size())));
    ASSERT_EQ(header.windowSize, uint64_t{1} << zstdMaxWindowLog);
}

TEST(compress, zstdLongDistanceMatchingMaxWindowLog)
{
    auto compressed = compress(CompressionAlgo::zstd, "hello", {.zstdFrameSize = 0, .zstdLong = zstdMaxWindowLog});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), "hello");

    ZSTD_frameHeader header;
    ASSERT_FALSE(ZSTD_isError(ZSTD_getFrameHeader(&header, compressed.data(), compressed.size())));
    ASSERT_EQ(header.windowSize, uint64_t{1} << zstdMaxWindowLog);
}

TEST(compress, zstdLongDistanceMatchingRejectsSmallWindowLog)
{
    ASSERT_THROW(compress(CompressionAlgo::zstd, "hello", {.zstdLong = zstdMinWindowLog - 1}), CompressionError);
}

TEST(compress, zstdLongDistanceMatchingMinimumWindowLog)
{
    auto compressed = compress(CompressionAlgo::zstd, "hello", {.zstdFrameSize = 0, .zstdLong = zstdMinWindowLog});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), "hello");
}

TEST(compress, zstdLongDistanceMatchingStreamingParallel)
{
    std::mt19937 engine{789};
    std::string str(16 * 1024 * 1024, '\0');
    for (auto & c : str)
        c = static_cast<char>(engine());

    auto compressed = compress(CompressionAlgo::zstd, str, {.parallel = true, .zstdFrameSize = 0, .zstdLong = 24});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), str);
    ASSERT_EQ(countZstdFrames(compressed), 1u);

    ZSTD_frameHeader header;
    ASSERT_FALSE(ZSTD_isError(ZSTD_getFrameHeader(&header, compressed.data(), compressed.size())));
    ASSERT_EQ(header.windowSize, uint64_t{1} << 24);
}

TEST(compress, zstdLongDistanceMatchingAcrossMultipleFrames)
{
    std::mt19937 engine{456};
    std::string block(1024 * 1024, '\0');
    for (auto & c : block)
        c = static_cast<char>(engine());
    std::string gap(3 * 1024 * 1024, '\0');
    for (auto & c : gap)
        c = static_cast<char>(engine());
    std::string tail(5 * 1024 * 1024, '\0');
    for (auto & c : tail)
        c = static_cast<char>(engine());
    std::string str = block + gap + block + tail;

    constexpr uint64_t frameSize = 8 * 1024 * 1024;
    auto compressed =
        compress(CompressionAlgo::zstd, str, {.parallel = true, .zstdFrameSize = frameSize, .zstdLong = 23});
    ASSERT_EQ(decompress(CompressionAlgo::zstd, compressed), str);
    ASSERT_EQ(countZstdFrames(compressed), 2u);

    auto withoutLong = compress(CompressionAlgo::zstd, str, {.parallel = true, .zstdFrameSize = frameSize});
    ASSERT_LT(compressed.size(), withoutLong.size());
}

/* ----------------------------------------------------------------------------
 * compression sinks
 * --------------------------------------------------------------------------*/

TEST(makeCompressionSink, noneSinkDoesNothingToInput)
{
    StringSink strSink;
    auto inputString = "slfja;sljfklsa;jfklsjfkl;sdjfkl;sadjfkl;sdjf;lsdfjsadlf";
    auto sink = makeCompressionSink(CompressionAlgo::none, strSink);
    (*sink)(inputString);
    sink->finish();

    ASSERT_STREQ(strSink.s.c_str(), inputString);
}

} // namespace nix
