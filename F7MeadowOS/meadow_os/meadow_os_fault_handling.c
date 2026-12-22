/****************************************************************************
 * meadow_os_fault_handling.c
 *
 *   Copyright (C) 2024 Wilderness Labs. All rights reserved.
 *   Author:  Wilderness Labs (Mark Stevens)
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name NuttX nor the names of its contributors may be
 *    used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
 * OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 ****************************************************************************/

#include <nuttx/config.h>

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/stat.h>

#include <nuttx/clock.h>
#include <nuttx/irq.h>
#include <nuttx/kstring.h>
#include <nuttx/panic_notifier.h>

#include <meadow/hcom_nuttx_shared.h>
#include <meadow/hcom_shared_common.h>
#include <meadow/hcom_bbreg_defn.h>
#include <meadow/meadow_os_fault_handling.h>
#include <meadow/meadow_os_battery_backed_domain.h>
#include <meadow/meadow_os.h>
#include <meadow/meadow_os_crash.h>
#include "../hcom_nx/hcom_nx_common.h"

/****************************************************************************
 * Uncomment the #define below to turn on debug help macros.
 ****************************************************************************/
// #define USE_MEADOW_DEBUG_HELPERS
#include <meadow/meadow_debug_helpers.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/**
 * @brief Number of bytes to reserve for the fault message.
 */
#define FAULT_BUFFER_LENGTH 256

/**
 * @brief Number of OS crashes whose files are kept in CRASH_DIR.
 */
#define OS_CRASHES_TO_KEEP 4

/**
 * @brief Prefix of the OS crash files: CRASH_DIR/os-<sequence>-<kind>.
 */
#define OS_CRASH_FILE_PREFIX "os-"

/**
 * @brief Maximum length of a crash file path.
 */
#define OS_CRASH_PATH_LENGTH 64

/**
 * @brief File that collects watchdog resets that left no crash record.
 */
#define OS_WATCHDOG_FILE_NAME CRASH_DIR "/os-watchdog-resets.txt"

/**
 * @brief Crash report written by the Legacy BKPSRAM code. It is no longer
 *        written, and an old copy is deleted at boot.
 */
#define LEGACY_OS_CRASH_FILE_NAME CRASH_DIR "/oscrash_report.txt"

/**
 * @brief Runtime crash report (apps/system/mono/mono_fault.c). Meadow.Core
 *        reads the same file (MeadowOS.FileSystem.RuntimeCrashFile).
 */
#define RT_CRASH_FILE_NAME CRASH_DIR "/mono_error.txt"

/****************************************************************************
 * Local type definitions.
 ****************************************************************************/

/****************************************************************************
 * External data
 ****************************************************************************/

/****************************************************************************
 * Private Data
 ****************************************************************************/

/**
 * @brief Status code from the last reset.  This will be read from the
 *        HCOM_NX_MEADOW_RESET_SOURCE_INFO_BBR_NUM register.
 */
static uint32_t _fault_status = 0;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_os_fault_logging_phase_string
 *
 * Description:
 *  Create a string representation of the fault logging phases and if they
 *  have started and completed.
 *
 * Input Parameters:
 *  fault - The fault status.
 *  buffer - Pointer to a buffer to store the string.
 *  length - The length of the buffer.
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
static void meadow_os_fault_logging_phase_string(uint8_t fault, char *buffer, uint32_t length)
{
    snprintf(
        buffer, length, "BKPSRAM %s (%s), Persistent storage %s (%s)", (fault & FAULT_LOGGING_PHASE1_STARTED) ? "started" : "not started", (fault & FAULT_LOGGING_PHASE1_COMPLETED) ? "completed" : "incomplete", (fault & FAULT_LOGGING_PHASE2_STARTED) ? "started" : "not started",
        (fault & FAULT_LOGGING_PHASE2_COMPLETED) ? "completed" : "incomplete");
}

/****************************************************************************
 * Name: exception_name
 *
 * Description:
 *  Name of the exception that was active when the panic notifier ran (the
 *  IPSR value saved in the crash record).
 *
 ****************************************************************************/
static const char *exception_name(uint32_t ipsr)
{
    static const char * const names[] = {
        "none (assertion in thread mode)", "reset", "NMI", "HardFault", "MemManage", "BusFault", "UsageFault", "reserved", "reserved", "reserved", "reserved", "SVCall", "DebugMonitor", "reserved", "PendSV", "SysTick",
    };

    if (ipsr < (sizeof(names) / sizeof(names[0])))
    {
        return names[ipsr];
    }
    return "interrupt";
}

/****************************************************************************
 * Name: write_bit_names
 *
 * Description:
 *  Write the names of the bits set in a fault status register.
 *
 ****************************************************************************/
static void write_bit_names(FILE *file, uint32_t value, const char * const names[32])
{
    for (int bit = 0; bit < 32; bit++)
    {
        if (((value & (1u << bit)) != 0) && (names[bit] != NULL))
        {
            fprintf(file, " %s", names[bit]);
        }
    }
    fprintf(file, "\n");
}

/****************************************************************************
 * Name: write_record_file
 *
 * Description:
 *  Write the crash record in words (Documentation/Plans/CoreDump.md, 6.3).
 *
 ****************************************************************************/
static int write_record_file(const meadow_os_crash_record_t *record, const char *path)
{
    static const char * const cfsr_names[32] = {
        [0] = "IACCVIOL", [1] = "DACCVIOL", [3] = "MUNSTKERR",  [4] = "MSTKERR",     [5] = "MLSPERR",   [7] = "MMARVALID", [8] = "IBUSERR", [9] = "PRECISERR",  [10] = "IMPRECISERR", [11] = "UNSTKERR",
        [12] = "STKERR",  [13] = "LSPERR",  [15] = "BFARVALID", [16] = "UNDEFINSTR", [17] = "INVSTATE", [18] = "INVPC",    [19] = "NOCP",   [24] = "UNALIGNED", [25] = "DIVBYZERO",
    };
    static const char * const hfsr_names[32] = {
        [1] = "VECTTBL",
        [30] = "FORCED",
        [31] = "DEBUGEVT",
    };
    const uint32_t *regs = record->registers;

    FILE *file = fopen(path, "w");
    if (file == NULL)
    {
        return -1;
    }

    fprintf(file, "Meadow.OS crash record %lu\n\n", (unsigned long) record->sequence);
    fprintf(file, "OS version:   %lu.%lu.%lu.%lu (build hash %08lx)\n", (unsigned long) record->os_major, (unsigned long) record->os_minor, (unsigned long) record->os_revision, (unsigned long) record->os_build, (unsigned long) record->os_hash);
    fprintf(file, "Uptime:       %lu ms\n", (unsigned long) TICK2MSEC(record->uptime_ticks)); // NOLINT(modernize-avoid-c-style-cast): the type of TICK2MSEC() depends on the configuration
    fprintf(file, "Panic type:   %s\n", (record->panic_type == PANIC_TASK) ? "task" : "kernel");
    fprintf(file, "Task:         %s (pid %ld)\n", record->task_name, (long) record->pid);
    fprintf(file, "Process:      %s (pid %ld)\n", record->process_name, (long) record->group_pid);
    fprintf(file, "Assertion:    %s:%ld \"%s\"\n", (record->filename[0] != '\0') ? record->filename : "(no file name)", (long) record->line_number, record->message);
    fprintf(file, "Exception:    %s (IPSR %lu)\n", exception_name(record->ipsr), (unsigned long) record->ipsr);
    fprintf(file, "CFSR:         %08lx", (unsigned long) record->cfsr);
    write_bit_names(file, record->cfsr, cfsr_names);
    fprintf(file, "HFSR:         %08lx", (unsigned long) record->hfsr);
    write_bit_names(file, record->hfsr, hfsr_names);
    if ((record->cfsr & (1 << 7)) != 0)
    {
        fprintf(file, "MMFAR:        %08lx (fault address)\n", (unsigned long) record->mmfar);
    }
    if ((record->cfsr & (1 << 15)) != 0)
    {
        fprintf(file, "BFAR:         %08lx (fault address)\n", (unsigned long) record->bfar);
    }
    fprintf(file, "DFSR %08lx  AFSR %08lx  BASEPRI %02lx  PRIMASK %lu  CONTROL %lx\n\n", (unsigned long) record->dfsr, (unsigned long) record->afsr, (unsigned long) record->basepri, (unsigned long) record->primask, (unsigned long) record->control);

    fprintf(file, "Registers (saved by _assert):\n");
    fprintf(file, "  R0  %08lx  R1  %08lx  R2  %08lx  R3  %08lx\n", (unsigned long) regs[REG_R0], (unsigned long) regs[REG_R1], (unsigned long) regs[REG_R2], (unsigned long) regs[REG_R3]);
    fprintf(file, "  R4  %08lx  R5  %08lx  R6  %08lx  R7  %08lx\n", (unsigned long) regs[REG_R4], (unsigned long) regs[REG_R5], (unsigned long) regs[REG_R6], (unsigned long) regs[REG_R7]);
    fprintf(file, "  R8  %08lx  R9  %08lx  R10 %08lx  R11 %08lx\n", (unsigned long) regs[REG_R8], (unsigned long) regs[REG_R9], (unsigned long) regs[REG_R10], (unsigned long) regs[REG_R11]);
    fprintf(file, "  R12 %08lx  SP  %08lx  LR  %08lx  PC  %08lx\n", (unsigned long) regs[REG_R12], (unsigned long) regs[REG_R13], (unsigned long) regs[REG_R14], (unsigned long) regs[REG_R15]);
    fprintf(file, "  xPSR %08lx  EXC_RETURN %08lx  CONTROL %08lx  BASEPRI %08lx\n\n", (unsigned long) regs[REG_XPSR], (unsigned long) regs[REG_EXC_RETURN], (unsigned long) regs[REG_CONTROL], (unsigned long) regs[REG_BASEPRI]);

    fprintf(
        file, "Crash handling: record %s, log %s (%lu bytes), core %s (%lu bytes)%s, final notifier %s\n", ((record->status & MEADOW_OS_CRASH_STATUS_RECORD_DONE) != 0) ? "written" : "incomplete", ((record->status & MEADOW_OS_CRASH_STATUS_LOG_DONE) != 0) ? "copied" : "not copied",
        (unsigned long) record->log_length, ((record->status & MEADOW_OS_CRASH_STATUS_CORE_DONE) != 0) ? "written" : "not written", (unsigned long) record->core_length, ((record->status & MEADOW_OS_CRASH_STATUS_CORE_TRUNCATED) != 0) ? " (truncated)" : "",
        ((record->status & MEADOW_OS_CRASH_STATUS_FINAL) != 0) ? "reached" : "not reached");

    int result = (ferror(file) != 0) ? -1 : 0;
    if (fclose(file) != 0)
    {
        result = -1;
    }
    return result;
}

/****************************************************************************
 * Name: write_data_file
 *
 * Description:
 *  Write a block of the DTCM crash data to a file.
 *
 ****************************************************************************/
static int write_data_file(const char *path, const uint8_t *data, size_t length)
{
    FILE *file = fopen(path, "w");
    if (file == NULL)
    {
        return -1;
    }

    int result = (fwrite(data, 1, length, file) == length) ? 0 : -1;
    if (fclose(file) != 0)
    {
        result = -1;
    }
    return result;
}

/****************************************************************************
 * Name: prune_os_crash_files
 *
 * Description:
 *  Delete the files of older crashes so that the latest OS_CRASHES_TO_KEEP
 *  remain, counting the new one. The sequence number restarts at 1 when DTCM
 *  loses power, so files with a sequence number above the new one are from
 *  an earlier series and are deleted too.
 *
 ****************************************************************************/
static void prune_os_crash_files(uint32_t sequence)
{
    DIR *directory = opendir(CRASH_DIR);
    if (directory == NULL)
    {
        return;
    }

    char path[sizeof(CRASH_DIR) + 1 + sizeof(((struct dirent *) 0)->d_name)];
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL)
    {
        //
        //  Crash files are named OS_CRASH_FILE_PREFIX "<sequence>-...".
        //
        if (strncmp(entry->d_name, OS_CRASH_FILE_PREFIX, sizeof(OS_CRASH_FILE_PREFIX) - 1) != 0)
        {
            continue;
        }

        const char *digits = entry->d_name + sizeof(OS_CRASH_FILE_PREFIX) - 1;
        char *end = NULL;
        errno = 0;
        unsigned long file_sequence = strtoul(digits, &end, 10);
        if ((errno == 0) && (end != digits) && (*end == '-'))
        {
            bool newer_series = (file_sequence > sequence);
            bool too_old = ((file_sequence + OS_CRASHES_TO_KEEP) <= sequence);
            if (newer_series || too_old)
            {
                snprintf(path, sizeof(path), CRASH_DIR "/%s", entry->d_name);
                unlink(path);
            }
        }
    }
    closedir(directory);
}

/****************************************************************************
 * Name: meadow_os_fault_handler_process_os_crash_record
 *
 * Description:
 *  Write the crash record and the log copy that the panic notifier left in
 *  DTCM to CRASH_DIR, then mark the record as processed if all of them
 *  were written.
 *
 ****************************************************************************/
static void meadow_os_fault_handler_process_os_crash_record(meadow_os_crash_record_t *record)
{
    char path[OS_CRASH_PATH_LENGTH];
    uint32_t sequence = record->sequence;
    int result = 0;

    mkdir(CRASH_DIR, 0777);
    prune_os_crash_files(sequence);

    snprintf(path, sizeof(path), CRASH_DIR "/" OS_CRASH_FILE_PREFIX "%lu-record.txt", (unsigned long) sequence);
    if (write_record_file(record, path) != 0)
    {
        result = -1;
    }

    uint32_t log_length = record->log_length;
    uint32_t log_area = (uint32_t) (_edtcm_crashlog - _sdtcm_crashlog); // cppcheck-suppress subtractPointers
    if (((record->status & MEADOW_OS_CRASH_STATUS_LOG_DONE) != 0) && (log_length > 0) && (log_length <= log_area))
    {
        snprintf(path, sizeof(path), CRASH_DIR "/" OS_CRASH_FILE_PREFIX "%lu-log.txt", (unsigned long) sequence);
        if (write_data_file(path, _sdtcm_crashlog, log_length) != 0)
        {
            result = -1;
        }
    }

    uint32_t core_length = record->core_length;
    uint32_t core_area = (uint32_t) (_edtcm_core - _sdtcm_core); // cppcheck-suppress subtractPointers
    if (((record->status & MEADOW_OS_CRASH_STATUS_CORE_DONE) != 0) && (core_length > 0) && (core_length <= core_area))
    {
        snprintf(path, sizeof(path), CRASH_DIR "/" OS_CRASH_FILE_PREFIX "%lu-core.elf", (unsigned long) sequence);
        if (write_data_file(path, _sdtcm_core, core_length) != 0)
        {
            result = -1;
        }
    }

    unsigned long uptime_ms = (unsigned long) TICK2MSEC(record->uptime_ticks); // NOLINT(modernize-avoid-c-style-cast): the type of TICK2MSEC() depends on the configuration
    syslog(
        LOG_MDIAG, "OS crash %lu: %s in %s (pid %ld), PC %08lx, LR %08lx, uptime %lu ms. Files: %s/" OS_CRASH_FILE_PREFIX "%lu-*%s\n", (unsigned long) sequence, exception_name(record->ipsr), record->task_name, (long) record->pid, (unsigned long) record->registers[REG_R15],
        (unsigned long) record->registers[REG_R14], uptime_ms, CRASH_DIR, (unsigned long) sequence, (result == 0) ? "" : " (error writing the files, will retry on the next boot)");

    //
    //  Mark the record processed only when every file was written. Otherwise
    //  leave it valid so the next boot writes the files again; a new crash
    //  before then replaces it and continues the sequence number.
    //
    if (result == 0)
    {
        record->magic = MEADOW_OS_CRASH_RECORD_MAGIC_DONE;
    }
}

/****************************************************************************
 * Name: meadow_os_fault_handler_process_rt_fault_message
 *
 * Description:
 *  Decode the RT fault status and send the results to syslog.
 *  syslog() is used directly: MEADOW_TRACE_INFORMATION() is compiled out
 *  in this file (USE_MEADOW_DEBUG_HELPERS is not defined).
 *
 * Input Parameters:
 *  fault - The fault status.
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  BKPSRAM will be cleared by the caller.
 *
 ****************************************************************************/
static void meadow_os_fault_handler_process_rt_fault_message(uint8_t fault)
{
    char *message;

    message = (char *) malloc(FAULT_BUFFER_LENGTH);
    if (message == NULL)
    {
        syslog(LOG_MDIAG, "RT Fault: Unable to allocate memory for fault message.\n");
    }
    else
    {
        meadow_os_fault_logging_phase_string(fault, message, FAULT_BUFFER_LENGTH);
        syslog(LOG_MDIAG, "RT Fault: %s\n", message);
        free(message);
        //
        //  fault holds the runtime bits shifted down to bits 0-7.
        //
        if (fault & (FAULT_LOGGING_RT_FILE_ERROR >> FAULT_LOGGING_RT_BIT_SHIFT))
        {
            syslog(LOG_MDIAG, "RT Fault: Error writing fault information to crash log file.\n");
        }
    }
    char *fault_string = (char *) malloc(MEADOW_OS_BBD_SRAM_SIZE);
    if (fault_string == NULL)
    {
        syslog(LOG_MDIAG, "RT Fault: Unable to allocate memory for fault message.\n");
    }
    else
    {
        meadow_os_bbd_strdup_from_sram(fault_string, MEADOW_OS_BBD_SRAM_SIZE);
        syslog(LOG_MDIAG, "Fault message:\n");
        syslog(LOG_MDIAG, "%s\n", fault_string);
        //
        //  The runtime writes the whole report to the runtime crash file
        //  (apps/system/mono/mono_fault.c).  If it did not finish, keep the
        //  BKPSRAM copy (the first 4 KB of the report) in that file instead.
        //
        if (((fault & FAULT_LOGGING_PHASE2_COMPLETED) == 0) && (fault_string[0] != '\0'))
        {
            mkdir(CRASH_DIR, 0777);
            FILE *file = fopen(RT_CRASH_FILE_NAME, "w");
            if (file == NULL)
            {
                syslog(LOG_MDIAG, "RT Fault: Unable to create %s.\n", RT_CRASH_FILE_NAME);
            }
            else
            {
                fprintf(file, "%s\n<Saved from BKPSRAM at the next boot, the runtime did not finish writing this file>\n", fault_string);
                fclose(file);
                syslog(LOG_MDIAG, "RT Fault: Fault message saved to %s.\n", RT_CRASH_FILE_NAME);
            }
        }
        free(fault_string);
    }
}

/****************************************************************************
 * Name: meadow_os_fault_handler_check_fault_code
 *
 * Description:
 *  Check the fault code following a reboot and determine the system (OS or
 *  RT) that has faulted and send the fault information to syslog.
 *
 *  The fault code will be reset at the end of this method.
 *
 * Input Parameters:
 *  None.
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
void meadow_os_fault_handler_check_fault_code(void)
{
    if (meadow_os_bbd_register_get_value(HCOM_NX_MEADOW_RESET_SOURCE_INFO_BBR_NUM, &_fault_status) != 0)
    {
        _fault_status = 0;
    }

    unlink(LEGACY_OS_CRASH_FILE_NAME);

    meadow_os_crash_record_t *record = meadow_os_crash_get_record();
    if (meadow_os_crash_record_is_valid(record))
    {
        meadow_os_fault_handler_process_os_crash_record(record);
    }
    else
    {
        if ((_fault_status & FAULT_LOGGING_OS_COMPONENT_ERRORED) != 0)
        {
            //
            //  The panic notifier ran but its record did not survive, for
            //  example because the bootloader applied an OTA image.
            //
            syslog(LOG_MDIAG, "OS crash flagged (fault status 0x%08lx) but the crash record in DTCM was lost\n", (unsigned long) _fault_status);
        }
        if ((meadow_os_reset_reason() & MEADOW_OS_RESET_INDEPENDENT_WATCHDOG) != 0)
        {
            syslog(LOG_MDIAG, "Independent watchdog reset with no OS crash record\n");
            mkdir(CRASH_DIR, 0777);
            FILE *file = fopen(OS_WATCHDOG_FILE_NAME, "a");
            if (file != NULL)
            {
                fprintf(file, "Independent watchdog reset with no OS crash record (reset code 0x%02lx, OS %d.%d.%d.%d)\n", (unsigned long) meadow_os_reset_reason(), HCOM_DEVICE_INFO_MAJOR, HCOM_DEVICE_INFO_MINOR, HCOM_DEVICE_INFO_REVISION, HCOM_DEVICE_INFO_BUILD);
                fclose(file);
            }
        }
    }

    if (_fault_status != 0)
    {
        //
        //  We will check the runtime fault status in case the RT reporting faulted and
        //  created an error in the OS (which will have been reported above).
        //
        if (_fault_status & FAULT_LOGGING_RT_COMPONENT_ERRORED)
        {
            meadow_os_fault_handler_process_rt_fault_message((_fault_status >> FAULT_LOGGING_RT_BIT_SHIFT) & 0xff);
        }
        meadow_os_bbd_clear_sram();
        //
        //  Clear any fault codes before we exit.
        //
        meadow_os_bbd_register_set_value(HCOM_NX_MEADOW_RESET_SOURCE_INFO_BBR_NUM, 0);
    }
}
