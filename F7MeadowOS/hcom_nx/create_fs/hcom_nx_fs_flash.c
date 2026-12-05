/****************************************************************************
 * Meadow.OS/hcom_nx/create_fs/hcom_nx_fs_flash.c
 *
 *   Copyright (C) 2019 - 2025 Wilderness Labs. All rights reserved.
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

// This module contains code that access the external QSPI flash memory

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include "../hcom_nx_common.h"
#include <meadow/hcom_protocol.h>
#include <meadow/hcom_upd_shared.h>
#include <meadow/hcom_shared_common.h>
#include <meadow/hcom_bbreg_defn.h>
#include <meadow/meadow_hw_version.h>
#include <nuttx/arch.h>
#include <nuttx/mtd/mtd.h>
#include "stm32_uid.h" // stm32_get_uniqueid()
#include <sys/boardctl.h>
#include <sys/stat.h>
#include <meadow/meadow_partition_share.h>

/****************************************************************************
 * Uncomment the #define below to turn on debug help macros.
 ****************************************************************************/
// #define USE_MEADOW_DEBUG_HELPERS
#include <meadow/meadow_debug_helpers.h>

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/
// Steps to use the following:
// 1. Use the python script Meadow.OS/alphaTooling/create_mock_sysfiles.py to
//     create files that contain text that is used to verify partition
//     boundaries.
// MEADOW_INCLUDE_CODE_FOR_TESTING_5MB_OF_FLASH is defined in
// hcom_shared_common.h
// Build using './build.sh --force --clean --u=misc'
// Use 'meadow developer -p 10 -v 1' to populate 5MB with known data
// Use 'meadow developer -p 10 -v 2' display 5MB boundaries
#if (MEADOW_INCLUDE_CODE_FOR_TESTING_5MB_OF_FLASH)
    #pragma GCC optimize("O0") // Prevent code optimization
    #pragma message "(--) hcom_nx_ex_flash.c"
#endif

#define error(x, ...)                                                                                                                                                                                                                                                                                      \
    do                                                                                                                                                                                                                                                                                                     \
    {                                                                                                                                                                                                                                                                                                      \
        if (cmdData)                                                                                                                                                                                                                                                                                       \
        {                                                                                                                                                                                                                                                                                                  \
            cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, x, ##__VA_ARGS__);                                                                                                                                                                                                       \
        }                                                                                                                                                                                                                                                                                                  \
        else                                                                                                                                                                                                                                                                                               \
        {                                                                                                                                                                                                                                                                                                  \
            char buf1[256];                                                                                                                                                                                                                                                                                \
            snprintf(buf1, sizeof(buf1), x, ##__VA_ARGS__);                                                                                                                                                                                                                                                \
            syslog(LOG_ERR, buf1);                                                                                                                                                                                                                                                                         \
        }                                                                                                                                                                                                                                                                                                  \
    }                                                                                                                                                                                                                                                                                                      \
    while (0);

#ifdef MEADOW_DEBUG_HELPERS
    //
    //  Output information messages when debugging.
    //
    #define info(x, ...)                                                                                                                                                                                                                                                                                   \
        do                                                                                                                                                                                                                                                                                                 \
        {                                                                                                                                                                                                                                                                                                  \
            if (cmdData)                                                                                                                                                                                                                                                                                   \
            {                                                                                                                                                                                                                                                                                              \
                char buf2[256];                                                                                                                                                                                                                                                                            \
                snprintf(buf2, sizeof(buf2), "%s@%d-%s\n", __FILE__, __LINE__, x);                                                                                                                                                                                                                         \
                snprintf(buf2, sizeof(buf2), buf2, ##__VA_ARGS__);                                                                                                                                                                                                                                         \
                cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, buf2, __FILE__, __LINE__);                                                                                                                                                                                                   \
            }                                                                                                                                                                                                                                                                                              \
            else                                                                                                                                                                                                                                                                                           \
            {                                                                                                                                                                                                                                                                                              \
                char buf3[256];                                                                                                                                                                                                                                                                            \
                snprintf(buf3, sizeof(buf3), x, ##__VA_ARGS__);                                                                                                                                                                                                                                            \
                syslog(LOG_ERR, buf3);                                                                                                                                                                                                                                                                     \
            }                                                                                                                                                                                                                                                                                              \
        }                                                                                                                                                                                                                                                                                                  \
        while (0);
#else
//
//  No output when not debugging.
//
    #define info(x, ...)
#endif

/****************************************************************************
 * Private Data
 ****************************************************************************/

/**
 * @brief Pointer to the _mtd driver for the flash memory on the board.
 *
 * Not lock-protected: safe only because every current caller funnels
 * through a single serialized task and hcom_nx_exec_ex_flash_setup() runs
 * once at boot before any task starts. This assumption would need
 * revisiting if the currently-unwired /dev/upd ioctl entry points
 * (HCOM_NX_UPD_UPDATE_OS1/OS2, HCOM_NX_UPD_COPY_RUNTIME_TO_RAM) are ever
 * reactivated from a second task. See _partInfoArray in
 * hcom_nx_fs_create.c for the same assumption.
 */
static FAR struct mtd_dev_s *_mtd;

/**
 * @brief Cached flash geometry, populated once in hcom_nx_exec_ex_flash_setup.
 */
static struct mtd_geometry_s _geo;

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_setup
 *
 * Description:
 *  Copy the pointer to the flash driver into a static local variable.
 *
 * Input Parameters:
 *  mtd - Pointer to the flash driver.
 *
 * Returned Value:
 *  OK
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_setup(FAR struct mtd_dev_s *mtd)
{
    _mtd = mtd;
    _mtd->ioctl(_mtd, MTDIOC_GEOMETRY, (unsigned long) ((uintptr_t) &_geo));
    return OK;
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_get_geometry
 *
 * Description:
 *  Get a pointer to the geometry structure for the flash memory.
 *
 * Input Parameters:
 *  None.
 *
 * Returned Value:
 *  OK if successful, -1 otherwise.
 *
 * Assumptions/Limitations:
 *  _mtd is set for the current flash driver.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_get_geometry(struct mtd_geometry_s *geometry)
{
    int result = OK;

    if (geometry != NULL)
    {
        if (_mtd->ioctl(_mtd, MTDIOC_GEOMETRY, (unsigned long) geometry) != 0)
        {
            result = -1;
        }
    }

    return (result);
}

/****************************************************************************
 * Name: MTD_BREAD_Proxy
 *
 * Description:
 *  Stand-in for MTD_READ.
 *
 * Input Parameters:
 *  mtd - Pointer to the flash driver.
 *  startBlock - Starting block number.
 *  numbBlocks - Number of blocks to read.
 *  destBuff - Destination buffer address.
 *
 * Returned Value:
 *  MTD_BREAD_Proxy's number read.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
static int MTD_BREAD_Proxy(struct mtd_dev_s *mtd, uint32_t startBlock, uint32_t numbBlocks, uint8_t *destBuff)
{
    return partMtdBRead(startBlock, numbBlocks, destBuff);
}

/****************************************************************************
 * Name: MTD_BWRITE_Proxy
 *
 * Description:
 *  Stand-in for MTD_BWRITE.
 *
 * Input Parameters:
 *  mtd - Pointer to the flash driver.
 *  startBlock - Starting block number.
 *  numbBlocks - Number of blocks to write.
 *  sourceBuff - Source buffer address.
 *
 * Returned Value:
 *  MTD_BWRITE_Proxy's number written.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
static int MTD_BWRITE_Proxy(struct mtd_dev_s *mtd, uint32_t startBlock, uint32_t numbBlocks, uint8_t *sourceBuff)
{
    return partMtdBWrite(startBlock, numbBlocks, sourceBuff);
}

/****************************************************************************
 * Name: MTD_ERASE_Proxy
 *
 * Description:
 *  Stand-in for MTD_ERASE.
 *
 * Input Parameters:
 *  mtd - Pointer to the flash driver.
 *  startBlock - Starting block number.
 *  numbBlocks - Number of blocks to erase.
 *
 * Returned Value:
 *  Error status of call (< 0 is error).
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
static int MTD_ERASE_Proxy(struct mtd_dev_s *mtd, uint32_t startBlock, uint32_t numbBlocks)
{
    return partMtdErase(startBlock, numbBlocks);
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_erase_ex_flash
 *
 * Description:
 *  Process the CLI request to erase all of the flash memory.
 *
 * Input Parameters:
 *  cmdData - Pointer to the command data structure holding the parameters
 *            (arguments) from CLI.
 *
 * Returned Value:
 *  OK on success, negative error code on error.
 *
 * Assumptions/Limitations:
 *  _mtd is set for the current flash driver.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_erase_ex_flash(struct hcom_nx_cmd_data *cmdData)
{
    int ret;

    cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, "Bulk erase started (~2-3 minutes)", __FILE__, __LINE__);

    syslog(LOG_INFO, "Bulk erase of External Flash begun\n");

    ret = _mtd->ioctl(_mtd, MTDIOC_BULKERASE, 0);
    if (ret < 0)
    {
        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-IOCTL MTDIOC_BULKERASE Err:%d\n", __FILE__, __LINE__, ret);

        char hostMsg[HCOM_NX_CMD_HOST_MSG_SIZE];
        snprintf_chk(hostMsg, HCOM_NX_CMD_HOST_MSG_SIZE, "Bulk Erase of QSPI Flash error:%d", ret);
        cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, hostMsg, __FILE__, __LINE__);
        return ret;
    }

    cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, "Bulk erase complete", __FILE__, __LINE__);

    syslog(LOG_INFO, "Bulk erase complete\n\n");
    return OK;
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_verify_ex_flash
 *
 * Description:
 *  Verify that the external flash has been erased.
 *
 * Input Parameters:
 *  cmdData - Pointer to the command data structure holding the parameters
 *            (arguments) from CLI.
 *
 * Returned Value:
 *  OK on success, negative error code on error.
 *
 * Assumptions/Limitations:
 *  _mtd is set for the current flash driver.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_verify_ex_flash(struct hcom_nx_cmd_data *cmdData)
{
    FAR struct mtd_geometry_s geo;
    int sectorCounter;
    int notErasedSectors;
    int ret;

    cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, "External flash verification started", __FILE__, __LINE__);

    syslog(LOG_NOTICE, "Verification of External Flash Erased beginning\n");

    // Get geometry of QSPI Flash
    ret = _mtd->ioctl(_mtd, MTDIOC_GEOMETRY, (unsigned long) ((uintptr_t) &geo));
    if (ret < 0)
    {
        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Read geo for MTD:%d\n", __FILE__, __LINE__, ret);
        return ret;
    }

    syslog(LOG_INFO, "Verifying MTD erase, sectors %" PRId32 ", era size %" PRId32 " pagesize %" PRId32 "\n", geo.neraseblocks, geo.erasesize, geo.blocksize);

    uint32_t writeable_pages_per_sector = geo.erasesize / geo.blocksize;
    uint8_t *readBuffer = (uint8_t *) malloc(geo.blocksize * writeable_pages_per_sector);
    if (readBuffer == NULL)
    {
        syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
        return -ENOMEM;
    }

    uint8_t *baseReference = (uint8_t *) malloc(geo.blocksize * writeable_pages_per_sector);
    if (baseReference == NULL)
    {
        free(readBuffer);
        syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
        return -ENOMEM;
    }

    memset(baseReference, 0xff, geo.blocksize * writeable_pages_per_sector); // base line for erased flash

    notErasedSectors = 0;

    // Access to the file system partition through MTD_BREAD_Proxy() is
    // restricted (-EINVAL), so the proxy only covers the reserved area in front
    // of it.  The file system partition is verified separately, below, through
    // its own MTD.
    uint32_t reservedSectors = MEADOW_PART_ADDR_OFFSET_FILE_SYS / geo.erasesize;
    if (reservedSectors > geo.neraseblocks)
    {
        reservedSectors = geo.neraseblocks;
    }

    bool readFailed = false;
    for (sectorCounter = 0; sectorCounter < reservedSectors; sectorCounter++)
    {
        ssize_t pagesRead = MTD_BREAD_Proxy(_mtd, sectorCounter * writeable_pages_per_sector, writeable_pages_per_sector, readBuffer);
        if (pagesRead == writeable_pages_per_sector)
        {
            ret = memcmp(baseReference, readBuffer, geo.blocksize * writeable_pages_per_sector);
            if (ret != 0)
            {
                syslog(LOG_WARNING, "%s@%d-4k sector at offset %04d is not erased\n", __FILE__, __LINE__, sectorCounter);
                notErasedSectors++;
            }
            continue;
        }

        if (pagesRead == 0)
        {
            break; // End of data
        }

        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Expected %" PRId32 " pages but read %d\n", __FILE__, __LINE__, writeable_pages_per_sector, (int) pagesRead);
        readFailed = true;
        break;
    }

    // Now the file system partition, which is the rest of the flash.
    if (!readFailed && (sectorCounter == reservedSectors))
    {
        meadow_part_info_t partInfo;
        ret = hcom_nx_fs_get_partition_info(MEADOW_FLASH_PART_OFFSET_FILE_SYS, &partInfo);
        if (ret < 0)
        {
            cmdData->logLevel = LOG_ERR;
            // Don't use snprintf_chk here
            cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-get partition %d info, err:%d\n", __FILE__, __LINE__, MEADOW_FLASH_PART_OFFSET_FILE_SYS, ret);
            readFailed = true;
        }
        else
        {
            uint32_t fsSectors = partInfo.partSize / geo.erasesize;
            for (int fsSector = 0; fsSector < fsSectors; fsSector++)
            {
                ssize_t pagesRead = MTD_BREAD(partInfo.mtdPart, fsSector * writeable_pages_per_sector, writeable_pages_per_sector, readBuffer);
                if (pagesRead != writeable_pages_per_sector)
                {
                    cmdData->logLevel = LOG_ERR;
                    // Don't use snprintf_chk here
                    cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-File system sector %d: expected %" PRId32 " pages but read %d\n", __FILE__, __LINE__, fsSector, writeable_pages_per_sector, (int) pagesRead);
                    readFailed = true;
                    break;
                }

                if (memcmp(baseReference, readBuffer, geo.blocksize * writeable_pages_per_sector) != 0)
                {
                    syslog(LOG_WARNING, "%s@%d-4k file system sector at offset %04d is not erased\n", __FILE__, __LINE__, fsSector);
                    notErasedSectors++;
                }
                sectorCounter++;
            }
        }
    }

    if (readFailed && (cmdData->logLevel == LOG_ERR))
    {
        // Tell the host, the user side forwarder only writes the log text to syslog.
        cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, cmdData->logMsg, __FILE__, __LINE__);
    }

    syslog(LOG_INFO, "Verified %04" PRId32 " bytes (%d of %" PRId32 " sectors)\n", sectorCounter * geo.erasesize, sectorCounter, geo.neraseblocks);
    syslog(LOG_NOTICE, "Verify complete, %d non-erased 4KB sectors\n\n", notErasedSectors);

    // Send text message to host
    char hostMsg[HCOM_NX_CMD_HOST_MSG_SIZE];
    snprintf_chk(hostMsg, HCOM_NX_CMD_HOST_MSG_SIZE, "Verified %04d bytes (%d of %d sectors), found %d not erased.", sectorCounter * geo.erasesize, sectorCounter, geo.neraseblocks, notErasedSectors);
    cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, hostMsg, __FILE__, __LINE__);

    free(baseReference);
    free(readBuffer);
    return OK;
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_renew_file_system
 *
 * Description:
 *  Process the CLI request to renew the file system.
 *
 *  This method erases the first 16 blocks of the file system.  This makes
 *  the file system appear as if it is new and no files are present.
 *
 * Input Parameters:
 *  cmdData - for the error log message. Its userData is not used: the file
 *            system partition is always the one erased.
 *
 * Returned Value:
 *  OK on success, negative error code on error.
 *
 * Assumptions/Limitations:
 *  _mtd is set for the current flash driver.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_renew_file_system(struct hcom_nx_cmd_data *cmdData)
{
    int ret;

    // The reason this code is necessary is that access to the file system
    // partition is restricted. Therefore, we must directly call MTD_ERASE, and
    // not use the MTD_ERASE_Proxy or the call will fail.
    meadow_part_info_t partInfo;

    // Get the MTD for the file system partition. This function does not
    // restrict the caller. Where MTD_ERASE would.
    ret = hcom_nx_fs_get_partition_info(MEADOW_FLASH_PART_OFFSET_FILE_SYS, &partInfo);
    if (ret < 0)
    {
        // partInfo is not valid, so don't erase through it
        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-get partition %d info, err:%d\n", __FILE__, __LINE__, MEADOW_FLASH_PART_OFFSET_FILE_SYS, ret);
        return ret;
    }

    // Erase the first few sectors of the file system partition and restart
    ret = MTD_ERASE(partInfo.mtdPart, 0, 16);
    if (ret < 0)
    {
        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-flash erase partition %d, err:%d\n", __FILE__, __LINE__, MEADOW_FLASH_PART_OFFSET_FILE_SYS, ret);
        return ret;
    }
    return OK;
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_get_block_size
 *
 * Description:
 *  Get the block size for the flash memory.
 *
 * Input Parameters:
 *  None.
 *
 * Returned Value:
 *  Block size in bytes.
 *
 * Assumptions/Limitations:
 *  _mtd is set for the current flash driver.
 *
 ****************************************************************************/
uint32_t hcom_nx_exec_ex_flash_get_block_size(void)
{
    return (_geo.blocksize);
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_get_erase_block_size
 *
 * Description:
 *  Get the erase blocksize for the flash memory.
 *
 * Input Parameters:
 *  None.
 *
 * Returned Value:
 *  Size of the erase block for the current flash memory.
 *
 * Assumptions/Limitations:
 *  _mtd is set for the current flash driver.
 *
 ****************************************************************************/
uint32_t hcom_nx_exec_ex_flash_get_erase_block_size(void)
{
    return (_geo.erasesize);
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_read_absolute_block
 *
 * Description:
 *  Read a block from flash memory.
 *
 * Input Parameters:
 *  blockNumber - The block number to read.
 *  destinationAddress - Address in memory to place the data from the flash
 *                       memory.
 *
 * Returned Value:
 *  OK
 *
 * Assumptions/Limitations:
 *  _mtd is set for the current flash driver.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_read_absolute_block(uint32_t blockNumber, void *destinationAddress)
{
    MTD_BREAD_Proxy(_mtd, blockNumber, 1, destinationAddress);
    return OK;
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_copy_blocks_to_memory
 *
 * Description:
 *  Read a number of blocks from flash memory into a data buffer.
 *
 *  The data is read twice, once into the destination buffer and then
 *  a second time into a local buffer for verification against the first
 *  read operation.
 *
 * Input Parameters:
 *  startBlock - The block number to start reading from.
 *  destinationAddress - Address in memory to place the data from the flash.
 *  numberOfBlocks - The number of blocks to read.
 *
 * Returned Value:
 *  OK on success, -1 if the data cannot be verified or if the data fails
 *  verification.
 *
 * Assumptions/Limitations:
 *  _mtd is set for the current flash driver.
 *  The destinationAddress must have enough space to hold the data.
 *
 ****************************************************************************/
// #pragma GCC optimize("O0")
int hcom_nx_exec_ex_flash_copy_blocks_to_memory(uint32_t startBlock, void *destinationAddress, uint32_t numberOfBlocks)
{
    uint32_t currentBlock = startBlock;
    uint32_t blocksRemaining = numberOfBlocks;
    void *destination = destinationAddress;
    uint32_t blockSize = hcom_nx_exec_ex_flash_get_block_size();
    int result = OK;

    while (blocksRemaining > 0)
    {
        MTD_BREAD_Proxy(_mtd, currentBlock, 1, destination);
        currentBlock++;
        destination += blockSize;
        blocksRemaining--;
    }
    //
    //  Now verify the copy.
    //
    void *buffer = kmm_malloc(blockSize);
    if (buffer == NULL)
    {
        result = -1;
    }
    else
    {
        currentBlock = startBlock;
        blocksRemaining = numberOfBlocks;
        destination = destinationAddress;
        while (blocksRemaining > 0)
        {
            MTD_BREAD_Proxy(_mtd, currentBlock, 1, buffer);
            if (memcmp(buffer, destination, blockSize) != 0)
            {
                result = -1;
                break;
            }
            currentBlock++;
            destination += blockSize;
            blocksRemaining--;
        }
        kmm_free(buffer);
    }

    return (result);
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_mono_flash
 *
 * Description:
 *  Copy the OS runtime binary into the correct location in flash memory.
 *
 * Input Parameters:
 *  cmdData - Pointer to the command data structure holding the parameters
 *           (arguments) from CLI.
 *
 * Returned Value:
 *  OK on success, -1 or negated errno on error.
 *
 * Assumptions/Limitations:
 *  _mtd is set for the current flash driver.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_mono_flash(struct hcom_nx_cmd_data *cmdData)
{
    int ret;
    uint32_t lastPercentSent = 0;

    // Check for Mono runtime binary on filesystem.
    const char runtimePath[] = "/meadow0/" HCOM_NX_FS_MONO_RUNTIME_FILENAME;

    int filefd = open(runtimePath, O_RDONLY);
    if (filefd == -1)
    {
        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Mono runtime was not found in %s.", __FILE__, __LINE__, runtimePath);
        cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, cmdData->logMsg, __FILE__, __LINE__);
        return -1;
    }

    struct stat fileStatus;
    ret = fstat(filefd, &fileStatus);
    if (ret < 0)
    {
        syslog(LOG_ERR, "%s@%d-fstat of %s failed errno:%d\n", __FILE__, __LINE__, runtimePath, errno);
        close(filefd);
        return -errno;
    }

    off_t fileSize = fileStatus.st_size;
    if (fileSize != MEADOW_FLASH_PART_SIZE_MONO_RUNTIME)
    {
        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Mono runtime binary has invalid size.", __FILE__, __LINE__);
        cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, cmdData->logMsg, __FILE__, __LINE__);
        close(filefd);
        return -1;
    }

    struct mtd_geometry_s geo;
    _mtd->ioctl(_mtd, MTDIOC_GEOMETRY, (unsigned long) ((uintptr_t) &geo));

    const char monoEraseFlashMsg1[] = "Erasing mono flash memory\n";
    cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, (char *) monoEraseFlashMsg1, __FILE__, __LINE__);

    size_t numBlocksToErase = fileSize / geo.erasesize;

    ret = MTD_ERASE_Proxy(_mtd, MEADOW_PART_ADDR_OFFSET_RUNTIME, numBlocksToErase);
    if (ret < 0)
    {
        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Erase of the Mono runtime flash failed:%d.", __FILE__, __LINE__, ret);
        cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, cmdData->logMsg, __FILE__, __LINE__);
        close(filefd);
        return -1;
    }

    const char monoEraseFlashMsg2[] = "Mono memory erase success\n";
    cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, (char *) monoEraseFlashMsg2, __FILE__, __LINE__);

    uint8_t buf[geo.blocksize];
    uint8_t *verify = NULL;
    size_t numBlocksToWrite = fileSize / geo.blocksize;
    for (int i = 0; i < numBlocksToWrite; i++)
    {
        if (read(filefd, buf, geo.blocksize) < 0)
        {
            cmdData->logLevel = LOG_ERR;
            // Don't use snprintf_chk here
            cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Error reading from %s.\n", __FILE__, __LINE__, HCOM_NX_FS_MONO_RUNTIME_FILENAME);
            goto cleanup;
        }

        ssize_t writtenBlocks = MTD_BWRITE_Proxy(_mtd, i, 1, buf);
        if (writtenBlocks != 1)
        {
            cmdData->logLevel = LOG_ERR;
            // Don't use snprintf_chk here
            cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Error while writing block %d to flash.\n", __FILE__, __LINE__, i);
            goto cleanup;
        }

        // 10%, 20% etc
        uint32_t percentDone = (i * 100) / numBlocksToWrite;
        if (percentDone / 10 != lastPercentSent)
        {
            char hostMsg[HCOM_NX_CMD_HOST_MSG_SIZE];
            lastPercentSent = percentDone / 10;

            snprintf_chk(hostMsg, HCOM_NX_CMD_HOST_MSG_SIZE, "Flashing %" PRIu32 "%% complete", percentDone);
            cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, hostMsg, __FILE__, __LINE__);
        }
    }
    //
    //  Now lets verify what has been written.
    //
    if (lseek(filefd, 0, SEEK_SET) != 0)
    {
        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Error resetting file pointer for file %s.\n", __FILE__, __LINE__, HCOM_NX_FS_MONO_RUNTIME_FILENAME);
        goto cleanup;
    }

    verify = malloc(geo.blocksize);
    if (verify == NULL)
    {
        cmdData->logLevel = LOG_ERR;
        // Don't use snprintf_chk here
        cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Error allocating memory for verification operation.\n", __FILE__, __LINE__);
        goto cleanup;
    }

    const char monoStartingVerificationOperation[] = "Verifying runtime flash operation.\n";
    cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, (char *) monoStartingVerificationOperation, __FILE__, __LINE__);

    lastPercentSent = 0;
    for (int i = 0; i < numBlocksToWrite; i++)
    {
        if (read(filefd, buf, geo.blocksize) < 0)
        {
            cmdData->logLevel = LOG_ERR;
            // Don't use snprintf_chk here
            cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Error reading from %s.\n", __FILE__, __LINE__, HCOM_NX_FS_MONO_RUNTIME_FILENAME);
            goto cleanup;
        }

        MTD_BREAD_Proxy(_mtd, i, 1, verify);
        if (memcmp(buf, verify, geo.blocksize) != 0)
        {
            cmdData->logLevel = LOG_ERR;
            // Don't use snprintf_chk here
            cmdData->logLen = snprintf(cmdData->logMsg, HCOM_NX_CMD_LOG_MSG_SIZE, "%s@%d-Error verifying %s.\n", __FILE__, __LINE__, HCOM_NX_FS_MONO_RUNTIME_FILENAME);
            goto cleanup;
        }

        // 10%, 20% etc
        uint32_t percentDone = (i * 100) / numBlocksToWrite;
        if (percentDone / 10 != lastPercentSent)
        {
            char hostMsg[HCOM_NX_CMD_HOST_MSG_SIZE];
            lastPercentSent = percentDone / 10;

            snprintf_chk(hostMsg, HCOM_NX_CMD_HOST_MSG_SIZE, "Verifying %" PRIu32 "%% complete", percentDone);
            cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, hostMsg, __FILE__, __LINE__);
        }
    }
    free(verify);
    verify = NULL;

    const char monoSuccessFlashMsg[] = "Runtime flashed successfully\n";
    syslog(LOG_INFO, monoSuccessFlashMsg);
    cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, (char *) monoSuccessFlashMsg, __FILE__, __LINE__);

cleanup:
    close(filefd);
    if (verify != NULL)
    {
        free(verify);
    }
    if (cmdData->logLevel != LOG_NONE)
    {
        if (cmdData->logLevel == LOG_ERR)
        {
            cmdData->send_host_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, cmdData->logMsg, __FILE__, __LINE__);
        }
        return -1;
    }
    return OK;
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_write_buffer_to_flash
 *
 * Description:
 *   Write the buffer of data to the specified location in flash.
 *
 *   The data is written into flash one block at a time.  The data is then
 *   read back from flash into a temporary buffer and the original and the
 *   version from flash are then verified.
 *
 * Input Parameters:
 *   data_buf - Pointer to the data to be written to flash.
 *   size - Amount of data to write to flash.
 *   offset - Offset in flash to write the data.
 *
 * Returned Value:
 *  OK if successful, -1 if there was a problem.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_write_buffer_to_flash(uint8_t *data_buf, off_t size, off_t offset)
{
    int ret;
    struct hcom_nx_cmd_data *cmdData = NULL;
    struct mtd_geometry_s geo;
    _mtd->ioctl(_mtd, MTDIOC_GEOMETRY, (unsigned long) ((uintptr_t) &geo));

    info("Erasing flash memory\n");

    off_t offsetInPages = offset / (off_t) geo.blocksize;
    off_t offsetInEraseBlocks = offset / (off_t) geo.erasesize;
    size_t numBlocksToWrite = size / geo.blocksize;
    size_t numBlocksToErase = size / geo.erasesize;

    ret = MTD_ERASE_Proxy(_mtd, offsetInEraseBlocks, numBlocksToErase);
    if (ret < 0)
    {
        return -ret;
    }
    info("Erase success\n");

    uint8_t *buf = calloc(geo.blocksize, 1);
    if (buf == NULL)
    {
        error("Error allocating write buffer\n");
        return -1;
    }

    for (int i = 0; i < numBlocksToWrite; i++)
    {
        ssize_t writtenBlocks = MTD_BWRITE_Proxy(_mtd, i + offsetInPages, 1, data_buf);
        if (writtenBlocks != 1)
        {
            error("Error while writing block %d to flash\n", i);
            free(buf);
            return -1;
        }

        // verify
        MTD_BREAD_Proxy(_mtd, i + offsetInPages, 1, buf);
        if (memcmp(buf, data_buf, geo.blocksize) != 0)
        {
            syslog(LOG_ERR, "Error while verifying block %d.\n", i);
            free(buf);
            return -1;
        }
        data_buf += geo.blocksize;
    }
    free(buf);

    return OK;
}

/****************************************************************************
 * Name: flash_file
 *
 * Description:
 *   Write the contents of the specified file into the location (offset) in
 *   flash.
 *
 * Input Parameters:
 *   path - Path to the file to be written to flash.
 *   size - Amount of data to write to flash.
 *   offset - Offset in flash to write the data.
 *
 * Returned Value:
 *  OK if successful, -1 or -errno if there was a problem.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
int flash_file(const char *path, off_t size, off_t offset)
{
    struct hcom_nx_cmd_data *cmdData = NULL;
    info("Flashing the file %s\n", path);
    int ret;

    int filefd = open(path, O_RDONLY);
    if (filefd == -1)
    {
        error("%s@%d-File not found: %s.\n", __FILE__, __LINE__, path);
        return -errno;
    }

    struct stat fileStatus;
    ret = fstat(filefd, &fileStatus);
    if (ret < 0)
    {
        error("%s@%d-fstat of %s failed errno:%d\n", __FILE__, __LINE__, path, errno);
        close(filefd);
        return -errno;
    }

    off_t fileSize = fileStatus.st_size;
    if (fileSize != size)
    {
        error("File has invalid size. Expected %" PRId32 ", got %" PRId32 "\n", size, fileSize);
        close(filefd);
        return -1;
    }

    struct mtd_geometry_s geo;
    _mtd->ioctl(_mtd, MTDIOC_GEOMETRY, (unsigned long) ((uintptr_t) &geo));

    info("Erasing flash memory\n");

    off_t offsetInEraseBlocks = offset / (off_t) geo.erasesize;
    size_t numBlocksToErase = fileSize / geo.erasesize;

    ret = MTD_ERASE_Proxy(_mtd, offsetInEraseBlocks, numBlocksToErase);
    if (ret < 0)
    {
        syslog(LOG_ERR, "%s@%d-Error\n", __FILE__, __LINE__);
        return -ret;
    }
    info("Erase success\n");
    ret = OK;

    uint8_t buf[geo.blocksize];
    size_t numBlocksToWrite = fileSize / geo.blocksize;
    size_t numBlocksToSkip = offset / geo.blocksize;
    for (int i = 0; i < numBlocksToWrite; i++)
    {
        if (read(filefd, buf, geo.blocksize) < 0)
        {
            syslog(LOG_ERR, "%s@%d-Error\n", __FILE__, __LINE__);
            error("Error reading from %s\n", path);
            ret = -1;
            goto cleanup;
        }

        ssize_t writtenBlocks = MTD_BWRITE_Proxy(_mtd, i + numBlocksToSkip, 1, buf);
        if (writtenBlocks != 1)
        {
            error("Error while writing block %d to flash\n", i);
            ret = -1;
            goto cleanup;
        }

        // 10%, 20% etc
        static uint32_t lastPercentSent = 0;
        uint32_t percentDone = (i * 100) / numBlocksToWrite;
        if (percentDone / 10 != lastPercentSent)
        {
            lastPercentSent = percentDone / 10;
            // The 'info' macro doesn't work here???
            syslog(2, "Flashing %" PRIu32 "%% complete\n", percentDone);
        }

#define NUTTX_UPDATE_VERIFY 0
#if NUTTX_UPDATE_VERIFY > 0
        uint8_t verify[geo.blocksize];
        //
        //  Don't we need to add numBlocksToSkip here?
        //
        MTD_BREAD_Proxy(_mtd, i, 1, verify);

        if (memcmp(buf, verify, geo.blocksize) != 0)
        {
            syslog(LOG_ERR, "Error while verifying block %d.\n", i);
            ret = -1;
            goto cleanup;
        }
#endif
    }
    info("Flash operation completed\n");
cleanup:
    close(filefd);
    return ret;
}

// mirroring the individual flags in bootloader/Core/Inc/ota_data.h
typedef struct
{
    uint8_t update;
    uint8_t rollback;
    uint8_t backup_flag;
    uint8_t update_failure_flag;
    uint8_t rollback_failure;
    uint8_t backup_failure;
    uint8_t rollback_on_fail;
    uint8_t reserved[0x1000 - 7]; // min struct size = flash geo.erasesize
} OTAState;

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_OS_update_flash1
 *
 * Description:
 *   Part 1 update - Update the operating system.
 *
 * Input Parameters:
 *   None.
 *
 * Returned Value:
 *  OK if successful, -1 or -errno if there was a problem.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_OS_update_flash1(void)
{
    int ret;
    OTAState state = {0};
    ret = flash_file(UPDATE_OS_DIR HCOM_NX_FS_NUTTX_UPDATE_FILENAME, MEADOW_FLASH_PART_SIZE_OS_UPDATE, MEADOW_FLASH_PART_SIZE_MONO_RUNTIME);
    if (ret)
    {
        return ret;
    }

#if (MEADOW_INCLUDE_CODE_FOR_TESTING_5MB_OF_FLASH > 0)
    // At boot-up this is called. For this testing disable.
    syslog(LOG_MTEST, "Not deleting Meadow.OS.Update.bin because testing is active\n");
    return OK;
#endif

    //
    //  Save the current OTA state to flash
    //
    state.update = 0x1;
    ret = hcom_nx_exec_ex_flash_write_buffer_to_flash(
        (uint8_t *) &state, MEADOW_FLASH_PART_SIZE_OTA_STATE,
        // (--) CONSOLIDATE THESE TWO INTO MEADOW_PART_ADDR_OFFSET_OTA_SPACE
        HCOM_NX_FS_MONO_RAW_PARTITION_SIZE + HCOM_NX_FS_NUTTX_UPDATE_SIZE);
    if (ret)
    {
        return ret;
    }
    ret = unlink(UPDATE_OS_DIR HCOM_NX_FS_NUTTX_UPDATE_FILENAME);
    if (ret)
    {
        return ret;
    }
    hcom_nx_common_utils_host_restart_meadow();
    return 0; // restarts; never actually returns
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_OS_update_flash2
 *
 * Description:
 *   Part 2 update - Update the runtime system.
 *
 * Input Parameters:
 *   None.
 *
 * Returned Value:
 *  OK if successful, -1 or -errno if there was a problem.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_OS_update_flash2(void)
{
    int ret;
    ret = flash_file(UPDATE_OS_DIR HCOM_NX_FS_MONO_RUNTIME_FILENAME, MEADOW_FLASH_PART_SIZE_MONO_RUNTIME, 0x0);
    if (ret)
    {
        return ret;
    }

#if (MEADOW_INCLUDE_CODE_FOR_TESTING_5MB_OF_FLASH > 0)
    // At boot-up this is called. For this testing disable.
    syslog(LOG_MTEST, "Not deleting Meadow.OS.Runtime.bin because testing is active\n");
    return OK;
#endif

    ret = unlink(UPDATE_OS_DIR HCOM_NX_FS_MONO_RUNTIME_FILENAME);
    if (ret)
    {
        return ret;
    }
    hcom_nx_common_utils_host_restart_meadow();
    return 0; // restarts; never actually returns
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_persistent_data_location
 *
 * Description:
 *   Get the location of the OS persistent data in flash memory.  This is one
 *   erase block past the start of the OtA data block.
 *
 * Input Parameters:
 *   None.
 *
 * Returned Value:
 *  Location in flash of the OS persistent data.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
uint32_t hcom_nx_exec_ex_flash_persistent_data_location(void)
{
    // (--) CONSOLIDATE THESE TWO INTO MEADOW_PART_ADDR_OFFSET_OTA_SPACE
    uint32_t location = MEADOW_FLASH_PART_SIZE_MONO_RUNTIME + MEADOW_FLASH_PART_SIZE_OS_UPDATE;
    location += hcom_nx_exec_ex_flash_get_erase_block_size();
    return (location);
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_assert_data_location
 *
 * Description:
 *   Get the location of the assertion data from up_assert in flash memory.
 *   this is 2 erase block past the start of the OtA data block.
 *
 * Input Parameters:
 *   None.
 *
 * Returned Value:
 *  Location in flash of the OS persistent data.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
uint32_t hcom_nx_exec_ex_flash_assert_data_location(void)
{
    // (--) CONSOLIDATE THESE TWO INTO MEADOW_PART_ADDR_OFFSET_OTA_SPACE
    uint32_t location = MEADOW_FLASH_PART_SIZE_MONO_RUNTIME + MEADOW_FLASH_PART_SIZE_OS_UPDATE;
    location += (2 * hcom_nx_exec_ex_flash_get_erase_block_size());
    return (location);
}

/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_write_assertion_data
 *
 * Description:
 *   Write the assertion data to flash.
 *
 * Input Parameters:
 *   data - pointer to the assertion data to be written to flash.
 *   length - amount of the data to be written.
 *
 * Returned Value:
 *  OK if successful, -1 or -errno if there was a problem.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_write_assertion_data(const char *data, uint32_t length)
{
    int result;

    if (data == NULL)
    {
        result = -EINVAL;
    }
    else
    {
        //
        //  The flash is far smaller than 2 GB, so the location and the (capped) length fit in the
        //  signed off_t that the flash write takes.
        //
        uint32_t location = hcom_nx_exec_ex_flash_assert_data_location();
        uint32_t amount_to_write = (length > MEADOW_FLASH_PART_SIZE_ASSERT_DATA) ? MEADOW_FLASH_PART_SIZE_ASSERT_DATA : length;
        result = hcom_nx_exec_ex_flash_write_buffer_to_flash((uint8_t *) data, (off_t) amount_to_write, (off_t) location);
    }

    return (result);
}

// (--) Note this function has no callers
/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_read_assertion_data
 *
 * Description:
 *   Read the assertion data from the last call to up_assert from flash.
 *
 * Input Parameters:
 *   data - Block of memory large enough to hold the assertion data.
 *
 * Returned Value:
 *  OK if successful, -1 or -errno if there was a problem.
 *
 * Assumptions/Limitations:
 *  data must be large enough to hold the assertion data.
 *
 ****************************************************************************/
int hcom_nx_exec_ex_flash_read_assertion_data(uint8_t *data)
{
    int result = OK;

    if (data == NULL)
    {
        result = -EINVAL;
    }
    else
    {
        uint32_t location = hcom_nx_exec_ex_flash_assert_data_location();
        uint32_t pageLocation = location / hcom_nx_exec_ex_flash_get_block_size();
        size_t pagesToRead = MEADOW_FLASH_PART_SIZE_ASSERT_DATA / hcom_nx_exec_ex_flash_get_block_size();

        size_t pagesRead = MTD_BREAD_Proxy(_mtd, pageLocation, pagesToRead, data);
        if (pagesRead != pagesToRead)
        {
            result = -EIO;
        }
    }

    return (result);
}

#if (HCOM_NX_EX_FLASH_SHOW_FLASH_STATS > 0)
/****************************************************************************
 * Name: hcom_nx_exec_ex_flash_syslog_qspi_flash_regions
 *
 * Description:
 *   Mimicking the above code, to output, via syslog, the name, start and size
 *   of each of the external flash's non-file system regions. Also, output
 *   the available flash memory.
 *
 * Based on the above code this is the current use of the top 5MB of flash
 *   Runtime       - Size: 3145728 ( 3072 KB), Offset:0x00000000
 *   Meadow update - Size: 1835008 ( 1792 KB), Offset:0x00300000
 *   OTA State     - Size:    4096 (    4 KB), Offset:0x004c0000
 *   OS Persisted  - Size:    4096 (    4 KB), Offset:0x004c1000
 *   Assert Data   - Size:   32768 (   32 KB), Offset:0x004c2000
 *   Unused        - Size:  221184 (  216 KB), Offset:0x004ca000
 *   File System   - Size:61865984 (60416 KB), Offset:0x00500000
 *
 * Input Parameters:
 *  none.
 *
 * Returned Value:
 *  none.
 *
 * Assumptions/Limitations:
 *  none.
 *
 ****************************************************************************/
void hcom_nx_exec_ex_flash_syslog_qspi_flash_regions(FAR struct mtd_dev_s *mtd)
{
    uint32_t thisOffset = 0;
    uint32_t flashEraseSize;
    uint32_t totalReserved = (MEADOW_FLASH_PART_SIZE_MONO_RUNTIME + MEADOW_FLASH_PART_SIZE_OTHER_RESERVED);
    // uint32_t meadowVersion = meadow_hw_version_get();
    struct mtd_geometry_s geo;

    mtd->ioctl(mtd, MTDIOC_GEOMETRY, (unsigned long) ((uintptr_t) &geo));

    flashEraseSize = geo.erasesize;

    // Segment 0 - Meadow.OS.Runtime.bin
    syslog(LOG_MDIAG, "Runtime       - Size:%8lu (%5lu KB), Offset:0x%08x\n", HCOM_NX_FS_MONO_RAW_PARTITION_SIZE, HCOM_NX_FS_MONO_RAW_PARTITION_SIZE / 1024, thisOffset);

    // Segment 1 - Meadow.OS.Update.bin
    thisOffset += HCOM_NX_FS_MONO_RAW_PARTITION_SIZE;
    syslog(LOG_MDIAG, "Meadow Update - Size:%8lu (%5lu KB), Offset:0x%08x\n", HCOM_NX_FS_NUTTX_UPDATE_SIZE, HCOM_NX_FS_NUTTX_UPDATE_SIZE / 1024, thisOffset);

    // Segment 2 - OTAState
    thisOffset += HCOM_NX_FS_NUTTX_UPDATE_SIZE;
    syslog(LOG_MDIAG, "OTA State     - Size:%8lu (%5lu KB), Offset:0x%08x\n", sizeof(OTAState), sizeof(OTAState) / 1024, thisOffset);

    // Segment 3 - OS Persisted Data
    thisOffset += flashEraseSize;
    syslog(LOG_MDIAG, "OS Persisted  - Size:%8lu (%5lu KB), Offset:0x%08x\n", flashEraseSize, flashEraseSize / 1024, thisOffset);

    // Segment 4 - Assert Data
    // See hcom_nx_exec_ex_flash_persistent_data_location();
    thisOffset += flashEraseSize;
    syslog(LOG_MDIAG, "Assert Data   - Size:%8lu (%5lu KB), Offset:0x%08x\n", HCOM_NX_MAXIMUM_ASSERTION_DATA_SIZE, HCOM_NX_MAXIMUM_ASSERTION_DATA_SIZE / 1024, thisOffset);

    // Segment 5 - Unused flash space
    thisOffset += HCOM_NX_MAXIMUM_ASSERTION_DATA_SIZE;
    syslog(LOG_MDIAG, "Unused        - Size:%8lu (%5lu KB), Offset:0x%08x\n", totalReserved - thisOffset, (totalReserved - thisOffset) / 1024, thisOffset);

    // Segment 6 - available for file system
    // Get the flash chip size based on the hardware version
    uint32_t fileSystemSize = meadow_hw_version_flash_size() - totalReserved;
    thisOffset += (totalReserved - thisOffset);
    syslog(LOG_MDIAG, "File System   - Size:%8lu (%5lu KB), Offset:0x%08x\n", fileSystemSize, fileSystemSize / 1024, thisOffset);
}
#endif // #if (HCOM_NX_EX_FLASH_SHOW_FLASH_STATS > 0)
