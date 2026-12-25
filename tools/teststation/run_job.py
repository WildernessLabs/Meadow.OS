#!/usr/bin/env python3
"""Run a test job: check the bench, write the build, run each test, watch it, collect the evidence
of a failure, classify it, and decide whether to go on.

  station run JOB.yaml              a path, or the name of a file in ~/teststation/jobs
  station run JOB.yaml --dry-run    check the job, the bench and the sources; do not touch a board
  station run JOB.yaml --wait 3600  wait up to an hour for a job that is already using the board

Jobs for different boards can run at the same time: start each one with its own command.

tools/testrunner runs each test and gives the verdict.  Results are in ~/teststation/runs/<job>.
Exit codes: 0 all passed, 1 a test failed, 3 someone is needed at the bench, 4 the bench failed.
"""

import argparse
import contextlib
import glob
import os
import re
import shutil
import socket
import subprocess
import sys
import time
import urllib.request

import yaml

from capture import Capture
from collect import collect
from install_board import fetch_build, install, prepare_sources, reset_board
from station_common import (EXIT_ENVIRONMENT, EXIT_FAIL, EXIT_PASS, EXIT_PERSON, RUNS, STATION_ROOT, TOOL_DIR, PersonNeeded,
                            StationError, board_config, load_station, load_yaml, lock, log, main_wrapper, now, read_json, redact,
                            stop_tree, workspace, write_json)
from station_ports import board_roles, syslog_port, wait_for_hcom
from triage import explained, triage_attempt

DEFAULT_APP_CLASS = "F7CoreComputeV2"
INFRASTRUCTURE = ("port", "cli-timeout", "deploy", "station")
DEFAULT_TIMEOUT_S = 900
DEFAULT_STALL_S = 900
MEMORY_WAIT_S = 3600
BUILD_MARGIN_S = 900            # the runner's timeout covers the app build; this covers stopping it


#
#   Job set-up.
#

def board_network_config(board, network, country_code):
    """meadow.config.yaml for this board and network.  DefaultInterface chooses the adapter."""
    config = {"Device": {"Name": "MeadowTests"}}
    if network != "none":
        interface = {"wifi": "WiFi", "ethernet": "Ethernet"}[network]
        config["Network"] = {"Interfaces": [{"Name": interface, "UseDHCP": True}], "DefaultInterface": interface,
                             "CountryCode": country_code, "DnsServers": ["1.1.1.1", "8.8.8.8"]}
    config["CoProcessor"] = {"AutomaticallyStartNetwork": network == "wifi", "AutomaticallyReconnect": True, "MaximumRetryCount": 7}
    if board.get("syslog", "none") != "none":
        #   Relay the ESP32's log into the syslog: the only ESP32 output on a board with no ESP-Prog.
        config["CoProcessor"].update({"LogDestination": "UART", "LogComponents": "WiFi;Messages;System"})
        config["InternalDebug"] = {"TraceLevel": 2}
        if board["syslog"] == "uart1":
            config["InternalDebug"]["Uart1Use"] = "trace"
    return config


def select_tests(job, tree, config_path):
    """The job's tests as (name, mode, single-test manifest, limits, source directory)."""
    selected = []
    for wanted in job["tests"]:
        manifest = load_yaml(os.path.join(tree, wanted.get("manifest", "tests/managed/manifest.yaml")))
        entry = next((test for test in manifest["tests"] if test["name"] == wanted["name"]), None)
        if entry is None:
            raise StationError(f"no test '{wanted['name']}' in {wanted.get('manifest', 'the manifest')}")
        entry = dict(entry, config=config_path)
        timeout_s = wanted.get("timeout_s", entry.get("timeout_s", DEFAULT_TIMEOUT_S))
        entry["timeout_s"] = timeout_s
        for mode in wanted.get("modes", entry.get("modes", ["jit"])):
            single = {"defaults": manifest.get("defaults", {}), "modes": manifest["modes"], "tests": [dict(entry, modes=[mode])]}
            selected.append({"name": wanted["name"], "mode": mode, "manifest": single, "timeout_s": timeout_s,
                             "stall_s": wanted.get("stall_s", DEFAULT_STALL_S), "needs_network": "config" in next(
                                 test for test in manifest["tests"] if test["name"] == wanted["name"]),
                             "source": os.path.join(tree, os.path.dirname(entry["project"]))})
    return selected


def compatibility_problems(tests, board, network, server):
    """Reasons a test app cannot run on this board and network.  The apps gain support by reading the
    MEADOW_TEST_* build properties, so this looks for those names in each app's sources."""
    problems = []
    for test in {test["name"]: test for test in tests}.values():
        text = ""
        for path in glob.glob(os.path.join(test["source"], "*.cs*")):
            with open(path, encoding="utf-8-sig") as file:
                text += file.read()
        if (board["app_class"] != DEFAULT_APP_CLASS) and ("MEADOW_TEST_BOARD" not in text):
            problems.append(f"{test['name']} is built for {DEFAULT_APP_CLASS} only, not {board['app_class']}")
        if not test["needs_network"]:
            continue
        if network == "none":
            problems.append(f"{test['name']} needs a network")
        if (network == "ethernet") and ("MEADOW_TEST_NETWORK" not in text):
            problems.append(f"{test['name']} supports WiFi only")
        fixed = re.search(r'string (?:LocalServer|IdleServer) = "([\d.]+)"', text)
        if fixed and (fixed.group(1) != server) and ("MEADOW_TEST_SERVER" not in text):
            problems.append(f"{test['name']} has the server address {fixed.group(1)} in its source; this station is {server or 'not set'}")
    return problems


def check_bench(station, board, tests, installing):
    """Everything that would make a run fail for reasons that have nothing to do with the software."""
    problems = []
    free_gb = shutil.disk_usage(STATION_ROOT).free / 1e9
    if free_gb < station.get("min_free_gb", 20):
        problems.append(f"only {free_gb:.0f} GB free")
    roles = board_roles(board)
    if "hcom" not in roles:
        #   The OS is written over SWD, so an install also works on a board in DFU mode or with no
        #   working OS.  The install checks that the USB port appears afterwards.
        if installing:
            log(f"{board['name']}: no USB port (DFU mode, or no working OS); the install will write the OS over SWD")
        else:
            problems.append(f"no USB port for board {board['name']}, and the job does not install an OS")
    if (board.get("syslog", "none") == "uart1") and ("stlink" not in roles):
        problems.append("the ST-Link virtual COM port is missing")
    if board.get("esp_prog_location") and ("esp_console" not in roles):
        problems.append("the ESP-Prog is not at its configured USB location")
    if any(test["needs_network"] for test in tests):
        fixtures = station.get("fixtures") or {}
        address = fixtures.get("address")
        if not address:
            problems.append("fixtures.address is not set in station.yaml")
        else:
            try:
                urllib.request.urlopen(f"http://{address}:{fixtures['web_port']}/", timeout=10).close()
            except OSError as ex:
                problems.append(f"web server {address}:{fixtures['web_port']}: {ex}")
            try:
                socket.create_connection((address, fixtures["idle_port"]), timeout=10).close()
            except OSError as ex:
                problems.append(f"idle server {address}:{fixtures['idle_port']}: {ex}")
    return problems


#
#   One attempt at one test.
#

def test_environment(job, station, board):
    server = (station.get("fixtures") or {}).get("address") or ""
    environment = dict(os.environ, MEADOW_CLI=os.path.join(TOOL_DIR, "meadow_on_port.sh"), MEADOW_PORT=wait_for_hcom(board),
                       MEADOW_RUNTIME_DIR=workspace(board, "runtime"),
                       MEADOW_CORE_DIR=workspace(board, "managed", "Meadow.Core"), MEADOW_TEST_BOARD=board["app_class"],
                       MEADOW_TEST_NETWORK=job.get("network", "none"), MEADOW_TEST_SERVER=server, MEADOW_SOAK_SERVER=server)
    #   NuGet's audit reports a high-severity advisory for the YamlDotNet version Meadow.Core uses, and
    #   Meadow.Core treats warnings as errors.  MSBuild reads this variable as a property; the restore
    #   ignores the same setting in Directory.Build.rsp.  The warning stays in the log.
    environment["WarningsNotAsErrors"] = "NU1903"
    environment.update({key: str(value) for key, value in (job.get("env") or {}).items()})
    return environment


def output_size(directory):
    return sum(os.path.getsize(path) for path in glob.glob(os.path.join(directory, "*", "*", "output.log")))


def app_started(directory):
    """True once the app is built, deployed and running."""
    for path in glob.glob(os.path.join(directory, "*", "events.jsonl")):
        with open(path, encoding="utf-8") as file:
            if '"app_started"' in file.read():
                return True
    return False


def run_attempt(test, tree, directory, environment, captures):
    """Run the test runner for one test.  It gives the verdict; this only stops it when the output
    goes quiet for stall_s, so that a hung board does not use up the rest of a long soak."""
    manifest_path = os.path.join(directory, "manifest.yaml")
    with open(manifest_path, "w", encoding="utf-8") as file:
        yaml.safe_dump(test["manifest"], file, sort_keys=False)
    command = [sys.executable, os.path.join(tree, "tools", "testrunner", "testrunner.py"), "--manifest", manifest_path,
               "--runs-dir", directory]
    for item in captures:
        item.start()
    #   One app build at a time.  Released when the app starts, so the tests themselves overlap.
    building = contextlib.ExitStack()
    building.enter_context(lock("memory", MEMORY_WAIT_S))
    started = last_change = time.monotonic()
    size = 0
    stopped = None
    with open(os.path.join(directory, "runner.log"), "w", encoding="utf-8") as output:
        process = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, env=environment)
        try:
            while process.poll() is None:
                time.sleep(2)
                clock = time.monotonic()
                if app_started(directory):
                    building.close()
                current = output_size(directory)
                if current != size:
                    size, last_change = current, clock
                if clock - last_change > test["stall_s"]:
                    stopped = ("stalled", f"no output for {test['stall_s']} s, {int(clock - started)} s into the test")
                    break
                if clock - started > test["timeout_s"] + BUILD_MARGIN_S:
                    stopped = ("timeout", "the test runner did not stop at its own limit")
                    break
        finally:
            stop_tree(process)
            building.close()
    results = glob.glob(os.path.join(directory, "*", f"{test['name']}-{test['mode']}", "result.json"))
    result = read_json(results[0], None) if results else None
    if (stopped is not None) or (result is None):
        kind, detail = stopped or ("station", "the test runner gave no result; see runner.log")
        result = {"name": f"{test['name']}-{test['mode']}", "verdict": "fail", "kind": kind, "detail": detail, "cases": [], "info": [],
                  "counts": {}, "duration_s": round(time.monotonic() - started, 1)}
    return result


def decide(result, attempt, triage, model_may_rerun):
    """What to do after an attempt: 'next', 'rerun' or 'stop'.  At most one rerun of any test, and a
    failure stays a failure in the report even if the rerun passes."""
    if result["verdict"] == "pass":
        return "next"
    #   The CLI can exit without a line the runner knows as a build error; the logs still show it.
    if (result["kind"] == "build") or (triage.get("category") == "build"):
        return "stop"
    if attempt > 1:
        return "next"
    if result["kind"] in INFRASTRUCTURE:
        return "rerun"
    if model_may_rerun and (triage.get("source") in ("model", "claude")) and (triage.get("next_step") == "rerun"):
        return "rerun"
    return "next"


#
#   The job.
#

def notify(station, message):
    log(message)
    url = station.get("notify_url")
    if url:
        try:
            urllib.request.urlopen(urllib.request.Request(url, message.encode()), timeout=15).close()
        except OSError as ex:
            log(f"notification failed: {ex}")


def write_summary(directory, record):
    lines = [f"# {record['job']} on {record['board']}: {record['outcome']}", "",
             f"- Build: {record['build'].get('spec')} (commit {str(record['build'].get('commit'))[:11]}), OS {record['device'].get('os', '?')}",
             f"- Network: {record['network']}", f"- Started {record['started']}, finished {record['finished']}"]
    lines += [f"- **{note}**" for note in record["notes"]]
    lines += ["", "| Attempt | Verdict | Time | Category | Summary |", "|---|---|---|---|---|"]
    for attempt in record["attempts"]:
        result, triage = attempt["result"], attempt.get("triage") or {}
        verdict = result["verdict"] + (f" ({result['kind']})" if result.get("kind") else "")
        summary = (triage.get("summary") or result.get("detail") or "").replace("|", "/").replace("\n", " ")
        category = f"{triage['category']} ({triage['source']})" if triage else ""
        lines.append(f"| {attempt['directory']} | {verdict} | {result.get('duration_s')}s | {category} | {summary[:200]} |")
    lines += ["", "Categories come from fixed rules or a model and are hints. The verdicts come from the test runner.", ""]
    for attempt in record["attempts"]:
        for name, count in (attempt.get("captured") or {}).items():
            if count == 0:
                lines.append(f"- {attempt['directory']}: {name} captured nothing. Check the wiring; silence is not evidence.")
    with open(os.path.join(directory, "summary.md"), "w", encoding="utf-8") as file:
        file.write("\n".join(lines) + "\n")


def run_tests(station, job, board, build, tests, directory, record):
    settings = station.get("triage") or {}
    environment = test_environment(job, station, board)
    bench_failures = 0
    for test in tests:
        attempt = 1
        while True:
            name = f"{test['name']}-{test['mode']}" + (f"-rerun{attempt - 1}" if attempt > 1 else "")
            attempt_dir = os.path.join(directory, name)
            os.makedirs(attempt_dir)
            captures = [Capture(os.path.join(attempt_dir, "syslog.log"), lambda: syslog_port(board, board_roles(board)), "syslog"),
                        Capture(os.path.join(attempt_dir, "esp_console.log"), lambda: board_roles(board).get("esp_console"), "esp_console")]
            captures = [item for item, wanted in zip(captures, (board.get("syslog", "none") != "none", board.get("esp_prog_location")))
                        if wanted]
            log(f"{name}: started")
            entry = {"directory": name}
            try:
                entry["result"] = result = run_attempt(test, workspace(board, "Meadow.OS"), attempt_dir, environment, captures)
                log(f"{name}: {result['verdict']} {result.get('kind') or ''} {redact(str(result.get('detail') or ''))[:200]}")
                if result["verdict"] != "pass":
                    entry["facts"] = collect(board, build, os.path.join(attempt_dir, "board"))
            finally:
                for item in captures:
                    item.stop()
            entry["captured"] = {item.name: item.received for item in captures}
            if result["verdict"] != "pass":
                with lock("memory", MEMORY_WAIT_S):
                    entry["triage"] = triage_attempt(settings, attempt_dir, result, entry["facts"])
                log(f"{name}: {entry['triage']['category']}: {entry['triage'].get('summary', '')[:200]}")
            write_json(os.path.join(attempt_dir, "attempt.json"), entry)
            record["attempts"].append(entry)
            write_json(os.path.join(directory, "job.json"), record)

            bench_failures = bench_failures + 1 if result.get("kind") in INFRASTRUCTURE else 0
            action = decide(result, attempt, entry.get("triage") or {}, settings.get("model_may_rerun", False))
            if bench_failures >= 2:
                raise StationError("two bench failures in a row; stopping")
            if action == "stop":
                raise StationError(f"{name}: the test app did not build, and the others may fail the same way; see output.log")
            if result["verdict"] != "pass":
                #   Leave nothing of the failed test behind.  This also proves that the board still answers.
                reset_board(board)
            if action != "rerun":
                break
            attempt += 1


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("job")
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--allow-fork", action="store_true")
    parser.add_argument("--wait", type=int, default=0, metavar="S", help="seconds to wait for the station to be free")
    arguments = parser.parse_args()
    path = arguments.job if os.path.exists(arguments.job) else os.path.join(STATION_ROOT, "jobs", arguments.job)
    if not os.path.exists(path) and os.path.exists(path + ".yaml"):
        path += ".yaml"
    job = load_yaml(path)
    station = load_station()
    board = board_config(station, job["board"])
    network = job.get("network", "none")
    if network not in ["none"] + list(board.get("networks") or []):
        raise StationError(f"board {board['name']} has no {network}")

    with lock(board["name"], arguments.wait):
        started = now()
        job_name = os.path.splitext(os.path.basename(path))[0]
        directory = os.path.join(RUNS, f"{started:%Y%m%d-%H%M%S}-{job_name}")
        os.makedirs(directory)
        record = {"job": job_name, "board": board["name"], "network": network, "started": started.isoformat(timespec="seconds"),
                  "finished": None, "outcome": "incomplete", "build": {}, "device": {}, "notes": [], "attempts": []}
        code = EXIT_ENVIRONMENT
        try:
            build = fetch_build(station, job["build"], arguments.allow_fork)
            record["build"] = read_json(os.path.join(build, "build.json"), {})
            prepare_sources(station, board, build)
            config_path = os.path.join(directory, "meadow.config.yaml")
            with open(config_path, "w", encoding="utf-8") as file:
                yaml.safe_dump(board_network_config(board, network, (station.get("fixtures") or {}).get("country_code", "GB")), file,
                               sort_keys=False)
            tests = select_tests(job, workspace(board, "Meadow.OS"), config_path)
            problems = compatibility_problems(tests, board, network, (station.get("fixtures") or {}).get("address"))
            problems += check_bench(station, board, tests, job.get("install", True))
            if problems:
                raise StationError("; ".join(problems))
            if arguments.dry_run:
                record["outcome"], code = "dry run: ready", EXIT_PASS
            else:
                if job.get("install", True):
                    record["device"] = install(board, build)
                else:
                    reset_board(board)
                    record["notes"].append("install: false, so the ELF files may not match the OS on the board")
                run_tests(station, job, board, build, tests, directory, record)
                failed = sum(1 for attempt in record["attempts"] if attempt["result"]["verdict"] != "pass")
                record["outcome"] = "PASS" if failed == 0 else f"FAIL ({failed} of {len(record['attempts'])} attempts)"
                code = EXIT_PASS if failed == 0 else EXIT_FAIL
        except PersonNeeded as ex:
            record["outcome"], code = "PERSON NEEDED", EXIT_PERSON
            record["notes"].append(redact(str(ex)))
        except StationError as ex:
            record["outcome"] = "BENCH FAILURE"
            record["notes"].append(redact(str(ex)))
        finally:
            record["finished"] = now().isoformat(timespec="seconds")
            write_json(os.path.join(directory, "job.json"), record)
            write_summary(directory, record)
        for note in record["notes"]:
            log(note)
        notify(station, f"{job_name} on {board['name']}: {record['outcome']}")
        print(os.path.join(directory, "summary.md"))
        return code


if __name__ == "__main__":
    main_wrapper(main)
