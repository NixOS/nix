#include <gtest/gtest.h>

#include "nix/store/filetransfer.hh"
#include "nix/util/file-system.hh"
#include "nix/util/processes.hh"
#include "nix/store/tests/libstore-network.hh"

namespace nix {

class FileTransferHttpCode : public testing::LibStoreNetworkTest
{};

TEST_F(FileTransferHttpCode, showHttpCodeOnlyIfNotSuccess)
{
    const auto script = OS_STR(R"(
import os
from http.server import ThreadingHTTPServer, SimpleHTTPRequestHandler

STATUSES = { 'ok': 200, 'bad_gateway': 502 }

class Handler(SimpleHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def do_GET(self):
        self.send_response(STATUSES[self.path.strip('/')])
        # Cause a curl error
        self.send_header('Content-Length', 'invalid')
        self.end_headers()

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
    settings.tries = 1;
    settings.enableHttp2 = false;
    settings.enableHttp3 = false;
    auto fileTransfer = makeFileTransfer(settings);

    try {
        fileTransfer->download({fmt("http://127.0.0.1:%d/ok", port)});
        unreachable();
    } catch (FileTransferError & e) {
        EXPECT_THAT(e.message(), ::testing::Not(::testing::HasSubstr("200")));
    }

    try {
        fileTransfer->download({fmt("http://127.0.0.1:%d/bad_gateway", port)});
        unreachable();
    } catch (FileTransferError & e) {
        EXPECT_THAT(e.message(), ::testing::HasSubstr("502"));
    }
}

} // namespace nix
