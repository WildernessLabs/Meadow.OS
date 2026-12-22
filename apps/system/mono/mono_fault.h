/****************************************************************************
 * apps/system/mono/mono_fault.h
 *
 *   Copyright (C) 2026 Wilderness Labs. All rights reserved.
 *
 *   Runtime fault recording (mono_fault.c, issue #978).
 *
 ****************************************************************************/

#ifndef __APPS_SYSTEM_MONO_MONO_FAULT_H
#define __APPS_SYSTEM_MONO_MONO_FAULT_H

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdint.h>

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_mono_fault_install
 *
 * Description:
 *   Install the Mono log handler and unhandled exception hook that record
 *   a runtime fault and reset the board.  Call after the MONO_LOG_*
 *   environment variables are set (the first Mono logging call reads them)
 *   and before monovm_initialize().
 *
 ****************************************************************************/

void meadow_mono_fault_install(void);

#ifdef CONFIG_MEADOW_OS_TESTS
/****************************************************************************
 * Name: meadow_mono_fault_test
 *
 * Description:
 *   Test hook, a P/Invoke in the "nuttx" library in builds with the OS
 *   tests (./build.sh --unittests=os).  Makes a runtime fault:
 *     0 - g_error()
 *     1 - g_assert()
 *     2 - an unhandled managed exception reaching the runtime
 *
 ****************************************************************************/

void meadow_mono_fault_test(int32_t kind);
#endif

#endif /* __APPS_SYSTEM_MONO_MONO_FAULT_H */
