# Crash and Core Dump Recording

Investigation of how Meadow.OS can record as much as possible about an `_assert` / PANIC so that it
can be read after the reboot, using NuttX features in place of the Legacy Meadow code where
possible. Written 2026-11-29 and revised 2026-12-01 against `main`, which is on NuttX 13.1.
Upstream `master` (late November 2026) has the same features for the STM32F7.

## 1. Summary

- **Rebase records nothing today.** The next-boot read side (`meadow_os_fault_handler_check_fault_code()`)
  was ported, but the code that saves the crash was not: Legacy saved it from a hook patched into
  its `up_assert.c`, and Rebase has no equivalent. The read side's text parsing also matches
  NuttX 7 names that current NuttX never prints (#800).
- **NuttX now has a hook for this.** `_assert()` calls a panic notifier chain before it prints
  anything and again after the full dump. Meadow can register a notifier from board code, so
  `sched/misc/assert.c` and `arch/` need no changes.
- **NuttX can write an ELF core dump to any stream.** `coredump()` (`CONFIG_COREDUMP`) is a public
  function that writes every thread's registers and used stack, plus any extra memory regions, as
  an ELF core that GDB opens on the host. `lib_memoutstream()` makes a RAM buffer into a stream,
  and `lib_lzfoutstream()` adds compression.
- **Saving to flash at crash time is not possible here.** The QSPI driver uses DMA and semaphores,
  so it cannot run with interrupts off or after the heap is corrupted, and internal flash has no
  free space. Save the data to RAM that survives a reset, then copy it to `/meadow0/crash` on the
  next boot. The NuttX `board_crashdump` help text describes the same design.
- **DTCM is the place to keep it.** It is in no heap: 128 KB at `0x20000000`, excluded by
  `CONFIG_STM32_DTCMEXCLUDE=y`. It survives a warm reset, an IWDG reset and a debugger reset. It
  does not survive a power cycle. The bootloader uses only its bottom ~1.7 KB on a normal boot
  (section 5).
- **Recommended design.** A Meadow panic notifier, on its first call and before `_assert` prints
  anything, does three things:
  1. writes a small fixed-format crash record and sets the existing `BK29R` fault flags;
  2. copies the last 8 KB of the RAMLOG (the syslog leading up to the crash) into DTCM;
  3. calls `coredump()` into a DTCM buffer.

  `_assert` then prints its normal text dump to the live syslog for bench use; nothing has to
  survive from it. On the next boot hcom writes a text summary, the log and the core to
  `/meadow0/crash/` and clears DTCM. This replaces the Legacy `up_assert` patch, the BKPSRAM text
  copy and its string parsing (#800), and the DTCM black box (#709 item 2).
- **Also:** start the independent watchdog (IWDG), kicked from the system tick, so that a wedged
  fault handler still resets the board (#709 item 1). Done in work item 6 (section 6.6).

## 2. What Legacy did

| Piece | Where | What it did |
|-------|-------|-------------|
| Fault status | `BK29R` (`HCOM_NX_MEADOW_RESET_SOURCE_INFO_BBR`) | OS flags in bits 0-7 and runtime flags in bits 8-15: `COMPONENT_ERRORED`, `PHASE1_STARTED/COMPLETED` (BKPSRAM), `PHASE2_STARTED/COMPLETED` ("persistent storage"), `RT_FILE_ERROR` |
| Save (phase 1) | `meadow_os_fault_handler_save_os_state()`, called from the end of Legacy's patched `up_assert()` | `kmm_strdup()` of the RAMLOG buffer (through a Legacy-only `ramlog_get_sysbuffer_pointer()`), cut from `up_hardfault` and with the `up_stackdump` part removed, then `strncpy` into the 4 KB BKPSRAM at `0x40024000` |
| Persist (phase 2) | `meadow_os_fault_handler_check_fault_code()` from hcom start-up | Reads BKPSRAM and writes the `up_`/`arm_` lines to `/meadow0/crash/oscrash_report.txt`, logs them, then clears BKPSRAM and `BK29R`. The `PHASE2_*` flags are defined but never set, so the "flash" step is only this next-boot file write |
| Runtime faults | `BK29R` bits 8-15 | Read and reported on boot. The runtime wrote `/meadow0/crash/mono_error.txt` |
| DTCM black box | `meadow_blackbox.h` in `up_hardfault`/`up_memfault` (787219747cf, ee1faa97bf9) | 256 bytes at `0x2001FF00`: magic, sequence, kind, CFSR/HFSR/DFSR/BFAR/AFSR/IPSR and 52 words of the exception context, written with plain stores before any printing |
| IWDG backstop | 73ec8bc4131 | IWDG kicked from SysTick every 1024 ticks, so a wedged fault handler resets the board in about 32 s |
| ESP32 core dump | `espcp_core_dump.c` | Fetches the ESP32's own core dump to `/meadow0/crash/esp-coredump-<ver>.bin` |

Weaknesses of the Legacy save path, which the plan avoids:

- It ran after the whole dump had been printed, and it called `kmm_strdup()` with a heap that may
  be the cause of the fault. The black box was added later because the handler sometimes wedged
  before reaching it.
- Only 4 KB of text survived, chosen by string matching on symbol names that changed with NuttX.

## 3. Current Rebase state

| Item | State |
|------|-------|
| `meadow_os_battery_backed_domain.c` (BKPSRAM and BKxR access) | Ported, with syscalls and `meadow_bbd_tests.c` |
| `meadow_os_fault_handler_check_fault_code()` | Ported and called from `hcom_nx_startup_mgr.c:281`, but nothing sets `BK29R` any more |
| Save side | Missing: nothing writes the crash data |
| Runtime fault bits | Nothing in Rebase or the runtime sets them |
| DTCM black box, IWDG, `/dev/liveness` | Not ported (#709) |
| ESP32 core dump | Ported |
| `CONFIG_STM32_BKPSRAM=y` | Set (clock and access only; the NuttX BBSRAM driver is not enabled) |
| `CONFIG_BOARD_RESET_ON_ASSERT=2` | Set. Every assert, including one in a user task, is treated as fatal: `_assert` enters the PANIC state, runs the full dump and resets the board |
| `CONFIG_RAMLOG_SYSLOG=y`, `CONFIG_RAMLOG_BUFSIZE=32768`, `CONFIG_RAMLOG_OVERWRITE=y` | Set. The buffer `g_sysbuffer` is at `0x20023788` in kernel `.bss`, so it is zeroed on every boot |
| `CONFIG_ARCH_STACKDUMP=y`, `CONFIG_DEBUG_ALERT=y` | Set |
| `CONFIG_SCHED_BACKTRACE`, `CONFIG_COREDUMP`, `CONFIG_LIBC_LZF`, `CONFIG_STM32_IWDG` | Not set |

## 4. What NuttX provides

| Feature | Config / API | Use for Meadow |
|---------|--------------|----------------|
| Panic notifier chain | `<nuttx/panic_notifier.h>`, `panic_notifier_chain_register()`. Called with `PANIC_KERNEL`/`PANIC_TASK` before any printing, and `PANIC_KERNEL_FINAL` after the full dump. Data: `rtcb`, `regs` (already copied to `g_last_regs`), `filename`, `linenum`, `msg` | **Use.** The single crash-time entry point (section 6.1) |
| ELF core dump | `CONFIG_COREDUMP` (`sched/misc/coredump.c`). `coredump(regions, stream, pid)` writes an ELF core: a register note per thread, each thread's used stack (saved SP to stack top, or the high-water mark if the SP is out of range), then the memory regions passed in. For the running task in interrupt context it uses the exception frame (`running_regs()`) | **Use**, called from the notifier into a DTCM stream (6.1) |
| Streams | `lib_memoutstream()` (RAM buffer), `lib_lzfoutstream()` (LZF, needs `CONFIG_LIBC_LZF`), `lib_blkoutstream_open()`, `lib_mtdoutstream_open()` | `lib_memoutstream` into DTCM, optionally wrapped by LZF |
| Board crash dump hook | `CONFIG_BOARD_CRASHDUMP_CUSTOM` -> `board_crashdump()`, called from `dump_fatal_info()` after the text task dump | Not used: it runs after the text dump, so a fault during that dump would lose the core. Calling `coredump()` from the notifier is earlier. Leave `BOARD_CRASHDUMP_NONE` set so the stock `coredump_dump()` does not also run |
| Core dump targets | `BOARD_COREDUMP_SYSLOG` (hex or base64 into syslog), `BOARD_COREDUMP_BLKDEV` / `BOARD_COREDUMP_MTDDEV` (written at panic time), `BOARD_COREDUMP_COMPRESSION`, `BOARD_COREDUMP_FULL` | Not used. SYSLOG would fill the RAMLOG. BLKDEV/MTDDEV cannot be used: see section 5 |
| `apps/system/coredump` | Dumps a live task, or (`SYSTEM_COREDUMP_RESTORE`) copies a core from the BLKDEV/MTDDEV device to a file at boot | Not needed. The Meadow restore step is a short file write (6.3) |
| Host tools | `nuttx/tools/coredump.py` (syslog hex/base64 -> ELF, and decompresses the NuttX LZF stream format), `tools/pynuttx` (`nxgdb`) | **Use** to read the cores (6.4) |
| RAMLOG | `CONFIG_RAMLOG_BUFFER_SECTION` places `g_sysbuffer` in a named section | **Use** to give Meadow the buffer's address through linker symbols, so the notifier can copy it (6.1) |
| STM32F7 BBSRAM driver | `CONFIG_STM32_BBSRAM`, `CONFIG_STM32_SAVE_CRASHDUMP`, `stm32_bbsram_savepanic()` | Not recommended: 4 KB only (6.5) |
| Backtrace on target | `CONFIG_SCHED_BACKTRACE` with `UNWINDER_ARM` or `UNWINDER_FRAME_POINTER` | Not needed for the core (GDB unwinds on the host). Optional for the live text dump |
| IWDG and auto-monitor | `CONFIG_STM32_IWDG`, `CONFIG_WATCHDOG_AUTOMONITOR_BY_WDOG` | **Not available on the F7 in 13.1**: the shared driver (`stm32_iwdg_m3m4_v1.c`) is only built for the legacy STM32 families, and its headers do not support the F7 (upstream master has a reworked driver). Meadow starts and kicks the IWDG itself (6.6) |

## 5. Constraints

### Crash-time code

At panic time interrupts are off, the scheduler is stopped and the heap or kernel structures may
be corrupt. Crash-time code must not allocate memory, take locks or use DMA, and should not follow
pointers it does not have to.

- **QSPI flash (and so `/meadow0` and any MTD partition) cannot be written then.** `stm32_qspi.c`
  is built with `CONFIG_STM32_QSPI_DMA=y` and waits on `nxsem_wait_uninterruptible(&priv->dmawait)`.
  The QSPI lock is an `nxmutex`, which may already be held by the task that faulted. This rules
  out `BOARD_COREDUMP_MTDDEV`/`BLKDEV` and the Legacy phase 2 idea.
- **Internal flash has no free space.** Bootloader 256 KB + `uflash` 1024 KB + `kflash` 768 KB =
  2 MB. The internal flash driver polls, so it would be usable at panic time, but it would need a
  reserved sector of at least 128 KB, taken from `kflash`. Kernel text currently ends at
  `0x081948fc` (about 338 KB used), so that is possible but costly. Not recommended.
- **`coredump_initialize()` runs too early for flash targets.** It runs straight after
  `board_late_initialize()`, before hcom creates the QSPI partitions, so a
  `BOARD_COREDUMP_DEVPATH` partition would not exist yet.
- **`coredump()` walks every task control block.** After heap corruption, a common Meadow fault
  class, that walk can fault. `_assert` then resets the board at once (`OSINIT_IS_PANIC()` ->
  `reset_board()`), leaving a partial core. The text dump has the same exposure. This is why the
  crash record and the log copy are written before the core (6.1).

Conclusion: at crash time write to RAM that survives a reset, and copy it to flash in a normal
context on the next boot.

### RAM that survives a reset

| Memory | Size | In a heap? | Survives | Notes |
|--------|------|------------|----------|-------|
| BKPSRAM `0x40024000` | 4 KB | No | Reset, IWDG, and power-off **if VBAT is held up** | Not cached. Needs backup domain write access (`PWR_CR1.DBP`) and the backup regulator on. Used today by `meadow_os_bbd_*` |
| RTC `BK0R`-`BK31R` | 32 x 4 bytes | -- | As BKPSRAM | `BK0R` is the NuttX RTC magic; `BK29R`/`BK30R`/`BK31R` are Meadow's. The bootloader writes `RCC->CSR` (reset cause, including `IWDGRSTF`) to `BK30R` on every boot (`bootloader/Core/Src/main.c:638`) |
| **DTCM `0x20000000`** | **128 KB** | **No** (`STM32_DTCMEXCLUDE=y`) | Reset, IWDG, debugger reset. Not power-off or brown-out | Not cached, so no cache flush is needed at panic time. Privileged access is allowed by the MPU background region (`mpu_control(true, false, true)`) |
| SRAM2 `0x2007C000` | 16 KB | **Yes**: `arm_addregion()` adds it to the user heap with `kumm_addregion()` | -- | Not usable. `Documentation/Memory.md` calls it "reserved / misc kernel use", which is wrong |

How the bootloader uses DTCM (its RAM region starts at `0x20000000`, from
`bootloader/STM32F777IIKX_FLASH.ld` and `bootloader/Debug/Meadow.BL.map`):

- `.data` + `.bss`: `0x20000000`-`0x200006A0`, overwritten on every boot. The newlib heap starts
  just above.
- `PerformUpdate()`, `PerformRollback()` and `VerifySecondaryImage()` call
  `malloc(IO_BLOCK_SIZE)` (256 KB). That overwrites all of DTCM, so crash data is lost on a boot
  that applies or checks an OTA image. Such a boot rarely follows a crash. If that matters, keep a
  short summary in BKPSRAM as well (6.1).
- The stack starts at `0x20080000`, the top of SRAM2, which is not used for crash data.
- With `ENABLE_BL_CDC`, `usbd_cdc.c` allocates a small CDC handle from the newlib heap.

Suggested DTCM layout:

| Range | Size | Use |
|-------|------|-----|
| `0x20000000`-`0x20001FFF` | 8 KB | Left for the bootloader (`.data`, `.bss`, small heap) |
| `0x20002000`-`0x20003FFF` | 8 KB | The last 8 KB of the RAMLOG, copied at the crash |
| `0x20004000`-`0x2001EFFF` | 108 KB | ELF core buffer |
| `0x2001F000`-`0x2001FFFF` | 4 KB | Crash record, including the 256-byte black box area at `0x2001FF00` named in #709 |

All of it goes in one `NOLOAD` output section in `kernel-space.ld` (no load image, not zeroed by
`.bss` initialisation), with symbols for each area:

```
.dtcm_crash (NOLOAD) :
{
    . = ALIGN(4);
    . = . + 0x2000;              /* bootloader area */
    _sdtcm_crashlog = .;
    . = . + 0x2000;              /* last 8 KB of the RAMLOG */
    _sdtcm_core = .;
    . = . + 0x1B000;             /* ELF core */
    _sdtcm_crashrec = .;
    . = . + 0x1000;              /* crash record */
} > dtcm
```

If the LZF compressor is used, its state (below) can go in this section too, taken from the core
area, rather than in kernel `.bss`.

## 6. Design

### 6.1 Crash time: the panic notifier

Kernel code, in `F7MeadowOS/meadow_os/meadow_os_fault_handling.c` or a new `meadow_os_crash.c`,
registered once from board start-up with `panic_notifier_chain_register()`. It must not allocate,
lock or print.

**First call (`PANIC_KERNEL` or `PANIC_TASK`), before `_assert` prints anything.** Each step
finishes and updates the record before the next starts, so a fault part-way through leaves
everything already written usable.

1. **Crash record** at `_sdtcm_crashrec`, written with plain stores:
   - magic, format version, sequence number, record length and CRC (CRC computed last, and
     updated after each later step);
   - the OS version string, copied from flash, and uptime ticks (`clock_systime_ticks()` only
     reads a variable);
   - CFSR, HFSR, DFSR, MMFAR, BFAR, AFSR, IPSR, BASEPRI and PRIMASK;
   - `regs` from the notifier data: the full `XCPTCONTEXT_REGS` copy that `_assert` has already
     saved in `g_last_regs`;
   - `rtcb->pid` and the task name, copied with a fixed length limit, and the parent process name
     if `rtcb->group` is valid;
   - `filename` (limited to 64 bytes), `linenum` and `msg`;
   - status fields for the next two steps: log copy length, core length, `core_truncated`,
     `core_done`.

   Then set `BK29R |= FAULT_LOGGING_OS_COMPONENT_ERRORED | FAULT_LOGGING_OS_PHASE1_STARTED`.
   This needs `PWR_CR1.DBP` set, which is a single register write.

   Optionally copy the first 256-512 bytes (fault registers, PC, LR, task name) into BKPSRAM as
   well. That keeps a summary through an OTA boot. It does not help across a power cycle: VBAT on
   the Meadow boards is not backed by a battery, so BKPSRAM is lost then too (accepted, section 8).
   This reuses the existing `meadow_os_bbd_*` code.

2. **Log copy.** Copy the last 8 KB of the RAMLOG to `_sdtcm_crashlog`, oldest byte first, and
   save the length copied in the record. The RAMLOG is circular: `rl_head` counts every byte ever
   written, and the newest byte is at `(rl_head - 1) % bufsize`. Copy
   `n = min(rl_head, 8 KB)` bytes ending at `rl_head % bufsize`, which is one `memcpy`, or two
   when the range wraps past the start of the buffer. The copy is then plain text in order, so
   the next boot needs no reordering. Set `CONFIG_RAMLOG_BUFFER_SECTION` to a named section (for example `.ramlog`, placed in
   kernel SRAM with `_sramlog`/`_eramlog` symbols around it) so that Meadow has the buffer's
   address without a NuttX change. The buffer starts with a two-word header (`rl_magic`,
   `rl_head`) that is private to `ramlog.c`; Meadow needs a copy of that layout, to be checked on
   each NuttX rebase. The copy holds the syslog leading up to the crash, which is often the most
   useful part, and is readable without any tools.

   Why 8 KB rather than the whole 32 KB buffer: 8 KB is more than 100 typical lines, which covers
   the lead-up to most faults, and the 24 KB saved goes to the core. The older part of the log is
   rarely needed for a crash. The size is one constant, so it can be changed after the core size
   has been measured (section 7, item 4).

   The RAMLOG itself stays in kernel SRAM and is zeroed on every boot as now, so the new boot
   starts with an empty log and hcom does not resend old text.

   The log is copied as a separate area rather than added to the core as a memory region (see
   6.5) because:
   - `coredump()` writes memory regions last, after every stack. If the core does not fit, the
     log would be the first thing lost.
   - `coredump()` walks every task control block, which can fault after heap corruption. The log
     copy is written before that walk, so it survives a failed core.
   - It can be read as text, without GDB.

3. **ELF core.** `lib_memoutstream()` over `_sdtcm_core`, optionally wrapped by
   `lib_lzfoutstream()`, then `coredump(regions, stream, INVALID_PROCESS_ID)`:
   - `regions`: a static, `{0, 0, 0}`-terminated `struct memory_region_s` array built at start-up.
     Include the SCB fault register range (`0xE000ED28`-`0xE000ED3F`) so that GDB can read CFSR
     and the others. Add small kernel objects later if they prove useful. Avoid large regions:
     they are written last and are the first to be cut off.
   - When it returns, record the bytes written. `lib_memoutstream` silently stops copying once
     the buffer is full and `coredump()` does not notice, so the ELF headers would then describe
     data that is not there. Treat "bytes written = buffer length - 1" as `core_truncated`.
   - If the core does not fit, choose in this order: LZF compression; dump only the faulting
     thread (`coredump(regions, stream, rtcb->pid)`); keep the RAMLOG itself in DTCM (6.5), which
     removes the copy altogether. Measure
     first (section 7).
   - Then set `core_done` and update the CRC.

**Last call (`PANIC_KERNEL_FINAL`), after the text dump.** Set
`FAULT_LOGGING_OS_PHASE1_COMPLETED`. If the core was written, set `FAULT_LOGGING_OS_PHASE2_*` too,
so that the existing flags show how far the crash handling got.

**After the notifier.** `_assert` prints its normal text dump: the "Assertion failed" line,
`up_dump_register`, the stack dump and the task list. It goes to the live syslog (RAMLOG and the
USB syslog port) for bench debugging, and none of it has to survive. Two settings make it cheaper:

- `CONFIG_ARCH_STACKDUMP_MAX_LENGTH`: now 0 (no limit). The hex stack dump of a deep task can be
  tens of KB and takes time with interrupts off. A limit such as 2048 is enough now that the core
  holds the stacks.
- The IWDG timeout (6.5) must allow for the notifier and the text dump together.

**What this covers.** Every fault that reaches `_assert`. With `CONFIG_DEBUG_HARDFAULT_ALERT` and
`CONFIG_DEBUG_MEMFAULT` off (as now), `arm_hardfault` and `arm_memfault` print nothing before
`PANIC_WITH_REGS()`; `arm_busfault` and `arm_usagefault` print one header line, which is also in
the log copy. A handler that wedges before reaching `_assert` (the case Legacy captured) leaves no
record. The IWDG (6.5) resets the board, and `BK30R` (`IWDGRSTF`) shows that a wedge happened. If
that case also needs register data, add the same plain-store capture at the top of
`arm_hardfault()`, a 3-line upstream change, or install a Meadow HardFault vector in front of it.

For the running task, `coredump()` takes its registers from the exception frame when called in
interrupt context (a fault). For an `assert()` or `PANIC()` from task context it saves the
current context inside `coredump()`, so GDB's backtrace starts there and runs back through
`_assert` to the caller.

### 6.2 Configuration

```
CONFIG_COREDUMP=y                    # selects LIBC_ARCH_ELF (already on through ELF=y)
CONFIG_BOARD_CRASHDUMP_NONE=y        # default; stops the stock coredump_dump() from also running
CONFIG_RAMLOG_BUFFER_SECTION=".ramlog"
CONFIG_ARCH_STACKDUMP_MAX_LENGTH=2048
# Optional compression:
CONFIG_LIBC_LZF=y
CONFIG_LIBC_LZF_HLOG=10              # default 13
CONFIG_STREAM_LZF_BLOG=10            # default
```

LZF compressor state is `1 << CONFIG_LIBC_LZF_HLOG` four-byte hash slots: 32 KB at the default of
13, 4 KB at 10. It also has a `(1 << CONFIG_STREAM_LZF_BLOG) - 1` byte input block. Keep the
stream object in static storage (or in the DTCM section), never on the faulting stack.

`coredump_initialize()` will run from `nx_bringup.c`. With no `BOARD_COREDUMP_*` target set, it
only sets up the default memory regions and does no I/O.

Cost: `coredump.c` and the stream code (and LZF) in `kflash`, which has room (about 338 KB of
768 KB used). Measure the size.

### 6.3 Next boot: copy to flash

Extend `meadow_os_fault_handler_check_fault_code()`, which already runs from hcom start-up after
`/meadow0` is mounted:

1. Read `BK29R` and the crash record (check magic, version and CRC).
2. If the record is valid, write the files of crash `<seq>` (the record's sequence number):
   - `/meadow0/crash/os-<seq>-record.txt`: the decoded record in words (exception from IPSR,
     CFSR/HFSR bit names, faulting address when valid, registers, task and process,
     file:line, message, version, uptime), plus how far the crash handling got (log copied, core
     written, truncated);
   - `/meadow0/crash/os-<seq>-log.txt` from the log copy, using the length in the record (the
     copy is already in order);
   - `/meadow0/crash/os-<seq>-core.elf` (or `.lzf` if compressed) from the core buffer, if
     `core_done` is set. Mark it truncated in the record file if `core_truncated` is set;
   - keep the files of the last 4 crashes. The sequence number restarts at 1 when DTCM loses
     power, so files with a higher sequence number are from an earlier series and are deleted;
   - report one line per crash in the syslog (`LOG_MDIAG`, shown at the default trace level);
   - set the record magic to "processed" (`MEADOW_OS_CRASH_RECORD_MAGIC_DONE`), which keeps the
     sequence number for the next crash. This is done only when every file was written; after an
     error the record stays valid and the next boot writes the files again (the syslog line says
     so). A new crash before then replaces the record and continues the sequence number.
3. If there is no valid record but `BK29R` says the OS errored, log that the record was lost (for
   example after an OTA boot). If the reset cause (`BK30R`) is the independent watchdog, log it
   and add a line to `/meadow0/crash/os-watchdog-resets.txt`. (No log is available in this case:
   see 6.5 for the option that keeps one.)
4. Clear `BK29R` and the BKPSRAM (still used by the runtime fault path), and delete the empty
   `oscrash_report.txt` left by the Legacy code.

Reflashing the board over SWD can lose a crash that has not been processed yet: OpenOCD's
`stm32f7x.cfg` uses DTCM as its flash programming work area (`0x20000000`, 128 KB, not backed
up). When this was tested the log copy was overwritten with zeros and the record at
`0x2001F000` survived, but that depends on how much of the work area the flash loader uses.

Code to delete: the 4 KB BKPSRAM text read and the `up_`/`arm_` line filter. That closes #800.

Later: an hcom request or CLI command to list and fetch `/meadow0/crash/*`. The files can already
be read with the normal file commands.

### 6.4 Reading a core on the host

1. Fetch the files from `/meadow0/crash/`.
2. If the core is compressed, decompress it with `nuttx/tools/coredump.py`, which understands the
   NuttX LZF stream format (it needs the Python `lzf` module).
3. `arm-none-eabi-gdb nuttx/nuttx.elf <core>`, then `add-symbol-file nuttx/nuttx_user.elf` for
   user-space frames. `tools/pynuttx` adds NuttX-aware commands (threads and others).
4. The ELF files must come from the same build as the board. For a release build, take them from
   the release's `Meadow.Debug.zip` (Meadow.Releases), which holds `nuttx.elf`, `nuttx_user.elf`
   and the map files; the release's `sources-*.tar.gz` has the matching source.
   The version string in the record identifies the build.

Known limits:

- Mono JIT frames have no symbols, as in the text dump.
- Fixed: GDB did not unwind through `arm_dispatch_syscall` (`armv7-m/arm_dispatch_syscall.S`).
  NuttX 13.1 gives its `.cfi_offset` values from the new SP instead of the CFA, so the frame after
  it was a system call argument (a semaphore or mutex address) and the user-space proxy was lost.
  Upstream master has the same offset fix (4548d80ca5, in `arm_m/`), but it never reached the
  13.x release files. Meadow also describes the entry (the caller's PC is in `ip`, put there by
  `arm_svcall()`) and the epilogue (after `add sp`, the PC is reloaded into `ip`), which upstream
  still gets wrong. Backtraces now go from the kernel function through the `PROXY_*` stub into
  user code, in cores and live.
- Add the host steps to `Documentation/Debugging.md` once they have been tried on a real core.

### 6.5 Options considered

- **Keep the RAMLOG itself in no-init DTCM** (`CONFIG_RAMLOG_BUFFER_SECTION` pointing at a
  `NOLOAD` DTCM section). This was the first version of this plan. Its advantage is that a log
  survives even when no notifier ran (a wedge followed by an IWDG reset). Its costs: the next
  boot appends to the old log, so it must be copied in `stm32_boardinitialize()` before anything
  logs; the dump must be found by recording the head at the start and end of `_assert`, with
  wrap and mismatch checks; and hcom's `/dev/kmsg` readers would resend the old log unless the
  copy step resets it. Consider it as an addition later if wedges without a log turn out to
  matter. It can share the same DTCM section.
- **Add the RAMLOG to the core as a memory region** instead of copying it separately. GDB can then
  rebuild the log from the core with the `dmesg` command in `nuttx/tools/pynuttx/nxgdb/dmesg.py`.
  Only the buffer (with `rl_head` in its header) has to be in the core; `g_sysdev` is initialised
  data that GDB reads from `nuttx.elf`. This keeps everything in one file and lets LZF compress
  the text, but it does not save space by itself (the same 32 KB moves into the core). The log is
  then written last and lost first when the core does not fit, it is lost if `coredump()` faults
  while walking the task list, and reading it needs GDB. Rejected in favour of an 8 KB copy.
- **Call `coredump()` from `board_crashdump()` (`BOARD_CRASHDUMP_CUSTOM`).** It runs after the
  text task dump, so a fault during that dump loses the core. The notifier is earlier.
- **NuttX BBSRAM driver (`CONFIG_STM32_BBSRAM` + `STM32_SAVE_CRASHDUMP`).** Upstream and tidy:
  CRC, timestamp, keeps the first crash. But it takes over the whole 4 KB BKPSRAM, so the
  `meadow_os_bbd_*` SRAM functions and `meadow_bbd_tests.c` would have to change, and 4 KB holds
  only a register record and a little stack. `stm32_bbsram_savepanic()` also uses `DEBUGASSERT`
  and the driver's state structure at panic time. Its one advantage, surviving a power cycle,
  needs VBAT to be backed, and it is not on the Meadow boards.
- **`BOARD_COREDUMP_SYSLOG`.** It writes the core as hex into syslog, about 2.2x the core size, so
  it overflows the RAMLOG. Useful only on a bench with `--esd` / USART1 and `tools/coredump.py`.
- **Writing to internal flash at panic time.** See section 5. Would need a 128 KB sector taken
  from `kflash`. It is the only option that would survive a power cut (VBAT is not backed), but
  losing crash data on a power cut is an accepted risk (section 8).
- **IWDG backstop (#709 item 1).** The NuttX driver and auto-monitor were the first choice, but
  NuttX 13.1 has no IWDG driver for the F7, so Meadow drives the registers itself (6.6). The espcp
  out-of-memory guards that #709 asked for first (Legacy e5626da9727) were found to be in Rebase
  already. The existing `CONFIG_MEADOW_WATCHDOGS` software slots are separate.
- **IWDG in Stop mode.** Options were: wake to kick (chosen), clearing the `IWDG_STOP`/`IWDG_STDBY`
  option bits on every board (a field write to the register that also holds the read protection
  level), or not supporting sleeps over ~30 s.
- **Runtime faults.** Done (issue #978). Legacy did set `BK29R` bits 8-15: its `mono_main`
  registered an abort function that saved the runtime's message to BKPSRAM and
  `/meadow0/crash/mono_error.txt`. The Mono host now does the same in
  `apps/system/mono/mono_fault.c` (a log handler and an unhandled exception hook), adds the
  managed stack, and ends with `_assert()`, so the crash record and core are written too.
  The BBD functions are already syscalls, so no new interface was needed. See "Runtime faults"
  in `Documentation/Debugging.md`.
- **ESP32 core dumps** already go to `/meadow0/crash/`, so OS crashes in the same folder can be
  collected the same way. Note: the `espcp_core_dump.c:193` comment says `/meadow0` is on
  internal flash; it is the LittleFS partition on QSPI.

### 6.6 Independent watchdog backstop (work item 6)

`F7MeadowOS/meadow_os/meadow_iwdg.c`, option `CONFIG_MEADOW_IWDG_BACKSTOP` (default y):

- `meadow_iwdg_start()`, from `board_late_initialize()`: sets `DBGMCU_APB1_FZ.DBG_IWDG_STOP` (so a
  debugger halt does not trip it), starts the IWDG with prescaler /256 and reload 3750 (about 30 s
  at 32 kHz; 20-56 s over the LSI range of 17-47 kHz), and arms a NuttX wdog timer that kicks it
  every 10 s. The wdog runs from the system tick, so the kicks stop exactly when a fault handler
  or an interrupt storm stops the tick.
- `meadow_iwdg_kick()` writes the reload key; harmless when the IWDG is not running. The panic
  notifier calls it at the start of each call and before the core, so each step of the crash
  handling has a full period with interrupts off.
- **Resets stop it.** Measured: any reset, including its own, leaves the IWDG stopped until the
  OS starts it again (option bit `IWDG_SW = 1`). So the bootloader, including an OTA update, runs
  without it, and no bootloader change is needed.
- **Stop mode.** The IWDG keeps counting in Stop mode (option bit `IWDG_STOP = 1`). While asleep,
  `pwrmgmt_enter_stop_mode()` arms the RTC wakeup timer (ck_spre, 10 s; the RTC is on the
  calibrated LSI then), and goes back into Stop mode after every wakeup until the RTC alarm or a
  Meadow GPIO sets the wake reason, kicking the IWDG each time. Testing also found wakeups with
  no Meadow source (no RTC, EXTI or wakeup timer flag; about 1 in 20 short sleeps with the
  backstop, none seen in 31 without it). They used to end the sleep early; they now go back to
  sleep.

Tested on an F7CoreComputeV2: the board stays up (kicks); a hang with interrupts off is reset in
about 28 s (reset code 0x24) and logged in `os-watchdog-resets.txt`; the crash data survives the
IWDG reset; crashes are recorded normally with the IWDG running; 10 s sleeps (40 runs) and 90 s
sleeps (8 kick wakeups) are correct. Not tested: a GPIO wake from Stop mode (power test 3 needs
PB4 driven high during the sleep).

## 7. Proposed work items

Each item is a separate commit, tested on hardware with a forced fault: a HardFault from a NULL
call, an `assert()` in a user task, and a `PANIC()` in a kernel thread.

1. Add the `.dtcm_crash` linker section and the panic notifier with the crash record and `BK29R`
   flags (6.1 step 1). Check that the record survives a fault, a
   `meadow device reset`, an SWD reset, an IWDG reset and the NRST pin (section 8). Update
   `Memory.md` (DTCM layout, SRAM2 is in the user heap, kernel `.bss` size).
2. Add the `.ramlog` section and the log copy (6.1 step 2), and set
   `CONFIG_ARCH_STACKDUMP_MAX_LENGTH`.
3. Rewrite the next-boot handling (6.3) for the record and the log: files in `/meadow0/crash/`,
   delete the Legacy parsing (closes #800).
4. Enable `CONFIG_COREDUMP` and add the core (6.1 step 3) and its file. First measure the core
   size without compression across the three forced faults, with the Mono runtime and a typical
   application running (about 20 threads), and estimate it for the maximum of 32. Then decide
   on LZF or a single-thread dump. Try the host steps (6.4).
5. Documentation and host support scripts:
   - a host script (in `tools/`) that fetches `/meadow0/crash/*` from the board with the Meadow
     CLI, prints the decoded crash record, decompresses the core if needed, and opens it in GDB
     with the matching `nuttx.elf` and `nuttx_user.elf`: from the local build, or from the
     release's `Meadow.Debug.zip` chosen by the version in the record;
   - (dropped: a GDB helper for NuttX threads. GDB reads the threads and registers from the core's
     notes itself, and the NuttX Python commands need kernel memory that is not in the core);
   - reading the crash straight from DTCM over SWD, for a board that has not booted since;
   - a crash recording section in `Documentation/Debugging.md` (what is recorded, where it is
     kept, the files in `/meadow0/crash/`, and the host steps of 6.4).
6. IWDG backstop (#709 item 1), done (6.6).
7. Runtime fault bits (6.5), done (issue #978).

## 8. Decisions and measurements

Reviewed 2026-12-01.

| Question | Decision |
|----------|----------|
| How big is the core, and does it fit in 108 KB without compression? | **Measured** (2026-12-01, 2.999.57.23): 21 KB with the runtime disabled (14 threads), 61.7 KB with the managed app running (27 threads), about 3 KB per extra thread, so about 78 KB for 32 threads. It fits without compression, so LZF is not used. This needed a NuttX change: `coredump()` copied the whole stack of the running task (64 KB for `hcom_main`, 86 KB core with 14 threads); it now copies only the used part, as for the other threads |
| Is VBAT backed by a battery or supercap? | **No.** BKPSRAM is lost on a power cycle, as DTCM is. Losing crash data on a power cut is **accepted as a risk**. The optional BKPSRAM summary (6.1 step 1) only helps across an OTA boot |
| Does DTCM keep its content through `NVIC_SystemReset` (`board_reset()`), IWDG, the NRST pin and debugger resets? | **Measured** (2026-12-01): yes for `board_reset()` after a panic, `meadow device reset`, an SWD reset and the NRST pin (all 120 KB of crash areas unchanged; BK30R reset code 0x04). and an IWDG reset (crash areas unchanged, reset code 0x24) |
| Does the crash folder need a size cap and a count limit? | **Expected to be fine**; confirm by measurement. Keep the simple last-N limit in 6.3. Reporting crashes to Meadow Cloud is out of scope |

## 9. Further reading

Background on the Cortex-M exception model, stack frames and unwinding used in this plan. Links
checked 2026-11-30. Arm's HTML pages have a "Download PDF" button; the
`documentation-service.arm.com/static/...` links are direct PDFs of a specific issue.

### Exception entry, stack frames and EXC_RETURN

| Document | Why read it | Link |
|----------|-------------|------|
| **ARMv7-M Architecture Reference Manual** (Arm DDI 0403, issue E.e) | The definitive source. Chapter B1.5, "ARMv7-M exception model": exception entry, the standard and extended frames, stack alignment on exception entry (xPSR bit 9), EXC_RETURN and exception return. The `PushStack()` and `ExceptionReturn()` pseudocode shows exactly what the hardware does, including how the 4-byte pad is applied | [developer.arm.com/documentation/ddi0403/latest](https://developer.arm.com/documentation/ddi0403/latest) (PDF download on the page) |
| **Cortex-M7 Devices Generic User Guide** (Arm DUI 0646C) | Shorter, M7-specific version of the above: the programmer's model, the exception model and stack frame diagrams, and the FPU and SCB registers (CCR.STKALIGN is fixed at 1 on the M7) | [PDF](https://documentation-service.arm.com/static/61efd8352dd99944d05142d1) |
| **STM32F7 and STM32H7 Cortex-M7 programming manual** (ST PM0253, Rev 6) | ST's version of the generic user guide for the exact core in the F777: exception model, fault status registers (CFSR, HFSR, MMFAR, BFAR), the MPU and the FPU. Good for decoding a crash record | [PDF](https://www.st.com/resource/en/programming_manual/pm0253-stm32f7-series-and-stm32h7-series-cortexm7-processor-programming-manual-stmicroelectronics.pdf) |
| **Cortex-M4(F) Lazy Stacking and Context Switching** (Arm Application Note 298, DAI0298A) | Explains the extended frame, FPCA, lazy stacking (FPCCR.LSPEN/ASPEN) and what an RTOS context switch must do with the FP registers. The M7 behaves the same way. This is what decides whether a thread gets a standard or an extended frame | [PDF](https://documentation-service.arm.com/static/5f0352c0cafe527e86f5bc66) |
| **Cortex-M7 Technical Reference Manual** (Arm DDI 0489F, r1p2) | Implementation detail: TCMs (DTCM, ITCM), caches, AXI/AHB ports. Useful for the DTCM part of this plan rather than for exception frames | [PDF](https://documentation-service.arm.com/static/5e906dc68259fe2368e2abbe) |
| **Armv8-M Exception Model User Guide** (Arm, version 1.0) | Optional. Upstream NuttX now shares one `arm_exception.S` between armv6-m, armv7-m and armv8-m (`arch/arm/src/arm_m/`). This guide shows what is different on v8-M (stack limit registers, security states) | [PDF](https://documentation-service.arm.com/static/64c7832738511951cb7a246e) |

### STM32F77x device detail

| Document | Why read it | Link |
|----------|-------------|------|
| **RM0410 reference manual** (STM32F76xxx/77xxx) | Memory map (DTCM, SRAM1/2, BKPSRAM), the backup domain and `PWR_CR1.DBP`, RTC backup registers, `RCC_CSR` reset flags (`IWDGRSTF`), the IWDG and `DBGMCU_APB1_FZ` | [ST documentation page](https://www.st.com/en/microcontrollers-microprocessors/stm32f7x7/documentation.html) (Reference manuals, RM0410) |
| **AN4838: Introduction to memory protection unit management on STM32 MCUs** (ST) | The MPU and its background region (`PRIVDEFENA`), which is what lets kernel code reach DTCM | [PDF](https://www.st.com/resource/en/application_note/an4838-introduction-to-memory-protection-unit-management-on-stm32-mcus-stmicroelectronics.pdf) |

### Calling convention, unwinding and CFI

| Document | Why read it | Link |
|----------|-------------|------|
| **Procedure Call Standard for the Arm Architecture** (AAPCS32, Arm IHI 0042) | Register usage, and stack alignment: 4 bytes at all times, 8 bytes only at public interfaces. That is why the hardware often has to add the xPSR bit 9 pad | [ARM-software/abi-aa releases](https://github.com/ARM-software/abi-aa/releases) (PDFs attached to each release) |
| **Exception Handling ABI for the Arm Architecture** (EHABI32, Arm IHI 0038) | The `.ARM.exidx` / `.ARM.extab` unwind tables used by `CONFIG_UNWINDER_ARM` | Same releases page |
| **DWARF Debugging Information Format, Version 5** | Section 6.4, "Call Frame Information": CIEs, FDEs and the `DW_CFA_*` rules that GDB uses to unwind. This is what the `.cfi_*` directives in `arm_exception.S` produce | [PDF](https://dwarfstd.org/doc/DWARF5.pdf) |
| **Introduction to the DWARF Debugging Format** (Michael Eager) | A short readable overview before tackling the standard | [PDF](https://dwarfstd.org/doc/Debugging%20using%20DWARF-2012.pdf) |
| **GNU as: CFI directives** | Reference for `.cfi_def_cfa`, `.cfi_offset` and the rest | [HTML](https://sourceware.org/binutils/docs/as/CFI-directives.html) (save the page for offline use) |

### Readable introductions (HTML; save or print to PDF)

- Memfault Interrupt, [A Practical guide to ARM Cortex-M Exception Handling](https://interrupt.memfault.com/blog/arm-cortex-m-exceptions-and-nvic): EXC_RETURN values, frame layout and the xPSR bit 9 pad, with diagrams.
- Memfault Interrupt, [ARM Cortex-M RTOS Context Switching](https://interrupt.memfault.com/blog/cortex-m-rtos-context-switching): how an RTOS saves the rest of the context around the hardware frame, as NuttX's `exception_common` does.
- Memfault Interrupt, [How to debug a HardFault on an ARM Cortex-M MCU](https://interrupt.memfault.com/blog/cortex-m-hardfault-debug): decoding CFSR/HFSR and recovering the faulting frame.
- Book (not free): Joseph Yiu, *The Definitive Guide to ARM Cortex-M3 and Cortex-M4 Processors*, 3rd edition (Newnes, 2014). Its exception and FPU chapters are the clearest long-form explanation; the M7 exception model is the same.

### In this repository

- `nuttx/Documentation/debugging/coredump.rst` and `nuttx/Documentation/applications/system/coredump/index.rst`: NuttX's core dump support and the `coredump` app.
- `nuttx/Documentation/debugging/gdbwithpython.rst`: the `pynuttx` GDB extensions.
- `nuttx/arch/arm/src/armv7-m/arm_exception.S`, `arm_sigdeliver.c` and `nuttx/arch/arm/include/armv7-m/irq.h`: the NuttX context layout (`REG_*`, `SW_XCPT_REGS`, `HW_XCPT_REGS`).
- `gdb/Nuttx.py` (`nx_read_saved_regs`): a worked example of recovering the SP from EXC_RETURN and xPSR bit 9.
