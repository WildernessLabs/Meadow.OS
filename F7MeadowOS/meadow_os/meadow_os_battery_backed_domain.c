/****************************************************************************
 * meadow_os_battery_backed_domain.c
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

#include <stdint.h>
#include <string.h>

#include <nuttx/irq.h>
#include <nuttx/kmalloc.h>

#include <arch/board/board.h>
#include "arm_internal.h"

//
//  Following two includes are needed for the battery backed register definitions.
//
#include "hardware/stm32_memorymap.h"
#include "hardware/stm32_rtcc.h"

#include <meadow/hcom_shared_common.h>
#include <meadow/meadow_os_battery_backed_domain.h>
#include "../hcom_nx/hcom_nx_common.h"
#include <meadow/hcom_bbreg_defn.h>

/****************************************************************************
 * Uncomment the #define below to turn on debug help macros.
 ****************************************************************************/
// #define USE_MEADOW_DEBUG_HELPERS
#include <meadow/meadow_debug_helpers.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/**
 *  @brief Address of the battery backed domain SRAM.
 */
#define BATTERY_BACKED_DOMAIN_SRAM_ADDRESS 0x40024000

/**
 * @brief Maximum register number (register numbers start at 0).
 */
#define MEADOW_OS_BBD_REGISTER_NUMBER_MAX (STM32_RTC_BKCOUNT - 1)

/**
 * @brief Base address of the battery backed domain registers.
 */
#define MEADOW_OS_BBR_BASE_ADDRESS STM32_RTC_BK0R

/**
 * @brief Maximum address of the battery backed domain registers.
 */
#define MEADOW_OS_BBR_MAXIMUM_ADDRESS (MEADOW_OS_BBR_BASE_ADDRESS + (MEADOW_OS_BBD_REGISTER_NUMBER_MAX * 4))

/****************************************************************************
 * Local type definitions.
 ****************************************************************************/

/****************************************************************************
 * Private Data
 ****************************************************************************/

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_os_bbd_is_bbr_address_valid
 *
 * Description:
 *  Check if the register address is valid.
 *
 * Input Parameters:
 *  address - Address of the register to check.
 *
 * Returned Value:
 *  true if the register address is valid, false otherwise.
 *
 * Assumptions/Limitations:
 *  None
 *
 ****************************************************************************/
static bool __attribute__((unused)) meadow_os_bbd_is_bbr_address_valid(uint32_t address)
{
    bool result = true;

    if ((address < MEADOW_OS_BBR_BASE_ADDRESS) || (address > MEADOW_OS_BBR_MAXIMUM_ADDRESS))
    {
        result = false;
    }
    else
    {
        if ((address % 4) != 0)
        {
            result = false;
        }
    }

    return (result);
}

/****************************************************************************
 * Name: meadow_os_bbd_is_bbr_number_valid
 *
 * Description:
 *  Check if the register number is valid.
 *
 * Input Parameters:
 *  register_number - Register number to be checked.
 *
 * Returned Value:
 *  true if the register number is valid, false otherwise.
 *
 * Assumptions/Limitations:
 *  None
 *
 ****************************************************************************/
static bool inline meadow_os_bbd_is_bbr_number_valid(uint32_t number)
{
    return (number <= MEADOW_OS_BBD_REGISTER_NUMBER_MAX);
}

/****************************************************************************
 * Name: meadow_os_bbd_bbr_number_to_address
 *
 * Description:
 *  Convert a battery backed register number into an address.
 *
 * Input Parameters:
 *  number - Register number to be converted.
 *
 * Returned Value:
 *  Address of the battery backed register.
 *
 * Assumptions/Limitations:
 *  Register number has been validated before this method is called.
 *
 ****************************************************************************/
static uint32_t inline *meadow_os_bbd_bbr_number_to_address(uint32_t number)
{
    return ((uint32_t *) (MEADOW_OS_BBR_BASE_ADDRESS + (number * 4))); // NOLINT(performance-no-int-to-ptr): battery backed register address
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_os_bbd_strdup_to_sram
 *
 * Description:
 *  Copy the message into battery backed RAM.
 *
 *  The message will be truncated to the 4095 bytes (allowing 1 byte for the
 *  terminating NULL).
 *
 *  The battery backed domain SRAM is cleared before the message is copied.
 *
 * Input Parameters:
 *  message - String to be saved.
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  This function is a syscall, so the clear and the copy are made in one
 *  critical section to stop a concurrent reader seeing a partial string.
 *
 ****************************************************************************/
void meadow_os_bbd_strdup_to_sram(const char *message)
{
    irqstate_t flags = enter_critical_section();

    meadow_os_bbd_clear_sram();
    if (message != NULL)
    {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
        strncpy((char *) BATTERY_BACKED_DOMAIN_SRAM_ADDRESS, message, MEADOW_OS_BBD_SRAM_SIZE - 1);
#pragma GCC diagnostic pop
    }

    leave_critical_section(flags);
}

/****************************************************************************
 * Name: meadow_os_bbd_strdup_from_sram
 *
 * Description:
 *  Copy the string held in battery backed RAM into the specified location.
 *
 * Input Parameters:
 *  destination - Location for the copy of the SRAM string.
 *  length - Length of the destination buffer.  Ideally this should be 4096
 *           bytes.
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  The copy is made in a critical section so that it cannot interleave with
 *  a concurrent meadow_os_bbd_strdup_to_sram() or meadow_os_bbd_clear_sram().
 *
 ****************************************************************************/
void meadow_os_bbd_strdup_from_sram(char *destination, int length)
{
    irqstate_t flags = enter_critical_section();

    strncpy(destination, (char *) BATTERY_BACKED_DOMAIN_SRAM_ADDRESS, length);

    leave_critical_section(flags);
}

/****************************************************************************
 * Name: meadow_os_bbd_clear_sram
 *
 * Description:
 *  Clear the battery backed domain SRAM.
 *
 * Input Parameters:
 *  None
 *
 * Returned Value:
 *  None
 *
 * Assumptions/Limitations:
 *  Critical sections nest, so this can be called from inside
 *  meadow_os_bbd_strdup_to_sram().
 *
 ****************************************************************************/
void meadow_os_bbd_clear_sram(void)
{
    irqstate_t flags = enter_critical_section();

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
    memset((void *) BATTERY_BACKED_DOMAIN_SRAM_ADDRESS, 0, MEADOW_OS_BBD_SRAM_SIZE);
#pragma GCC diagnostic pop

    leave_critical_section(flags);
}

/****************************************************************************
 * Name: meadow_os_bbd_register_get_value
 *
 * Description:
 *  Get a value from a battery backed register.
 *
 * Input Parameters:
 *  register_number - Register number to read.
 *  value - Location to store the value.
 *
 * Returned Value:
 *  OK if the register number is valid, ERROR otherwise.
 *
 * Assumptions/Limitations:
 *  None
 *
 ****************************************************************************/
int meadow_os_bbd_register_get_value(uint32_t register_number, uint32_t *value)
{
    int result = OK;

    if (!meadow_os_bbd_is_bbr_number_valid(register_number))
    {
        result = ERROR;
    }
    else
    {
        *value = getreg32(meadow_os_bbd_bbr_number_to_address(register_number));
    }

    return (result);
}

/****************************************************************************
 * Name: meadow_os_bbd_register_set_value
 *
 * Description:
 *  Set the value in the specified battery backed register.
 *
 * Input Parameters:
 *  register_number - Register number to write.
 *  value - Value to write.
 *
 * Returned Value:
 *  OK if the register number is valid, ERROR otherwise.
 *
 * Assumptions/Limitations:
 *  None
 *
 ****************************************************************************/
int meadow_os_bbd_register_set_value(uint32_t register_number, uint32_t value)
{
    int result = OK;

    if (!meadow_os_bbd_is_bbr_number_valid(register_number))
    {
        result = ERROR;
    }
    else
    {
        putreg32(value, meadow_os_bbd_bbr_number_to_address(register_number));
    }

    return (result);
}

/****************************************************************************
 * Name: meadow_os_bbd_register_set_bits
 *
 * Description:
 *  Set bit in the specified battery backed register.
 *
 * Input Parameters:
 *  register_number - Register number to write.
 *  value - Bits to be set.
 *
 * Returned Value:
 *  OK if the register number is valid, ERROR otherwise.
 *
 * Assumptions/Limitations:
 *  The read-modify-write is made in a critical section so that concurrent
 *  callers (this is a syscall) cannot lose each other's updates.
 *
 ****************************************************************************/
int meadow_os_bbd_register_set_bits(uint32_t register_number, uint32_t value)
{
    int result = OK;

    if (!meadow_os_bbd_is_bbr_number_valid(register_number))
    {
        result = ERROR;
    }
    else
    {
        uint32_t *address = meadow_os_bbd_bbr_number_to_address(register_number);
        irqstate_t flags = enter_critical_section();
        uint32_t current_value = getreg32(address);
        current_value |= value;
        putreg32(current_value, address);
        leave_critical_section(flags);
    }

    return (result);
}

/****************************************************************************
 * Name: meadow_os_bbd_register_clear_bits
 *
 * Description:
 *  Clear the specified bit in the battery backed register.
 *
 * Input Parameters:
 *  register_number - Register number to write.
 *  value - Bits to be cleared.
 *
 * Returned Value:
 *  OK if the register number is valid, ERROR otherwise.
 *
 * Assumptions/Limitations:
 *  The read-modify-write is made in a critical section so that concurrent
 *  callers (this is a syscall) cannot lose each other's updates.
 *
 ****************************************************************************/
int meadow_os_bbd_register_clear_bits(uint32_t register_number, uint32_t value)
{
    int result = OK;

    if (!meadow_os_bbd_is_bbr_number_valid(register_number))
    {
        result = ERROR;
    }
    else
    {
        uint32_t *address = meadow_os_bbd_bbr_number_to_address(register_number);
        irqstate_t flags = enter_critical_section();
        uint32_t current_value = getreg32(address);
        current_value &= ~value;
        putreg32(current_value, address);
        leave_critical_section(flags);
    }

    return (result);
}
