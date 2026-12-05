/****************************************************************************
 * Meadow.OS/pwrmgmt/pwrmgmt_enter_stop_mode.c
 *
 *   Copyright (C) 2022-2024 Wilderness Labs. All rights reserved.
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

// This module controls the power management features (sleep modes) of the
// Meadow F7. It also calls a function that control the ESP32 sleep modes.

// Note: Nuttx has it's own power management implementation but after studying
// it, I decided to not use it because it made some assumptions about behavior
// that I thought were not in line with how Meadow was to operate. That said
// I did use the Nuttx implementation for "inspiration". Peter Moody 25Mar22

// The STM32F777 has 3 low power modes. This is their order, smallest power
// savings to largest. Meadow is currently using 'Stop' hence the name of
// this file.
// 1. Sleep
// 2. Stop
// 3. Standby

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <nuttx/power/pm.h>

#include "arm_internal.h"
#include "stm32_pm.h"

#include <syslog.h>
#include "stm32_rcc.h"
#include <meadow/hcom_shared_common.h>
#include <meadow/hcom_bbreg_defn.h>

#include "pwrmgmt_local.h"

// These 3 are needed for otg register access. This allows the USB transceiver
// to be turned off during low-power modes.
#include "hardware/stm32f76xx77xx_memorymap.h"

// Need one line from here so that chip/stm32_otg.h will build
#define STM32_OTG_BASE STM32_USBOTGFS_BASE
#include "hardware/stm32_otg.h"

#include "hardware/stm32f76xx77xx_pwr.h"
#include "hardware/stm32_exti.h"
#include "stm32_fmc.h" // Needed for SDRAM access

#include "nvic.h"

#include <arch/board/board.h>
#include "stm32_gpio.h"

#include "hcom_nx/hcom_nx_common.h"
#include "misc/meadow_stm32f7_clockenable.h"

#include "stm32_alarm.h"

#include <meadow/meadow_iwdg.h>
#include <meadow/meadow_syscall_support.h>

#ifdef CONFIG_POWER_MANAGEMENT_TESTS
    #pragma message "(--) pwrmgmt_enter_stop_mode.c"
#endif

// This controls the entire modules code built
#ifdef CONFIG_MEADOW_PWR_MGMT_SUPPORT

    // Diagnostic only
    // #define USE_MEADOW_DEBUG_HELPERS
    #include <meadow/meadow_debug_helpers.h>

    /************************************************************************************
     * Pre-processor Definitions
     ************************************************************************************/

    // These are the other interrupt sources besides Alarm A
    #define PWRMGMT_ALL_UNUSED_RTC_INTERRUPT_SRCS (RTC_ISR_ALRBF | RTC_ISR_WUTF | RTC_ISR_TSF | RTC_ISR_TSOVF | RTC_ISR_TAMP1F | RTC_ISR_TAMP2F)

    #define MEADOW_PWRMGMT_SHOW_RTC_NUTTX_TIME (0)

    // Seconds between wakeups that kick the independent watchdog in Stop mode.
    // The IWDG keeps counting in Stop mode (option bit IWDG_STOP = 1) and times
    // out after about 30 s at the nominal LSI frequency, or about 22 s at the
    // fastest LSI the F7 allows. The RTC runs from the calibrated LSI in Stop
    // mode, so 10 s leaves a wide margin.
    #define PWRMGMT_IWDG_KICK_PERIOD_S (10)

    // Upper bound on the polls of RTC_ISR.WUTWF, which the RTC sets within a
    // few RTC clock cycles of the wakeup timer being disabled.
    #define PWRMGMT_WUTWF_POLL_LIMIT (0xfffff)
    #define PWRMGMT_ADD_LEDS_FOR_DIAGNOSTIC_INFO (0)

    #if (PWRMGMT_ADD_LEDS_FOR_DIAGNOSTIC_INFO > 0)
        // DIAGNOSTIC GPIO D03 for F7FeatherV2
        #define TEST_PIN_V2_D03_STOP_TEST (GPIO_OUTPUT | GPIO_PUSHPULL | GPIO_SPEED_100MHz | GPIO_PORTB | GPIO_PIN8)
    #endif

/************************************************************************************
 * Private Data
 ************************************************************************************/

enum MeadowWakeupReason_e {
    wake_reason_unknown = 0,             // Wakeup reason not known
    wake_reason_wakeup_time_reached = 1, // Wakeup time reached
    wake_reason_gpio_caused_wakeup = 2,  // GPIO interrupt caused wakeup
};

    #if (PWRMGMT_ADD_LEDS_FOR_DIAGNOSTIC_INFO > 0)
static bool _firstTime = true;
    #endif

static volatile bool _isMeadowInStopMode = false;
static volatile enum MeadowWakeupReason_e _wakeupReason = wake_reason_unknown;

/************************************************************************************
 * Public Data
 ************************************************************************************/

/************************************************************************************
 * Private Functions
 ************************************************************************************/

//=============================================================
// ISR called when the RTC generates an alarm, or the wakeup timer expires,
// indicating time to exit low-power mode.
static int meadow_rtc_wakeup_isr_handler(int irq, FAR void *context, FAR void *arg)
{
    uint32_t regval;
    uint32_t rtcIsr;

    #if (PWRMGMT_ADD_LEDS_FOR_DIAGNOSTIC_INFO > 0)
    stm32_gpiowrite(TEST_PIN_V2_D03_STOP_TEST, false);
    #endif

    // Clear the EXTI Pending Register bit for the RTC Alarm
    regval = getreg32(STM32_EXTI_PR);
    regval |= (EXTI_RTC_ALARM); // Writing '1' clears
    putreg32(regval, STM32_EXTI_PR);

    // Clear the Alarm A flag and remember its state
    // Per ES0334 - Rev 9 - 2.12.2 implemented the following pattern to check
    // the significant interrupt twice.
    bool AlarmA = false;
    #if (PWRMGMT_LOW_PWR_0_USE_RTC_ALARM_A == 0)
    rtcIsr = getreg32(STM32_RTC_ISR);
    if ((rtcIsr & RTC_ISR_ALRAF) != 0)
    {
        AlarmA = true;
        rtcIsr &= ~(RTC_ISR_ALRAF);
        putreg32(rtcIsr, STM32_RTC_ISR);
    }
    #endif // #if (PWRMGMT_LOW_PWR_0_USE_RTC_ALARM_A == 0) Alarm B not supported

    // Clear any other interrupt source that shares the EXTI line
    rtcIsr = getreg32(STM32_RTC_ISR);
    if ((rtcIsr & PWRMGMT_ALL_UNUSED_RTC_INTERRUPT_SRCS) != 0)
    {
        rtcIsr &= ~(PWRMGMT_ALL_UNUSED_RTC_INTERRUPT_SRCS);
        putreg32(rtcIsr, STM32_RTC_ISR);
    }

    #if (PWRMGMT_LOW_PWR_0_USE_RTC_ALARM_A == 0)
    // Check the Alarm A flag again (per Errata ES0334 - Rev 9 - 2.12.2)
    if (!AlarmA)
    {
        rtcIsr = getreg32(STM32_RTC_ISR);
        if ((rtcIsr & RTC_ISR_ALRAF) != 0)
        {
            AlarmA = true;
            rtcIsr &= ~(RTC_ISR_ALRAF);
            putreg32(rtcIsr, STM32_RTC_ISR);
        }
    }
    #elif (PWRMGMT_LOW_PWR_0_USE_RTC_ALARM_A == 1)
        #error "Only Alarm A supported in module"
    #endif

    // If Alarm A didn't cause the interrupt exit
    if (!AlarmA)
    {
        return OK;
    }

    _wakeupReason = wake_reason_wakeup_time_reached;

    // Reconfigure the internal clocks. Restarts the clocks as defined in
    // board.h. Starting these clocks, will allow the remaining wakeup code
    // to be executed.
    meadow_clockenable();

    // Don't leave ISR until the clocks have been fully enabled
    asm volatile("dsb");

    return OK;
}

    #ifdef CONFIG_MEADOW_IWDG_BACKSTOP
//=============================================================
// ISR for the RTC wakeup timer, which wakes the F7 from Stop mode every
// PWRMGMT_IWDG_KICK_PERIOD_S seconds so that the independent watchdog can be
// kicked. It only clears the interrupt: the clocks are not restarted, because
// pwrmgmt_enter_stop_mode() kicks the watchdog and goes straight back into
// Stop mode (it leaves only when _wakeupReason is set).
static int meadow_rtc_iwdg_kick_isr_handler(int irq, FAR void *context, FAR void *arg)
{
    uint32_t regval;

    // Clear the EXTI pending bit of the RTC wakeup line (22). Writing 1 clears.
    putreg32(EXTI_RTC_WAKEUP, STM32_EXTI_PR);

    // Clear the wakeup timer flag. The other RTC_ISR flags are cleared by
    // writing 0, so writing back the value read leaves them unchanged.
    regval = getreg32(STM32_RTC_ISR);
    regval &= ~RTC_ISR_WUTF;
    putreg32(regval, STM32_RTC_ISR);

    return OK;
}

//=============================================================
// Start the RTC wakeup timer, clocked by ck_spre (1 Hz), so that it wakes the
// F7 from Stop mode every PWRMGMT_IWDG_KICK_PERIOD_S seconds.
static void pwrmgmt_start_iwdg_kick_timer(void)
{
    uint32_t regval;
    uint32_t polls;

    pwrmgmt_rtc_wprunlock();

    regval = getreg32(STM32_RTC_CR);
    regval &= ~(RTC_CR_WUTE | RTC_CR_WUTIE);
    putreg32(regval, STM32_RTC_CR);
    for (polls = 0; polls < PWRMGMT_WUTWF_POLL_LIMIT; polls++)
    {
        if ((getreg32(STM32_RTC_ISR) & RTC_ISR_WUTWF) != 0)
        {
            break;
        }
    }

    // With ck_spre the timer counts WUTR + 1 seconds.
    putreg32(PWRMGMT_IWDG_KICK_PERIOD_S - 1, STM32_RTC_WUTR);

    regval = getreg32(STM32_RTC_ISR);
    regval &= ~RTC_ISR_WUTF;
    putreg32(regval, STM32_RTC_ISR);

    regval = getreg32(STM32_RTC_CR);
    regval &= ~RTC_CR_WUCKSEL_MASK;
    regval |= (RTC_CR_WUCKSEL_CKSPRE | RTC_CR_WUTIE | RTC_CR_WUTE);
    putreg32(regval, STM32_RTC_CR);

    pwrmgmt_rtc_wprlock();

    // Route the wakeup timer to EXTI line 22 as a rising edge interrupt.
    putreg32(EXTI_RTC_WAKEUP, STM32_EXTI_PR);
    modifyreg32(STM32_EXTI_RTSR, 0, EXTI_RTC_WAKEUP);
    modifyreg32(STM32_EXTI_FTSR, EXTI_RTC_WAKEUP, 0);
    modifyreg32(STM32_EXTI_EMR, EXTI_RTC_WAKEUP, 0);
    modifyreg32(STM32_EXTI_IMR, 0, EXTI_RTC_WAKEUP);

    irq_attach(STM32_IRQ_RTC_WKUP, meadow_rtc_iwdg_kick_isr_handler, NULL);
    up_enable_irq(STM32_IRQ_RTC_WKUP);
}

//=============================================================
// Stop the RTC wakeup timer started by pwrmgmt_start_iwdg_kick_timer().
static void pwrmgmt_stop_iwdg_kick_timer(void)
{
    uint32_t regval;

    up_disable_irq(STM32_IRQ_RTC_WKUP);
    irq_detach(STM32_IRQ_RTC_WKUP);
    modifyreg32(STM32_EXTI_IMR, EXTI_RTC_WAKEUP, 0);

    pwrmgmt_rtc_wprunlock();
    regval = getreg32(STM32_RTC_CR);
    regval &= ~(RTC_CR_WUTE | RTC_CR_WUTIE);
    putreg32(regval, STM32_RTC_CR);
    regval = getreg32(STM32_RTC_ISR);
    regval &= ~RTC_ISR_WUTF;
    putreg32(regval, STM32_RTC_ISR);
    pwrmgmt_rtc_wprlock();

    putreg32(EXTI_RTC_WAKEUP, STM32_EXTI_PR);
}
    #endif // CONFIG_MEADOW_IWDG_BACKSTOP

//=============================================================
// This public function is called from Meadow GPIO interrupt handling code.
// This allows a GPIO interrupts to be configured for stop mode wakeup.
int pwrmgmt_isr_gpio_wakeup_code(void)
{
    // This check is for the case when a GPIO interrupt is received while
    // Meadow is not in stop mode and for when multiple interrupts may be
    // generated via switch bounce.
    if (!_isMeadowInStopMode)
    {
        // Meadow is not currently in stop mode. Either being put into stop mode
        // or being waken or no stop mode request was ever initiated.
        return OK;
    }

    _wakeupReason = wake_reason_gpio_caused_wakeup;

    // Reconfigure the internal clocks. Restarts the clocks as defined in
    // board.h. Starting these clocks, will allow the remaining wakeup code
    // to be executed.
    meadow_clockenable();

    // Don't leave ISR until the clocks have been fully enabled
    asm volatile("dsb");

    return OK;
}

//=============================================================
// This public function will put the F7 into stop mode
int pwrmgmt_enter_stop_mode(void)
{
    uint32_t regval;
    volatile uint32_t sdramTimeout;

    #if (PWRMGMT_ADD_LEDS_FOR_DIAGNOSTIC_INFO > 0)
    // One time GPIO initialization
    if (_firstTime)
    {
        _firstTime = false;

        stm32_configgpio(TEST_PIN_V2_D03_STOP_TEST);
        stm32_gpiowrite(TEST_PIN_V2_D03_STOP_TEST, false);
    }
    #endif

    // Reset the wakeup reason
    _wakeupReason = wake_reason_unknown;

    // ETHERNET POWERED DOWN
    // See Ref Man section 42.5.8, step-by-step at page bottom.
    // Might be clues in stmcube ETH_PhyEnterPowerDownMode. The main savings
    // would be the PHY chip, if Ethernet implemented.
    // #if defined(CONFIG_MEADOW_ETHNET_INCLUDE_IN_BUILD) && defined(CONFIG_NETDEV_LATEINIT)
    //   if(meadow_hw_version_ethernet_supported())
    //   {
    //     // Ethernet Supported
    //   }
    // #endif

    // SD-CARD POWER DOWN
    // See Ref Man section 39.8.1 SDMMC power control register and 39.8.2 SDMMC
    // clock control register bit 9. These may save only a bit of power, but we
    // don't want any on going SD Card activity to corrupt the SD Card's data.

    // ESP32 POWER DOWN
    // Done before this point, in thread context: pwrmgmt_enter_stm32f7_stop_mode()
    // holds the ESP32 in reset (Issue #680).

    // Disable System tick early so the scheduler won't do any context switching
    up_disable_irq(STM32_IRQ_SYSTICK);

    // Turn-off USB OTG's power to its transceiver. This will cause the USB
    // serial port on the host PC (CLI) to cease to exist. This is the desired
    // behavior because without this action the USB serial gets corrupted when
    // entering low-power modes. When the low-power mode ends, the data sent to
    // the host PC over USB serial no longer arrives at the CLI. There may be a
    // more elegant solution. I tried dropping re-establishing the HCOM serial
    // connections to the CLI but that didn't solve the problem.
    regval = getreg32(STM32_OTG_GCCFG);
    regval &= ~(OTG_GCCFG_PWRDWN);
    putreg32(regval, STM32_OTG_GCCFG);

    // Unlock the locked RTC registers
    pwrmgmt_rtc_wprunlock();

    regval = getreg32(STM32_PWR_CR1);

    // Clear the bits used to control the various power regulators
    regval &= ~(PWR_CR1_LPDS);        // Bit 0:0=Main regulator vs Low-power
    regval &= ~(PWR_CR1_PDDS);        // Bit 1:0=Enter Stop, 1=Enter Standby
    regval &= ~(PWR_CR1_FPDS);        // Bit 9:1=Flash power off in Stop mode
    regval &= ~(PWR_CR1_LPUDS);       // Bit 10:1=Low-power regulator in under-drive
    regval &= ~(PWR_CR1_MRUDS);       // Bit 11:Main regulator in under-drive
    regval &= ~(PWR_CR1_UDEN_ENABLE); // Bits 18-19:11=Under-drive, 00=disable

    // Setting the following seems to be the highest power savings for the stop
    // mode. Without these the Meadow current drops to about 58 ma. With the
    // following settings added Meadow drops to about 52 ma.
    // See Table 19 in Ref Man for information
    regval |= PWR_CR1_LPDS;        // Low-power regulator on in Stop
    regval |= PWR_CR1_LPUDS;       // Low-power regulator in under-drive
    regval |= PWR_CR1_UDEN_ENABLE; // Set both bits for under-drive
    putreg32(regval, STM32_PWR_CR1);

    // Set SLEEPDEEP bit of Cortex System Control Register. This is the same
    // setting for Stop or Standby. PWR_CR1_PDDS controls Stop or Standby. This
    // setting determines if Sleep or Stop/Standby when WFI or WFE is executed.
    // See PM0253 Programming manual for more details
    regval = getreg32(NVIC_SYSCON);
    regval |= NVIC_SYSCON_SLEEPDEEP;
    putreg32(regval, NVIC_SYSCON);

    // Relock the RTC registers
    pwrmgmt_rtc_wprlock();

    // Setup the ISR for the RTC alarm when date/time match. When the date and
    // time match an interrupt is generated.
    irq_attach(STM32_IRQ_RTCALRM, meadow_rtc_wakeup_isr_handler, NULL);
    up_enable_irq(STM32_IRQ_RTCALRM);

    #ifdef CONFIG_MEADOW_IWDG_BACKSTOP
    // The independent watchdog keeps counting in Stop mode and nothing else
    // kicks it there: wake periodically to kick it.
    pwrmgmt_start_iwdg_kick_timer();
    #endif

    #if MEADOW_PWRMGMT_SHOW_RTC_NUTTX_TIME > 0
    struct timespec abstime;
    struct tm tmNowOs;
    struct tm tmNowRtc;

    up_rtc_getdatetime(&tmNowRtc);           // RTC Hardware time
    clock_gettime(CLOCK_REALTIME, &abstime); // Nuttx internal time
    gmtime_r(&abstime.tv_sec, &tmNowOs);

    syslog(
        LOG_MDIAG, "Before Stop:RTC-%4d-%02d-%02dT%02d:%02d:%02d, Nuttx-%4d-%02d-%02dT%02d:%02d:%02d\n", tmNowRtc.tm_year + 1900, tmNowRtc.tm_mon + 1, tmNowRtc.tm_mday, tmNowRtc.tm_hour, tmNowRtc.tm_min, tmNowRtc.tm_sec, tmNowOs.tm_year + 1900, tmNowOs.tm_mon + 1, tmNowOs.tm_mday, tmNowOs.tm_hour,
        tmNowOs.tm_min, tmNowOs.tm_sec);
    #endif

    // Put SDRAM into self-refresh mode so data isn't lost (saves current).
    // This must follow all other activities because once in the self-refresh
    // mode, *ANY* SDRAM access will return the SDRAM to normal mode.
    // Wait for SDRAM to not be busy (or a timeout occurs). 0xffff matches
    // Nuttx's own stm32_fmc_sdram_wait() timeout for this same busy flag
    // (arch/arm/src/stm32f7/stm32_fmc.c).
    for (sdramTimeout = 0; sdramTimeout < 0xffff; sdramTimeout++)
    {
        if ((getreg32(STM32_FMC_SDSR) & FMC_SDSR_BUSY) == 0)
        {
            break;
        }
    }
    if (sdramTimeout >= 0xffff)
    {
        syslog(LOG_ERR, "%s@%d-SDRAM controller busy-wait timed out\n", __FILE__, __LINE__);
    }

    putreg32(FMC_SDRAM_MODE_CMD_SELF_REFRESH | FMC_SDRAM_CMD_BANK_1, STM32_FMC_SDCMR);

    // Wait again till busy flag is cleared and SDRAM is fully in self-refresh
    for (sdramTimeout = 0; sdramTimeout < 0xffff; sdramTimeout++)
    {
        if ((getreg32(STM32_FMC_SDSR) & FMC_SDSR_BUSY) == 0)
        {
            break;
        }
    }
    if (sdramTimeout >= 0xffff)
    {
        syslog(LOG_ERR, "%s@%d-SDRAM controller busy-wait timed out\n", __FILE__, __LINE__);
    }

    // DIAGNOSTIC-LED on when sleeping. The ISR will turn this off ASAP
    #if (PWRMGMT_ADD_LEDS_FOR_DIAGNOSTIC_INFO > 0)
    stm32_gpiowrite(TEST_PIN_V2_D03_STOP_TEST, true);
    #endif

    _isMeadowInStopMode = true;

    #ifdef CONFIG_MEADOW_IWDG_BACKSTOP
    // Go back into Stop mode until the RTC alarm or a Meadow GPIO wakes the F7
    // for real (they set _wakeupReason). Every other wakeup kicks the watchdog
    // and goes back into Stop mode: the RTC wakeup timer that exists for that,
    // and also wakeups with no Meadow source, which were seen about once in 20
    // short sleeps (no RTC, EXTI or wakeup timer flag set) and used to end the
    // sleep early.
    do
    {
        meadow_iwdg_kick();

        // Clear the under-drive ready flags (written as 1s) before entering
        // Stop mode in under-drive again.
        modifyreg32(STM32_PWR_CSR1, 0, PWR_CSR1_UDSRDY_MASK);
    #endif

        // Force memory sync before wfe, thus ensuring that all instructions done
        // before entering the STOP mode Data Synchronous Barrier (DSB) just after
        // the write operation. This will force the CPU to respect the sequence of
        // instructions (no optimization).
        asm volatile("dsb" ::: "memory"); // All memory access needs to be completed
        asm volatile("isb" ::: "memory"); // Throw away prefetched instructions, execute in order

        // Put into stop-mode
        asm volatile("sev" ::: "memory"); // Set an event
        asm volatile("wfe" ::: "memory"); // Clear just set Event, we know our state now
        asm volatile("wfe" ::: "memory"); // This is the wait that forces low-power to begin

    #ifdef CONFIG_MEADOW_IWDG_BACKSTOP
    }
    while (_wakeupReason == wake_reason_unknown);

    pwrmgmt_stop_iwdg_kick_timer();
    meadow_iwdg_kick();
    #endif

    //----------------------------------------------------------------------
    // The calling thread is stopped here while in Stop Mode
    //----------------------------------------------------------------------
    //
    // Meadow is running again. ISR has handled starting all the necessary
    // clocks, that must be in the ISR handler or things don't start
    // correctly.
    // Restore all the needed register values.
    _isMeadowInStopMode = false;

    // Clear power control bits in Power Controller register
    regval = getreg32(STM32_PWR_CR1);
    regval &= ~(PWR_CR1_LPDS | PWR_CR1_PDDS);
    regval &= ~(PWR_CR1_UDEN_ENABLE | PWR_CR1_MRUDS | PWR_CR1_LPUDS);
    putreg32(regval, STM32_PWR_CR1);

    // Clear SLEEPDEEP bit of Cortex System Control Register. Otherwise any
    // WFI or WFE will become a SLEEPDEEP event. And normally WFI/WFE
    // are used to Sleep the MCU core (not Stop/Standby).
    regval = getreg32(NVIC_SYSCON);
    regval &= ~NVIC_SYSCON_SLEEPDEEP;
    putreg32(regval, NVIC_SYSCON);

    // We won't need anymore waking up or interrupts
    // Disable RTC Alarm
    pwrmgmt_disable_rtc_alarm_wakeup();

    up_disable_irq(STM32_IRQ_RTCALRM);
    irq_detach(STM32_IRQ_RTCALRM);

    // Synch Nuttx clock with RTC hardware, which keeps time while in stop
    // mode. The RTC clock may drift because the Meadow doesn't have a crystal
    // or resonator for the LSE clock. Therefore, we're using the LSI clock
    // which can drift over time.
    clock_synchronize(NULL);

    // Turn on USB OTG's power to its transceiver to re-enable communications
    regval = getreg32(STM32_OTG_GCCFG);
    regval |= (OTG_GCCFG_PWRDWN);
    putreg32(regval, STM32_OTG_GCCFG);

    // Put ESP32 into its normal running mode
    // Done after this returns, in thread context: pwrmgmt_enter_stm32f7_stop_mode()
    // releases the ESP32 from reset (Issue #680).

    // Restore Ethernet to operation

    // Restore SD Card to operation

    // Restart Nuttx Systick so the scheduler can switch to other threads
    up_enable_irq(STM32_IRQ_SYSTICK);

    #if MEADOW_PWRMGMT_SHOW_RTC_NUTTX_TIME > 0
    struct timespec abstime2;
    struct tm tmNowOs2;
    struct tm tmNowRtc2;

    up_rtc_getdatetime(&tmNowRtc2);           // RTC Hardware time
    clock_gettime(CLOCK_REALTIME, &abstime2); // Nuttx internal time
    gmtime_r(&abstime2.tv_sec, &tmNowOs2);

    syslog(
        LOG_MDIAG, "Awake! - RTC-%4d-%02d-%02dT%02d:%02d:%02d, Nuttx-%4d-%02d-%02dT%02d:%02d:%02d\n", tmNowRtc2.tm_year + 1900, tmNowRtc2.tm_mon + 1, tmNowRtc2.tm_mday, tmNowRtc2.tm_hour, tmNowRtc2.tm_min, tmNowRtc2.tm_sec, tmNowOs2.tm_year + 1900, tmNowOs2.tm_mon + 1, tmNowOs2.tm_mday,
        tmNowOs2.tm_hour, tmNowOs2.tm_min, tmNowOs2.tm_sec);
    #endif

    return OK;
}

//=============================================================
// This public function returns the wakeup reason to managed code or any
// other caller. It returns a simple integer.
// 0 = Wakeup reason not known
// 1 = Wakeup time reached
// 2 = GPIO interrupt caused wakeup
int pwrmgmt_most_recent_wakeup_reason(void)
{
    return (int) _wakeupReason;
}

#endif // #if defined (CONFIG_MEADOW_PWR_MGMT_SUPPORT)
