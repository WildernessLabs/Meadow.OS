/****************************************************************************
 * meadow_iwdg.h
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
 * Independent watchdog (IWDG) hardware backstop (Documentation/Plans/
 * CoreDump.md, work item 6, and issue #709).
 *
 * meadow_iwdg_start() starts the IWDG at boot with a timeout of about 30 s,
 * and a wdog timer, which runs from the system tick, kicks it every 10 s. If
 * a fault handler hangs or an interrupt storm stops the system tick, nothing
 * kicks it and it resets the board.
 *
 * Nothing but a reset stops it. Any reset, including its own, leaves it
 * stopped until the next boot starts it again: the boards use the software
 * watchdog option (IWDG_SW = 1).
 *
 * Two places kick it directly, because the wdog timer cannot run there: the
 * panic notifier (interrupts are off) and Stop mode (the system tick is
 * stopped, but the IWDG keeps counting: option bit IWDG_STOP = 1).
 *
 * NuttX 13.1 has no IWDG driver for the STM32F7 (the shared STM32 driver is
 * only built for the legacy families), so the registers are used directly.
 ****************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdint.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/**
 * @brief IWDG registers (RM0410 section 31.4); STM32_IWDG_BASE is 0x40003000.
 */
#define MEADOW_IWDG_KR (0x40003000 + 0x00)  // Key register
#define MEADOW_IWDG_PR (0x40003000 + 0x04)  // Prescaler register
#define MEADOW_IWDG_RLR (0x40003000 + 0x08) // Reload register
#define MEADOW_IWDG_SR (0x40003000 + 0x0C)  // Status register

/**
 * @brief Keys written to MEADOW_IWDG_KR.
 */
#define MEADOW_IWDG_KEY_RELOAD 0xAAAA // Reload the counter (kick)
#define MEADOW_IWDG_KEY_ACCESS 0x5555 // Allow writes to PR and RLR
#define MEADOW_IWDG_KEY_START 0xCCCC  // Start the watchdog

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_iwdg_start
 *
 * Description:
 *  Start the IWDG and the wdog timer that kicks it. Call once from board
 *  start-up. Does nothing if CONFIG_MEADOW_IWDG_BACKSTOP is not set.
 *
 ****************************************************************************/
void meadow_iwdg_start(void);

/****************************************************************************
 * Name: meadow_iwdg_kick
 *
 * Description:
 *  Reload the IWDG counter with a single register write. Safe in any context
 *  (interrupts off, a panic, a Stop mode wakeup), and harmless when the IWDG
 *  has not been started: only the start key starts it.
 *
 ****************************************************************************/
static inline void meadow_iwdg_kick(void)
{
#ifdef CONFIG_MEADOW_IWDG_BACKSTOP
    *((volatile uint32_t *) MEADOW_IWDG_KR) = MEADOW_IWDG_KEY_RELOAD;
#endif
}
