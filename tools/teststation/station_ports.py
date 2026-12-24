#!/usr/bin/env python3
"""Find each board's serial ports and debug probe by USB identity, never by port name.

  station ports                      everything attached, and which configured board it belongs to
  station ports --board feather      that board's roles, one per line
  station ports --board feather hcom one port only, for $(...); exit 1 when it is absent
  station ports --json

Roles: hcom (Meadow CLI), cdc2 (second USB port of a --dualcdc build), stlink (ST-Link virtual COM
port), esp_console (ESP-Prog channel B), esp_jtag (ESP-Prog channel A).

The Meadow and the ST-Link have USB serial numbers.  The ESP-Prog has none, so it is identified by
the USB socket it is plugged into: keep it in the same one.
"""

import argparse
import json
import plistlib
import subprocess
import sys
import time

from serial.tools import list_ports

from station_common import PersonNeeded, StationError, board_config, load_station, main_wrapper

MEADOW_VID = 0x2E6A
ST_VID = 0x0483
DFU_PID = 0xDF11
STLINK_PIDS = {0x3748, 0x374B, 0x374D, 0x374E, 0x374F, 0x3752, 0x3753, 0x3754, 0x3757}
FTDI_VID, FT2232_PID = 0x0403, 0x6010


def location_name(number):
    """The IOKit locationID in the form pyserial uses, such as 0-1.1."""
    text, rest = f"{number >> 24}-", number
    parts = []
    while rest & 0xF00000:
        parts.append(str((rest >> 20) & 0xF))
        rest = (rest << 4) & 0xFFFFFFFF
    return text + ".".join(parts)


def usb_devices():
    """Probes and boards on USB, including those with no serial port (a board in DFU mode)."""
    output = subprocess.run(["ioreg", "-p", "IOUSB", "-l", "-w0", "-a"], capture_output=True, timeout=30).stdout
    found = []

    def walk(node):
        vid, pid = node.get("idVendor"), node.get("idProduct")
        kind = None
        if vid == MEADOW_VID:
            kind = "meadow"
        elif (vid == ST_VID) and (pid == DFU_PID):
            kind = "dfu"
        elif (vid == ST_VID) and (pid in STLINK_PIDS):
            kind = "stlink"
        elif (vid == FTDI_VID) and (pid == FT2232_PID):
            kind = "esp_prog"
        if kind:
            found.append({"kind": kind, "serial": node.get("USB Serial Number"),
                          "location": location_name(node.get("locationID", 0)), "product": node.get("USB Product Name", "")})
        for child in node.get("IORegistryEntryChildren", []):
            walk(child)

    walk(plistlib.loads(output))
    return found


def serial_ports():
    return [{"device": p.device, "vid": p.vid, "pid": p.pid, "serial": p.serial_number, "location": p.location}
            for p in list_ports.comports() if p.vid is not None]


def assign_roles(board, ports):
    """Role to device for one board.  Pure, so the tests cover it without hardware."""
    roles = {}
    meadow = sorted(p["device"] for p in ports if (p["vid"] == MEADOW_VID) and (p["serial"] == board.get("meadow_serial")))
    #   macOS names the ports <serial>1 (HCOM) and <serial>3 (the second port).
    for role, device in zip(("hcom", "cdc2"), meadow):
        roles[role] = device
    for port in ports:
        if (port["vid"] == ST_VID) and board.get("stlink_serial") and (port["serial"] == board["stlink_serial"]):
            roles["stlink"] = port["device"]
    location = board.get("esp_prog_location")
    ftdi = sorted(p["device"] for p in ports
                  if (p["vid"] == FTDI_VID) and (p["pid"] == FT2232_PID) and location and (p["location"] == location))
    if len(ftdi) == 2:
        roles["esp_jtag"], roles["esp_console"] = ftdi
    return roles


def board_roles(board):
    return assign_roles(board, serial_ports())


def syslog_port(board, roles):
    return roles.get({"uart1": "stlink", "cdc2": "cdc2"}.get(board.get("syslog"), ""))


def wait_for_hcom(board, timeout_s=90):
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        port = board_roles(board).get("hcom")
        if port:
            return port
        time.sleep(0.5)
    if any(device["kind"] == "dfu" for device in usb_devices()):
        raise PersonNeeded(f"board {board['name']}: no USB port, and a board is in DFU mode; reset it")
    raise StationError(f"board {board['name']}: no USB port for {timeout_s} s")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--board")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("role", nargs="?")
    arguments = parser.parse_args()
    if arguments.board:
        roles = board_roles(board_config(load_station(), arguments.board))
        if arguments.role:
            if arguments.role not in roles:
                print(f"{arguments.board}: no {arguments.role} port", file=sys.stderr)
                return 1
            print(roles[arguments.role])
        elif arguments.json:
            print(json.dumps(roles, indent=2))
        else:
            for role, device in roles.items():
                print(f"{role:12} {device}")
        return 0 if roles else 1

    devices, ports = usb_devices(), serial_ports()
    try:
        boards = load_station().get("boards") or {}
    except StationError:
        boards = {}
    if arguments.json:
        print(json.dumps({"usb": devices, "ports": ports}, indent=2))
        return 0
    owners = {}
    for name, board in boards.items():
        owners.update({device: f"{name} {role}" for role, device in assign_roles(board, ports).items()})
    for device in devices:
        print(f"{device['kind']:9} serial={device['serial'] or '-':26} location={device['location']:10} {device['product']}")
        for port in ports:
            if port["location"] == device["location"]:
                print(f"          {port['device']:40} {owners.get(port['device'], 'not in station.yaml')}")
    if not devices:
        print("No Meadow boards or debug probes found.")
        return 1
    return 0


if __name__ == "__main__":
    main_wrapper(main)
