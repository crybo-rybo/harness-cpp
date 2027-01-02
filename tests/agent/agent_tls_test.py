#!/usr/bin/env python3

"""Exercise synchronous Agent against a self-signed OpenAI-compatible HTTPS server."""

from __future__ import annotations

import argparse
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import ssl
import subprocess
import threading


STREAM = (
    'data: {"id":"chatcmpl-tls","object":"chat.completion.chunk","choices":'
    '[{"index":0,"delta":{"role":"assistant","content":"TLS ok"},"finish_reason":null}]}\n\n'
    'data: {"id":"chatcmpl-tls","object":"chat.completion.chunk","choices":'
    '[{"index":0,"delta":{},"finish_reason":"stop"}]}\n\n'
    'data: {"id":"chatcmpl-tls","object":"chat.completion.chunk","choices":[],'
    '"usage":{"prompt_tokens":2,"completion_tokens":2,"total_tokens":4}}\n\n'
    "data: [DONE]\n\n"
).encode()


class SelfSignedHandler(BaseHTTPRequestHandler):
    def do_POST(self) -> None:
        content_length = int(self.headers.get("Content-Length", "0"))
        if content_length > 0:
            self.rfile.read(content_length)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(STREAM)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(STREAM)

    def log_message(self, format: str, *args: object) -> None:
        pass


class SelfSignedHTTPServer(HTTPServer):
    def __init__(self, certificate: Path, key: Path) -> None:
        super().__init__(("127.0.0.1", 0), SelfSignedHandler)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(certificate, key)
        self.socket = context.wrap_socket(
            self.socket, server_side=True, do_handshake_on_connect=False
        )
        self.accepted = 0
        self.errors: list[str] = []

    @property
    def url(self) -> str:
        return f"https://127.0.0.1:{self.server_address[1]}/v1"

    def get_request(self):
        client, addr = super().get_request()
        self.accepted += 1
        try:
            client.do_handshake()
        except (ssl.SSLError, ConnectionResetError, BrokenPipeError) as error:
            client.close()
            if self.accepted != 1:
                self.errors.append(f"unexpected TLS handshake failure: {error}")
            raise
        return client, addr

    def handle_error(self, request, client_address) -> None:
        if self.accepted != 1:
            self.errors.append(f"unexpected request error from {client_address}")


def run_probe(probe: Path, url: str, mode: str, extra: list[str]) -> None:
    completed = subprocess.run(
        [probe, url, mode, *extra],
        check=False,
        capture_output=True,
        text=True,
        timeout=6,
    )
    if completed.returncode != 0:
        raise RuntimeError(
            f"{mode} probe failed ({completed.returncode}): "
            f"{completed.stdout}{completed.stderr}"
        )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--cert", type=Path, required=True)
    parser.add_argument("--key", type=Path, required=True)
    args = parser.parse_args()

    server = SelfSignedHTTPServer(args.cert, args.key)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        run_probe(args.probe, server.url, "verify", [])
        run_probe(args.probe, server.url, "ca_bundle", [str(args.cert)])
        run_probe(args.probe, server.url, "insecure", [])
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=2)
    if server.accepted != 3 or server.errors:
        raise RuntimeError(
            f"expected three TLS connections, got {server.accepted}: {server.errors}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
