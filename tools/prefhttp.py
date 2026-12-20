#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Serves the files of the client for a local run, as nginx does on the deployment (server/config/preferans.pro):
    python3 tools/prefhttp.py build-dbg-client/bin --host 192.168.2.194 --port 8000

Every answer has "Cache-Control: no-cache", which `python3 -m http.server` doesn't send: without it the browser may
keep the files of the build before, so a page that reloads after a new build gets the old client again.
"""

import argparse
import functools
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import prefdata


class Handler(SimpleHTTPRequestHandler):
    def end_headers(self) -> None:
        self.send_header("Cache-Control", "no-cache")
        super().end_headers()


def main() -> int:
    parser = argparse.ArgumentParser(description="Static files of the client, always checked for changes")
    parser.add_argument("directory", help="Path to the files (build-dbg-client/bin)")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8000)
    args = parser.parse_args()

    directory = Path(args.directory).resolve()
    if not directory.is_dir():
        parser.error(f"no such directory: {directory}")
    server = ThreadingHTTPServer((args.host, args.port), functools.partial(Handler, directory=str(directory)))
    prefdata.announce_serving("HTTP", args.host, args.port, str(directory))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping...")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
