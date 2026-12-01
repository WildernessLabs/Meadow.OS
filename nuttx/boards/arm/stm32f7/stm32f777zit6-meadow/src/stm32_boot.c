/****************************************************************************
 * boards/arm/stm32f7/stm32f777zit6-meadow/src/stm32_boot.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.  The
 * ASF licenses this file to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance with the
 * License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 ****************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <nuttx/debug.h>
#include <assert.h>

#include <nuttx/board.h>
#include <arch/board/board.h>
#include <nuttx/mtd/mtd.h>
#include <nuttx/spi/qspi.h>
#include <sys/boardctl.h>
#include "stm32_gpio.h"
#include "stm32_pwr.h"
#include "mpu.h"

#include <meadow/stm32f777zit6-meadow.h>
#include <meadow/meadow_hw_version.h>
#include "hcom_nx/hcom_nx_common.h"
#include <meadow/hcom_shared_common.h>
#include <meadow/meadow_os_crash.h>
#include <meadow/meadow_iwdg.h>

#ifdef CONFIG_STM32_QSPI
#  include "stm32_qspi.h"

#  ifdef CONFIG_FS_FAT
#    include <sys/mount.h>
#    include <nuttx/fs/fat.h>
#  endif
#endif    // #ifdef CONFIG_STM32_QSPI

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/****************************************************************************
 * Function declarations
 ****************************************************************************/

/****************************************************************************
 * Global definitions
 ****************************************************************************/

#if defined(CONFIG_STM32_QSPI)
struct qspi_dev_s *g_qspi;
#endif

/****************************************************************************
 * Private Functions
 ****************************************************************************/

// Called from above to initialize USB communications.  Only built when its
// caller is (CONFIG_CDCACM), which build.sh --emulator turns off.
#if defined(CONFIG_CDCACM)
static int board_init_usbdev(void)
{
#if defined(CONFIG_BOARDCTL_USBDEVCTRL)
  FAR void *handle;
  struct boardioc_usbdev_ctrl_s ctrl;
  int ret;

#if defined(CONFIG_USBDEV_COMPOSITE)
  /* Developer only dual CDC/ACM build, see enable_dualcdc() in
   * scripts/configuration_tweaks.sh and Issue 457.  With
   * CONFIG_CDCACM_COMPOSITE set, boardctl() compiles out its stand alone
   * CDC/ACM connect but still returns OK for it, so without this branch the
   * board would come up with no USB device at all.  The composite device is
   * initialized, then connected using configuration 0, which
   * board_composite_connect() builds.
   */

  ctrl.usbdev   = BOARDIOC_USBDEV_COMPOSITE;
  ctrl.action   = BOARDIOC_USBDEV_INITIALIZE;
  ctrl.instance = 0;
  ctrl.config   = 0;
  ctrl.handle   = NULL;

  ret = boardctl(BOARDIOC_USBDEV_CONTROL, (uintptr_t)&ctrl);
  if (ret < 0)
    {
      return ret;
    }

  ctrl.action   = BOARDIOC_USBDEV_CONNECT;
  ctrl.handle   = &handle;
#elif defined(CONFIG_CDCACM)
  ctrl.usbdev   = BOARDIOC_USBDEV_CDCACM;
  ctrl.action   = BOARDIOC_USBDEV_CONNECT;
  ctrl.instance = 0;
  ctrl.handle   = &handle;
#else
  ctrl.usbdev   = BOARDIOC_USBDEV_PL2303;
  ctrl.action   = BOARDIOC_USBDEV_CONNECT;
  ctrl.instance = 0;
  ctrl.handle   = &handle;
#endif

  ret = boardctl(BOARDIOC_USBDEV_CONTROL, (uintptr_t)&ctrl);
  if (ret < 0)
    {
      return ret;
    }
#endif

  return OK;
}
#endif

#if defined(CONFIG_MTD_W25QXXXJV)
static struct mtd_dev_s * board_init_mtd_w25qxxxjv(FAR struct qspi_dev_s *qspi)
{
  FAR struct mtd_dev_s *mtd;
  mtd = w25qxxxjv_initialize(qspi, true);
  if (!mtd)
  {
    syslog(LOG_ERR, "ERROR: W25QxxxJV Flash initialization failed\n");
    return 0;
  }

  return mtd;
}
#endif

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: stm32_boardinitialize
 *
 * Description:
 *   All STM32 architectures must provide the following entry point. This
 *   entry point is called early in the initialization -- after all memory
 *   has been configured and mapped but before any devices have been
 *   initialized.
 * 
 * Note: This function is called very early in the Nuttx startup
 *
 ****************************************************************************/

void stm32_boardinitialize(void)
{
// NOTE: Do NOT call syslog() here, even under CONFIG_DEBUG_FEATURES. This
// function runs before nx_start() has initialized g_readytorun, and the
// RAMLOG syslog backend (ramlog_addbuf() in vendored nuttx/drivers/syslog/
// ramlog.c) unconditionally calls sched_lock(), which dereferences a NULL
// this_task() this early -> silent HardFault (DEBUGASSERT is compiled out
// unless CONFIG_DEBUG_ASSERTIONS is also set). This is why enabling
// CONFIG_DEBUG_FEATURES alone used to hang the board right after showprogress
// prints 'A' and before it prints 'B'.

#if defined(CONFIG_STM32_SPI1) || defined(CONFIG_STM32_SPI2) || \
    defined(CONFIG_STM32_SPI3) || defined(CONFIG_STM32_SPI4) || \
    defined(CONFIG_STM32_SPI5)
  /* Configure SPI chip selects if 1) SPI is not disabled, and 2) the weak
   * function stm32_spidev_initialize() has been brought into the link.
   */

  if (stm32_spidev_initialize)
    {
      stm32_spidev_initialize();
    }
#endif

#ifdef CONFIG_SPORADIC_INSTRUMENTATION
  /* This configuration has been used for evaluating the NuttX sporadic
   * scheduler.
   * The following call initializes the sporadic scheduler monitor.
   */

  arch_sporadic_initialize();
#endif

// Rebase Note: Nuttx function name changed from stm32_enablefmc() to
// stm32_sdram_initialize(). The code is also slightly different.
#ifdef CONFIG_STM32_FMC
  stm32_sdram_initialize();
#endif

#ifdef CONFIG_STM32_OTGFS
  // This configures the USB gpio
  stm32_usbinitialize();
#endif
}

/****************************************************************************
 * Name: board_late_initialize
 *
 * Description:
 *   If CONFIG_BOARD_LATE_INITIALIZE is selected, then an additional
 *   initialization call will be performed in the boot-up sequence to a
 *   function called board_late_initialize().
 *   board_late_initialize() will be called immediately after up_initialize()
 *   is called and just before the initial application is started.
 *   This additional initialization phase may be used, for example, to
 *   initialize board-specific device drivers.
 *
 ****************************************************************************/

// Rebase Note: This function is where Meadow does a lot of initialization.
// This code was copied from Legacy Meadow, pretty much without any changes.
// 
#ifdef CONFIG_BOARD_LATE_INITIALIZE
void board_late_initialize(void)
{
  int ret;

#if defined(CONFIG_STM32_PWR)
  // Initialize the backup SRAM and the 32 registers
  stm32_pwr_initbkp(true);    // initialize as writable
#endif

  // Record crashes in DTCM for the next boot (Documentation/Plans/CoreDump.md).
  // Registered first so that a panic in the rest of start-up is recorded.
  meadow_os_crash_initialize();

  // Independent watchdog backstop (Documentation/Plans/CoreDump.md, item 6,
  // and issue #709): resets the board if a fault handler or a stuck interrupt
  // stops the system tick.
  meadow_iwdg_start();

#ifdef CONFIG_PWM
  // Initialize PWM and register the PWM device.
  ret = stm32_pwm_setup();
  if (ret < 0)
    {
      syslog(LOG_ERR, "ERROR: stm32_pwm_setup() failed: %d\n", ret);
    }
#endif

#if defined(CONFIG_CDCACM)
  ret = board_init_usbdev();
  if(ret < 0)
  {
    syslog(LOG_ERR, "%s@%d-Error: board_init_usbdev failed, ret:%d\n",
              __FILE__, __LINE__, ret);
  }
#endif

#ifdef CONFIG_BUILD_PROTECTED
 #if defined(CONFIG_ARM_MPU)
  // Map in the entire GPIO register range.
  // Due to MPU alignment requirements, size needs to be slightly larger
  // than the GPIO memory region, leaving the CRC, RCC and Flash interface
  // registers open to user code as well.
  size_t size = 1 << mpu_log2regionceil(STM32_GPIOK_BASE - STM32_GPIOA_BASE);
  mpu_user_peripheral(STM32_GPIOA_BASE, size);

  // Map the Mono runtime image area at the start of SDRAM for user space:
  // the runtime is copied there from QSPI flash and executes in place, and
  // the user heap (CONFIG_HEAP2_BASE) starts above it.  The heap's own MPU
  // region happens to cover this area too, because MPU regions are rounded
  // to 4 MB subregions, but that would stop being true if the reserved size
  // became a multiple of 4 MB.  Same attributes as the user heap.
  mpu_configure_region(HCOM_NX_MONO_RUNTIME_SDRAM_ADDR,
                       HCOM_NX_FS_MONO_RAW_PARTITION_SIZE,
                       MPU_RASR_TEX_SO   | // Ordered
                       MPU_RASR_C        | // Cacheable
                                           // Not Bufferable
                                           // Not Shareable
                       MPU_RASR_AP_RWRW    // P:RW   U:RW
                                           // Instruction access
                       );
 #endif
#endif

  // Register the Meadow UPD driver (/dev/upd). This is the only path user
  // space has into the kernel - both the MUPD_* commands used by the .NET
  // runtime and the HCOM_NX_UPD_* commands used by hcom go through it - so
  // it must not be made conditional on any configuration option.
  ret = meadow_upd_initialize();
  if (ret < 0)
  {
    syslog(LOG_CRIT, "ERROR: meadow_upd_initialize() failed: %d\n", ret);
    return;
  }

#ifdef CONFIG_STM32_QSPI
  FAR struct qspi_dev_s *qspi;
  FAR struct mtd_dev_s *mtd = NULL;

  // Part of every QSPI flash chip is an API with at a standard set of
  // functions. This means we can read the flash chip's vendor information
  // without knowing much about the chip. stm32_qspi_initialize() sets the
  // defconfig CONFIG_STM32_QSPI_FLASH_SIZE, the 64 MB of the W25Q512 used
  // by every supported board, and reading the chip's ID does not depend on
  // that size.
  qspi = stm32_qspi_initialize(0);
  if (!qspi)
    {
      syslog(LOG_ERR, "ERROR: stm32_qspi_initialize, no qspi\n");
      return;
    }

  g_qspi = qspi;

  // Get the version of this board.
  uint32_t meadowHwVer = meadow_hw_version_find_device_ver(qspi);

  if (meadowHwVer == MEADOW_F7_HW_VERSION_NUMB_UNKNOWN ||
      meadowHwVer == MEADOW_F7_HW_VERSION_NUMB_ERROR)
  {
    ferr("ERROR: Meadow version could not be determined\n");
    syslog(LOG_ERR, "%s@%d-ERROR: Meadow version could not be determined\n",
      __FILE__, __LINE__);
    return;
  }

  // The F7FeatherV1 and its 32 MB S25FL flash are not supported (Issue #453).
  // Light the red LED (active low) and set up nothing more: no flash
  // driver, file system or config. hcom_main() then starts only host comms
  // and answers every CLI request with a "not supported" error.
  if (meadowHwVer == MEADOW_F7_HW_VERSION_NUMB_F7V1)
  {
    syslog(LOG_EMERG, "F7FeatherV1 (S25FL flash) is not supported by this "
                      "Meadow.OS release\n");
    stm32_configgpio(GPIO_LED_RED);
    stm32_gpiowrite(GPIO_LED_RED, false);
    return;
  }

  // Get the correct flash chip size based on the hardware version
  size_t flashSize = meadow_hw_version_flash_size();

 #if defined(CONFIG_ARM_MPU)
  // Allow user-space access to the QSPI flash memory region.
  //
  // The region is strongly ordered (TEX=000, C=0, B=0) as AN4838 (Managing
  // memory protection unit in STM32 MCUs) recommends for QSPI: speculative
  // reads of the region can leave the QSPI BUSY flag set after a transfer.
  // See https://community.st.com/s/question/0D50X00009XkXMHSA3 and Meadow
  // Legacy 21c33c52169.  With MPU_RASR_C set, as it was, TEX=000 C=1 B=0 is
  // Normal write-through memory, not strongly ordered.
  mpu_configure_region(STM32_FMC_BANK4, flashSize,
                           MPU_RASR_TEX_SO   | // Strongly ordered
                                               // Not Cacheable
                                               // Not Bufferable
                           MPU_RASR_S        | // Shareable
                           MPU_RASR_AP_RWRW    // P:RW   U:RW
                                               // Instruction access
                                               );
 #endif

  // Initialize the flash driver
  switch(meadow_hw_version_get())
  {
 #if defined(CONFIG_MTD_W25QXXXJV)
    case MEADOW_F7_HW_VERSION_NUMB_F7V2:
    case MEADOW_F7_HW_VERSION_NUMB_CCMV2:
    mtd = board_init_mtd_w25qxxxjv(qspi);
    break;
 #endif

    default:
      syslog(LOG_ERR, "%s@%d-Unknown MTD:%p, meadowHwVer:%" PRId32 "\n", __FILE__, __LINE__, mtd, meadowHwVer);
      return;
  }

 #if defined(CONFIG_MTD)
  if (mtd != NULL)
  {
    // Provides a Nuttx block driver wrapper around an MTD interface
    ret = ftl_initialize(0, mtd);
    if (ret < 0)
    {
      ferr("ERROR: Initialize the FTL layer. returned %d\n", ret);
      return;
    }
 #endif // #if defined(CONFIG_MTD)
  }

 #if defined(CONFIG_MEADOW_HCOM)
    // Initialize Meadow HCOM nuttx
    ret = hcom_nx_setup_mgr(mtd);
    if(ret < 0)
    {
      syslog(LOG_EMERG, "ERROR: HCOM proxy initialization failed!\n");
      PANIC();
    }
 #endif

#endif    // #ifdef CONFIG_STM32_QSPI
}
#endif    // #ifdef CONFIG_BOARD_LATE_INITIALIZE
