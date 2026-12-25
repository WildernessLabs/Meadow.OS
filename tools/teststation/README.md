# Test station

Scripts that turn a Mac with one or more Meadow boards into an unattended test station. They install
a CI build on a board, run the managed tests through `tools/testrunner`, watch them, collect the logs
and crash files of a failure, and classify it. The test runner gives the verdicts; nothing here
changes one.

`station` is the entry point. It loads `~/teststation/env.sh`, then runs the script.

| Command | Script | Purpose |
|---|---|---|
| `station setup [--check]` | `setup.sh` | install what is missing; `--check` only reports |
| `station ports` | `station_ports.py` | which port and debug probe belongs to which board |
| `station install` | `install_board.py` | fetch a CI build, write OS and runtime, provision WiFi |
| `station run JOB` | `run_job.py` | a whole job: check, install, test, monitor, collect, triage |
| `station collect` | `collect.py` | collect logs and crash files from a board now |
| `station triage RUN` | `triage.py` | classify the failures of a run again, or evaluate the model |
| `station fixtures` | `fixtures.py` | the web server and idle server the network tests use |
| `station service` | `service.sh` | start the fixtures at boot, run a job every day |

## First use

```bash
git clone https://github.com/WildernessLabs/Meadow.OS.git ~/teststation-tools
cd ~/teststation-tools/tools/teststation
./station setup --check
./station setup --with-model
./station ports --save ccm                   # with only the CCM and its probes connected
./station ports --save feather               # with only the Feather and its probes connected
./station install --board ccm --build ci:main
./station install --board ccm --wifi         # once for each board, from secrets/wifi.config.yaml
./station run smoke --dry-run
./station run smoke
./station service install fixtures
./station service install soak-wifi 1 0      # every day at 01:00
```

The scripts must not run from `~/teststation/src`. The trees there are checked out again for each build
under test.

## Two boards at once

Start one job for each board, in two terminals or as two services at the same time:

```bash
./station run soak-wifi          # Feather V2
./station run soak-ethernet      # CCM
```

- Each board has a lock, a workspace (`src/<board>`) and its own port. Every CLI command gets `-s`, so the
  account's `meadow config route` setting is neither used nor changed.
- App builds and model answers take turns, because 8 GB is not enough for two. The second job waits
  until the first one's app is running; the tests then overlap.
- A second job for a board that is in use stops, or waits with `--wait SECONDS`.

## Files

`~/teststation` holds `station.yaml` (boards and addresses), `jobs/`, `builds/`, `runs/`, `src/`,
`logs/`, `www/` and `secrets/` (`wifi.config.yaml`, `gh_token`, `claude_token`; mode 600).

A run directory has `summary.md`, `job.json` and one directory for each attempt: the test runner's
output, `syslog.log`, `esp_console.log`, `attempt.json`, and after a failure `triage.json` and
`board/` (`ramlog.txt`, `dtcm.txt`, `crash-<seq>.txt`, `crash/`). Text logs are redacted with the values
in `secrets/wifi.config.yaml`. The raw crash files in `board/dtcm*` and `board/crash/` are not, so do
not send a run directory outside the bench network.

## Rules it applies

| Situation | Action |
|---|---|
| a bench check fails, or a test does not support the board or network | nothing is written to the board; exit 4 |
| no output for `stall_s` | stop the test (kind `stalled`) |
| the test app does not build | stop the job |
| port, CLI or deploy failure | collect, reset, rerun once; two bench failures in a row stop the job |
| crash, restart, hang or failed case | collect, classify, reset, go on; the model may ask for one rerun |
| SWD "Examination failed", or the runtime cannot be disabled | stop; exit 3, a person is needed |

A failed attempt stays in the report as a failure when its rerun passes.

## Tests

```bash
python3 tools/teststation/test_teststation.py
```
