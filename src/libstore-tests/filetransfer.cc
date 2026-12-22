#include <gtest/gtest.h>

#include "nix/store/filetransfer.hh"
#include "nix/util/file-system.hh"
#include "nix/util/processes.hh"
#include "nix/store/tests/libstore-network.hh"

namespace nix {

class FileTransferTest : public testing::LibStoreNetworkTest
{};

TEST_F(FileTransferTest, http1QueueSizeEqualToNumberOfConnections)
{
    const auto script = OS_STR(R"(
import os, sys, time
from http.server import ThreadingHTTPServer, SimpleHTTPRequestHandler

class Handler(SimpleHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def do_GET(self):
        time.sleep(2)
        body = b"something"
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(b"something")

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
# Write to the portfile.
print(server.server_address[1], flush=True)
# Signal startup completion.
os.close(1)
# To the actual serving.
server.serve_forever()
)");

    Pipe portfile;
    portfile.create();

    Pid serverPid = spawnProgram(
        {
            .program = OS_STR("python3"),
            .lookupPath = true,
            .args = {OS_STR("-u"), OS_STR("-c"), script},
        },
        std::to_array<FdRedirection>({
            {.from = portfile.writeSide.get(), .to = FdRedirection::stdOut},
        }));

    portfile.writeSide.close();
    uint16_t port = string2Int<uint16_t>(chomp(drainFD(portfile.readSide.get()))).value();

    FileTransferSettings settings;
    settings.connectTimeout = 1;
    settings.httpConnections = 1;
    settings.enableHttp2 = false;
    settings.enableHttp3 = false;
    auto fileTransfer = makeFileTransfer(settings);
    auto url = fmt("http://127.0.0.1:%d", port);
    auto future1 = fileTransfer->enqueueFileTransfer({url});
    auto future2 = fileTransfer->enqueueFileTransfer({url});
    auto res1 = future1.get().data;
    auto res2 = future2.get().data;
    EXPECT_EQ(res1, "something");
    EXPECT_EQ(res2, "something");
}

namespace {

/**
 * Spawn a tiny local Python HTTP/1.1 server and return (pid, port).
 */
std::pair<Pid, uint16_t> spawnHttpServer(const OsString & script)
{
    Pipe portfile;
    portfile.create();

    Pid serverPid = spawnProgram(
        {
            .program = OS_STR("python3"),
            .lookupPath = true,
            .args = {OS_STR("-u"), OS_STR("-c"), script},
        },
        std::to_array<FdRedirection>({
            {.from = portfile.writeSide.get(), .to = FdRedirection::stdOut},
        }));

    portfile.writeSide.close();
    uint16_t port = string2Int<uint16_t>(chomp(drainFD(portfile.readSide.get()))).value();
    return {std::move(serverPid), port};
}

} // namespace

TEST_F(FileTransferTest, resumeAtEndHandlesHttp416)
{
    const auto script = OS_STR(R"(
import os
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

payload = b"hello world from nix cache!" * 64
requests_seen = []

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, format, *args):
        pass
    def do_GET(self):
        requests_seen.append(self.headers.get("Range"))
        if len(requests_seen) == 1:
            # Deliver every byte in chunked encoding, then close before the
            # terminating 0-length chunk so libcurl sees a partial transfer
            # after all payload bytes have already reached the sink.
            self.send_response(200)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("ETag", '"test-etag-1"')
            self.end_headers()
            self.wfile.write(f"{len(payload):x}\r\n".encode() + payload + b"\r\n")
            self.wfile.flush()
            self.close_connection = True
        else:
            range_hdr = self.headers.get("Range", "")
            expected = f"bytes={len(payload)}-"
            assert range_hdr == expected, f"unexpected Range header: {range_hdr!r} != {expected!r}"
            body = b"Range Not Satisfiable"
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{len(payload)}")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
print(server.server_address[1], flush=True)
os.close(1)
server.serve_forever()
)");

    auto [serverPid, port] = spawnHttpServer(script);

    FileTransferSettings settings;
    settings.tries = 3;
    settings.retryDelayMs = 10;
    settings.retryJitter = false;
    settings.enableHttp2 = false;
    settings.enableHttp3 = false;
    auto fileTransfer = makeFileTransfer(settings);

    FileTransferRequest req(VerbatimURL{fmt("http://127.0.0.1:%d/nar/test", port)});
    StringSink sink;
    FileTransferResult res;
    fileTransfer->download(std::move(req), sink, [&](FileTransferResult r) { res = std::move(r); });

    std::string expected;
    for (int i = 0; i < 64; ++i)
        expected += "hello world from nix cache!";
    EXPECT_EQ(sink.s, expected);
    EXPECT_EQ(res.etag, "\"test-etag-1\"");
    EXPECT_EQ(res.bodySize, 0u);
}

TEST_F(FileTransferTest, resumeHttp416MismatchedContentRangeFails)
{
    const auto script = OS_STR(R"(
import os
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

payload = b"0123456789" * 10
attempt = 0

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, format, *args):
        pass
    def do_GET(self):
        global attempt
        attempt += 1
        if attempt == 1:
            self.send_response(200)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            self.wfile.write(f"{len(payload):x}\r\n".encode() + payload + b"\r\n")
            self.wfile.flush()
            self.close_connection = True
        else:
            body = b"Range Not Satisfiable"
            self.send_response(416)
            # Server reports a smaller total size than writtenToSink -> must fail!
            self.send_header("Content-Range", f"bytes */{len(payload) - 1}")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
print(server.server_address[1], flush=True)
os.close(1)
server.serve_forever()
)");

    auto [serverPid, port] = spawnHttpServer(script);

    FileTransferSettings settings;
    settings.tries = 3;
    settings.retryDelayMs = 10;
    settings.retryJitter = false;
    settings.enableHttp2 = false;
    settings.enableHttp3 = false;
    auto fileTransfer = makeFileTransfer(settings);

    FileTransferRequest req(VerbatimURL{fmt("http://127.0.0.1:%d/nar/shrank", port)});
    StringSink sink;
    EXPECT_THROW(
        {
            try {
                fileTransfer->download(std::move(req), sink);
            } catch (const FileTransferError & e) {
                EXPECT_EQ(e.error, FileTransfer::Misc);
                throw;
            }
        },
        FileTransferError);
}

TEST_F(FileTransferTest, resumeHttp416MismatchedEtagFails)
{
    const auto script = OS_STR(R"(
import os
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

payload = b"abcdefghij" * 10
attempt = 0

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, format, *args):
        pass
    def do_GET(self):
        global attempt
        attempt += 1
        if attempt == 1:
            self.send_response(200)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("ETag", '"etag-v1"')
            self.end_headers()
            self.wfile.write(f"{len(payload):x}\r\n".encode() + payload + b"\r\n")
            self.wfile.flush()
            self.close_connection = True
        else:
            body = b"Range Not Satisfiable"
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{len(payload)}")
            self.send_header("ETag", '"etag-v2"')
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
print(server.server_address[1], flush=True)
os.close(1)
server.serve_forever()
)");

    auto [serverPid, port] = spawnHttpServer(script);

    FileTransferSettings settings;
    settings.tries = 3;
    settings.retryDelayMs = 10;
    settings.retryJitter = false;
    settings.enableHttp2 = false;
    settings.enableHttp3 = false;
    auto fileTransfer = makeFileTransfer(settings);

    FileTransferRequest req(VerbatimURL{fmt("http://127.0.0.1:%d/nar/changed", port)});
    StringSink sink;
    EXPECT_THROW(fileTransfer->download(std::move(req), sink), FileTransferError);
}

TEST_F(FileTransferTest, resumeHttp416WithoutSizeConfirmationFails)
{
    const auto script = OS_STR(R"(
import os
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

payload = b"abcdefghij" * 10
attempt = 0

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, format, *args):
        pass
    def do_GET(self):
        global attempt
        attempt += 1
        if attempt == 1:
            self.send_response(200)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            self.wfile.write(f"{len(payload):x}\r\n".encode() + payload + b"\r\n")
            self.wfile.flush()
            self.close_connection = True
        else:
            body = b"Range Not Satisfiable"
            self.send_response(416)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
print(server.server_address[1], flush=True)
os.close(1)
server.serve_forever()
)");

    auto [serverPid, port] = spawnHttpServer(script);

    FileTransferSettings settings;
    settings.tries = 3;
    settings.retryDelayMs = 10;
    settings.retryJitter = false;
    settings.enableHttp2 = false;
    settings.enableHttp3 = false;
    auto fileTransfer = makeFileTransfer(settings);

    FileTransferRequest req(VerbatimURL{fmt("http://127.0.0.1:%d/nar/no-range-hdr", port)});
    StringSink sink;
    EXPECT_THROW(fileTransfer->download(std::move(req), sink), FileTransferError);
}

TEST_F(FileTransferTest, initialHttp416Fails)
{
    const auto script = OS_STR(R"(
import os
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, format, *args):
        pass
    def do_GET(self):
        body = b"Range Not Satisfiable"
        self.send_response(416)
        self.send_header("Content-Range", "bytes */0")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
print(server.server_address[1], flush=True)
os.close(1)
server.serve_forever()
)");

    auto [serverPid, port] = spawnHttpServer(script);

    FileTransferSettings settings;
    settings.tries = 2;
    settings.retryDelayMs = 10;
    settings.retryJitter = false;
    settings.enableHttp2 = false;
    settings.enableHttp3 = false;
    auto fileTransfer = makeFileTransfer(settings);

    FileTransferRequest req(VerbatimURL{fmt("http://127.0.0.1:%d/nar/empty", port)});
    StringSink sink;
    EXPECT_THROW(fileTransfer->download(std::move(req), sink), FileTransferError);
}

TEST_F(FileTransferTest, resumeMultiHopPartialThenHttp416)
{
    const auto script = OS_STR(R"(
import os
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

part1 = b"first-half-payload-" * 32
part2 = b"second-half-payload" * 32
full = part1 + part2
attempt = 0

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, format, *args):
        pass
    def do_GET(self):
        global attempt
        attempt += 1
        if attempt == 1:
            self.send_response(200)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("ETag", '"multi-etag"')
            self.end_headers()
            self.wfile.write(f"{len(part1):x}\r\n".encode() + part1 + b"\r\n")
            self.wfile.flush()
            self.close_connection = True
        elif attempt == 2:
            assert self.headers.get("Range") == f"bytes={len(part1)}-"
            self.send_response(206)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Range", f"bytes {len(part1)}-{len(full)-1}/{len(full)}")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            self.wfile.write(f"{len(part2):x}\r\n".encode() + part2 + b"\r\n")
            self.wfile.flush()
            self.close_connection = True
        else:
            assert self.headers.get("Range") == f"bytes={len(full)}-"
            body = b"Range Not Satisfiable"
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{len(full)}")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
print(server.server_address[1], flush=True)
os.close(1)
server.serve_forever()
)");

    auto [serverPid, port] = spawnHttpServer(script);

    FileTransferSettings settings;
    settings.tries = 4;
    settings.retryDelayMs = 10;
    settings.retryJitter = false;
    settings.enableHttp2 = false;
    settings.enableHttp3 = false;
    auto fileTransfer = makeFileTransfer(settings);

    FileTransferRequest req(VerbatimURL{fmt("http://127.0.0.1:%d/nar/multihop", port)});
    StringSink sink;
    FileTransferResult res;
    fileTransfer->download(std::move(req), sink, [&](FileTransferResult r) { res = std::move(r); });

    std::string expected;
    for (int i = 0; i < 32; ++i)
        expected += "first-half-payload-";
    for (int i = 0; i < 32; ++i)
        expected += "second-half-payload";
    EXPECT_EQ(sink.s, expected);
    EXPECT_EQ(res.etag, "\"multi-etag\"");
    EXPECT_EQ(res.bodySize, 0u);
}

} // namespace nix
