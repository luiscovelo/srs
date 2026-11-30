#!/usr/bin/env python3
# HTTPS receiver for the SRS HTTP hooks, used by run.sh.
#
# It answers every POST with {"code": 0}, so SRS accepts the event, and writes one JSON line per
# request to --log, with the hook body and the TLS version, cipher and SNI that SRS negotiated.
import argparse
import json
import ssl
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--cert", required=True)
    p.add_argument("--key", required=True)
    p.add_argument("--log", required=True)
    p.add_argument("--min-tls", choices=["1.2", "1.3"], default="1.2")
    args = p.parse_args()

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(args.cert, args.key)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3 if args.min_tls == "1.3" else ssl.TLSVersion.TLSv1_2

    # The SNI is only visible in the callback, so keep it on the socket for the handler.
    def on_sni(sock, server_name, _ctx):
        sock.srs_sni = server_name or ""
    ctx.sni_callback = on_sni

    log = open(args.log, "a", buffering=1)

    class Handler(BaseHTTPRequestHandler):
        def do_POST(self):
            size = int(self.headers.get("Content-Length") or 0)
            raw = self.rfile.read(size) if size else b""
            try:
                body = json.loads(raw or b"{}")
            except ValueError:
                body = {"raw": raw.decode("utf-8", "replace")}
            sock = self.connection
            cipher = sock.cipher() or ("", "", 0)
            log.write(json.dumps({
                "ts": time.time(),
                "path": self.path,
                "tls": sock.version(),
                "cipher": cipher[0],
                "sni": getattr(sock, "srs_sni", ""),
                "body": body,
            }) + "\n")
            out = b'{"code": 0}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(out)))
            self.end_headers()
            self.wfile.write(out)

        def log_message(self, fmt, *a):
            pass

    httpd = ThreadingHTTPServer((args.host, args.port), Handler)
    httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)
    print("hook server on https://%s:%d min_tls=%s" % (args.host, args.port, args.min_tls), file=sys.stderr, flush=True)
    httpd.serve_forever()


if __name__ == "__main__":
    main()
