/****************************************************************************
 * meadow_iwdg.c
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
 * Independent watchdog (IWDG) hardware backstop. See meadow_iwdg.h.
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdint.h>

#include <nuttx/arch.h>
#include <nuttx/clock.h>
#include <nuttx/wdog.h>

#include "arm_internal.h"
#include "hardware/stm32_dbgmcu.h"

#include <meadow/meadow_iwdg.h>

#ifdef CONFIG_MEADOW_IWDG_BACKSTOP

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/**
 * @brief Prescaler divider 256 (PR = 6): one count every 8 ms at the nominal
 *        32 kHz LSI.
 */
    #define IWDG_PRESCALER_DIV256 6

/**
 * @brief Reload value for a timeout of about 30 s at the nominal 32 kHz LSI
 *        (3750 x 256 / 32000). The LSI may run between 17 and 47 kHz, which
 *        gives 20 to 56 s; the 10 s kick interval is inside that range.
 */
    #define IWDG_RELOAD_30S 3750

/**
 * @brief Interval between kicks from the wdog timer.
 */
    #define IWDG_KICK_INTERVAL_MS 10000

/**
 * @brief Upper bound on the polls of the status register while the prescaler
 *        and reload values are copied into the LSI clock domain (a few LSI
 *        cycles).
 */
    #define IWDG_SR_POLL_LIMIT 0xfffff

/****************************************************************************
 * Private Data
 ****************************************************************************/

/**
 * @brief wdog timer that kicks the IWDG from the system tick.
 */
static struct wdog_s _iwdg_kick_wdog;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: iwdg_kick_timer
 *
 * Description:
 *  wdog callback, run from the system tick interrupt: kick the IWDG and
 *  rearm. When the system tick stops, so do the kicks.
 *
 ****************************************************************************/
static void iwdg_kick_timer(wdparm_t arg)
{
    UNUSED(arg);
    meadow_iwdg_kick();
    wd_start(&_iwdg_kick_wdog, MSEC2TICK(IWDG_KICK_INTERVAL_MS), iwdg_kick_timer, 0);
}

#endif // CONFIG_MEADOW_IWDG_BACKSTOP

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_iwdg_start
 ****************************************************************************/
void meadow_iwdg_start(void)
{
#ifdef CONFIG_MEADOW_IWDG_BACKSTOP
    // Stop the IWDG while a debugger has the core halted, so that breakpoints
    // do not reset the board.
    modifyreg32(STM32_DBGMCU_APB1_FZ, 0, DBGMCU_APB1_IWDGSTOP);

    // Start the IWDG (this also starts the LSI), then set the timeout: the
    // sequence in RM0410 31.3.2. The reset default (prescaler /4, about
    // 0.5 s) applies until the new values are copied into the LSI clock
    // domain, which takes a few LSI cycles, so this must run straight through.
    putreg32(MEADOW_IWDG_KEY_START, MEADOW_IWDG_KR);
    putreg32(MEADOW_IWDG_KEY_ACCESS, MEADOW_IWDG_KR);
    putreg32(IWDG_PRESCALER_DIV256, MEADOW_IWDG_PR);
    putreg32(IWDG_RELOAD_30S, MEADOW_IWDG_RLR);
    for (uint32_t polls = 0; polls < IWDG_SR_POLL_LIMIT; polls++)
    {
        if (getreg32(MEADOW_IWDG_SR) == 0)
        {
            break;
        }
    }
    meadow_iwdg_kick();

    wd_start(&_iwdg_kick_wdog, MSEC2TICK(IWDG_KICK_INTERVAL_MS), iwdg_kick_timer, 0);
#endif
}
