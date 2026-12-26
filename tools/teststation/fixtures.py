#!/usr/bin/env python3
"""Run the two servers the network tests connect to, and restart one that stops.

The web server is Python's http.server with a longer connection queue.  The usual queue of 5 suits one
board: the soak test holds up to 4 connections, so two boards would refuse each other.  The idle server is tests/managed/EspcpTests/idle_server.py.
"""

import functools
import http.server
import os
import signal
import subprocess
import sys
import time

from station_common import STATION_ROOT, TOOL_DIR, load_station, log, main_wrapper, stop_tree


class WebServer(http.server.ThreadingHTTPServer):
    request_queue_size = 32


def main():
    if sys.argv[1:2] == ["--web"]:
        handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=os.path.join(STATION_ROOT, "www"))
        WebServer(("", int(sys.argv[2])), handler).serve_forever()
    if len(sys.argv) > 1:
        print(__doc__)
        return 0
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    fixtures = load_station().get("fixtures") or {}
    idle_server = os.path.join(TOOL_DIR, "..", "..", "tests", "managed", "EspcpTests", "idle_server.py")
    commands = {
        "web": [sys.executable, os.path.abspath(__file__), "--web", str(fixtures.get("web_port", 8080))],
        "idle": [sys.executable, idle_server, str(fixtures.get("idle_port", 8081))],
    }
    running = {}
    try:
        while True:
            for name, command in commands.items():
                if (name not in running) or (running[name].poll() is not None):
                    log(f"starting the {name} server")
                    running[name] = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(5)
    finally:
        for process in running.values():
            stop_tree(process)


if __name__ == "__main__":
    main_wrapper(main)
