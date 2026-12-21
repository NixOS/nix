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

} // namespace nix
