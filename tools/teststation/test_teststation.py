#!/usr/bin/env python3
"""Tests for the test station scripts.  No board, network or model is needed:

    python3 tools/teststation/test_teststation.py
"""

import os
import stat
import sys
import tempfile
import time
import unittest

import yaml

ROOT = tempfile.mkdtemp(prefix="teststation-")
os.environ["STATION_ROOT"] = ROOT
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import collect  # noqa: E402
import install_board  # noqa: E402
import run_job  # noqa: E402
import station_common  # noqa: E402
import station_ports  # noqa: E402
import triage  # noqa: E402

REPOSITORY = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))

#
#   Two boards, listed in an unhelpful order.  The values have the form seen on the bench.
#
PORTS = [
    {"device": "/dev/cu.usbmodemBBB3", "vid": 0x2E6A, "pid": 1, "serial": "BBB", "location": "0-1.5"},
    {"device": "/dev/cu.usbmodemAAA1", "vid": 0x2E6A, "pid": 1, "serial": "AAA", "location": "0-1.3"},
    {"device": "/dev/cu.usbmodemBBB1", "vid": 0x2E6A, "pid": 1, "serial": "BBB", "location": "0-1.5"},
    {"device": "/dev/cu.usbmodem1203", "vid": 0x0483, "pid": 0x374E, "serial": "ST-A", "location": "0-1.2"},
    {"device": "/dev/cu.usbmodem1403", "vid": 0x0483, "pid": 0x374E, "serial": "ST-B", "location": "0-1.4"},
    {"device": "/dev/cu.usbserial-1101", "vid": 0x0403, "pid": 0x6010, "serial": None, "location": "0-1.1"},
    {"device": "/dev/cu.usbserial-1100", "vid": 0x0403, "pid": 0x6010, "serial": None, "location": "0-1.1"},
]
FEATHER = {"name": "feather", "app_class": "F7FeatherV2", "meadow_serial": "AAA", "stlink_serial": "ST-A",
           "esp_prog_location": "0-1.1", "syslog": "uart1", "networks": ["wifi"]}
CCM = {"name": "ccm", "app_class": "F7CoreComputeV2", "meadow_serial": "BBB", "stlink_serial": "ST-B",
       "esp_prog_location": "", "syslog": "cdc2", "networks": ["ethernet", "wifi"]}


CCM_UART = dict(CCM, syslog="uart1")


class Ports(unittest.TestCase):
    def test_each_board_gets_its_own_ports(self):
        self.assertEqual(station_ports.assign_roles(FEATHER, PORTS),
                         {"hcom": "/dev/cu.usbmodemAAA1", "stlink": "/dev/cu.usbmodem1203",
                          "esp_jtag": "/dev/cu.usbserial-1100", "esp_console": "/dev/cu.usbserial-1101"})
        self.assertEqual(station_ports.assign_roles(CCM, PORTS),
                         {"hcom": "/dev/cu.usbmodemBBB1", "cdc2": "/dev/cu.usbmodemBBB3", "stlink": "/dev/cu.usbmodem1403"})

    def test_unset_probe_never_matches(self):
        self.assertNotIn("stlink", station_ports.assign_roles(dict(FEATHER, stlink_serial=""), PORTS))

    def test_location_matches_pyserial(self):
        self.assertEqual(station_ports.location_name(1114112), "0-1.1")
        self.assertEqual(station_ports.location_name(34676736), "2-1.1.2")

    def test_openocd_refuses_without_a_probe_serial(self):
        with self.assertRaises(station_common.StationError):
            station_common.openocd(dict(FEATHER, stlink_serial=""), ["init"])


class SaveIdentities(unittest.TestCase):
    MEADOW = {"kind": "meadow", "serial": "0123", "location": "0-1.3"}
    STLINK = {"kind": "stlink", "serial": "ST-9", "location": "0-1.2"}
    ESP_PROG = {"kind": "esp_prog", "serial": None, "location": "0-1.1"}

    def example(self):
        with open(os.path.join(REPOSITORY, "tools", "teststation", "station.example.yaml"), encoding="utf-8") as file:
            return file.read()

    def test_only_the_named_board_changes(self):
        before = self.example()
        after = station_ports.update_config(before, "ccm", station_ports.identities([self.MEADOW, self.STLINK]))
        boards = yaml.safe_load(after)["boards"]
        self.assertEqual((boards["ccm"]["meadow_serial"], boards["ccm"]["stlink_serial"]), ("0123", "ST-9"))
        self.assertEqual(boards["feather"], yaml.safe_load(before)["boards"]["feather"])
        self.assertEqual(before.count("#"), after.count("#"))
        self.assertEqual(station_ports.update_config(after, "ccm", {"meadow_serial": "", "stlink_serial": ""}), before)

    def test_esp_prog_location(self):
        values = station_ports.identities([self.MEADOW, self.STLINK, self.ESP_PROG])
        self.assertEqual(yaml.safe_load(station_ports.update_config(self.example(), "feather", values))["boards"]["feather"]
                         ["esp_prog_location"], "0-1.1")

    def test_ambiguous_or_missing_is_refused(self):
        for devices in ([self.MEADOW, self.STLINK, self.STLINK], [self.MEADOW], []):
            with self.assertRaises(station_common.StationError):
                station_ports.identities(devices)
        with self.assertRaises(station_common.StationError):
            station_ports.update_config(self.example(), "nosuch", {})


class TwoBoards(unittest.TestCase):
    def test_locks_are_separate(self):
        with station_common.lock("feather"), station_common.lock("ccm"):
            with self.assertRaises(station_common.StationError):
                with station_common.lock("ccm"):
                    pass

    def test_workspaces_are_separate(self):
        self.assertNotEqual(station_common.workspace(FEATHER, "Meadow.OS"), station_common.workspace(CCM, "Meadow.OS"))

    def test_every_command_names_its_board(self):
        station_common._port = None
        with self.assertRaises(station_common.StationError):
            station_common.meadow_command(["device", "info"])
        station_common.select_port("/dev/cu.usbmodemAAA1")
        self.assertEqual(station_common.meadow_command(["device", "info"])[-2:], ["-s", "/dev/cu.usbmodemAAA1"])

    def test_runtime_write_uses_the_serial_number(self):
        calls = []
        original = install_board.run
        install_board.run = lambda command, timeout_s: (calls.append(command), (0, ""))[1]
        station_common.select_port("/dev/cu.none")
        try:
            install_board.meadow, saved = (lambda *_: (0, "")), install_board.meadow
            install_board.write_runtime(CCM, "/x/Meadow.OS.Runtime.bin")
        finally:
            install_board.run, install_board.meadow = original, saved
        self.assertEqual(calls[0][-2:], ["-s", "BBB"])


class Evidence(unittest.TestCase):
    def ramlog(self, head, buffer):
        return collect.RAMLOG_MAGIC.to_bytes(4, "little") + head.to_bytes(4, "little") + buffer

    def test_ramlog(self):
        self.assertEqual(collect.decode_ramlog(self.ramlog(3, b"abc\0\0\0")), "abc")
        self.assertEqual(collect.decode_ramlog(self.ramlog(8, b"ghcdef")), "cdefgh")
        with self.assertRaises(station_common.StationError):
            collect.decode_ramlog(bytes(16))

    def test_redaction(self):
        station_common._secret_values = ["hunter22"]
        text = station_common.redact("joined with hunter22, ssid=Home password: 'a b' SSID 'My Net' done")
        for secret in ("hunter22", "Home", "a b", "My Net"):
            self.assertNotIn(secret, text)
        self.assertTrue(text.endswith("done"))
        station_common._secret_values = None


class BenchCheck(unittest.TestCase):
    def problems(self, installing, ports):
        original = run_job.board_roles
        run_job.board_roles = lambda board: station_ports.assign_roles(board, ports)
        try:
            return run_job.check_bench({"min_free_gb": 0}, CCM_UART, [], installing)
        finally:
            run_job.board_roles = original

    def test_dfu_mode_is_accepted_only_for_an_install(self):
        no_usb = [port for port in PORTS if port["serial"] != "BBB"]
        self.assertEqual(self.problems(True, no_usb), [])
        self.assertEqual(len(self.problems(False, no_usb)), 1)

    def test_the_debug_probe_is_always_needed(self):
        self.assertEqual(self.problems(True, []), ["the ST-Link virtual COM port is missing"])


class ShippedApps(unittest.TestCase):
    """The test apps in this repository support the boards and networks of the jobs shipped with the station."""

    def test_the_shipped_jobs_are_compatible(self):
        for name, board in (("smoke", CCM), ("soak-ethernet", CCM), ("soak-wifi", FEATHER)):
            with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "jobs", name + ".yaml"), encoding="utf-8") as file:
                job = yaml.safe_load(file)
            tests = run_job.select_tests(job, REPOSITORY, None)
            self.assertEqual(run_job.compatibility_problems(tests, board, job["network"], "10.1.2.3"), [], name)

    def test_an_app_for_one_board_is_refused(self):
        tests = [{"name": "celltests", "source": os.path.join(REPOSITORY, "tests", "managed", "CellTests"), "needs_network": False}]
        self.assertEqual(len(run_job.compatibility_problems(tests, FEATHER, "none", "")), 1)


class EthernetTriage(unittest.TestCase):
    def test_a_socket_error_over_ethernet_is_not_the_esp32(self):
        result = {"kind": "cases", "detail": "tcp.nodelay"}
        for network, category in (("wifi", "espcp"), ("ethernet", "test-assert")):
            with tempfile.TemporaryDirectory() as directory:
                path = os.path.join(directory, "output.log")
                with open(path, "w", encoding="utf-8") as file:
                    file.write(f"TESTRUN INFO network={network} server=10.1.2.3\nTESTRUN CASE tcp.nodelay FAIL 9 SocketException: Unknown socket error\n")
                self.assertEqual(triage.match_signatures(result, [path], None)["category"], category)


class OpenOcd(unittest.TestCase):
    def test_the_esp_idf_scripts_are_not_used(self):
        """Runs a stand-in for OpenOCD that prints the variable; no probe is opened."""
        original = station_common.openocd_program, os.environ.get("OPENOCD_SCRIPTS")
        with tempfile.TemporaryDirectory() as directory:
            program = os.path.join(directory, "openocd")
            with open(program, "w", encoding="utf-8") as file:
                file.write('#!/bin/sh\necho "scripts=[$OPENOCD_SCRIPTS]"\n')
            os.chmod(program, 0o755)
            station_common.openocd_program = lambda: program
            os.environ["OPENOCD_SCRIPTS"] = "/esp-idf/scripts"
            try:
                self.assertIn("scripts=[]", station_common.openocd(CCM, ["init"]))
            finally:
                station_common.openocd_program = original[0]
                os.environ.pop("OPENOCD_SCRIPTS")
                if original[1] is not None:
                    os.environ["OPENOCD_SCRIPTS"] = original[1]


class Decisions(unittest.TestCase):
    def test_rules(self):
        failed = {"verdict": "fail", "kind": "timeout"}
        model = {"source": "model", "next_step": "rerun"}
        self.assertEqual(run_job.decide({"verdict": "pass", "kind": None}, 1, {}, True), "next")
        self.assertEqual(run_job.decide({"verdict": "fail", "kind": "build"}, 1, model, True), "stop")
        self.assertEqual(run_job.decide({"verdict": "fail", "kind": "port"}, 1, {}, False), "rerun")
        self.assertEqual(run_job.decide({"verdict": "fail", "kind": "deploy"}, 1, {"category": "build"}, True), "stop")
        self.assertEqual(run_job.decide(failed, 1, model, True), "rerun")
        self.assertEqual(run_job.decide(failed, 1, model, False), "next")
        self.assertEqual(run_job.decide(failed, 2, model, True), "next")

    def test_network_config(self):
        config = run_job.board_network_config(CCM, "ethernet", "GB")
        self.assertEqual(config["Network"]["DefaultInterface"], "Ethernet")
        self.assertNotIn("Uart1Use", config["InternalDebug"])
        self.assertEqual(run_job.board_network_config(FEATHER, "wifi", "GB")["InternalDebug"]["Uart1Use"], "trace")

    def test_example_jobs_name_real_tests(self):
        jobs = os.path.join(os.path.dirname(os.path.abspath(__file__)), "jobs")
        for name in os.listdir(jobs):
            tests = run_job.select_tests(station_common.load_yaml(os.path.join(jobs, name)), REPOSITORY, "/config.yaml")
            self.assertTrue(tests)
            for test in tests:
                self.assertTrue(os.path.isdir(test["source"]), test["source"])


class Triage(unittest.TestCase):
    def attempt(self, text):
        directory = tempfile.mkdtemp(dir=ROOT)
        with open(os.path.join(directory, "output.log"), "w", encoding="utf-8") as file:
            file.write(text)
        return directory

    def test_signature_beats_model(self):
        directory = self.attempt("info> x\ninfo> up_assert: failed\n")
        final = triage.triage_attempt({"model": "never-called", "ollama_url": "http://127.0.0.1:1"}, directory, {"kind": "restart"}, {})
        self.assertEqual((final["category"], final["source"]), ("board-crash", "rules"))

    def test_falls_back_to_rules_without_a_model(self):
        final = triage.triage_attempt({"model": "x", "ollama_url": "http://127.0.0.1:1"}, self.attempt("quiet\n"), {"kind": "timeout"}, {})
        self.assertEqual((final["category"], final["source"]), ("hang", "rules"))

    def test_invented_evidence_is_rejected(self):
        answer = {"category": "espcp", "summary": "", "evidence": ["real line"], "next_step": "rerun"}
        self.assertTrue(triage.valid(answer, "a real   line here"))
        self.assertFalse(triage.valid(dict(answer, evidence=["not there"]), "a real line here"))
        self.assertFalse(triage.valid(dict(answer, category="made-up"), "a real line here"))


class Runner(unittest.TestCase):
    """The real tools/testrunner with a stand-in for the Meadow CLI."""

    def run_with_cli(self, script, stall_s):
        directory = tempfile.mkdtemp(dir=ROOT)
        cli = os.path.join(directory, "meadow")
        with open(cli, "w", encoding="utf-8") as file:
            file.write("#!/bin/bash\n[ \"$1\" = app ] || exit 0\n" + script)
        os.chmod(cli, os.stat(cli).st_mode | stat.S_IXUSR)
        job = {"tests": [{"name": "gcthreadtests", "modes": ["jit"]}]}
        test = run_job.select_tests(job, REPOSITORY, os.path.join(REPOSITORY, "tests/managed/GcThreadTests/meadow.config.yaml"))[0]
        test["stall_s"] = stall_s
        environment = dict(os.environ, MEADOW_CLI=cli, MEADOW_RUNTIME_DIR=directory, MEADOW_CORE_DIR=directory)
        return run_job.run_attempt(test, REPOSITORY, directory, environment, []), directory

    def test_pass(self):
        result, _ = self.run_with_cli("echo 'stdout> TESTRUN BEGIN gc 1'\necho 'stdout> TESTRUN CASE a PASS 5 ok'\n"
                                      "echo 'stdout> TESTRUN END failures=0 cases=1'\nsleep 60\n", 60)
        self.assertEqual(result["verdict"], "pass")

    def test_stall_stops_the_cli_too(self):
        result, directory = self.run_with_cli("echo $$ > \"$(dirname \"$0\")/pid\"\necho 'stdout> TESTRUN BEGIN gc 1'\nsleep 300 & wait\n", 4)
        self.assertEqual((result["verdict"], result["kind"]), ("fail", "stalled"))
        with open(os.path.join(directory, "pid"), encoding="utf-8") as file:
            pid = int(file.read())
        time.sleep(1)
        self.assertFalse(station_common.alive(pid), "the CLI kept running and would hold the serial port")


if __name__ == "__main__":
    unittest.main()
