/****************************************************************************
 * \apps\examples\hcom\tests\meadow_os_tests.c
 *
 *   Copyright (C) 2024 Wilderness Labs. All rights reserved.
 *   Author:  Wilderness Labs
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
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <assert.h>

#include <inttypes.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>

#include <arch/irq.h>
#include <nuttx/arch.h>
#include <nuttx/irq.h>
#include <nuttx/clock.h>
#include <nuttx/kthread.h>
#include <nuttx/semaphore.h>
#include <nuttx/signal.h>

#include <meadow/hcom_shared_common.h>
#include <meadow/meadow_kernel_tests.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

//
//  The FPU context test is only built into test builds (-u=os or -u=all) on
//  a processor with an FPU.
//
#if (defined(CONFIG_MEADOW_OS_TESTS) || defined(CONFIG_ALL_MEADOW_TESTS)) && defined(CONFIG_ARCH_FPU)
    #define FPU_TEST_AVAILABLE
#endif

#ifdef FPU_TEST_AVAILABLE

    /**
     * @brief Number of worker threads doing floating point work.
     */
    #define FPU_TEST_THREADS 2

    /**
     * @brief Number of passes each worker makes when -v is 0.
     */
    #define FPU_TEST_DEFAULT_LOOPS 16

    /**
     * @brief Value of -v that runs the self-check (deliberate corruption).
     */
    #define FPU_TEST_SELF_CHECK 999

    /**
     * @brief Number of passes in a self-check run.
     */
    #define FPU_TEST_SELF_CHECK_LOOPS 2

    /**
     * @brief Time each worker sleeps per pass so that the other one runs.
     */
    #define FPU_TEST_DELAY_MS 750

    /**
     * @brief Priority of the test threads.
     */
    #define FPU_TEST_PRIORITY 100

    /**
     * @brief Stack size of the test threads.
     */
    #define FPU_TEST_STACK_SIZE 4096

#endif // FPU_TEST_AVAILABLE

/****************************************************************************
 * Private types
 ****************************************************************************/

#ifdef FPU_TEST_AVAILABLE

/**
 * @brief Per-thread data for the FPU context test.
 *
 * The volatile results only stop the compiler from optimising the floating
 * point calculations away.
 */
typedef struct
{
    uint32_t save1[XCPTCONTEXT_REGS] __attribute__((aligned(8)));
    uint32_t save2[XCPTCONTEXT_REGS] __attribute__((aligned(8)));
    volatile float sp1;
    volatile float sp2;
    volatile float sp3;
    volatile float sp4;
    volatile double dp1;
    volatile double dp2;
    volatile double dp3;
    volatile double dp4;
} fpu_test_thread_data_t;

#endif // FPU_TEST_AVAILABLE

/****************************************************************************
 * Private Data
 ****************************************************************************/

#ifdef FPU_TEST_AVAILABLE

/**
 * @brief Register save areas and results, one per worker thread.
 */
static fpu_test_thread_data_t _fpuThreadData[FPU_TEST_THREADS];

/**
 * @brief Number of worker threads that have started (gives each its id).
 */
static uint8_t _fpuThreadCount = 0;

/**
 * @brief Number of passes each worker makes.
 */
static uint32_t _fpuLoops = FPU_TEST_DEFAULT_LOOPS;

/**
 * @brief True when FPU#1 should corrupt s16 on its first pass (self-check).
 */
static bool _fpuInjectCorruption = false;

/**
 * @brief Number of workers that found the callee-saved FPU registers changed.
 */
static volatile int _fpuFailures = 0;

/**
 * @brief Posted by each worker when it finishes.
 */
static sem_t _fpuDone;

/**
 * @brief True while a test run is in progress.
 */
static volatile bool _fpuTestRunning = false;

#endif // FPU_TEST_AVAILABLE

/****************************************************************************
 * Private Functions
 ****************************************************************************/

#ifdef FPU_TEST_AVAILABLE

/****************************************************************************
 * Name: fpu_test_report_mismatch
 *
 * Description:
 *  Log the callee-saved FPU registers (s16-s31) that differ between two
 *  saved contexts.
 *
 * Input Parameters:
 *  id - Worker id (1 or 2).
 *  before - Context saved first.
 *  after - Context saved second.
 *  when - Description of what happened between the two saves.
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
static void fpu_test_report_mismatch(int id, const uint32_t *before, const uint32_t *after, const char *when)
{
    syslog(LOG_MTEST, "FPU#%d: ERROR s16-s31 changed %s\n", id, when);
    for (int index = 0; index < SW_FPU_REGS; index++)
    {
        uint32_t first = before[REG_S16 + index];
        uint32_t second = after[REG_S16 + index];
        if (first != second)
        {
            syslog(LOG_MTEST, "FPU#%d:   s%d %08" PRIx32 " -> %08" PRIx32 "\n", id, 16 + index, first, second);
        }
    }
}

/****************************************************************************
 * Name: fpu_test_worker
 *
 * Description:
 *  Kernel port of the NuttX ostest FPU test (apps/testing/ostest/fpu.c),
 *  which only builds in the flat build because it calls the kernel functions
 *  up_saveusercontext() and up_fpucmp().
 *
 *  Each pass does some single and double precision arithmetic, saves the
 *  register context twice and checks that s16-s31 match, then sleeps so that
 *  the other worker runs, saves again and checks that s16-s31 survived the
 *  context switches.  s16-s31 are callee-saved, so nothing the thread itself
 *  calls may change them.
 *
 * Input Parameters:
 *  argc - Not used.
 *  argv - Not used.
 *
 * Returned Value:
 *  Always 0; the result is recorded in _fpuFailures.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
static int fpu_test_worker(int argc, char *argv[])
{
    fpu_test_thread_data_t *fpu;
    register float sp1;
    register float sp2;
    register float sp3;
    register float sp4;
    register double dp1;
    register double dp2;
    register double dp3;
    register double dp4;
    bool failed = false;
    int id;

    sched_lock();
    fpu = &_fpuThreadData[_fpuThreadCount];
    id = (int) (++_fpuThreadCount);
    sched_unlock();

    sp1 = (float) id;
    dp1 = (double) id;

    for (uint32_t loop = 0; loop < _fpuLoops; loop++)
    {
        syslog(LOG_MTEST, "FPU#%d: pass %" PRIu32 "\n", id, loop + 1);

        //
        //  Fill the save areas with a value no register holds, so that a save
        //  that did not happen cannot pass.
        //
        memset(fpu->save1, 0xff, sizeof(fpu->save1));
        memset(fpu->save2, 0xff, sizeof(fpu->save2));

        sched_lock();

        sp4 = 3.14159f * sp1;
        sp3 = sp4 + 1.61803f;
        sp2 = sp3 / 2.71828f;
        sp1 = sp2 + 1.0f;
        fpu->sp1 = sp1;
        fpu->sp2 = sp2;
        fpu->sp3 = sp3;
        fpu->sp4 = sp4;

        dp4 = 3.14159 * dp1;
        dp3 = dp4 + 1.61803;
        dp2 = dp3 / 2.71828;
        dp1 = dp2 + 1.0;
        fpu->dp1 = dp1;
        fpu->dp2 = dp2;
        fpu->dp3 = dp3;
        fpu->dp4 = dp4;

        up_saveusercontext(fpu->save1);
        up_saveusercontext(fpu->save2);
        if (!up_fpucmp(fpu->save1, fpu->save2))
        {
            fpu_test_report_mismatch(id, fpu->save1, fpu->save2, "between two immediate saves");
            failed = true;
            sched_unlock();
            break;
        }

        if (loop == 0)
        {
            syslog(
                LOG_MTEST, "FPU#%d: s16-s19 %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 ", CONTROL %08" PRIx32 ", EXC_RETURN %08" PRIx32 "\n", id, fpu->save1[REG_S16], fpu->save1[REG_S16 + 1], fpu->save1[REG_S16 + 2], fpu->save1[REG_S16 + 3], fpu->save1[REG_CONTROL],
                fpu->save1[REG_EXC_RETURN]);
        }

        sched_unlock();

        //
        //  Sleep so that the other worker (and the rest of the system) runs.
        //
        nxsig_usleep(FPU_TEST_DELAY_MS * 1000);

        if ((_fpuInjectCorruption) && (id == 1) && (loop == 0))
        {
            //
            //  Self-check: change s16 behind the compiler's back, the way a
            //  broken context switch would, so that the comparison below must
            //  fail.  s16 is the first register up_fpucmp() compares, so this
            //  also checks that up_saveusercontext() stores it in REG_S16.
            //
            __asm__ volatile("vmov.f32 s16, #1.0");
        }

        up_saveusercontext(fpu->save2);
        if (!up_fpucmp(fpu->save1, fpu->save2))
        {
            fpu_test_report_mismatch(id, fpu->save1, fpu->save2, "across the sleep");
            failed = true;
            break;
        }
    }

    if (failed)
    {
        _fpuFailures++;
        syslog(LOG_MTEST, "FPU#%d: FAILED\n", id);
    }
    else
    {
        syslog(LOG_MTEST, "FPU#%d: Succeeded\n", id);
    }

    nxsem_post(&_fpuDone);
    return (0);
}

/****************************************************************************
 * Name: fpu_test_supervisor
 *
 * Description:
 *  Start the worker threads, wait for them and report the overall result.
 *  Runs in its own thread so that the hcom request returns at once.
 *
 * Input Parameters:
 *  argc - Not used.
 *  argv - Not used.
 *
 * Returned Value:
 *  Always 0.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
static int fpu_test_supervisor(int argc, char *argv[])
{
    int started = 0;
    bool timedOut = false;

    _fpuThreadCount = 0;
    _fpuFailures = 0;
    nxsem_init(&_fpuDone, 0, 0);

    syslog(LOG_MTEST, "FPU test: %d threads, %" PRIu32 " passes, %d ms sleep%s\n", FPU_TEST_THREADS, _fpuLoops, FPU_TEST_DELAY_MS, _fpuInjectCorruption ? ", self-check (FPU#1 must fail)" : "");

    for (int index = 0; index < FPU_TEST_THREADS; index++)
    {
        int pid = kthread_create("FpuTest", FPU_TEST_PRIORITY, FPU_TEST_STACK_SIZE, fpu_test_worker, NULL);
        if (pid < 0)
        {
            syslog(LOG_MTEST, "FPU test: ERROR failed to start worker %d, ret:%d\n", index + 1, pid);
        }
        else
        {
            started++;
        }
    }

    //
    //  Each pass takes a little over FPU_TEST_DELAY_MS; allow twice that plus
    //  ten seconds before declaring a worker stuck.
    //
    uint32_t timeout = MSEC2TICK((_fpuLoops * FPU_TEST_DELAY_MS * 2) + 10000);
    for (int index = 0; index < started; index++)
    {
        if (nxsem_tickwait_uninterruptible(&_fpuDone, timeout) < 0)
        {
            timedOut = true;
            break;
        }
    }

    if ((started == FPU_TEST_THREADS) && (!timedOut) && (_fpuFailures == 0))
    {
        syslog(LOG_MTEST, "FPU test: PASS\n");
    }
    else
    {
        syslog(LOG_MTEST, "FPU test: FAIL (started %d of %d, failures %d%s)\n", started, FPU_TEST_THREADS, _fpuFailures, timedOut ? ", timed out" : "");
    }

    //
    //  A stuck worker may still post the semaphore, so only destroy it when
    //  every worker has finished.
    //
    if (!timedOut)
    {
        nxsem_destroy(&_fpuDone);
    }

    _fpuTestRunning = false;
    return (0);
}

#endif // FPU_TEST_AVAILABLE

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_kt_assert_test
 *
 * Description:
 *  Force a fatal error in the kernel (in the calling task, through the test syscall), to test the crash handling.
 *
 * Input Parameters:
 *  userdata - Value passed to the test from the meadow command line.
 *             See: -v / --value parameter in meadow command line.
 *             0 - write to address 0 (a memory fault);
 *             1 - PANIC(), an assertion with this file name and line;
 *             2 - hang with interrupts disabled, so that nothing runs and
 *                 only the independent watchdog can reset the board.
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
void meadow_kt_assert_test(uint32_t userdata)
{
    if (userdata == 1)
    {
        PANIC();
    }
    if (userdata == 2)
    {
        up_irq_save();
        for (;;)
        {
        }
    }
    *((volatile uint32_t *) NULL) = 0; // cppcheck-suppress nullPointer
}

/****************************************************************************
 * Name: meadow_kt_fpu_test
 *
 * Description:
 *  Check that the callee-saved FPU registers survive context switches (a
 *  kernel port of the NuttX ostest FPU test).  The test runs in its own
 *  threads and reports through syslog (LOG_MTEST), ending with
 *  "FPU test: PASS" or "FPU test: FAIL".
 *
 * Input Parameters:
 *  userdata - 0 for the default 16 passes, 1-998 for that many passes, or
 *             999 for a self-check that deliberately corrupts s16 in FPU#1
 *             (that run must report FAIL).
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  Only one run at a time.
 *
 ****************************************************************************/
void meadow_kt_fpu_test(uint32_t userdata)
{
#ifdef FPU_TEST_AVAILABLE
    if (_fpuTestRunning)
    {
        syslog(LOG_MTEST, "FPU test: already running\n");
        return;
    }

    _fpuInjectCorruption = (userdata == FPU_TEST_SELF_CHECK);
    _fpuLoops = FPU_TEST_DEFAULT_LOOPS;
    if (_fpuInjectCorruption)
    {
        _fpuLoops = FPU_TEST_SELF_CHECK_LOOPS;
    }
    else
    {
        if (userdata > 0)
        {
            _fpuLoops = userdata;
        }
    }

    _fpuTestRunning = true;
    int pid = kthread_create("FpuTestMain", FPU_TEST_PRIORITY, FPU_TEST_STACK_SIZE, fpu_test_supervisor, NULL);
    if (pid < 0)
    {
        _fpuTestRunning = false;
        syslog(LOG_MTEST, "FPU test: ERROR failed to start, ret:%d\n", pid);
    }
#else
    syslog(LOG_MTEST, "FPU test: not built (needs -u=os and CONFIG_ARCH_FPU)\n");
#endif
}
