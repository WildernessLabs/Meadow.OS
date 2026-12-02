/****************************************************************************
 * meadow_os_crash.h
 *
 *   Copyright (C) 2026 Wilderness Labs. All rights reserved.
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

#pragma once

/****************************************************************************
 * Crash recording (Documentation/Plans/CoreDump.md).
 *
 * A panic notifier writes a crash record to DTCM before _assert() prints
 * anything. DTCM is in no heap and keeps its content through a reset, so the
 * record can be read on the next boot. The DTCM areas are defined by the
 * .dtcm_crash section in kernel-space.ld:
 *
 *   0x20000000 - 0x20001FFF   8 KB    left for the bootloader
 *   0x20002000 - 0x20003FFF   8 KB    last 8 KB of the RAMLOG
 *   0x20004000 - 0x2001EFFF   108 KB  ELF core
 *   0x2001F000 - 0x2001FFFF   4 KB    crash record (meadow_os_crash_record_t)
 *
 * The record layout is also read by the host tools, so any change to it must
 * bump MEADOW_OS_CRASH_RECORD_VERSION.
 ****************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdbool.h>
#include <stdint.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/**
 * @brief Magic number of a valid crash record that has not been processed.
 */
#define MEADOW_OS_CRASH_RECORD_MAGIC 0x4D435253 // "MCRS"

/**
 * @brief Magic number of a crash record that has been processed on a later
 *        boot. The sequence number is kept so the next crash can continue it.
 */
#define MEADOW_OS_CRASH_RECORD_MAGIC_DONE 0x4D435244 // "MCRD"

/**
 * @brief Version of the crash record layout.
 */
#define MEADOW_OS_CRASH_RECORD_VERSION 1

/**
 * @brief Number of 32-bit words of registers saved in the record. This is
 *        XCPTCONTEXT_REGS for armv7-m with the FPU (REG_R13 .. REG_FPSCR).
 */
#define MEADOW_OS_CRASH_REGISTER_COUNT 54

/**
 * @brief Field sizes in the crash record (including the terminating NUL).
 */
#define MEADOW_OS_CRASH_NAME_LENGTH 32
#define MEADOW_OS_CRASH_FILE_LENGTH 64
#define MEADOW_OS_CRASH_MESSAGE_LENGTH 64

/**
 * @brief Bits in meadow_os_crash_record_t.status.
 */
#define MEADOW_OS_CRASH_STATUS_RECORD_DONE (1 << 0)    // Record fields written
#define MEADOW_OS_CRASH_STATUS_LOG_DONE (1 << 1)       // RAMLOG copy written
#define MEADOW_OS_CRASH_STATUS_CORE_DONE (1 << 2)      // ELF core written
#define MEADOW_OS_CRASH_STATUS_CORE_TRUNCATED (1 << 3) // ELF core did not fit
#define MEADOW_OS_CRASH_STATUS_FINAL (1 << 4)          // _assert() reached its final notifier call

/****************************************************************************
 * Public Types
 ****************************************************************************/

/**
 * @brief Crash record kept in DTCM across the reset.
 *
 * All fields are fixed size and little endian. The CRC is the IEEE CRC-32
 * used by zlib (NuttX crc32_ieeepart() with an initial value of 0, Python
 * zlib.crc32()) of the whole record with the crc field set to 0.
 */
struct meadow_os_crash_record_s
{
    uint32_t magic;    // MEADOW_OS_CRASH_RECORD_MAGIC
    uint16_t version;  // MEADOW_OS_CRASH_RECORD_VERSION
    uint16_t length;   // sizeof(meadow_os_crash_record_t)
    uint32_t crc;      // CRC-32 of the record, computed with crc = 0
    uint32_t sequence; // Crash count, carried on from the previous record

    uint32_t os_major; // OS version
    uint32_t os_minor;
    uint32_t os_revision;
    uint32_t os_build;
    uint32_t os_hash;      // Build hash number

    uint32_t status;       // MEADOW_OS_CRASH_STATUS_* bits
    uint32_t panic_type;   // PANIC_KERNEL or PANIC_TASK
    uint32_t uptime_ticks; // clock_systime_ticks() at the crash

    uint32_t cfsr;         // Fault status registers
    uint32_t hfsr;
    uint32_t dfsr;
    uint32_t mmfar;
    uint32_t bfar;
    uint32_t afsr;
    uint32_t ipsr; // Special registers in the notifier
    uint32_t basepri;
    uint32_t primask;
    uint32_t control;

    uint32_t registers[MEADOW_OS_CRASH_REGISTER_COUNT]; // Copy of g_last_regs (NuttX REG_* order)

    int32_t pid;                                        // Faulting task or thread
    int32_t group_pid;                                  // Its task group (process)
    char task_name[MEADOW_OS_CRASH_NAME_LENGTH];
    char process_name[MEADOW_OS_CRASH_NAME_LENGTH];
    char filename[MEADOW_OS_CRASH_FILE_LENGTH];         // Last part of the file name passed to _assert()
    int32_t line_number;
    char message[MEADOW_OS_CRASH_MESSAGE_LENGTH];

    uint32_t log_length;  // Bytes in the RAMLOG copy
    uint32_t core_length; // Bytes in the ELF core
};

typedef struct meadow_os_crash_record_s meadow_os_crash_record_t;

/****************************************************************************
 * Public Data
 ****************************************************************************/

/**
 * @brief Areas of the .dtcm_crash section (kernel-space.ld).
 */
extern uint8_t _sdtcm_crashlog[];
extern uint8_t _edtcm_crashlog[];
extern uint8_t _sdtcm_core[];
extern uint8_t _edtcm_core[];
extern uint8_t _sdtcm_crashrec[];
extern uint8_t _edtcm_crashrec[];

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_os_crash_initialize
 *
 * Description:
 *  Register the crash recording panic notifier. Call once from board
 *  start-up, after the backup domain has been initialised.
 *
 ****************************************************************************/
void meadow_os_crash_initialize(void);

/****************************************************************************
 * Name: meadow_os_crash_get_record
 *
 * Description:
 *  Return the crash record area in DTCM. The caller checks the magic, version
 *  and CRC with meadow_os_crash_record_is_valid().
 *
 ****************************************************************************/
meadow_os_crash_record_t *meadow_os_crash_get_record(void);

/****************************************************************************
 * Name: meadow_os_crash_record_is_valid
 *
 * Description:
 *  Return true if the record holds an unprocessed crash with a good CRC.
 *
 ****************************************************************************/
bool meadow_os_crash_record_is_valid(const meadow_os_crash_record_t *record);
