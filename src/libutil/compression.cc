#include "nix/util/compression.hh"
#include "nix/util/signals.hh"
#include "nix/util/tarfile.hh"
#include "nix/util/logging.hh"
#include "nix/util/current-process.hh"

#include <archive.h>
#include <archive_entry.h>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <limits>

#include <brotli/decode.h>
#include <brotli/encode.h>

/* `ZSTD_getCParams` is needed to know the default window log for a
   compression level. It is exported by shared libzstd builds. */
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#undef ZSTD_STATIC_LINKING_ONLY
#include <thread>

namespace nix {

void CompressionError::anchor() {}

void CompressionSink::anchor() {}

static const int COMPRESSION_LEVEL_DEFAULT = -1;

uint32_t zstdDefaultWindowLog(int level)
{
    auto effectiveLevel = level == COMPRESSION_LEVEL_DEFAULT ? ZSTD_CLEVEL_DEFAULT : level;
    return ZSTD_getCParams(effectiveLevel, 0, 0).windowLog;
}

void warnIfZstdFrameSizeSmallerThanWindow(uint64_t frameSize, uint32_t windowLog)
{
    static std::atomic<bool> warned{false};
    if (windowLog == 0 || frameSize == 0)
        return;
    auto windowSize = uint64_t{1} << windowLog;
    if (frameSize < windowSize && !warned.exchange(true))
        warn(
            "zstd frame size (%d bytes) is smaller than the long-distance matching window (%d bytes), "
            "so the window cannot be fully used; consider using a frame size of 0 or at least the window size",
            frameSize,
            windowSize);
}

void warnIfZstdWindowLogSmallerThanDefault(uint32_t windowLog, int level)
{
    static std::atomic<bool> warned{false};
    if (windowLog == 0)
        return;
    auto effectiveLevel = level == COMPRESSION_LEVEL_DEFAULT ? ZSTD_CLEVEL_DEFAULT : level;
    auto defaultWindowLog = zstdDefaultWindowLog(effectiveLevel);
    if (windowLog < defaultWindowLog && !warned.exchange(true))
        warn(
            "zstd-long value %u is smaller than the default window log (%u) for compression level %d "
            "and will reduce the compression window",
            windowLog,
            defaultWindowLog,
            effectiveLevel);
}

namespace {

// Don't feed brotli too much at once.
struct ChunkedCompressionSink : CompressionSink
{
    uint8_t outbuf[32 * 1024];

    void writeUnbuffered(std::string_view data) override
    {
        const size_t CHUNK_SIZE = sizeof(outbuf) << 2;
        while (!data.empty()) {
            size_t n = std::min(CHUNK_SIZE, data.size());
            writeInternal(data.substr(0, n));
            data.remove_prefix(n);
        }
    }

    virtual void writeInternal(std::string_view data) = 0;
};

struct ArchiveDecompressionSource : Source
{
    std::unique_ptr<TarArchive> archive;
    Source & src;
    CompressionAlgo compressionMethod;

    ArchiveDecompressionSource(Source & src, CompressionAlgo compressionMethod)
        : src(src)
        , compressionMethod(compressionMethod)
    {
    }

    ~ArchiveDecompressionSource() override {}

    size_t read(char * data, size_t len) override
    {
        struct archive_entry * ae;
        if (!archive) {
            archive = std::make_unique<TarArchive>(src, /*raw=*/true, compressionMethod);
            archive->check(archive_read_next_header(this->archive->archive, &ae), "failed to read header (%s)");
            if (archive_filter_count(this->archive->archive) < 2) {
                throw CompressionError("input compression not recognized");
            }
        }
        ssize_t result = archive_read_data(this->archive->archive, data, len);
        if (result > 0)
            return result;
        if (result == 0) {
            throw EndOfFile("reached end of compressed file");
        }
        this->archive->check(result, "failed to read compressed data (%s)");
        return result;
    }
};

/* Algorithms whose *compression* is handled by libarchive.  zstd is
   intentionally absent: ZstdMultiFrameCompressionSink compresses it
   directly so the output is split into independent frames; zstd
   *decompression* is still handled by libarchive via
   ArchiveDecompressionSource. */
#define NIX_FOR_EACH_LA_ALGO(MACRO) \
    MACRO(bzip2)                    \
    MACRO(compress)                 \
    MACRO(grzip)                    \
    MACRO(gzip)                     \
    MACRO(lrzip)                    \
    MACRO(lz4)                      \
    MACRO(lzip)                     \
    MACRO(lzma)                     \
    MACRO(lzop)                     \
    MACRO(xz)

struct ArchiveCompressionSink : CompressionSink
{
    Sink & nextSink;
    struct archive * archive;
    /* Exception thrown by `nextSink`. Once set, no more data is written to `nextSink`. */
    std::exception_ptr writeException;

    ArchiveCompressionSink(
        Sink & nextSink, CompressionAlgo method, bool parallel, int level = COMPRESSION_LEVEL_DEFAULT)
        : nextSink(nextSink)
    {
        archive = archive_write_new();
        if (!archive)
            throw Error("failed to initialize libarchive");

        auto [addFilter, format] = [method]() -> std::pair<int (*)(struct archive *), const char *> {
            switch (method) {
            case CompressionAlgo::none:
            case CompressionAlgo::brotli:
            case CompressionAlgo::zstd:
                unreachable();
#define NIX_DEF_LA_ALGO_CASE(algo) \
    case CompressionAlgo::algo:    \
        return {archive_write_add_filter_##algo, #algo};
                NIX_FOR_EACH_LA_ALGO(NIX_DEF_LA_ALGO_CASE)
#undef NIX_DEF_LA_ALGO_CASE
            }
            unreachable();
        }();

        check(addFilter(archive), "couldn't initialize compression (%s)");
        check(archive_write_set_format_raw(archive));
        if (parallel)
            check(archive_write_set_filter_option(archive, format, "threads", "0"));
        if (level != COMPRESSION_LEVEL_DEFAULT)
            check(archive_write_set_filter_option(archive, format, "compression-level", std::to_string(level).c_str()));
        // disable internal buffering
        check(archive_write_set_bytes_per_block(archive, 0));
        // disable output padding
        check(archive_write_set_bytes_in_last_block(archive, 1));
        open();
    }

    ArchiveCompressionSink(ArchiveCompressionSink &&) = delete;
    ArchiveCompressionSink(const ArchiveCompressionSink &) = delete;
    ArchiveCompressionSink & operator=(ArchiveCompressionSink &&) = delete;
    ArchiveCompressionSink & operator=(const ArchiveCompressionSink &) = delete;

    ~ArchiveCompressionSink() override
    {
        if (archive)
            archive_write_free(archive);
    }

    void finish() override
    {
        flush();
        check(archive_write_close(archive));
    }

    void check(int err, FormatString<1> reason = "failed to compress (%s)")
    {
        if (err == ARCHIVE_EOF)
            throw EndOfFile("reached end of archive");
        else if (err != ARCHIVE_OK) {
            if (writeException)
                /* Throw a copy of the exception. */
                rethrowExceptionCopy(writeException);
            throw Error(reason, archive_error_string(this->archive));
        }
    }

    void writeUnbuffered(std::string_view data) override
    {
        ssize_t result = archive_write_data(archive, data.data(), data.length());
        if (result <= 0)
            check(result);
    }

private:
    void open()
    {
        check(archive_write_open(archive, this, nullptr, ArchiveCompressionSink::callback_write, nullptr));
        auto ae = archive_entry_new();
        archive_entry_set_filetype(ae, AE_IFREG);
        check(archive_write_header(archive, ae));
        archive_entry_free(ae);
    }

    /* Exceptions must not propagate through libarchive. Also, `archive_write_free()` in the destructor flushes
       pending output through this callback, which must not throw. So we record the exception and rethrow it in
       `check()`. */
    static ssize_t callback_write(struct archive * archive, void * _self, const void * buffer, size_t length) noexcept
    {
        auto self = (ArchiveCompressionSink *) _self;
        if (self->writeException)
            return ARCHIVE_FATAL;
        try {
            self->nextSink({(const char *) buffer, length});
            return length;
        } catch (...) {
            self->writeException = std::current_exception();
            return ARCHIVE_FATAL;
        }
    }
};

struct NoneSink : CompressionSink
{
    Sink & nextSink;

    NoneSink(Sink & nextSink, int level = COMPRESSION_LEVEL_DEFAULT)
        : nextSink(nextSink)
    {
        if (level != COMPRESSION_LEVEL_DEFAULT)
            warn("requested compression level '%d' not supported by compression method 'none'", level);
    }

    void finish() override
    {
        flush();
    }

    void writeUnbuffered(std::string_view data) override
    {
        nextSink(data);
    }
};

struct BrotliDecompressionSink : ChunkedCompressionSink
{
    Sink & nextSink;
    BrotliDecoderState * state;
    bool finished = false;

    BrotliDecompressionSink(Sink & nextSink)
        : nextSink(nextSink)
    {
        state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
        if (!state)
            throw CompressionError("unable to initialize brotli decoder");
    }

    BrotliDecompressionSink(BrotliDecompressionSink &&) = delete;
    BrotliDecompressionSink(const BrotliDecompressionSink &) = delete;
    BrotliDecompressionSink & operator=(BrotliDecompressionSink &&) = delete;
    BrotliDecompressionSink & operator=(const BrotliDecompressionSink &) = delete;

    ~BrotliDecompressionSink()
    {
        BrotliDecoderDestroyInstance(state);
    }

    void finish() override
    {
        flush();
        /* Like the libarchive-based decompressors (which enable
           `archive_read_support_format_empty`), treat completely empty
           input as an empty stream rather than a truncated one. */
        if (!BrotliDecoderIsUsed(state))
            return;
        writeInternal({});
    }

    /**
     * @param data Chunk of data to feed to brotli. A default constructed std::string_view
     *             serves as the EOF indicator.
     */
    void writeInternal(std::string_view data) override
    {
        auto next_in = (const uint8_t *) data.data();
        size_t avail_in = data.size();
        uint8_t * next_out = outbuf;
        size_t avail_out = sizeof(outbuf);

        while (!finished && (!data.data() || avail_in)) {
            checkInterrupt();

            auto result = BrotliDecoderDecompressStream(state, &avail_in, &next_in, &avail_out, &next_out, nullptr);
            if (result == BROTLI_DECODER_RESULT_ERROR)
                throw CompressionError("error while decompressing brotli file");
            /* If we are in finish(), barf on incomplete inputs. */
            if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT && !data.data())
                throw CompressionError("truncated brotli file");

            if (avail_out < sizeof(outbuf) || avail_in == 0) {
                nextSink({(char *) outbuf, sizeof(outbuf) - avail_out});
                next_out = outbuf;
                avail_out = sizeof(outbuf);
            }

            finished = BrotliDecoderIsFinished(state);
        }
    }
};

} // namespace

std::string decompress(CompressionAlgo method, std::string_view in)
{
    StringSink ssink;
    auto sink = makeDecompressionSink(method, ssink);
    (*sink)(in);
    sink->finish();
    return std::move(ssink.s);
}

std::unique_ptr<FinishSink> makeDecompressionSink(CompressionAlgo method, Sink & nextSink)
{
    if (method == CompressionAlgo::none)
        return std::make_unique<NoneSink>(nextSink);
    else if (method == CompressionAlgo::brotli)
        return std::make_unique<BrotliDecompressionSink>(nextSink);
    else
        return sourceToSink([method, &nextSink](Source & source) {
            auto decompressionSource = std::make_unique<ArchiveDecompressionSource>(source, method);
            decompressionSource->drainInto(nextSink);
        });
}

namespace {

struct BrotliCompressionSink : ChunkedCompressionSink
{
    Sink & nextSink;
    uint8_t outbuf[BUFSIZ];
    BrotliEncoderState * state;
    bool finished = false;

    BrotliCompressionSink(Sink & nextSink)
        : nextSink(nextSink)
    {
        state = BrotliEncoderCreateInstance(nullptr, nullptr, nullptr);
        if (!state)
            throw CompressionError("unable to initialise brotli encoder");
    }

    ~BrotliCompressionSink()
    {
        BrotliEncoderDestroyInstance(state);
    }

    void finish() override
    {
        flush();
        writeInternal({});
    }

    void writeInternal(std::string_view data) override
    {
        auto next_in = (const uint8_t *) data.data();
        size_t avail_in = data.size();
        uint8_t * next_out = outbuf;
        size_t avail_out = sizeof(outbuf);

        while (!finished && (!data.data() || avail_in)) {
            checkInterrupt();

            if (!BrotliEncoderCompressStream(
                    state,
                    data.data() ? BROTLI_OPERATION_PROCESS : BROTLI_OPERATION_FINISH,
                    &avail_in,
                    &next_in,
                    &avail_out,
                    &next_out,
                    nullptr))
                throw CompressionError("error while compressing brotli compression");

            if (avail_out < sizeof(outbuf) || avail_in == 0) {
                nextSink({(const char *) outbuf, sizeof(outbuf) - avail_out});
                next_out = outbuf;
                avail_out = sizeof(outbuf);
            }

            finished = BrotliEncoderIsFinished(state);
        }
    }
};

/**
 * Zstd compression that cuts a new frame every `zstdFrameSize` bytes
 * of uncompressed input.  The result is a concatenation of independent
 * frames, which any conformant zstd decoder (RFC 8878 §3.1) handles
 * transparently — including libarchive's, which is what the nix
 * substituter path uses for decompression.  Because each frame is
 * independent and carries its decompressed size, a parallel decoder
 * can split work across them.
 *
 * The default frame size is 16 MiB of input.  zstd's window size is
 * level-dependent (~2 MiB at the default level 3, up to 8 MiB at
 * higher levels), so the ratio loss from not being able to reference
 * across a frame boundary is small.  16 MiB gives ~700 frames for the
 * biggest NARs, which is ample parallelism and lets a decoder start
 * work before the whole blob is downloaded.
 *
 * A frame size of 0 encodes the entire input as a single frame.  In
 * that case input is streamed through the encoder instead of being
 * buffered, because buffering an entire NAR in memory is not viable.
 * Frames produced this way do not carry a `Frame_Content_Size` field.
 */
struct ZstdMultiFrameCompressionSink : CompressionSink
{
    Sink & nextSink;
    std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> cctx{nullptr, ZSTD_freeCCtx};
    std::vector<char> outbuf;
    /**
     * Input buffer for the current frame.  We accumulate a full
     * frame's worth before compressing so we can set an exact
     * `ZSTD_CCtx_setPledgedSrcSize` — that writes `Frame_Content_Size`
     * into the frame header, allowing a parallel decoder to compute
     * each frame's output offset up front.
     */
    std::vector<char> inbuf;
    bool emittedAnyFrame = false;
    uint64_t bytesPerFrame;

    ZstdMultiFrameCompressionSink(Sink & nextSink, const CompressionOptions & options)
        : nextSink(nextSink)
        , outbuf(ZSTD_CStreamOutSize())
        , bytesPerFrame(options.zstdFrameSize)
    {
        if constexpr (sizeof(size_t) < sizeof(uint64_t)) {
            if (bytesPerFrame > static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
                throw CompressionError("zstd frame size is too large for this platform");
        }
        if (bytesPerFrame > 0)
            inbuf.reserve(std::min<uint64_t>(bytesPerFrame, zstdDefaultFrameSize));
        cctx.reset(ZSTD_createCCtx());
        if (!cctx)
            throw CompressionError("unable to initialise zstd encoder");
        if (options.level != COMPRESSION_LEVEL_DEFAULT)
            checkZstd(ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_compressionLevel, options.level));
        if (options.zstdLong != 0) {
            if (options.zstdLong < zstdMinWindowLog)
                throw CompressionError(
                    "zstd long-distance matching window log must be at least %u (got %u)",
                    zstdMinWindowLog,
                    options.zstdLong);
            auto windowLog = options.zstdLong;
            if (windowLog > zstdMaxWindowLog) {
                static std::atomic<bool> warned{false};
                if (!warned.exchange(true))
                    warn(
                        "zstd-long value %u exceeds the maximum window log accepted by stock zstd decoders; "
                        "clamping to %u",
                        options.zstdLong,
                        zstdMaxWindowLog);
                windowLog = zstdMaxWindowLog;
            }
            warnIfZstdWindowLogSmallerThanDefault(windowLog, options.level);
            warnIfZstdFrameSizeSmallerThanWindow(bytesPerFrame, windowLog);
            checkZstd(ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_enableLongDistanceMatching, 1));
            checkZstd(ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_windowLog, (int) windowLog));
        }
        if (options.parallel) {
            unsigned ncpu = getMaxCPU();
            if (ncpu == 0)
                ncpu = std::thread::hardware_concurrency();
            /* Cap nbWorkers: zstd's MT engine splits each frame into
               per-worker jobs.  With 16 MiB frames, more than ~4
               workers yields diminishing returns (< 4 MiB per worker)
               and the thread synchronisation overhead can make
               compression slower than single-threaded. */
            if (ncpu > 4)
                ncpu = 4;
            if (ncpu > 1)
                /* Don't checkZstd(): if libzstd was built without
                   ZSTD_MULTITHREAD this returns an error, but per the
                   zstd docs the parameter is simply ignored and
                   compression falls back to single-threaded. */
                ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_nbWorkers, ncpu);
        }
    }

    void checkZstd(size_t ret)
    {
        if (ZSTD_isError(ret))
            throw CompressionError("zstd error: %s", ZSTD_getErrorName(ret));
    }

    /**
     * Feed `data` to the compressor, looping until the compressor has
     * consumed all of it (and, when ending a frame, flushed all output).
     */
    void compressStream(std::string_view data, ZSTD_EndDirective directive)
    {
        ZSTD_inBuffer in = {data.data(), data.size(), 0};
        for (;;) {
            checkInterrupt();
            ZSTD_outBuffer out = {outbuf.data(), outbuf.size(), 0};
            size_t remaining = ZSTD_compressStream2(cctx.get(), &out, &in, directive);
            checkZstd(remaining);
            if (out.pos > 0)
                nextSink({outbuf.data(), out.pos});
            if (in.pos < in.size)
                continue;
            if (directive == ZSTD_e_continue || remaining == 0)
                break;
        }
    }

    /**
     * Compress all of `inbuf` as one complete frame, pledged at its
     * exact size so `Frame_Content_Size` lands in the header.
     */
    void emitFrame()
    {
        checkZstd(ZSTD_CCtx_reset(cctx.get(), ZSTD_reset_session_only));
        checkZstd(ZSTD_CCtx_setPledgedSrcSize(cctx.get(), inbuf.size()));
        compressStream(std::string_view{inbuf.data(), inbuf.size()}, ZSTD_e_end);
        inbuf.clear();
        emittedAnyFrame = true;
    }

    void writeUnbuffered(std::string_view data) override
    {
        if (bytesPerFrame == 0) {
            compressStream(data, ZSTD_e_continue);
            return;
        }

        while (!data.empty()) {
            uint64_t room = bytesPerFrame - inbuf.size();
            size_t n = (room < data.size()) ? room : data.size();

            inbuf.insert(inbuf.end(), data.data(), data.data() + n);
            data.remove_prefix(n);

            if (inbuf.size() >= bytesPerFrame)
                emitFrame();
        }
    }

    void finish() override
    {
        flush();
        if (bytesPerFrame == 0) {
            /* End the single frame. This also emits a valid empty frame
               if we never wrote anything. */
            compressStream({}, ZSTD_e_end);
            return;
        }
        /* Emit the trailing partial frame, or an empty frame if we
           never wrote anything — the output must contain at least one
           frame header to be valid zstd (otherwise the libarchive
           decoder chokes on round-tripped empty input). */
        if (!inbuf.empty() || !emittedAnyFrame)
            emitFrame();
    }
};

} // namespace

ref<CompressionSink> makeCompressionSink(CompressionAlgo method, Sink & nextSink, CompressionOptions options)
{
    switch (method) {
    case CompressionAlgo::none:
        return make_ref<NoneSink>(nextSink);
    case CompressionAlgo::brotli:
        return make_ref<BrotliCompressionSink>(nextSink);
    case CompressionAlgo::zstd:
        return make_ref<ZstdMultiFrameCompressionSink>(nextSink, options);
        /* Everything else is supported via libarchive. */
#define NIX_DEF_LA_ALGO_CASE(algo) case CompressionAlgo::algo:
        NIX_FOR_EACH_LA_ALGO(NIX_DEF_LA_ALGO_CASE)
        return make_ref<ArchiveCompressionSink>(nextSink, method, options.parallel, options.level);
#undef NIX_DEF_LA_ALGO_CASE
    }
    unreachable();
}

ref<CompressionSink> makeCompressionSink(CompressionAlgo method, Sink & nextSink, const bool parallel, int level)
{
    return makeCompressionSink(method, nextSink, CompressionOptions{.parallel = parallel, .level = level});
}

std::string compress(CompressionAlgo method, std::string_view in, CompressionOptions options)
{
    StringSource source(in);
    return compress(method, source, options);
}

std::string compress(CompressionAlgo method, std::string_view in, const bool parallel, int level)
{
    return compress(method, in, CompressionOptions{.parallel = parallel, .level = level});
}

std::string compress(CompressionAlgo method, Source & in, CompressionOptions options)
{
    StringSink ssink;
    auto sink = makeCompressionSink(method, ssink, options);
    in.drainInto(*sink);
    sink->finish();
    return std::move(ssink.s);
}

std::string compress(CompressionAlgo method, Source & in, const bool parallel, int level)
{
    return compress(method, in, CompressionOptions{.parallel = parallel, .level = level});
}

} // namespace nix
