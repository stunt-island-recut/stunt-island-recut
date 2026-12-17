#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>

from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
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


if __name__ == "__main__":
    handler = partial(PlayerHandler, directory=sys.argv[1])
    with ThreadingHTTPServer(("127.0.0.1", int(sys.argv[2])), handler) as server:
        print(f"Serving the film player at http://127.0.0.1:{server.server_port}/", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
