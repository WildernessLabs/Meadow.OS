#!/usr/bin/env python3
"""
Meadow.OS crash files: fetch them from a board, read them, and open a core in GDB.

When the OS panics, a panic notifier writes a crash record, the last 8 KB of the syslog and an ELF
core of every thread to DTCM, and the next boot writes them to /meadow0/crash/ as
os-<seq>-record.txt, os-<seq>-log.txt and os-<seq>-core.elf (Documentation/Plans/CoreDump.md and
the "Crash recording" section of Documentation/Debugging.md).

Commands:

  fetch   copy the OS crash files from the board with the Meadow CLI
  list    list the crashes in a local directory
  show    print a crash record and the end of its log
  gdb     open a core in GDB with the nuttx.elf and nuttx_user.elf of the build that crashed
  dtcm    read the crash data straight from DTCM over SWD (OpenOCD, no reset), for a board that
          has not rebooted into the OS or cannot write its files

The ELF files come from the local build (nuttx/ in this repository) or, with --release, from the
Meadow.Debug.zip of the release named by the version in the crash record. The build hash in the
record is the last 8 hex digits of the source commit, and is checked against the ELF source.
"""

import argparse
import json
import os
import re
import shlex
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib

REPOSITORY_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
DEFAULT_ELF_DIR = os.path.join(REPOSITORY_ROOT, "nuttx")
DEFAULT_CACHE_DIR = os.path.join(os.path.expanduser("~"), ".cache", "meadow-crash")
RELEASES_REPOSITORY = "WildernessLabs/Meadow.Releases"
BOARD_CRASH_DIR = "/meadow0/crash"
GDB = "arm-none-eabi-gdb"

CRASH_FILE = re.compile(r"^os-(\d+)-(record\.txt|log\.txt|core\.elf)$")
RECORD_VERSION = re.compile(r"^OS version:\s+(\d+)\.(\d+)\.(\d+)\.(\d+) \(build hash ([0-9a-fA-F]{8})\)", re.M)

#
#   DTCM crash areas (kernel-space.ld, F7MeadowOS/include/meadow/meadow_os_crash.h).
#
DTCM_BASE = 0x20000000
DTCM_SIZE = 0x20000
LOG_OFFSET = 0x2000
LOG_SIZE = 0x2000
CORE_OFFSET = 0x4000
CORE_SIZE = 0x1B000
RECORD_OFFSET = 0x1F000

#
#   meadow_os_crash_record_t, version 1. Keep in step with meadow_os_crash.h.
#
RECORD_MAGIC = 0x4D435253
RECORD_MAGIC_DONE = 0x4D435244
RECORD_VERSION_NUMBER = 1
REGISTER_COUNT = 54
NAME_LENGTH = 32
FILE_LENGTH = 64
MESSAGE_LENGTH = 64
RECORD_FORMAT = ("<IHHII" + "5I" + "3I" + "10I" + f"{REGISTER_COUNT}I" + "ii"
                 + f"{NAME_LENGTH}s{NAME_LENGTH}s{FILE_LENGTH}si{MESSAGE_LENGTH}s" + "II")
RECORD_SIZE = struct.calcsize(RECORD_FORMAT)
RECORD_FIELDS = (["magic", "version", "length", "crc", "sequence",
                  "os_major", "os_minor", "os_revision", "os_build", "os_hash",
                  "status", "panic_type", "uptime_ticks",
                  "cfsr", "hfsr", "dfsr", "mmfar", "bfar", "afsr", "ipsr", "basepri", "primask", "control"]
                 + [f"r{i}" for i in range(REGISTER_COUNT)]
                 + ["pid", "group_pid", "task_name", "process_name", "filename", "line_number", "message",
                    "log_length", "core_length"])

STATUS_LOG_DONE = 1 << 1
STATUS_CORE_DONE = 1 << 2
STATUS_CORE_TRUNCATED = 1 << 3

#
#   NuttX armv7-m register save area (REG_* in nuttx/arch/arm/include/armv7-m/irq.h, with the FPU).
#
REGISTER_NAMES = {0: "SP", 1: "BASEPRI", 2: "R4", 3: "R5", 4: "R6", 5: "R7", 6: "R8", 7: "R9", 8: "R10", 9: "R11",
                  10: "CONTROL", 11: "EXC_RETURN", 28: "R0", 29: "R1", 30: "R2", 31: "R3", 32: "R12", 33: "LR",
                  34: "PC", 35: "xPSR"}


class CrashError(Exception):
    pass


def run(command, check=True):
    """Run a command and return its standard output."""
    result = subprocess.run(command, capture_output=True, text=True)
    if check and (result.returncode != 0):
        raise CrashError(f"{shlex.join(command)} failed ({result.returncode}): {result.stderr.strip() or result.stdout.strip()}")
    return result.stdout


#
#   Crash record decoding (raw DTCM).
#

def decode_record(data):
    """Decode a raw crash record. Returns a dict, with 'valid' False if the magic, version or CRC is wrong."""
    if len(data) < RECORD_SIZE:
        raise CrashError("the record area is too short")
    values = struct.unpack_from(RECORD_FORMAT, data)
    record = dict(zip(RECORD_FIELDS, values))
    for name in ("task_name", "process_name", "filename", "message"):
        record[name] = record[name].split(b"\0")[0].decode("utf-8", "replace")
    record["registers"] = [record.pop(f"r{i}") for i in range(REGISTER_COUNT)]
    unprocessed = record["magic"] == RECORD_MAGIC
    shape_ok = (record["magic"] in (RECORD_MAGIC, RECORD_MAGIC_DONE)) and (record["version"] == RECORD_VERSION_NUMBER) and (record["length"] == RECORD_SIZE)
    crc_ok = False
    if shape_ok:
        raw = bytearray(data[:RECORD_SIZE])
        raw[8:12] = b"\0\0\0\0"
        crc_ok = (zlib.crc32(bytes(raw)) & 0xFFFFFFFF) == record["crc"]
    record["processed"] = record["magic"] == RECORD_MAGIC_DONE
    #   A processed record keeps its old CRC (only the magic changes), so only an unprocessed one is checked.
    record["valid"] = shape_ok and (crc_ok or not unprocessed)
    return record


def format_record(record):
    """Text summary of a decoded raw record (the board writes a fuller one to os-<seq>-record.txt)."""
    regs = record["registers"]
    lines = [
        f"Crash record {record['sequence']}{' (already processed by the board)' if record['processed'] else ''}",
        f"OS version:   {record['os_major']}.{record['os_minor']}.{record['os_revision']}.{record['os_build']} (build hash {record['os_hash']:08x})",
        f"Uptime:       {record['uptime_ticks']} ticks",
        f"Task:         {record['task_name']} (pid {record['pid']}), process {record['process_name']} (pid {record['group_pid']})",
        f"Assertion:    {record['filename'] or '(no file name)'}:{record['line_number']} \"{record['message']}\"",
        f"IPSR {record['ipsr']}  CFSR {record['cfsr']:08x}  HFSR {record['hfsr']:08x}  MMFAR {record['mmfar']:08x}  BFAR {record['bfar']:08x}",
        "Registers:    " + "  ".join(f"{name} {regs[index]:08x}" for index, name in sorted(REGISTER_NAMES.items(), key=lambda item: item[0])),
        f"Log {record['log_length']} bytes, core {record['core_length']} bytes"
        + (" (truncated)" if record["status"] & STATUS_CORE_TRUNCATED else ""),
    ]
    return "\n".join(lines)


def read_record_version(record_text):
    """Return ('a.b.c.d', 'hash') from the text of an os-<seq>-record.txt file."""
    match = RECORD_VERSION.search(record_text)
    if match is None:
        raise CrashError("no 'OS version' line in the crash record")
    return ".".join(match.group(i) for i in range(1, 5)), match.group(5).lower()


#
#   Local crash directories.
#

def crashes_in(directory):
    """Return {sequence: {kind: path}} for the OS crash files in a directory."""
    crashes = {}
    for name in sorted(os.listdir(directory)):
        match = CRASH_FILE.match(name)
        if match:
            crashes.setdefault(int(match.group(1)), {})[match.group(2).split(".")[0]] = os.path.join(directory, name)
    return crashes


def find_crash(directory, sequence):
    crashes = crashes_in(directory)
    if not crashes:
        raise CrashError(f"no os-<seq>-* crash files in {directory}")
    if sequence is None:
        sequence = max(crashes)
    if sequence not in crashes:
        raise CrashError(f"no crash {sequence} in {directory} (have {', '.join(str(s) for s in sorted(crashes))})")
    return sequence, crashes[sequence]


#
#   ELF files.
#

def check_build_hash(expected_hash, commit, source):
    if commit is None:
        print(f"warning: cannot check the build hash against {source}", file=sys.stderr)
        return
    if not commit.lower().endswith(expected_hash):
        print(f"warning: the crash came from source commit ...{expected_hash}, but {source} is {commit[:12]}: "
              "the backtraces may be wrong", file=sys.stderr)


def local_elfs(elf_dir, version, build_hash):
    nuttx = os.path.join(elf_dir, "nuttx.elf")
    user = os.path.join(elf_dir, "nuttx_user.elf")
    for path in (nuttx, user):
        if not os.path.exists(path):
            raise CrashError(f"{path} not found: build the OS, or use --release")
    commit = None
    try:
        commit = run(["git", "-C", elf_dir, "rev-parse", "HEAD"]).strip()
    except (CrashError, OSError):
        pass
    check_build_hash(build_hash, commit, f"the local checkout ({elf_dir}) for {version}")
    return nuttx, user


def release_elfs(version, build_hash, cache_dir):
    """Download (once) the Meadow.Debug.zip and manifest.json of a release and return its ELF paths."""
    target = os.path.join(cache_dir, version)
    nuttx = os.path.join(target, "os", "nuttx", "nuttx.elf")
    user = os.path.join(target, "os", "nuttx", "nuttx_user.elf")
    manifest = os.path.join(target, "manifest.json")
    if not (os.path.exists(nuttx) and os.path.exists(user) and os.path.exists(manifest)):
        os.makedirs(target, exist_ok=True)
        print(f"Downloading Meadow.Debug.zip of release {version} from {RELEASES_REPOSITORY}...", file=sys.stderr)
        with tempfile.TemporaryDirectory() as download:
            run(["gh", "release", "download", version, "-R", RELEASES_REPOSITORY, "-p", "Meadow.Debug.zip", "-p", "manifest.json", "-D", download])
            with zipfile.ZipFile(os.path.join(download, "Meadow.Debug.zip")) as archive:
                for member in ("os/nuttx/nuttx.elf", "os/nuttx/nuttx_user.elf"):
                    archive.extract(member, target)
            os.replace(os.path.join(download, "manifest.json"), manifest)
    commit = None
    try:
        with open(manifest) as file:
            commit = json.load(file)["sources"]["Meadow.OS"]["commit"]
    except (OSError, KeyError, ValueError):
        pass
    check_build_hash(build_hash, commit, f"the Meadow.OS commit of release {version}")
    return nuttx, user


def gdb_command(nuttx, user, core, batch, extra_commands):
    command = [GDB, "-nx", "-q", "-ex", "set pagination off", "-ex", f"file {nuttx}", "-ex", f"add-symbol-file {user}",
               "-ex", f"core-file {core}", "-ex", "info threads", "-ex", "bt"]
    for extra in extra_commands:
        command += ["-ex", extra]
    if batch:
        command.insert(1, "-batch")
    return command


#
#   Board access.
#

def board_crash_files(port):
    """Names of the OS crash files in /meadow0/crash on the board."""
    command = ["meadow", "file", "list", BOARD_CRASH_DIR]
    if port:
        command += ["-s", port]
    names = []
    for line in run(command).splitlines():
        name = line.split()[0] if line.split() else ""
        if CRASH_FILE.match(name):
            names.append(name)
    return names


def read_dtcm(openocd_dir, output):
    """Read all of DTCM over SWD without halting or resetting the board."""
    openocd = os.path.join(openocd_dir, "src", "openocd")
    command = [openocd, "-s", os.path.join(openocd_dir, "tcl"), "-f", "interface/stlink.cfg", "-f", "target/stm32f7x.cfg",
               "-c", "reset_config none separate", "-c", "gdb port disabled", "-c", "tcl port disabled",
               "-c", "telnet port disabled", "-c", "init", "-c", f"dump_image {output} {DTCM_BASE:#x} {DTCM_SIZE:#x}",
               "-c", "shutdown"]
    result = subprocess.run(command, capture_output=True, text=True, timeout=60)
    if (result.returncode != 0) or (not os.path.exists(output)) or (os.path.getsize(output) != DTCM_SIZE):
        raise CrashError(f"OpenOCD could not read DTCM: {result.stderr.strip()[-400:]}")


#
#   Commands.
#

def command_fetch(arguments):
    os.makedirs(arguments.out, exist_ok=True)
    names = board_crash_files(arguments.port)
    if not names:
        print(f"No OS crash files in {BOARD_CRASH_DIR}")
        return 0
    for name in names:
        local = os.path.join(arguments.out, name)
        command = ["meadow", "file", "read", f"{BOARD_CRASH_DIR}/{name}", local]
        if arguments.port:
            command += ["-s", arguments.port]
        run(command)
        print(f"{local} ({os.path.getsize(local)} bytes)")
    return 0


def command_list(arguments):
    for sequence, files in sorted(crashes_in(arguments.dir).items()):
        summary = ""
        if "record" in files:
            with open(files["record"], errors="replace") as file:
                text = file.read()
            exception = re.search(r"^Exception:\s+(.*)$", text, re.M)
            task = re.search(r"^Task:\s+(.*)$", text, re.M)
            summary = f"{exception.group(1) if exception else '?'} in {task.group(1) if task else '?'}"
        print(f"{sequence:4d}  {' '.join(sorted(files)):20s}  {summary}")
    return 0


def command_show(arguments):
    sequence, files = find_crash(arguments.dir, arguments.seq)
    if "record" in files:
        with open(files["record"], errors="replace") as file:
            print(file.read().rstrip())
    if "log" in files:
        with open(files["log"], "rb") as file:
            lines = file.read().decode("utf-8", "replace").replace("\r", "").rstrip("\n").split("\n")
        shown = lines if arguments.lines == 0 else lines[-arguments.lines:]
        print(f"\nLast {len(shown)} of {len(lines)} log lines ({files['log']}):")
        print("\n".join(shown))
    return 0


def command_gdb(arguments):
    if arguments.core is not None:
        core = arguments.core
        record_path = re.sub(r"-core\.elf$", "-record.txt", core)
    else:
        sequence, files = find_crash(arguments.dir, arguments.seq)
        if "core" not in files:
            raise CrashError(f"crash {sequence} has no core file")
        core = files["core"]
        record_path = files.get("record", "")
    if not os.path.exists(record_path):
        raise CrashError(f"no crash record next to {core}: it gives the version of the build that crashed")
    with open(record_path, errors="replace") as file:
        version, build_hash = read_record_version(file.read())
    if arguments.release:
        nuttx, user = release_elfs(version, build_hash, arguments.cache)
    else:
        nuttx, user = local_elfs(arguments.elf_dir, version, build_hash)
    command = gdb_command(nuttx, user, core, arguments.batch, arguments.ex or [])
    print(shlex.join(command), file=sys.stderr)
    if arguments.print_only:
        return 0
    return subprocess.call(command)


def command_dtcm(arguments):
    os.makedirs(arguments.out, exist_ok=True)
    dump = os.path.join(arguments.out, "dtcm.bin")
    if arguments.dump:
        dump = arguments.dump
    else:
        openocd_dir = arguments.openocd or os.environ.get("MEADOW_OPENOCD_DIR")
        if not openocd_dir:
            raise CrashError("set MEADOW_OPENOCD_DIR or pass --openocd")
        read_dtcm(openocd_dir, dump)
    with open(dump, "rb") as file:
        data = file.read()
    if len(data) != DTCM_SIZE:
        raise CrashError(f"{dump} is {len(data)} bytes, not the {DTCM_SIZE} bytes of DTCM")
    record = decode_record(data[RECORD_OFFSET:])
    if not record["valid"]:
        print("No valid crash record in DTCM.")
        return 1
    print(format_record(record))
    prefix = os.path.join(arguments.out, f"dtcm-{record['sequence']}")
    if (record["status"] & STATUS_LOG_DONE) and (0 < record["log_length"] <= LOG_SIZE):
        with open(prefix + "-log.txt", "wb") as file:
            file.write(data[LOG_OFFSET:LOG_OFFSET + record["log_length"]])
        print(f"Log:  {prefix}-log.txt")
    if (record["status"] & STATUS_CORE_DONE) and (0 < record["core_length"] <= CORE_SIZE):
        with open(prefix + "-core.elf", "wb") as file:
            file.write(data[CORE_OFFSET:CORE_OFFSET + record["core_length"]])
        print(f"Core: {prefix}-core.elf")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)

    fetch = commands.add_parser("fetch", help="copy the OS crash files from the board")
    fetch.add_argument("--out", default="meadow-crash", help="local directory (default: ./meadow-crash)")
    fetch.add_argument("-s", "--port", help="Meadow serial port")
    fetch.set_defaults(handler=command_fetch)

    listing = commands.add_parser("list", help="list the crashes in a local directory")
    listing.add_argument("--dir", default="meadow-crash")
    listing.set_defaults(handler=command_list)

    show = commands.add_parser("show", help="print a crash record and the end of its log")
    show.add_argument("--dir", default="meadow-crash")
    show.add_argument("--seq", type=int, help="crash sequence number (default: the highest)")
    show.add_argument("--lines", type=int, default=40, help="log lines to print, 0 for all (default: 40)")
    show.set_defaults(handler=command_show)

    gdb = commands.add_parser("gdb", help="open a core in GDB")
    gdb.add_argument("core", nargs="?", help="core file (default: the core of --seq in --dir)")
    gdb.add_argument("--dir", default="meadow-crash")
    gdb.add_argument("--seq", type=int, help="crash sequence number (default: the highest)")
    gdb.add_argument("--release", action="store_true", help="use the ELF files of the release named in the crash record")
    gdb.add_argument("--elf-dir", default=DEFAULT_ELF_DIR, help=f"directory of a local build (default: {DEFAULT_ELF_DIR})")
    gdb.add_argument("--cache", default=DEFAULT_CACHE_DIR, help=f"release download cache (default: {DEFAULT_CACHE_DIR})")
    gdb.add_argument("--batch", action="store_true", help="print the threads and the backtrace, then exit")
    gdb.add_argument("--ex", action="append", help="extra GDB command (repeatable)")
    gdb.add_argument("--print-only", action="store_true", help="print the GDB command without running it")
    gdb.set_defaults(handler=command_gdb)

    dtcm = commands.add_parser("dtcm", help="read the crash data from DTCM over SWD")
    dtcm.add_argument("--out", default="meadow-crash")
    dtcm.add_argument("--openocd", help="Meadow OpenOCD build (default: $MEADOW_OPENOCD_DIR)")
    dtcm.add_argument("--dump", help="decode an existing 128 KB DTCM dump instead of reading the board")
    dtcm.set_defaults(handler=command_dtcm)

    arguments = parser.parse_args(argv)
    try:
        return arguments.handler(arguments)
    except CrashError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
