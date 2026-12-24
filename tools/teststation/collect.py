#!/usr/bin/env python3
"""Collect the evidence from a board: the RAM syslog and crash memory over SWD, then a reset, then
the crash files, with a backtrace from the ELF files of the build on the board.

  station collect --board feather --build DIR --out DIR

The order matters.  The next boot overwrites the RAM log and turns crash memory into files, so the
SWD reads come first.  They do not halt the processor.  This resets the board and leaves the
runtime disabled.
"""

import argparse
import os
import re
import subprocess
import sys

from station_common import (EXIT_PASS, STATE, StationError, board_config, device_info, load_station, lock, log, main_wrapper,
                            meadow, openocd, read_json, redact, run, workspace, write_json)
from station_ports import wait_for_hcom
from install_board import disable_runtime, reset_board

DTCM_BASE, DTCM_SIZE = 0x20000000, 0x20000
RAMLOG_SIZE = 0x8000
RAMLOG_MAGIC = 0x12345678


def ramlog_address(build):
    output = subprocess.run(["arm-none-eabi-nm", os.path.join(build, "nuttx.elf")], capture_output=True, text=True, timeout=60).stdout
    match = re.search(r"^([0-9a-f]+) \w g_sysbuffer$", output, re.M)
    if match is None:
        raise StationError("g_sysbuffer is not in nuttx.elf")
    return int(match.group(1), 16)


def decode_ramlog(data):
    """RAM log text: a magic number, the count of bytes written, then a circular buffer."""
    if int.from_bytes(data[0:4], "little") != RAMLOG_MAGIC:
        raise StationError("no RAM log at g_sysbuffer: the ELF files are not from the build on the board")
    head, buffer = int.from_bytes(data[4:8], "little"), data[8:]
    if head > len(buffer):
        split = head % len(buffer)
        buffer = buffer[split:] + buffer[:split]
    else:
        buffer = buffer[:head]
    return buffer.replace(b"\0", b"").decode("utf-8", "replace")


def crash_tool(board, arguments, timeout_s=180):
    return run([sys.executable, os.path.join(workspace(board, "Meadow.OS"), "tools", "crash", "meadow_crash.py")] + arguments, timeout_s)


def write_text(path, text):
    with open(path, "w", encoding="utf-8") as file:
        file.write(redact(text))


def collect(board, build, out, swd=True):
    """Every step is separate: one that fails is noted and the rest still run."""
    out = os.path.abspath(out)
    os.makedirs(out, exist_ok=True)
    facts = {"notes": [], "new_crashes": []}

    def step(name, action):
        try:
            return action()
        except (StationError, OSError, subprocess.SubprocessError) as ex:
            facts["notes"].append(f"{name}: {redact(str(ex))[:300]}")
            log(f"collect: {name} failed: {redact(str(ex))[:200]}")
            return None

    def read_memory():
        ramlog, dtcm = os.path.join(out, "ramlog.bin"), os.path.join(out, "dtcm.bin")
        openocd(board, ["init", f"dump_image {{{ramlog}}} {ramlog_address(build):#x} {RAMLOG_SIZE:#x}",
                        f"dump_image {{{dtcm}}} {DTCM_BASE:#x} {DTCM_SIZE:#x}"])
        with open(ramlog, "rb") as file:
            write_text(os.path.join(out, "ramlog.txt"), decode_ramlog(file.read()))
        #   The text is redacted; the raw image is not, so it is not kept.
        os.remove(ramlog)
        code, output = crash_tool(board, ["dtcm", "--dump", dtcm, "--out", os.path.join(out, "dtcm")])
        write_text(os.path.join(out, "dtcm.txt"), output)
        if code != 0:
            facts["notes"].append("no crash record in DTCM")

    def read_files():
        crash_dir = os.path.join(out, "crash")
        code, output = crash_tool(board, ["fetch", "--out", crash_dir, "--port", wait_for_hcom(board)], 600)
        if code != 0:
            facts["notes"].append(f"crash fetch: {redact(output.strip()[-200:])}")
        os.makedirs(crash_dir, exist_ok=True)
        #   file read needs an absolute local path.
        meadow(["file", "read", "/meadow0/crash/mono_error.txt", os.path.join(crash_dir, "mono_error.txt")], 60)
        sequences = sorted({int(m.group(1)) for m in (re.match(r"os-(\d+)-", name) for name in os.listdir(crash_dir)) if m})
        #   The board keeps its last four crashes, so remember which ones an earlier run reported.
        state_path = os.path.join(STATE, f"crashes-{board['name']}.json")
        seen = read_json(state_path, [])
        facts["new_crashes"] = [sequence for sequence in sequences if sequence not in seen]
        for sequence in facts["new_crashes"]:
            _, record = crash_tool(board, ["show", "--dir", crash_dir, "--seq", str(sequence)])
            _, trace = crash_tool(board, ["gdb", "--dir", crash_dir, "--seq", str(sequence), "--elf-dir", build, "--batch"])
            write_text(os.path.join(out, f"crash-{sequence}.txt"), record + "\n" + trace)
        write_json(state_path, sorted(set(seen) | set(sequences))[-50:])

    if swd:
        step("memory over SWD", read_memory)
    step("reset", lambda: reset_board(board))
    step("disable the runtime", disable_runtime)
    facts["device"] = step("device info", device_info)
    step("crash files", read_files)
    write_json(os.path.join(out, "collected.json"), facts)
    return facts


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--board", required=True)
    parser.add_argument("--build", required=True, help="directory with the ELF files of the build on the board")
    parser.add_argument("--out", required=True)
    parser.add_argument("--no-swd", action="store_true")
    arguments = parser.parse_args()
    board = board_config(load_station(), arguments.board)
    with lock(board["name"]):
        facts = collect(board, os.path.abspath(arguments.build), arguments.out, not arguments.no_swd)
    log(f"new crashes: {facts['new_crashes'] or 'none'}; {arguments.out}")
    return EXIT_PASS


if __name__ == "__main__":
    main_wrapper(main)
