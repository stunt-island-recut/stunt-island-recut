#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer, ThreadingHTTPSServer
import socket
import sys
from urllib.parse import urlsplit


class PlayerHandler(SimpleHTTPRequestHandler):
    entry_page = False

    def send_head(self):
        # All Nix store files have the same timestamp, even across builds.
        # A previous launch may have cached the entry page with that date.
        self.entry_page = urlsplit(self.path).path in ("/", "/index.html")
        if self.entry_page:
            del self.headers["If-Modified-Since"]
        return super().send_head()

    def end_headers(self):
        if self.entry_page:
            self.send_header("Cache-Control", "no-cache")
        super().end_headers()


def main(root, argv):
    parser = argparse.ArgumentParser(
        prog="nix run .#film-player-wasm --",
        description="Serve the Stunt Island film player and the local archive if available.",
        epilog="On a trusted LAN, use --host 0.0.0.0 and open the computer's LAN "
               "address on the other device. WebXR requires HTTPS or localhost.")
    parser.add_argument("--host", default="127.0.0.1",
                        help="address to bind (default: %(default)s)")
    ports = parser.add_mutually_exclusive_group()
    ports.add_argument("-p", "--port", type=int,
                       help="TCP port (default: 8000, 0 picks a free port)")
    ports.add_argument("port_number", metavar="PORT", nargs="?", type=int,
                       help="shorthand for --port PORT")
    parser.add_argument("--cert", metavar="FILE", help="enable HTTPS with a PEM certificate chain")
    parser.add_argument("--key", metavar="FILE", help="PEM private key if separate from --cert")
    args = parser.parse_args(argv)
    if args.key and not args.cert:
        parser.error("--key requires --cert")
    port = args.port if args.port is not None else args.port_number
    if port is None:
        port = 8000
    if not 0 <= port <= 65535:
        parser.error("port must be between 0 and 65535")

    handler = partial(PlayerHandler, directory=root)
    server_class = ThreadingHTTPSServer if args.cert else ThreadingHTTPServer
    tls = dict(certfile=args.cert, keyfile=args.key) if args.cert else {}
    try:
        family, _, _, _, address = socket.getaddrinfo(args.host, port, type=socket.SOCK_STREAM)[0]
        server_class.address_family = family
        server = server_class(address, handler, **tls)
    except OSError as error:
        parser.exit(1, f"Could not start the film server: {error}\n")

    with server:
        scheme = "https" if args.cert else "http"
        if args.host in ("0.0.0.0", "::"):
            print(f"Listening on {args.host} port {server.server_port}. "
                  f"Open {scheme}://<LAN-address>:{server.server_port}/ on the other device.",
                  flush=True)
        else:
            host = f"[{args.host}]" if ":" in args.host else args.host
            print(f"Serving the film player at {scheme}://{host}:{server.server_port}/", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2:])
