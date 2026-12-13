/****************************************************************************
 * Meadow.OS/kerneltests/meadow_spi_dma_tests.c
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

// This file contains SPI test developed when adding DMA to SPI for Meadow.

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include "../hcom_nx/hcom_nx_common.h"
#include <meadow/hcom_shared_common.h>
#include <meadow/meadow_kernel_tests.h>
#include <nuttx/kthread.h>
#include <nuttx/spi/spi.h>
#include "stm32_spi.h"
#include "arm_internal.h"

// Only build if configured
#if defined(CONFIG_SPI_DMA_TESTS) || defined(CONFIG_ALL_MEADOW_TESTS)
    #pragma message "(--) spi_dma_tests.c"

    // This #define is needed to time the SPI DMA send/receive time
    // #define USE_MEADOW_DEBUG_HELPERS
    #include <meadow/meadow_debug_helpers.h>

    #if defined(USE_MEADOW_DEBUG_HELPERS)
        #include "stm32_gpio.h"
    #endif

    /************************************************************************************
     * Pre-processor Definitions
     ************************************************************************************/
    // The actual frequency is related to the F7's PCLK frequency and multiples
    // thereof. So this choice will be around 24 or 48MHz. SPI2 and SPI3 have a
    // maximum of 24MHz and all others 48MHz.
    #define MEADOW_SPI_TESTING_SPI_FREQ (50000000)

/************************************************************************************
 * Private Data
 ************************************************************************************/
static struct work_s _spi_test_work;

struct SPITestingOptions_s
{
    struct spi_dev_s *spiDev;
    uint32_t repeatExchange;
    uint32_t spiNumber;
    size_t msgBits;
    size_t bufferSize;
};
typedef struct SPITestingOptions_s SPITestingOptions;

SPITestingOptions SpiTestOps;
SPITestingOptions *_testOps = &SpiTestOps;

// Guards against a second invocation racing the async work-queue callback
// still using _testOps from a prior invocation. Matches the busy-flag
// pattern used for _mqMonitorThreadCreated in meadow_interrupt_tests.c.
static bool _spiTestInFlight = false;

// Buffer sizes for each meadow_kt_spi_dma_tests userData value. 0-13 step
// through common sizes from 4k down to 1 byte; 14-32 step up in 10k
// increments to 200k; 33-37 straddle the F7 DMA controller's 65535-item
// single-transaction limit (Ref Man section 8.3.6/8.3.16 last bullet: "This
// means that a maximum of 65535 data items can be managed by the DMA in a
// single transaction") to exercise the driver's split-transfer workaround.
static const size_t _spiDmaTestBufferSizes[] = {
    // 0-9
    4096,
    3072,
    2048,
    1024,
    512,
    256,
    128,
    64,
    32,
    16,

    // 10-19
    8,
    4,
    2,
    1,
    1024 * 10,
    1024 * 20,
    1024 * 40,
    1024 * 50,
    1024 * 60,
    1024 * 70,

    // 20-29
    1024 * 80,
    1024 * 90,
    1024 * 100,
    1024 * 110,
    1024 * 120,
    1024 * 130,
    1024 * 140,
    1024 * 150,
    1024 * 160,
    1024 * 170,

    // 30-37
    1024 * 180,
    1024 * 190,
    1024 * 200,
    65534,
    65535,
    65536,
    65537,
    65538,
};

    #define SPI_DMA_TEST_BUFFER_COUNT (sizeof(_spiDmaTestBufferSizes) / sizeof(_spiDmaTestBufferSizes[0]))

/************************************************************************************
 * Public Data
 ************************************************************************************/

/************************************************************************************
 * Private Function Prototypes
 ************************************************************************************/

static int spi_initiate_loopback_test(SPITestingOptions *testOps);
static void spi_test_main_work_function(FAR void *arg);

/************************************************************************************
 * Public Functions
 ************************************************************************************/
// developer -p 17 comes here
void meadow_kt_spi_dma_tests(uint32_t userData)
{
    int ret;

    if (_spiTestInFlight)
    {
        syslog(LOG_MTEST, "SPI DMA test already in progress, ignoring request\n");
        return;
    }

    memset(_testOps, 0, sizeof(SPITestingOptions));
    // Default values SPI3/5, aligned 2k buffer, 8 byte message, no repeat
    _testOps->repeatExchange = 1;
    _testOps->spiNumber = 5;
    _testOps->bufferSize = 2048;
    _testOps->msgBits = 8;

    if (userData >= SPI_DMA_TEST_BUFFER_COUNT)
    {
        syslog(LOG_MTEST, "Undefined test meadow_kt_spi_dma_tests, userData:%lu\n", userData);
        return;
    }

    _testOps->bufferSize = _spiDmaTestBufferSizes[userData];
    // if (userData >= 14)
    // {
    //   _testOps->repeatExchange = 20;
    // }

    // Set before scheduling the work item, not after: rolled back below only
    // if scheduling itself fails. This is the same pattern used for
    // _mqMonitorThreadCreated in meadow_interrupt_tests.c (Issue #377).
    _spiTestInFlight = true;
    ret = spi_initiate_loopback_test(_testOps);
    if (ret < 0)
    {
        _spiTestInFlight = false;
    }
}

/************************************************************************************
 * Private Functions
 ************************************************************************************/
int spi_initiate_loopback_test(SPITestingOptions *testOps)
{
    int ret;

    // Also sets GPIO low
    DEBUG_CONFIGURE_PIN(DEBUG_PIN_CCM_A04_PB1);

    testOps->spiDev = NULL;
    testOps->spiDev = stm32_spibus_initialize(testOps->spiNumber); // Nuttx function
    if (testOps->spiDev == NULL)
    {
        syslog(LOG_MTEST, "%s@%d-SPI%d failed to initialize\n", __FILE__, __LINE__, 3);
        return -ENODEV;
    }

    SPI_SETFREQUENCY(testOps->spiDev, MEADOW_SPI_TESTING_SPI_FREQ);

    // Set the mode 0-4
    // SPIDEV_MODE0: /* CPOL=0; CPHA=0 */
    // SPIDEV_MODE1: /* CPOL=0; CPHA=1 */
    // SPIDEV_MODE2: /* CPOL=1; CPHA=0 */
    // SPIDEV_MODE3: /* CPOL=1; CPHA=1 */
    SPI_SETMODE(testOps->spiDev, SPIDEV_MODE0);

    // Set the number of bits per word. 4 - 32 is legal
    SPI_SETBITS(testOps->spiDev, testOps->msgBits);

    #if defined(CONFIG_STM32_SPI_DMA)
    syslog(LOG_MTEST, "%s@%d-DMA test, SPI%" PRIu32 ", allocate %zd bytes\n", __FILE__, __LINE__, testOps->spiNumber, testOps->bufferSize);
    #else
    syslog(LOG_MTEST, "%s@%d-Non-DMA test, SPI%" PRIu32 ", allocate %zd bytes\n", __FILE__, __LINE__, testOps->spiNumber, testOps->bufferSize);
    #endif

    ret = work_queue(HPWORK, &_spi_test_work, spi_test_main_work_function, testOps, 0);
    if (ret < 0)
    {
        syslog(LOG_MTEST, "%s@%d-Error work_queue returned with error:%d\n", __FILE__, __LINE__, ret);
        usleep(30 * 1000);
    }

    return ret;
}

//==================================================================
// This function is responsible for sending and receiving data to the SPI bus
void spi_test_main_work_function(FAR void *arg)
{
    SPITestingOptions *testOps = (SPITestingOptions *) arg;

    size_t bufOff;
    uint8_t *txBuff;
    uint8_t *rxBuff;

    // Allocate buffers
    txBuff = malloc(testOps->bufferSize);
    if (txBuff == NULL)
    {
        syslog(LOG_MTEST, "%s@%d-Couldn't allocate mem for txBuff\n", __FILE__, __LINE__);
        usleep(20 * 1000);
        _spiTestInFlight = false;
        return;
    }

    rxBuff = malloc(testOps->bufferSize);
    if (rxBuff == NULL)
    {
        free(txBuff);
        syslog(LOG_MTEST, "%s@%d-Couldn't allocate mem for rxBuff\n", __FILE__, __LINE__);
        _spiTestInFlight = false;
        return;
    }

    // syslog(LOG_MTEST,
    //  "%s@%d- 24 MHz, sending:%lu (0x%08x) bytes, testOps:%p, txBuff:%p, rxBuff:%p\n",
    //  __FILE__, __LINE__, testOps->bufferSize, testOps->bufferSize,
    //  testOps, txBuff, rxBuff); usleep(20 * 1000);

    // Fill send buffer with pseudo "data"
    for (bufOff = 0; bufOff < testOps->bufferSize; bufOff++)
    {
        // Use a prime number to create a pattern that repeats
        txBuff[bufOff] = bufOff % 11;
        // // 0x00-0xff and repeat pattern. This pattern didn't find the 65535
        // byte DMA limit, because it landed on a boundry
        // txBuff[bufOff] = bufOff & 0xff;
    }

    int firstMismatch[testOps->repeatExchange];
    int failCount[testOps->repeatExchange];
    int successCount[testOps->repeatExchange];
    int loopOff;

    for (loopOff = 0; loopOff < testOps->repeatExchange; loopOff++)
    {
        firstMismatch[loopOff] = 0;
        failCount[loopOff] = 0;
        successCount[loopOff] = 0;
    }

    // Send repeatedly
    for (loopOff = 0; loopOff < testOps->repeatExchange; loopOff++)
    {
        // Refill the entire receive buffer
        memset(rxBuff, 0x5a, testOps->bufferSize);

        DEBUG_SET_HIGH(DEBUG_PIN_CCM_A04_PB1);

        // Note: There is code like the following in meadow-upd.c. This is a workaround for the 65535 byte SPI DMA limit.
        if (testOps->bufferSize <= 0xffff)
        {
            SPI_EXCHANGE(testOps->spiDev, txBuff, rxBuff, testOps->bufferSize);
        }
        else
        {
            // There is also a requirement that the number be multiple of 4,
            // in some cases.
            uint32_t numbToSend = testOps->bufferSize;
            uint8_t *txTempBuf = txBuff;
            uint8_t *rxTempBuf = rxBuff;

            while (numbToSend > 65532)
            {
                // syslog(LOG_MTEST, "->Send Loop-to send %lu bytes, tx:%p->rx:%p\n",
                //           numbToSend, txTempBuf, rxTempBuf);
                SPI_EXCHANGE(testOps->spiDev, txTempBuf, rxTempBuf, 65532);
                txTempBuf += 65532;
                rxTempBuf += 65532;
                numbToSend -= 65532;
            }
            // syslog(LOG_MTEST, "->Send Last-%lu bytes, tx:%p->rx:%p\n",
            //             numbToSend, txTempBuf, rxTempBuf);
            SPI_EXCHANGE(testOps->spiDev, txTempBuf, rxTempBuf, numbToSend);
        }
        DEBUG_SET_LOW(DEBUG_PIN_CCM_A04_PB1);

        // Compare data sent with data received
        for (bufOff = 0; bufOff < testOps->bufferSize; bufOff++)
        {
            // Quit on error and show buffers
            if (txBuff[bufOff] != rxBuff[bufOff])
            {
                syslog(
                    LOG_MTEST, "-->Loop:%02d - Error sent:%zd(0x%08x) bytes, err@bufOff:%zd(0x%08x), txBuff:%p, rxBuff:%p [txBuff:0x%02x(%p) != rxBuff:0x%02x(%p)]\n", loopOff, testOps->bufferSize, testOps->bufferSize, bufOff, bufOff, txBuff, rxBuff, txBuff[bufOff], &txBuff[bufOff], rxBuff[bufOff],
                    &rxBuff[bufOff]);

                // #if HCOM_INCLUDE_DIAG_PRINT_BUFFER_CODE > 0
                //         // Show bytes before and after error
                //         syslog(LOG_MTEST, "------------------------ txBuff ---------------------------\n");
                //         hcom_nx_diag_print_buffer((&txBuff[bufOff]) - 24, 48, 1);
                //         syslog(LOG_MTEST, "------------------------ rxBuff ---------------------------\n");
                //         hcom_nx_diag_print_buffer((&rxBuff[bufOff]) - 24, 48, 1);
                //         syslog(LOG_MTEST, "-------------------- End of rxBuff ------------------------\n");
                //         hcom_nx_diag_print_buffer(rxBuff + (testOps->bufferSize - 16), 16, 1);

                //         usleep(30 * 1000);
                // #endif
                // Count the error
                if (firstMismatch[loopOff] == 0)
                    firstMismatch[loopOff] = bufOff;

                failCount[loopOff]++;

                break; // Continue with outer loop
            }
            else
            {
                // Success count
                successCount[loopOff]++;
            }
        }
    }

    // Final results
    for (loopOff = 0; loopOff < testOps->repeatExchange; loopOff++)
    {
        if (failCount[loopOff] == 0)
        {
            syslog(LOG_MTEST, "Loop:%02d - Successful transfer of:%d bytes\n", loopOff + 1, successCount[loopOff]);
        }
        else
        {
            syslog(LOG_MTEST, "Loop:%02d - Transfer failed. First offset:%d, total errors:%d, total success:%d\n", loopOff, firstMismatch[loopOff], failCount[loopOff], successCount[loopOff]);
        }
    }

    // syslog(LOG_MTEST, "Successful transfered:%d of %d\n", score, testOps->repeatExchange);

    free(txBuff);
    free(rxBuff);
    // syslog(LOG_MTEST, "Memory freed\n"); usleep(10 * 1000);

    _spiTestInFlight = false;
}

#endif // #if defined(CONFIG_SPI_DMA_TESTS)
