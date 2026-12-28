"""Shared parts of the test station scripts: configuration, the station lock, bounded commands,
redaction, the Meadow CLI and OpenOCD.  Every wait has a limit."""

import contextlib
import datetime
import fcntl
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time

import yaml

TOOL_DIR = os.path.dirname(os.path.abspath(__file__))
STATION_ROOT = os.path.abspath(os.environ.get("STATION_ROOT", os.path.expanduser("~/teststation")))
SOURCES = os.path.join(STATION_ROOT, "src")
BUILDS = os.path.join(STATION_ROOT, "builds")
RUNS = os.path.join(STATION_ROOT, "runs")
SECRETS = os.path.join(STATION_ROOT, "secrets")
STATE = os.path.join(STATION_ROOT, "state")
WIFI_CONFIG = os.path.join(SECRETS, "wifi.config.yaml")

EXIT_PASS, EXIT_FAIL, EXIT_USAGE, EXIT_PERSON, EXIT_ENVIRONMENT = 0, 1, 2, 3, 4


class StationError(Exception):
    """A failure of the bench or the host, not of the software under test."""


class PersonNeeded(StationError):
    """Only someone at the bench can clear this (DFU mode, a cable, a missing fixture)."""


def now():
    return datetime.datetime.now().astimezone()


def log(message):
    print(f"[{now():%H:%M:%S}] {message}", flush=True)


def load_yaml(path):
    try:
        with open(path, encoding="utf-8") as file:
            return yaml.safe_load(file) or {}
    except OSError as ex:
        raise StationError(f"cannot read {path}: {ex.strerror}") from ex


def load_station():
    return load_yaml(os.path.join(STATION_ROOT, "station.yaml"))


def board_config(station, name):
    boards = station.get("boards") or {}
    if name not in boards:
        raise StationError(f"no board '{name}' in station.yaml (have {', '.join(boards) or 'none'})")
    board = dict(boards[name])
    board["name"] = name
    if not board.get("meadow_serial"):
        raise StationError(f"board {name}: no meadow_serial in station.yaml; connect only this board and run 'station ports --save {name}'")
    return board


def workspace(board, *parts):
    """A board's own copy of the sources.  Two boards can test different builds, and two app builds in
    one tree would overwrite each other's obj directories."""
    return os.path.join(SOURCES, board["name"], *parts)


@contextlib.contextmanager
def lock(name, wait_s=0):
    """Locks in use: the name of a board (one job for each board), "shared" (the download and
    firmware directories) and "memory" (an app build or a model answer: one at a time on 8 GB)."""
    os.makedirs(STATE, exist_ok=True)
    with open(os.path.join(STATE, f"{name}.lock"), "a+", encoding="utf-8") as file:
        deadline = time.monotonic() + wait_s
        while True:
            try:
                fcntl.flock(file, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    file.seek(0)
                    raise StationError(f"{name} is in use: {file.read().strip() or 'unknown'}") from None
                time.sleep(1)
        file.truncate(0)
        file.write(f"pid {os.getpid()}, since {now():%Y-%m-%d %H:%M}, {' '.join(sys.argv)}")
        file.flush()
        yield


#
#   Processes.
#

def descendants(pid):
    """Every process below pid.  The test runner starts the CLI in a session of its own, so a signal
    to the runner's process group does not reach it, and it would keep the serial port open."""
    children = {}
    listing = subprocess.run(["ps", "-axo", "pid=,ppid="], capture_output=True, text=True, timeout=30).stdout
    for line in listing.splitlines():
        child, parent = (int(value) for value in line.split())
        children.setdefault(parent, []).append(child)
    found, pending = [], [pid]
    while pending:
        for child in children.get(pending.pop(), []):
            found.append(child)
            pending.append(child)
    return found


def stop_tree(process):
    """Stop a process this script started, and everything below it."""
    if process.poll() is not None:
        return
    tree = [process.pid] + descendants(process.pid)
    for sig, wait_s in ((signal.SIGINT, 10), (signal.SIGTERM, 5), (signal.SIGKILL, 5)):
        for pid in tree:
            with contextlib.suppress(ProcessLookupError, PermissionError):
                os.kill(pid, sig)
        deadline = time.monotonic() + wait_s
        while time.monotonic() < deadline:
            process.poll()
            if not any(alive(pid) for pid in tree):
                return
            time.sleep(0.2)


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def run(command, timeout_s, cwd=None, env=None):
    """Run a command with a limit; returns (exit code, output).  The code is None after a timeout."""
    try:
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                   text=True, errors="replace", cwd=cwd, env=env)
    except OSError as ex:
        raise StationError(f"cannot run {command[0]}: {ex.strerror}") from ex
    try:
        output, _ = process.communicate(timeout=timeout_s)
        return process.returncode, output
    except subprocess.TimeoutExpired:
        stop_tree(process)
        output, _ = process.communicate()
        return None, output


def checked(command, timeout_s, cwd=None, env=None):
    code, output = run(command, timeout_s, cwd, env)
    if code != 0:
        reason = "timed out" if code is None else f"exit {code}"
        raise StationError(f"{' '.join(command[:4])}... {reason}: {redact(output.strip()[-600:])}")
    return output


#
#   Redaction.  The patterns catch values that software prints with a label; the literal values from
#   the station's own WiFi file catch the rest.
#
PATTERNS = [
    (re.compile(r"(ssid\s*[=:]\s*|passw(?:or)?d\s*[=:]\s*)('[^']*'|\"[^\"]*\"|\S+)", re.I), r"\1<redacted>"),
    (re.compile(r"(SSID\s+)'[^']*'", re.I), r"\1'<redacted>'"),
]
_secret_values = None


def secret_values():
    global _secret_values
    if _secret_values is None:
        values = []

        def walk(node):
            if isinstance(node, dict):
                for value in node.values():
                    walk(value)
            elif isinstance(node, list):
                for value in node:
                    walk(value)
            elif (node is not None) and (not isinstance(node, bool)) and (len(str(node)) >= 4):
                values.append(str(node))

        if os.path.exists(WIFI_CONFIG):
            walk(load_yaml(WIFI_CONFIG))
        _secret_values = sorted(set(values), key=len, reverse=True)
    return _secret_values


def redact(text):
    for value in secret_values():
        text = text.replace(value, "<redacted>")
    for pattern, replacement in PATTERNS:
        text = pattern.sub(replacement, text)
    return text


#
#   Meadow CLI.  Every command names its port with -s.  The port that "meadow config route" stores is
#   one setting for the whole account, so it is neither used nor changed.
#
_port = None


def select_port(port):
    """The port of this process's board.  A process works on one board only."""
    global _port
    _port = port


def meadow_command(arguments):
    if _port is None:
        raise StationError("no board port is selected")
    return ["meadow"] + arguments + ["-s", _port]


def meadow(arguments, timeout_s):
    return run(meadow_command(arguments), timeout_s)


def device_info(attempts=3):
    output = ""
    for _ in range(attempts):
        code, output = meadow(["device", "info"], 60)
        info = {}
        for line in output.splitlines():
            match = re.match(r"\s*(OS|Runtime|Coprocessor|Hardware version|Serial number):\s*(\S+)", line)
            if match:
                info[match.group(1).lower().replace(" ", "_")] = match.group(2)
        if (code == 0) and ("os" in info):
            return info
        time.sleep(5)
    raise StationError(f"meadow device info failed: {redact(output.strip()[-300:])}")


#
#   OpenOCD.  The probe serial number is required: with two ST-Links attached OpenOCD takes whichever
#   it finds first, which could write to the wrong board.
#

def openocd_program():
    for candidate in ("/opt/homebrew/bin/openocd", "/usr/local/bin/openocd"):
        if os.path.exists(candidate):
            return candidate
    found = shutil.which("openocd")
    if found is None:
        raise StationError("OpenOCD is not installed (station setup)")
    return found


def openocd(board, commands, timeout_s=60):
    if not board.get("stlink_serial"):
        raise StationError(f"board {board['name']}: no stlink_serial in station.yaml; connect only this board and run 'station ports --save {board['name']}'")
    #   ESP-IDF's export script sets OPENOCD_SCRIPTS, which makes this OpenOCD read Espressif's
    #   configuration files.  Those use commands that it does not have.
    command = ["/usr/bin/env", "-u", "OPENOCD_SCRIPTS", openocd_program(), "-f", "interface/stlink.cfg", "-c", f"adapter serial {board['stlink_serial']}",
               "-c", "gdb_port disabled", "-c", "tcl_port disabled", "-c", "telnet_port disabled",
               "-f", "target/stm32f7x.cfg", "-c", "reset_config none separate"]
    for item in commands:
        command += ["-c", item]
    code, output = run(command + ["-c", "shutdown"], timeout_s)
    if "Examination failed" in output:
        raise PersonNeeded(f"board {board['name']}: SWD examination failed; put the board in DFU mode, then run the job again")
    if code != 0:
        raise StationError(f"OpenOCD {'timed out' if code is None else 'failed'}: {output.strip()[-500:]}")
    return output


def write_json(path, value):
    with open(path, "w", encoding="utf-8") as file:
        json.dump(value, file, indent=2)
        file.write("\n")


def read_json(path, default):
    try:
        with open(path, encoding="utf-8") as file:
            return json.load(file)
    except (OSError, ValueError):
        return default


def main_wrapper(main):
    """Exit codes for every script: 0 pass, 1 failure, 2 usage, 3 a person is needed, 4 the bench."""
    try:
        sys.exit(main())
    except PersonNeeded as ex:
        print(f"PERSON NEEDED: {ex}", file=sys.stderr)
        sys.exit(EXIT_PERSON)
    except StationError as ex:
        print(f"ERROR: {ex}", file=sys.stderr)
        sys.exit(EXIT_ENVIRONMENT)
    except KeyboardInterrupt:
        sys.exit(130)
