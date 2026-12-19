"""Queued HTTP/1.1 lookups must not time out before reaching the cache."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
import subprocess
import tempfile
import threading
import time


def test_http1_queue(connections):
    store = os.environ["NIX_STORE_DIR"]
    hashes = [digit * 32 for digit in "012"]
    expected = [f"/{h}.narinfo" for h in hashes]
    received = []
    lock = threading.Lock()

    class Cache(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def do_GET(self):
            if self.path == "/nix-cache-info":
                body = f"StoreDir: {store}\nWantMassQuery: 1\n".encode()
                self.send_response(200)
            else:
                with lock:
                    received.append(self.path)
                time.sleep(2)  # Longer than connect-timeout, after accepting the request.
                body = b""
                self.send_response(404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_args):
            pass

    with tempfile.TemporaryDirectory() as cache_dir:
        env = {**os.environ, "XDG_CACHE_HOME": cache_dir}
        with ThreadingHTTPServer(("127.0.0.1", 0), Cache) as cache:
            worker = threading.Thread(target=cache.serve_forever)
            worker.start()
            try:
                result = subprocess.run(
                    [
                        "nix",
                        "build",
                        "--dry-run",
                        "--store",
                        "local",
                        "--fallback",
                        "--substituters",
                        f"http://127.0.0.1:{cache.server_port}",
                        "--option",
                        "http2",
                        "false",
                        "--option",
                        "http3",
                        "false",
                        "--http-connections",
                        str(connections),
                        "--connect-timeout",
                        "1",
                        *(f"{store}/{h}-queue-test" for h in hashes),
                    ],
                    capture_output=True,
                    text=True,
                    timeout=30,
                    env=env,
                )
            finally:
                cache.shutdown()
                worker.join()

    assert result.returncode == 0, result.stderr
    assert sorted(received) == sorted(expected), (received, result.stderr)
    assert "disabling binary cache" not in result.stderr, result.stderr


if __name__ == "__main__":
    test_http1_queue(1)
    test_http1_queue(0)
