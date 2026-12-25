#pragma once
///@file

#include "nix/util/ref.hh"
#include "nix/util/types.hh"
#include "nix/util/serialise.hh"
#include "nix/util/compression-algo.hh"

#include <string>

namespace nix {

class CompressionSink : public BufferedSink, public FinishSink
{
    void anchor() override;

public:
    using BufferedSink::operator();
    using BufferedSink::writeUnbuffered;
    using FinishSink::finish;
};

/** The default number of uncompressed bytes per zstd frame. */
inline constexpr uint64_t zstdDefaultFrameSize = 16 * 1024 * 1024;

/** The smallest window log accepted by zstd. */
inline constexpr uint32_t zstdMinWindowLog = 10;

/** The largest window log stock zstd decoders accept (a 128 MiB window). */
inline constexpr uint32_t zstdMaxWindowLog = 27;

/**
 * The default window log used by zstd for the given compression level,
 * or -1 for zstd's default level.
 */
uint32_t zstdDefaultWindowLog(int level);

/**
 * Emit a warning (at most once per process) if a non-zero zstd frame
 * size is smaller than a long-distance matching window.
 */
void warnIfZstdFrameSizeSmallerThanWindow(uint64_t frameSize, uint32_t windowLog);

/**
 * Emit a warning (at most once per process) if a zstd long-distance
 * matching window log is smaller than the default window log for the
 * compression level.
 */
void warnIfZstdWindowLogSmallerThanDefault(uint32_t windowLog, int level);

struct CompressionOptions
{
    /**
     * Use multiple threads where the compression method supports it.
     */
    bool parallel = false;

    /**
     * The preset compression level, or -1 for the method's default.
     */
    int level = -1;

    /**
     * For zstd, the number of uncompressed bytes per frame. A value of
     * 0 encodes the whole input as a single frame.
     */
    uint64_t zstdFrameSize = zstdDefaultFrameSize;

    /**
     * For zstd, enable long-distance matching with this window log
     * (base-2 logarithm of the window size). A value of 0 disables
     * long-distance matching.
     */
    uint32_t zstdLong = 0;
};

std::string decompress(CompressionAlgo method, std::string_view in);

std::unique_ptr<FinishSink> makeDecompressionSink(CompressionAlgo method, Sink & nextSink);

std::string compress(CompressionAlgo method, std::string_view in, CompressionOptions options);

std::string compress(CompressionAlgo method, std::string_view in, const bool parallel = false, int level = -1);

std::string compress(CompressionAlgo method, Source & in, CompressionOptions options);

std::string compress(CompressionAlgo method, Source & in, const bool parallel = false, int level = -1);

ref<CompressionSink> makeCompressionSink(CompressionAlgo method, Sink & nextSink, CompressionOptions options);

ref<CompressionSink>
makeCompressionSink(CompressionAlgo method, Sink & nextSink, const bool parallel = false, int level = -1);

MakeError(CompressionError, Error);

} // namespace nix
