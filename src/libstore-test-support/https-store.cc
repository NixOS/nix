#include "nix/store/tests/https-store.hh"
#include "nix/util/os-string.hh"

#include <thread>

namespace nix::testing {

void TestHttpBinaryCacheStore::init()
{
    BinaryCacheStore::init();
}

ref<TestHttpBinaryCacheStore> TestHttpBinaryCacheStoreConfig::openTestStore(ref<FileTransfer> fileTransfer) const
{
    auto store = make_ref<TestHttpBinaryCacheStore>(
        ref{// FIXME we shouldn't actually need a mutable config
            std::const_pointer_cast<HttpBinaryCacheStore::Config>(shared_from_this())},
        fileTransfer);
    store->init();
    return store;
}

void HttpsBinaryCacheStoreTest::openssl(Strings args)
{
    runProgram("openssl", /*lookupPath=*/true, toOsStrings(std::move(args)));
}

void HttpsBinaryCacheStoreTest::SetUp()
{
    LibStoreNetworkTest::SetUp();

    /* A skip in the base returns from the base only, so guard the setup below. */
    if (IsSkipped())
        return;

    tmpDir = createTempDir();
    cacheDir = tmpDir / "cache";
    delTmpDir = AutoDelete(tmpDir);

    localCacheStore =
        make_ref<LocalBinaryCacheStoreConfig>(cacheDir, LocalBinaryCacheStoreConfig::Params{})->openStore();

    caCert = tmpDir / "ca.crt";
    caKey = tmpDir / "ca.key";
    serverCert = tmpDir / "server.crt";
    serverKey = tmpDir / "server.key";
    clientCert = tmpDir / "client.crt";
    clientKey = tmpDir / "client.key";

    // clang-format off
    openssl({"ecparam", "-genkey", "-name", "prime256v1", "-out", caKey.string()});
    openssl({"req", "-new", "-x509", "-days", "1", "-key", caKey.string(), "-out", caCert.string(), "-subj", "/CN=TestCA"});
    auto serverExtFile = tmpDir / "server.ext";
    writeFile(serverExtFile, "subjectAltName=DNS:localhost,IP:127.0.0.1");
    openssl({"ecparam", "-genkey", "-name", "prime256v1", "-out", serverKey.string()});
    openssl({"req", "-new", "-key", serverKey.string(), "-out", (tmpDir / "server.csr").string(), "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1"});
    openssl({"x509", "-req", "-in", (tmpDir / "server.csr").string(), "-CA", caCert.string(), "-CAkey", caKey.string(), "-CAcreateserial", "-out", serverCert.string(), "-days", "1", "-extfile", serverExtFile.string()});
    openssl({"ecparam", "-genkey", "-name", "prime256v1", "-out", clientKey.string()});
    openssl({"req", "-new", "-key", clientKey.string(), "-out", (tmpDir / "client.csr").string(), "-subj", "/CN=TestClient"});
    openssl({"x509", "-req", "-in", (tmpDir / "client.csr").string(), "-CA", caCert.string(), "-CAkey", caKey.string(), "-CAcreateserial", "-out", clientCert.string(), "-days", "1"});
    // clang-format on

    Pipe portfile;
    portfile.create();

    serverPid = spawnProgram(
        {
            .program = OS_STR("python3"),
            .lookupPath = true,
            .args = serverArgs(),
            .chdir = cacheDir,
        },
        std::to_array<FdRedirection>({
            {.from = portfile.writeSide.get(), .to = FdRedirection::stdOut},
        }));

    portfile.writeSide.close();
    port = string2Int<uint16_t>(chomp(drainFD(portfile.readSide.get()))).value();

    /* Create custom FileTransferSettings with our test CA certificate.
       This avoids mutating global settings. */
    testFileTransferSettings = std::make_unique<FileTransferSettings>();
    testFileTransferSettings->caFile = caCert;
    testFileTransfer = makeFileTransfer(*testFileTransferSettings);
}

void HttpsBinaryCacheStoreTest::TearDown()
{
    if (serverPid)
        serverPid.kill();
    delTmpDir.deletePath();
    testFileTransferSettings.reset();
}

OsStrings HttpsBinaryCacheStoreTest::serverArgs()
{
    /* Very simple https server in python. It's already in our closure for meson
       and pretty much everything else. */

    const auto script = OS_STR(R"(
import os, ssl, sys
from http.server import ThreadingHTTPServer, SimpleHTTPRequestHandler

port = int(sys.argv[1])
cert = sys.argv[2]
key = sys.argv[3]
ca = sys.argv[4] if len(sys.argv) > 4 else None

ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(cert, key)
# Optional, for MTLS tests.
if ca:
    ctx.load_verify_locations(ca)
    ctx.verify_mode = ssl.CERT_REQUIRED

class Handler(SimpleHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

class HTTPSServer(ThreadingHTTPServer):
    daemon_threads = True
    def process_request_thread(self, request, client_address):
        try:
            tls_sock = ctx.wrap_socket(request, server_side=True)
            super().process_request_thread(tls_sock, client_address)
        except ssl.SSLError as e:
            sys.stderr.write(f'{e}\n')
            self.shutdown_request(request)

httpd = HTTPSServer(('127.0.0.1', port), Handler)
# Write to the portfile.
print(httpd.server_address[1], flush=True)
# Signal startup completion.
os.close(1)
# To the actual serving.
httpd.serve_forever()
)");

    return {
        OS_STR("-u"),
        OS_STR("-c"),
        script,
        /*port=*/OS_STR("0"),
        serverCert.native(),
        serverKey.native(),
    };
}

OsStrings HttpsBinaryCacheStoreMtlsTest::serverArgs()
{
    auto args = HttpsBinaryCacheStoreTest::serverArgs();
    args.push_back(caCert.native());
    return args;
}

ref<TestHttpBinaryCacheStoreConfig> HttpsBinaryCacheStoreTest::makeConfig()
{
    auto res = make_ref<TestHttpBinaryCacheStoreConfig>(
        ParsedURL{
            .scheme = "https",
            .authority =
                ParsedURL::Authority{
                    .host = "localhost",
                    .port = port,
                },
        },
        TestHttpBinaryCacheStoreConfig::Params{});
    res->pathInfoCacheSize = 0; /* We don't want any caching in tests. */
    return res;
}

ref<TestHttpBinaryCacheStore> HttpsBinaryCacheStoreTest::openStore(ref<TestHttpBinaryCacheStoreConfig> config)
{
    return config->openTestStore(ref<FileTransfer>{testFileTransfer});
}

} // namespace nix::testing
