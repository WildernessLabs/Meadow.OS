/****************************************************************************
 * meadow_os_crash.c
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

/****************************************************************************
 * Crash recording at panic time (Documentation/Plans/CoreDump.md, 6.1).
 *
 * The panic notifier runs inside _assert() with interrupts off, the
 * scheduler stopped and the heap possibly corrupt. It must not allocate,
 * lock, print or use DMA, and it only follows the pointers it needs. A fault
 * inside the notifier makes _assert() reset the board at once (it is already
 * in the PANIC state), so each step completes and updates the CRC before the
 * next one starts.
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <nuttx/arch.h>
#include <nuttx/clock.h>
#include <nuttx/coredump.h>
#include <nuttx/crc32.h>
#include <nuttx/irq.h>
#include <nuttx/notifier.h>
#include <nuttx/panic_notifier.h>
#include <nuttx/sched.h>
#include <nuttx/streams.h>

#include "arm_internal.h"
#include "nvic.h"
#include "hardware/stm32_pwr.h"
#include "hardware/stm32_rtcc.h"

#include <meadow/hcom_nuttx_shared.h>
#include <meadow/hcom_shared_common.h>
#include <meadow/hcom_bbreg_defn.h>
#include <meadow/meadow_os_crash.h>
#include <meadow/meadow_iwdg.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/**
 * @brief Microseconds to wait after enabling backup domain write access
 *        (the same delay as stm32_pwr_enablebkp()).
 */
#define BACKUP_DOMAIN_ENABLE_DELAY_US 4

/**
 * @brief Magic number at the start of an initialised RAMLOG buffer. This is
 *        RAMLOG_MAGIC_NUMBER, which is private to nuttx/drivers/syslog/ramlog.c:
 *        check it on each NuttX rebase.
 */
#define CRASH_RAMLOG_MAGIC_NUMBER 0x12345678

/****************************************************************************
 * Private Types
 ****************************************************************************/

/**
 * @brief Header at the start of the RAMLOG buffer. This is a copy of
 *        struct ramlog_header_s, which is private to
 *        nuttx/drivers/syslog/ramlog.c: check it on each NuttX rebase.
 *        rl_head counts every byte ever written; the circular buffer of
 *        (buffer size - header size) bytes follows the header.
 */
struct crash_ramlog_header_s
{
    uint32_t rl_magic;
    volatile uint32_t rl_head;
    char rl_buffer[];
};

/****************************************************************************
 * External Data
 ****************************************************************************/

/**
 * @brief Start and end of the RAMLOG buffer (the .bss.ramlog input section
 *        in kernel-space.ld, from CONFIG_RAMLOG_BUFFER_SECTION).
 */
extern uint8_t _sramlog[];
extern uint8_t _eramlog[];

/****************************************************************************
 * Compile time checks
 ****************************************************************************/

_Static_assert(XCPTCONTEXT_REGS == MEADOW_OS_CRASH_REGISTER_COUNT, "The crash record register count must match XCPTCONTEXT_REGS");
_Static_assert(sizeof(meadow_os_crash_record_t) <= 4096, "The crash record must fit in its 4 KB DTCM area");

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

static int meadow_os_crash_panic_notifier(struct notifier_block *nb, unsigned long action, void *data);

/****************************************************************************
 * Private Data
 ****************************************************************************/

/**
 * @brief Entry in the NuttX panic notifier chain.
 */
static struct notifier_block _crash_notifier = {
    .notifier_call = meadow_os_crash_panic_notifier,
};

#ifdef CONFIG_COREDUMP
/**
 * @brief Stream that writes the ELF core to its DTCM area. Static so that it
 *        is not on the stack of the task that faulted.
 */
static struct lib_memoutstream_s _core_stream;
#endif

/**
 * @brief True once the first panic notifier call has written the record.
 *        Only the first panic of a boot is recorded.
 */
static bool _crash_recorded = false;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: copy_string
 *
 * Description:
 *  Copy at most length - 1 characters and always terminate the destination.
 *  A NULL source gives an empty string.
 *
 ****************************************************************************/
static void copy_string(char *destination, const char *source, size_t length)
{
    size_t index = 0;

    if (source != NULL)
    {
        while ((index < (length - 1)) && (source[index] != '\0'))
        {
            destination[index] = source[index];
            index++;
        }
    }
    destination[index] = '\0';
}

/****************************************************************************
 * Name: copy_file_name
 *
 * Description:
 *  Copy the end of a file name: when it is too long, the directories at the
 *  start are the part that is dropped.
 *
 ****************************************************************************/
static void copy_file_name(char *destination, const char *source, size_t length)
{
    if (source != NULL)
    {
        size_t source_length = strnlen(source, 256);
        if (source_length >= length)
        {
            source += source_length - (length - 1);
        }
    }
    copy_string(destination, source, length);
}

/****************************************************************************
 * Name: update_crc
 *
 * Description:
 *  Recompute the record CRC. Called after each step so that the record is
 *  valid however far the crash handling gets.
 *
 ****************************************************************************/
static void update_crc(meadow_os_crash_record_t *record)
{
    record->crc = 0;
    record->crc = crc32_ieeepart((const uint8_t *) record, sizeof(meadow_os_crash_record_t), 0);
}

/****************************************************************************
 * Name: set_fault_flags
 *
 * Description:
 *  Set bits in the Meadow fault status backup register (BK29R). Backup
 *  domain writes are enabled directly: interrupts are off and the board is
 *  about to reset, so the PWR reference count does not matter.
 *
 ****************************************************************************/
static void set_fault_flags(uint32_t flags)
{
    uint32_t cr1 = getreg32(STM32_PWR_CR1);
    if ((cr1 & PWR_CR1_DBP) == 0)
    {
        putreg32(cr1 | PWR_CR1_DBP, STM32_PWR_CR1);
        up_udelay(BACKUP_DOMAIN_ENABLE_DELAY_US);
    }
    putreg32(getreg32(HCOM_NX_MEADOW_RESET_SOURCE_INFO_BBR) | flags, HCOM_NX_MEADOW_RESET_SOURCE_INFO_BBR);
}

/****************************************************************************
 * Name: write_record
 *
 * Description:
 *  Fill in the crash record from the panic notifier data (6.1 step 1).
 *
 ****************************************************************************/
static void write_record(meadow_os_crash_record_t *record, unsigned long action, struct panic_notifier_s *panic)
{
    uint32_t sequence = 0;
    if ((record->magic == MEADOW_OS_CRASH_RECORD_MAGIC) || (record->magic == MEADOW_OS_CRASH_RECORD_MAGIC_DONE))
    {
        sequence = record->sequence;
    }

    memset(record, 0, sizeof(meadow_os_crash_record_t));
    record->magic = MEADOW_OS_CRASH_RECORD_MAGIC;
    record->version = MEADOW_OS_CRASH_RECORD_VERSION;
    record->length = sizeof(meadow_os_crash_record_t);
    record->sequence = sequence + 1;

    record->os_major = HCOM_DEVICE_INFO_MAJOR;
    record->os_minor = HCOM_DEVICE_INFO_MINOR;
    record->os_revision = HCOM_DEVICE_INFO_REVISION;
    record->os_build = HCOM_DEVICE_INFO_BUILD;
    record->os_hash = HCOM_DEVICE_INFO_BUILD_HASH_NUMBER;

    record->panic_type = action;
    record->uptime_ticks = (uint32_t) clock_systime_ticks();

    record->cfsr = getreg32(NVIC_CFAULTS);
    record->hfsr = getreg32(NVIC_HFAULTS);
    record->dfsr = getreg32(NVIC_DFAULTS);
    record->mmfar = getreg32(NVIC_MEMMANAGE_ADDR);
    record->bfar = getreg32(NVIC_BFAULT_ADDR);
    record->afsr = getreg32(NVIC_AFAULTS);
    __asm__ volatile("mrs %0, ipsr" : "=r"(record->ipsr));
    __asm__ volatile("mrs %0, basepri" : "=r"(record->basepri));
    __asm__ volatile("mrs %0, primask" : "=r"(record->primask));
    __asm__ volatile("mrs %0, control" : "=r"(record->control));

    record->pid = -1;
    record->group_pid = -1;
    if (panic != NULL)
    {
        if (panic->regs != NULL)
        {
            memcpy(record->registers, panic->regs, sizeof(record->registers));
        }

        struct tcb_s *tcb = panic->rtcb;
        if (tcb != NULL)
        {
            record->pid = tcb->pid;
#if CONFIG_TASK_NAME_SIZE > 0
            copy_string(record->task_name, tcb->name, sizeof(record->task_name));
#endif
            if (tcb->group != NULL)
            {
                record->group_pid = tcb->group->tg_pid;
#if CONFIG_TASK_NAME_SIZE > 0
                struct tcb_s *main_tcb = nxsched_get_tcb(tcb->group->tg_pid);
                if (main_tcb != NULL)
                {
                    copy_string(record->process_name, main_tcb->name, sizeof(record->process_name));
                }
#endif
            }
        }

        copy_file_name(record->filename, panic->filename, sizeof(record->filename));
        record->line_number = panic->linenum;
        copy_string(record->message, panic->msg, sizeof(record->message));
    }

    record->status = MEADOW_OS_CRASH_STATUS_RECORD_DONE;
    update_crc(record);
}

/****************************************************************************
 * Name: copy_log
 *
 * Description:
 *  Copy the newest part of the RAMLOG, up to the size of the DTCM log area,
 *  oldest byte first, so that the copy is plain text in order (6.1 step 2).
 *  Returns the number of bytes copied: 0 if there is no RAMLOG.
 *
 ****************************************************************************/
static uint32_t copy_log(void)
{
    const struct crash_ramlog_header_s *header = (const struct crash_ramlog_header_s *) _sramlog;
    uint32_t section_size = (uint32_t) (_eramlog - _sramlog);            // cppcheck-suppress subtractPointers
    uint32_t area_size = (uint32_t) (_edtcm_crashlog - _sdtcm_crashlog); // cppcheck-suppress subtractPointers

    if ((section_size <= sizeof(struct crash_ramlog_header_s)) || (header->rl_magic != CRASH_RAMLOG_MAGIC_NUMBER))
    {
        return 0;
    }

    uint32_t buffer_size = section_size - sizeof(struct crash_ramlog_header_s);
    uint32_t head = header->rl_head;
    uint32_t count = head;
    if (count > area_size)
    {
        count = area_size;
    }
    if (count > buffer_size)
    {
        count = buffer_size;
    }

    // The newest byte is at (head - 1) % buffer_size, so the copy ends at
    // head % buffer_size and may wrap past the start of the buffer.
    uint32_t end = head % buffer_size;
    uint32_t start = (end + buffer_size - count) % buffer_size;
    uint32_t first = buffer_size - start;
    if (first > count)
    {
        first = count;
    }
    memcpy(_sdtcm_crashlog, &header->rl_buffer[start], first);
    memcpy(_sdtcm_crashlog + first, &header->rl_buffer[0], count - first);
    return count;
}

/****************************************************************************
 * Name: write_core
 *
 * Description:
 *  Write an ELF core of every thread to the DTCM core area (6.1 step 3):
 *  a register note per thread and each thread's used stack. Sets the core
 *  length, CORE_DONE and, if the core did not fit, CORE_TRUNCATED.
 *
 *  coredump() walks every task control block; after heap corruption that
 *  walk can fault, and _assert() then resets the board at once. That is why
 *  the record and the log copy are written first.
 *
 ****************************************************************************/
static void write_core(meadow_os_crash_record_t *record)
{
#ifdef CONFIG_COREDUMP
    size_t area_size = (size_t) (_edtcm_core - _sdtcm_core); // cppcheck-suppress subtractPointers

    lib_memoutstream(&_core_stream, (char *) _sdtcm_core, area_size);
    coredump(NULL, &_core_stream.common, INVALID_PROCESS_ID);

    // lib_memoutstream keeps the last byte for a terminator and silently
    // stops copying when the buffer is full, so a full buffer means the core
    // was cut short.
    record->core_length = (uint32_t) _core_stream.common.nput;
    record->status |= MEADOW_OS_CRASH_STATUS_CORE_DONE;
    if ((size_t) _core_stream.common.nput >= _core_stream.buflen)
    {
        record->status |= MEADOW_OS_CRASH_STATUS_CORE_TRUNCATED;
    }
    update_crc(record);
#else
    UNUSED(record);
#endif
}

/****************************************************************************
 * Name: meadow_os_crash_panic_notifier
 *
 * Description:
 *  Panic notifier. The first call (PANIC_KERNEL or PANIC_TASK) is made by
 *  _assert() before it prints anything; the last (PANIC_KERNEL_FINAL) after
 *  the full text dump, just before the reset.
 *
 ****************************************************************************/
static int meadow_os_crash_panic_notifier(struct notifier_block *nb, unsigned long action, void *data)
{
    UNUSED(nb);
    meadow_os_crash_record_t *record = meadow_os_crash_get_record();

    // Interrupts are off from here to the reset, so the watchdog auto-monitor
    // no longer kicks the IWDG. Kick it at the start of each step so that each
    // one has a full timeout period, however long ago the last kick was. If a
    // step hangs (for example coredump() on a corrupt task list) the IWDG
    // still resets the board one period later.
    meadow_iwdg_kick();

    if ((action == PANIC_KERNEL) || (action == PANIC_TASK))
    {
        if (!_crash_recorded)
        {
            _crash_recorded = true;
            write_record(record, action, (struct panic_notifier_s *) data);
            set_fault_flags(FAULT_LOGGING_OS_COMPONENT_ERRORED | FAULT_LOGGING_OS_PHASE1_STARTED);

            record->log_length = copy_log();
            record->status |= MEADOW_OS_CRASH_STATUS_LOG_DONE;
            update_crc(record);

            meadow_iwdg_kick();
            write_core(record);
        }
    }

    if (action == PANIC_KERNEL_FINAL)
    {
        if (_crash_recorded && (record->magic == MEADOW_OS_CRASH_RECORD_MAGIC))
        {
            record->status |= MEADOW_OS_CRASH_STATUS_FINAL;
            update_crc(record);
            set_fault_flags(FAULT_LOGGING_OS_PHASE1_COMPLETED);
        }
    }
    return 0;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_os_crash_get_record
 ****************************************************************************/
meadow_os_crash_record_t *meadow_os_crash_get_record(void)
{
    return ((meadow_os_crash_record_t *) _sdtcm_crashrec);
}

/****************************************************************************
 * Name: meadow_os_crash_record_is_valid
 ****************************************************************************/
bool meadow_os_crash_record_is_valid(const meadow_os_crash_record_t *record)
{
    if ((record->magic != MEADOW_OS_CRASH_RECORD_MAGIC) || (record->version != MEADOW_OS_CRASH_RECORD_VERSION) || (record->length != sizeof(meadow_os_crash_record_t)))
    {
        return false;
    }

    meadow_os_crash_record_t copy;
    memcpy(&copy, record, sizeof(copy));
    copy.crc = 0;
    return (crc32_ieeepart((const uint8_t *) &copy, sizeof(copy), 0) == record->crc);
}

/****************************************************************************
 * Name: meadow_os_crash_initialize
 ****************************************************************************/
void meadow_os_crash_initialize(void)
{
    panic_notifier_chain_register(&_crash_notifier);
}
