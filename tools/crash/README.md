# meadow_crash.py

Host tool for the Meadow.OS crash files. See the "Crash recording" section of
`Documentation/Debugging.md` for what the board records, and `Documentation/Plans/CoreDump.md` for
the design.

Needs Python 3 (standard library only), the Meadow CLI (`fetch`), `arm-none-eabi-gdb` (`gdb`), the
GitHub CLI `gh` with access to `WildernessLabs/Meadow.Releases` (`gdb --release`), and the Meadow
OpenOCD build in `MEADOW_OPENOCD_DIR` (`dtcm`).

```bash
tools/crash/meadow_crash.py fetch                 # copy /meadow0/crash/os-* to ./meadow-crash
tools/crash/meadow_crash.py list                  # one line per crash
tools/crash/meadow_crash.py show [--seq N]        # the record and the last 40 log lines
tools/crash/meadow_crash.py gdb [--seq N]         # open the core with the local build's ELF files
tools/crash/meadow_crash.py gdb --release         # ... with the ELF files of the release that crashed
tools/crash/meadow_crash.py gdb --batch --ex "thread apply all bt"
tools/crash/meadow_crash.py dtcm                  # read DTCM over SWD, no reset
```

- Without a sequence number the highest one in the directory is used.
- `gdb` reads the OS version and build hash from `os-<seq>-record.txt`. The build hash is the last
  8 hex digits of the source commit of the build; the tool warns when the local checkout's `HEAD`
  (or, with `--release`, the Meadow.OS commit in the release's `manifest.json`) does not match,
  because the backtraces are then unreliable.
- `--release` downloads `Meadow.Debug.zip` and `manifest.json` once into
  `~/.cache/meadow-crash/<version>/`.
- `dtcm` is for a board that has not booted the OS since the crash (or when the files cannot be
  written). It decodes the record, prints it, and writes `dtcm-<seq>-log.txt` and
  `dtcm-<seq>-core.elf`. `--dump FILE` decodes a 128 KB DTCM dump taken some other way.

Tests (no board needed):

```bash
python3 tools/crash/test_meadow_crash.py
```

The record layout in the script (`RECORD_FORMAT`) must match `meadow_os_crash_record_t` in
`F7MeadowOS/include/meadow/meadow_os_crash.h`; the board stores the size in the record, and the
tests check it is 516 bytes for version 1.
