#!/usr/bin/env python3
"""Write a Meadow.OS build to a board: the OS over SWD, then the matching Mono runtime over USB.

  station install --board feather --build ci:main      newest successful CI build of a branch
  station install --board feather --build run:12345    one CI run
  station install --board feather --build pr:1010      the CI build of a pull request's head
  station install --board feather --build dir:PATH     a directory laid out like ~/teststation/builds/*
  station install --build ci:main --fetch-only         download only; touches no board
  station install --board feather --wifi               store the WiFi credentials on the ESP32

The OS and the runtime are always written together, from the same build.  The runtime is left
disabled: 'meadow app run' enables it when it deploys an app.  The ESP32 firmware is not changed.
"""

import argparse
import json
import os
import re
import shutil
import tempfile

from station_common import (BUILDS, EXIT_PASS, SOURCES, WIFI_CONFIG, PersonNeeded, StationError, board_config, checked,
                            device_info, load_station, lock, log, main_wrapper, meadow, meadow_command, openocd, read_json, redact,
                            run, select_port, workspace, write_json)
from station_ports import wait_for_hcom

WORKFLOW = "build-system.yml"
FIRMWARE_STORE = os.path.expanduser("~/Library/Application Support/WildernessLabs/Firmware")
OS_IMAGES = ("Meadow.OS.bin", "Meadow.OS.Update.bin", "Meadow.OS.Runtime.bin")
ELF_FILES = ("nuttx.elf", "nuttx_user.elf")
MANAGED = os.path.join(SOURCES, "managed")
LOCK_WAIT_S = 1800


#
#   Builds.
#

def find_run(repository, spec, allow_fork=False):
    """(run id, source commit) of the CI run a build spec names."""
    kind, _, value = spec.partition(":")
    fields = ["--json", "databaseId,headSha,conclusion"]
    if kind == "run":
        run = json.loads(checked(["gh", "run", "view", value, "-R", repository] + fields, 60))
        return run["databaseId"], run["headSha"]
    command = ["gh", "run", "list", "-R", repository, "--workflow", WORKFLOW, "--status", "success", "-L", "1"] + fields
    if kind == "ci":
        command += ["--branch", value or "main", "--event", "push"]
    elif kind == "pr":
        pull = json.loads(checked(["gh", "pr", "view", value, "-R", repository, "--json", "headRefOid,isCrossRepository"], 60))
        if pull["isCrossRepository"] and not allow_fork:
            raise StationError(f"PR {value} comes from a fork; read the change, then use --allow-fork")
        command += ["--commit", pull["headRefOid"]]
    else:
        raise StationError(f"unknown build '{spec}' (use ci:, run:, pr: or dir:)")
    runs = json.loads(checked(command, 60))
    if not runs:
        raise StationError(f"no successful CI build for {spec}")
    return runs[0]["databaseId"], runs[0]["headSha"]


def find_file(directory, name):
    for folder, _, files in os.walk(directory):
        if name in files:
            return os.path.join(folder, name)
    raise StationError(f"{name} is not in the build ({directory})")


def fetch_build(station, spec, allow_fork=False):
    with lock("shared", LOCK_WAIT_S):
        return fetch_build_locked(station, spec, allow_fork)


def fetch_build_locked(station, spec, allow_fork):
    """Download a build once.  Returns its directory, which holds the images, the ELF files,
    meadow_assemblies/ and build.json."""
    if spec.startswith("dir:"):
        directory = os.path.abspath(os.path.expanduser(spec[4:]))
        for name in OS_IMAGES + ELF_FILES + ("build.json",):
            if not os.path.exists(os.path.join(directory, name)):
                raise StationError(f"{directory} has no {name}")
        return directory
    repository = station.get("repository", "WildernessLabs/Meadow.OS")
    run_id, commit = find_run(repository, spec, allow_fork)
    target = os.path.join(BUILDS, str(run_id))
    if os.path.exists(os.path.join(target, "build.json")):
        log(f"build {run_id} ({commit[:11]}) is already here")
        os.utime(target)
        return target
    log(f"downloading CI run {run_id} ({commit[:11]})")
    os.makedirs(BUILDS, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=BUILDS, prefix="download-") as download:
        checked(["gh", "run", "download", str(run_id), "-R", repository, "-n", "Meadow.OS", "-n", "Meadow.OS Debug Symbols",
                 "-n", "meadow_assemblies", "-D", download], 1200)
        staged = os.path.join(download, "staged")
        os.makedirs(staged)
        for name in OS_IMAGES + ELF_FILES + ("build-info.json",):
            shutil.copy(find_file(download, name), staged)
        shutil.copytree(os.path.dirname(find_file(download, "System.Private.CoreLib.dll")), os.path.join(staged, "meadow_assemblies"))
        write_json(os.path.join(staged, "build.json"), {"spec": spec, "run": run_id, "commit": commit})
        os.rename(staged, target)
    prune_builds(station.get("keep_builds", 5), keep=target)
    return target


def prune_builds(count, keep):
    """Delete the oldest downloaded builds.  Only directories named by a CI run number are touched."""
    builds = sorted((os.path.join(BUILDS, name) for name in os.listdir(BUILDS) if name.isdigit()), key=os.path.getmtime, reverse=True)
    for old in builds[count:]:
        if old != keep:
            shutil.rmtree(old)


def write_build_options(directory):
    """MSBuild reads this file for every project below it.  A test app builds Meadow.Core twice, with and
    without a runtime identifier; in parallel, both write the same .nupkg file and one of them fails."""
    with open(os.path.join(directory, "Directory.Build.rsp"), "w", encoding="utf-8") as file:
        file.write("-maxCpuCount:1\n-p:GeneratePackageOnBuild=false\n")


def prepare_sources(station, board, build):
    """Check out the Meadow.OS and runtime trees of a build: the test apps, and the runtime sources
    that MiniTests compiles.  They go in the board's workspace with a copy of the managed sources."""
    test_tree, runtime_tree = workspace(board, "Meadow.OS"), workspace(board, "runtime")
    os.makedirs(workspace(board, "managed"), exist_ok=True)
    write_build_options(workspace(board))
    for name in sorted(os.listdir(MANAGED)) if os.path.isdir(MANAGED) else []:
        source, copy = os.path.join(MANAGED, name), workspace(board, "managed", name)
        if not os.path.isdir(os.path.join(source, ".git")):
            continue
        if not os.path.isdir(copy):
            shutil.copytree(source, copy, symlinks=True)
        head = checked(["git", "-C", source, "rev-parse", "HEAD"], 60).strip()
        if checked(["git", "-C", copy, "rev-parse", "HEAD"], 60).strip() != head:
            checked(["git", "-C", copy, "fetch", "--quiet", "origin", head], 600)
            checked(["git", "-C", copy, "checkout", "--quiet", "--force", "--detach", head], 600)
    commit = read_json(os.path.join(build, "build.json"), {})["commit"]
    if not os.path.isdir(os.path.join(test_tree, ".git")):
        url = f"https://github.com/{station.get('repository', 'WildernessLabs/Meadow.OS')}.git"
        checked(["git", "clone", "--quiet", "--filter=blob:none", "--no-checkout", url, test_tree], 1800)
    checked(["git", "-C", test_tree, "fetch", "--quiet", "origin", commit], 600)
    checked(["git", "-C", test_tree, "checkout", "--quiet", "--force", "--detach", commit], 900)
    with open(os.path.join(test_tree, "MONO_RUNTIME_COMMIT"), encoding="utf-8") as pin_file:
        pin = dict(re.findall(r"^(\w+)=(\S+)$", pin_file.read(), re.M))
    if not os.path.isdir(os.path.join(runtime_tree, ".git")):
        checked(["git", "init", "--quiet", runtime_tree], 60)
        checked(["git", "-C", runtime_tree, "remote", "add", "origin", pin["repository"]], 60)
        checked(["git", "-C", runtime_tree, "sparse-checkout", "set", "src/mono/mono/mini"], 60)
    checked(["git", "-C", runtime_tree, "fetch", "--quiet", "--depth", "1", "--filter=blob:none", "origin", pin["commit"]], 1200)
    checked(["git", "-C", runtime_tree, "checkout", "--quiet", "--force", "--detach", pin["commit"]], 900)
    log(f"sources: Meadow.OS {commit[:11]}, runtime {pin['commit'][:11]}")


#
#   The board.
#

def reset_board(board):
    """Reset over SWD, which works when the OS does not answer, and wait for USB to come back."""
    openocd(board, ["init", "reset run", "sleep 500"])
    port = wait_for_hcom(board)
    select_port(port)
    return port


def disable_runtime(attempts=4):
    output = ""
    for _ in range(attempts):
        code, output = meadow(["runtime", "disable"], 60)
        if code == 0:
            return
    raise PersonNeeded(f"the runtime cannot be disabled; the board may be in a reset loop: {redact(output.strip()[-200:])}")


def write_runtime(board, image):
    for attempt in (1, 2):
        #   Here -s is a serial number, not a port.  Without it the CLI writes to the first Meadow it finds.
        code, output = run(["meadow", "firmware", "write", "runtime", "-f", image, "-s", board["meadow_serial"]], 1200)
        if (code == 0) and ("timed out" not in output.lower()):
            #   The staged copy only takes up space once it is in the runtime partition.
            meadow(["file", "delete", os.path.basename(image)], 60)
            return
        log(f"runtime write failed (attempt {attempt}): {redact(output.strip()[-200:])}")
        disable_runtime()
    raise StationError("the runtime could not be written")


def publish_to_store(build, version):
    """The CLI trims apps against meadow_assemblies from its firmware store, by OS version.  Without
    this entry it would silently use an older version's assemblies."""
    if not re.fullmatch(r"\d+(\.\d+){3}", version):
        raise StationError(f"unexpected OS version '{version}'")
    with lock("shared", LOCK_WAIT_S):
        copy_to_store(build, os.path.join(FIRMWARE_STORE, version))


def copy_to_store(build, target):
    if read_json(os.path.join(target, "build.json"), None) == read_json(os.path.join(build, "build.json"), {}):
        return                  # already there, and the other board may be building against it
    os.makedirs(target, exist_ok=True)
    for name in OS_IMAGES:
        shutil.copy(os.path.join(build, name), target)
    assemblies = os.path.join(target, "meadow_assemblies")
    if os.path.isdir(assemblies):
        shutil.rmtree(assemblies)
    shutil.copytree(os.path.join(build, "meadow_assemblies"), assemblies)
    shutil.copy(os.path.join(build, "build.json"), target)


def install(board, build):
    """Write a build and check that the board runs it.  Returns the device information."""
    image = os.path.join(build, "Meadow.OS.bin")
    log(f"{board['name']}: disabling the runtime")
    try:
        select_port(wait_for_hcom(board, 10))
        disable_runtime(attempts=1)
    except StationError as ex:
        #   Expected on a blank or crashed board; SWD does not need the OS.
        log(f"{board['name']}: continuing without it ({ex})")
    log(f"{board['name']}: writing the OS over SWD")
    openocd(board, ["init", "reset init", f"flash write_image erase {{{image}}} 0x08000000", f"verify_image {{{image}}} 0x08000000"], 300)
    reset_board(board)
    disable_runtime()
    log(f"{board['name']}: writing the runtime (several minutes)")
    write_runtime(board, os.path.join(build, "Meadow.OS.Runtime.bin"))
    #   device info reports the runtime version read at boot, so reset before comparing.
    reset_board(board)
    info = device_info()
    if info["os"] != info.get("runtime"):
        raise StationError(f"the OS is {info['os']} but the runtime is {info.get('runtime')}")
    publish_to_store(build, info["os"])
    log(f"{board['name']}: running {info['os']}")
    return info


def provision_wifi(board):
    """The OS sends the file's credentials to the ESP32 on the next boot, then deletes the file."""
    if not os.path.exists(WIFI_CONFIG):
        raise StationError(f"no {WIFI_CONFIG}")
    select_port(wait_for_hcom(board))
    disable_runtime()
    checked(meadow_command(["file", "write", "-f", WIFI_CONFIG, "-t", "wifi.config.yaml"]), 120)
    if "wifi.config.yaml" not in checked(meadow_command(["file", "list"]), 60):
        raise StationError("wifi.config.yaml was not written")
    reset_board(board)
    if "wifi.config.yaml" in checked(meadow_command(["file", "list"]), 60):
        raise StationError("wifi.config.yaml is still on the board after a reset, so it was not accepted")
    log(f"{board['name']}: WiFi credentials stored")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--board")
    parser.add_argument("--build")
    parser.add_argument("--fetch-only", action="store_true")
    parser.add_argument("--wifi", action="store_true", help="store the credentials in secrets/wifi.config.yaml on the ESP32")
    parser.add_argument("--allow-fork", action="store_true", help="accept a pull request from a fork (its code runs here)")
    arguments = parser.parse_args()
    if not (arguments.build or arguments.wifi) or not (arguments.board or arguments.fetch_only):
        parser.error("give --board with --build or --wifi, or --build with --fetch-only")
    station = load_station()
    if arguments.fetch_only:
        print(fetch_build(station, arguments.build, arguments.allow_fork))
        return EXIT_PASS
    board = board_config(station, arguments.board)
    with lock(board["name"]):
        if arguments.build:
            build = fetch_build(station, arguments.build, arguments.allow_fork)
            install(board, build)
        if arguments.wifi:
            provision_wifi(board)
    return EXIT_PASS


if __name__ == "__main__":
    main_wrapper(main)
