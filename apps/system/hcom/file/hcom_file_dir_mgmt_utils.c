/****************************************************************************
 * \apps\examples\hcom\file\hcom_dir_mgmt_utils.c
 *
 *   Copyright (C) 2023 Wilderness Labs. All rights reserved.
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

// This module contains utilities to support adding subdirectories to Meadow.OS
// This will resolve Meadow_Issues #320 Add HCOM support for "current directory"

// The situation before adding subdirectories is that all files have been
// placed in the '/meadow0' directory and the CLI just sends the bare file name
// which has been assumed to be written to the /meadow0/ device.
//
// The following rules will be followed:
// 1. All reads or writes sent with just a bare file name will default to using
//     /meadow0/. The intent is to support the existing CLIv1 behavior, without
//     changes to it.
// 2. All file writes or reads for the SD-Card must begin with /sdcard/.
// 3. Files prepended with a '/' (e.g. '/filename' or './filename') will
//     considered an error. Also, a single '/' character or a string
//     containing '/text/' will be considered an error, even though these
//     would be useful to inspect the file systems root.
// 4. Files downloaded to subdirectory must be in this format
//      '/meadow0/dir/filename' or '/sdcard/dir/filename'
// 5. There is a limit of 6 nested subdirectories, not counting /meadow0.
// 6. For writing files, if the directory or directories don't exist, they will
//      automatically be created.
// 7. When a file is delete all lower, empty directories will automatically be
//      deleted.
// 8. Reads from a non-existing directory will return an error.

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include "../hcom_common.h"
#include <meadow/hcom_protocol.h>
#include <meadow/hcom_dnld_shared.h>
#include <meadow/meadow_os.h>
#include <meadow/meadow_extended_errno.h>

#include <sys/stat.h>
#include <sys/ioctl.h>
#include <nuttx/fs/fs.h>
#include <syslog.h>

#if defined(CONFIG_DIR_MGMT_TESTS)
    #pragma message "(--) dir_mgmt_utils.c"
#endif

// #pragma GCC optimize("O0")    // Prevent compiler from changing the code

#define HCOM_FILE_DIR_OUTPUT_TO_SYSLOG (1)

// The following deal with testing subdirectory support
#define MEADOW_FILE_SUBDIR_PREPEND_MEADOW_STR ("/meadow0/")
#define MEADOW_FILE_SUBDIR_PREPEND_MEADOW_LEN (strlen(MEADOW_FILE_SUBDIR_PREPEND_MEADOW_STR))
#define MEADOW_FILE_SUBDIR_PREPEND_SDCARD_STR ("/sdcard/")
#define MEADOW_FILE_SUBDIR_PREPEND_SDCARD_LEN (strlen(MEADOW_FILE_SUBDIR_PREPEND_SDCARD_STR))

/****************************************************************************
 * Private Data
 ****************************************************************************/

static hcom_dnld_shared_t *_dnldShared;

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

/****************************************************************************
 * Public Types
 ****************************************************************************/

/****************************************************************************
 * Private Functions
 ****************************************************************************/
// This function will return the depth of subdirectories in the file name.
static uint32_t find_pathname_element_count(const char *pathName, size_t strLen)
{
    // Allocate a modifiable version of the string for tokenizing
    char *pathNameTemp = malloc(strLen + 1);
    if (pathNameTemp == NULL)
    {
        syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
        return 0;
    }
    strcpy(pathNameTemp, pathName);

    // Count the number of '/' characters to give an indication of the subdir
    // depth
    uint32_t elementCount = 0;
    char *savePtr;
    char *token = strtok_r(pathNameTemp, "/", &savePtr);

    while (token != NULL)
    {
        elementCount++;
        token = strtok_r(NULL, "/", &savePtr);
    }

    free(pathNameTemp);

    return elementCount;
}

#if defined(CONFIG_DIR_MGMT_TESTS)
//============================================================================
// This function will check the received path/file name and categorize it and
char *hcom_file_dir_mgmt_find_category(enum hcom_file_msg_cat_e cat)
{
    switch (cat)
    {
        case pathnameNotUsed:
            return "pathnameNotUsed";
        case pathnameInvalid:
            return "pathnameInvalid";
        case pathnameInvalidNoSlash:
            return "pathnameInvalidNoSlash";
        case pathnameInvalidSlash:
            return "pathnameInvalidSlash";
        case pathnameOriginal:
            return "pathnameOriginal";
        case pathnameMeadow:
            return "pathnameMeadow";
        case pathnameSdcard:
            return "pathnameSdcard";
        case pathnameSingleSlash:
            return "pathnameSingleSlash";
        case pathnameSlashSlash:
            return "pathnameSlashSlash";
        default:
            return "Not categorized";
    }

    return "Not categorized";
}
#endif

//============================================================================
// This function will check the received path/file name and categorize it and
// determine if the format is valid. This way the remaining steps will know
// what they are dealing with. Valid file names are:
// 'filename', '/meadow0/filename', '/meadow0/dir1/dir2/filename', '/'
//
// These are illegal formats:
// '/filename' - has leading '/'
// /dirname/filename/ - missing leading '/meadow0'
// endExpectFileName: true = pathname no ending '/', false = ending '/' needed
static enum hcom_file_msg_cat_e hcom_dir_mgmt_categorize_pathname(const char *pathName, size_t strLen, uint32_t *pathNameElements, bool endExpectFileName)
{
    *pathNameElements = 0;

    // Is this a simple filename (i.e. no '/')
    if (memchr(pathName, '/', strLen) == NULL)
    {
        // No '/' in file name, this is like original file naming scheme for
        // download
        if (endExpectFileName)
        {
            *pathNameElements = 2; // 2 includes '/meadow0' and file name
        }
        else
        {
            *pathNameElements = 0; // For file list there's no file name
        }

        return pathnameOriginal;
    }
    else if (memcmp(MEADOW_FILE_SUBDIR_PREPEND_MEADOW_STR, pathName, MEADOW_FILE_SUBDIR_PREPEND_MEADOW_LEN) == 0)
    {
        // '/meadow0/' found. If this is for file download it cannot end in '/',
        // it must end with a file name. However, if this being called for a file
        // list it must end in '/'.
        if (endExpectFileName)
        {
            // Ends without file name
            if (pathName[strLen - 1] == '/')
            {
                return pathnameInvalidSlash;
            }
        }
        else
        {
            // Ends with something beside '/'
            if (pathName[strLen - 1] != '/')
            {
                return pathnameInvalidNoSlash;
            }
        }

        *pathNameElements = find_pathname_element_count(pathName, strLen);
#if defined(CONFIG_DIR_MGMT_TESTS)

        syslog(2, "%s@%d-Directory-pathname for Meadow found, path name:'%s'\n", __FILE__, __LINE__, pathName);
#endif
        return pathnameMeadow;
    }

#if defined(CONFIG_STM32_SDMMC2)
    else if (memcmp(MEADOW_FILE_SUBDIR_PREPEND_SDCARD_STR, pathName, MEADOW_FILE_SUBDIR_PREPEND_SDCARD_LEN) == 0)
    {
        meadow_configuration_t *config = meadow_os_deep_copy_config();
        bool sdcardSupported = (config != NULL) && (config->sd_storage_supported != 0);
        meadow_os_config_free_resources(config);

        if (sdcardSupported)
        {
            // '/sdcard/' found, If this is for file download it cannot end in '/',
            // it must end with a file name. However, if this being called for a file
            // list it must end in '/'.
            if (endExpectFileName)
            {
                // Ends without file name
                if (pathName[strLen - 1] == '/')
                {
                    return pathnameInvalidSlash;
                }
            }
            else
            {
                // Ends with something beside '/'
                if (pathName[strLen - 1] != '/')
                {
                    return pathnameInvalidNoSlash;
                }
            }

            *pathNameElements = find_pathname_element_count(pathName, strLen);
    #if defined(CONFIG_DIR_MGMT_TESTS)
            syslog(2, "-->%s@%d-Directory-pathname for SDCard found at path name:'%s'\n", __FILE__, __LINE__, pathName);
    #endif
            return pathnameSdcard;
        }
        else
        {
    #if defined(CONFIG_DIR_MGMT_TESTS)
            syslog(LOG_MTEST, "SDCard not configured for use\n");
    #endif
            return pathnameSdcardNoConfig;
        }
    }
#endif // CONFIG_STM32_SDMMC2

    // The following 2 path names ('/' and '/text/') where originally thought to
    // be needed, but have been changed to be considered errors. This means that
    // only '/meadow0', '/meadow0/' and '/sdcard', /sdcard/ are available to the
    // HCOM user. Some existing code was left for possible future use.
    else if (strLen == 1 && pathName[0] == '/')
    {
        // At this time this is considered an error.
#if defined(CONFIG_DIR_MGMT_TESTS)
        syslog(2, "-->%s@%d-Directory-invalid path name:'%s'\n", __FILE__, __LINE__, pathName);
#endif
        return pathnameSingleSlash; // Starts with '/' or '/dev'

                                    // The following code was left for possible future use.
        // Found a single '/', only useful for file list to see devices etc.
        // if(endExpectFileName)
        // {
        //   return pathnameInvalidNoSlash;
        // }
        // else
        // {
        //   *pathNameElements = 1;      // One is kind of correct
        //   return pathnameSingleSlash;
        // }
    }
    else if (pathName[0] == '/' && pathName[strLen - 1] == '/')
    {
        // Not /meadow0/ or /sdcard/ but starts with '/' and ends with '/'
        // At this time this is considered an error.
#if defined(CONFIG_DIR_MGMT_TESTS)
        syslog(2, "-->%s@%d-Directory-invalid path name:'%s'\n", __FILE__, __LINE__, pathName);
#endif
        return pathnameSlashSlash; // Starts with '/anytext/'

                                   // The following code was left for possible future use.
        // Found '/pathname/', this maybe used in the future for file list (e.g. /dev/)
        // if(endExpectFileName)
        // {
        //   return pathnameInvalidNoSlash;
        // }
        // else
        // {
        //   *pathNameElements = find_pathname_element_count(pathName, strLen);
        //   return pathnameSlashSlash;
        // }
    }
    else
    {
#if defined(CONFIG_DIR_MGMT_TESTS)
        syslog(2, "-->%s@%d-Directory-invalid path name:'%s'\n", __FILE__, __LINE__, pathName);
#endif
        return pathnameInvalid;
    }

    // Lots of other reasons, upper/lower case, spelling.... Wish I knew them
    // all above mostly looking for the positive reasons to allow processing.
#if defined(CONFIG_DIR_MGMT_TESTS)
    syslog(1, "-->%s@%d-Directory-invalid path name:'%s'\n", __FILE__, __LINE__, pathName);
#endif
    // Lots of reasons, upper/lower case, spelling.... Wish I knew them all
    // The above is only looking for the positive reasons to allow processing.
    return pathnameInvalid;
}

//=====================================================================
// File name processing. This is the entry point for all downloads, deletes
// etc.
static int hcom_dir_mgmt_eval_build_pathname(hcom_dnld_shared_t *dnldShared, char *pathNameStr, size_t fileNameLength, bool endExpectFileName)
{
    enum hcom_file_msg_cat_e catType;
    uint32_t pathNameElements;
    size_t dnldFileAndPathLen;
    char *hostMsg = NULL;

    // Make sure shared version available
    _dnldShared = dnldShared;

    // Allocated + space for string terminating NULL
    dnldShared->dnldOrigPathName = malloc(fileNameLength + 1);
    if (dnldShared->dnldOrigPathName == NULL)
    {
        syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
        return -ENOMEM;
    }

    // Continue to populate shared download struct with file information
    strcpy(dnldShared->dnldOrigPathName, pathNameStr);

    // There are 3 valid path name formats.
    // 1. A simple file name, with just a file name, nothing else.
    // 2. A path name beginning with '/meadow0/'
    // 3. A path name beginning with '/sdcard/'
    // This call will categorize as one of the above or error. It is assumes
    // that the last '/' signifies the start of the file name, unless it is
    // a 'file list' command.
    catType = hcom_dir_mgmt_categorize_pathname(dnldShared->dnldOrigPathName, fileNameLength, &pathNameElements, endExpectFileName);

    // Check the number of elements included all levels.
    if (pathNameElements > HCOM_FILE_DNLD_MAX_NUMB_DIR_ELEMENTS)
    {
        syslog(LOG_ERR, "%s@%d-subdirectories limited to %u, found %lu\n", __FILE__, __LINE__, HCOM_FILE_DNLD_MAX_NUMB_USER_SUBDIRS, pathNameElements - HCOM_FILE_DNLD_MANDATORY_DIR_ELEMENTS);

        hostMsg = malloc(HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH);
        if (hostMsg == NULL)
        {
            syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
            return -ENOMEM; // No Memory
        }

        snprintf_chk(hostMsg, HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH, "Maximum subdirectory levels %lu, request contained %lu\n", HCOM_FILE_DNLD_MAX_NUMB_USER_SUBDIRS, pathNameElements - HCOM_FILE_DNLD_MANDATORY_DIR_ELEMENTS);
        hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, hostMsg, __FILE__, __LINE__);

        free(hostMsg);
        return -EMEADOW_PATH_SUBDIR_DEPTH; // Too many subdirectories
    }

    // Preallocate memory as needed either for the full file name or
    // error message to host.
    // The error messages will free the memory before returning. The full
    // path name will be freed after the file has been processed.
    if (catType == pathnameOriginal)
    {
        // A file name based on the original naming convention needs
        // to have '/meadow0/' prepended to the filename.
        // (e.g. /meadow0/filename.ext).
        dnldFileAndPathLen = strlen(dnldShared->dnldOrigPathName) + MEADOW_FILE_SUBDIR_PREPEND_MEADOW_LEN + 2; // Room for '/' + NULL

        dnldShared->dnldFullPathName = malloc(dnldFileAndPathLen + 1);
        if (dnldShared->dnldFullPathName == NULL)
        {
            syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
            return -ENOMEM;
        }
    }
    else if (catType == pathnameMeadow || catType == pathnameSdcard)
    {
        // The '/meadow0/' or '/sdcard/' is already part of the string, so allocate
        // as provided plus room for null.
        dnldShared->dnldFullPathName = malloc(fileNameLength + 1);
        if (dnldShared->dnldFullPathName == NULL)
        {
            syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
            return -ENOMEM;
        }
    }
    else
    {
        // All other categories are currently considered errors. So we need
        // a buffer for the error message.
        hostMsg = malloc(HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH);
        if (hostMsg == NULL)
        {
            syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
            return -ENOMEM; // No Memory
        }
    }

    //-------------------------------------------------------------------------
    // This switch statement will process each category type as needed. For
    // bad categories, a message will be sent to the host.
    // MEADOW.REBASE - There is a lot of room in the following code for
    // refactoring.
    switch (catType)
    {
        case pathnameOriginal:
            {
                // The following code is for the original file naming scheme. This is
                // where the file name is sent without any path information.
                // A file name based on the original naming convention needs to have
                // '/meadow0/' prepended to the filename as the desired directory was
                // always /meadow0, thus treating it as if a CLIv1 command.
                // (e.g. convert 'filename.ext' to '/meadow0/filename.ext').
                dnldFileAndPathLen = strlen(dnldShared->dnldOrigPathName) + MEADOW_FILE_SUBDIR_PREPEND_MEADOW_LEN + 2; // Room for '/' + NULL

                // Prepend '/meadow0/' the file name in the prepared location
                snprintf_chk(dnldShared->dnldFullPathName, dnldFileAndPathLen, "%s/%s", MONO_MEADOW_FILE_SYSTEM_MOUNTED_NAME, dnldShared->dnldOrigPathName);
                break;
            }

        case pathnameMeadow:
            {
                // The '/meadow0/ is already here so just copy the name, null and all.
                strcpy(dnldShared->dnldFullPathName, dnldShared->dnldOrigPathName);
                break;
            }

        case pathnameSdcard:
            {
                // '/sdcard/ is there so just copy the name, null and all.
                strcpy(dnldShared->dnldFullPathName, dnldShared->dnldOrigPathName);
                break;
            }

        // The remaining cases are considered errors and will send an error
        // message to the CLI.
        case pathnameSdcardNoConfig:
            {
                syslog(LOG_ERR, "%s@%d-pathname '%s' but, SDCard not configured\n", __FILE__, __LINE__, dnldShared->dnldOrigPathName);

                snprintf_chk(hostMsg, HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH, "Path name '%s' is valid, but not configured\n", dnldShared->dnldOrigPathName);
                hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, hostMsg, __FILE__, __LINE__);

                free(hostMsg);
                return -EMEADOW_PATH_INVALID_CONFIG; // Invalid pathname
            }

        case pathnameInvalid:
            {
                syslog(LOG_ERR, "%s@%d-pathname '%s' is invalid\n", __FILE__, __LINE__, dnldShared->dnldOrigPathName);

                snprintf_chk(hostMsg, HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH, "Path name '%s' is invalid\n", dnldShared->dnldOrigPathName);
                hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, hostMsg, __FILE__, __LINE__);

                free(hostMsg);
                return -EMEADOW_PATH_INVALID; // Invalid pathname
            }

        // These 2 cases are not currently supported.
        case pathnameInvalidNoSlash:
        case pathnameInvalidSlash:
            {
                syslog(LOG_ERR, "%s@%d-pathname '%s' invalid, %s ending '/'\n", __FILE__, __LINE__, dnldShared->dnldOrigPathName, catType == pathnameInvalidSlash ? "has" : "missing");

                snprintf_chk(hostMsg, HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH, "Path name '%s' is invalid, %s ending '/'\n", dnldShared->dnldOrigPathName, catType == pathnameInvalidSlash ? "has" : "missing");

                hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, hostMsg, __FILE__, __LINE__);

                free(hostMsg);
                return -EMEADOW_PATH_SLASHS; // Problem with '/' in pathname
            }

        default:
            {
                syslog(LOG_ERR, "%s@%d-Unhandled pathname category: %d\n", __FILE__, __LINE__, catType);

                snprintf_chk(hostMsg, HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH, "Path name '%s' couldn't be parsed\n", dnldShared->dnldOrigPathName);

                hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, hostMsg, __FILE__, __LINE__);

                free(hostMsg);
                return -EMEADOW_PATH_UNKNOWN; // Bad argument
            }
    }

    // Only valid entries reach here.
    dnldShared->dnldRqstCat = catType;

    // Save number of elements in pathname.
    dnldShared->dnldPathNameEleCount = pathNameElements;

    return OK;
}

/****************************************************************************
 * Public Functions
 ***************************************************************************/
// This public function will parse the information from the request and save it
// as needed in the hcom_dnld_shared_t structure.
//
// The 'isFileMsgType' bool determines if the received messages used the
// 'HcomProtoFileMsg_t' or 'HcomProtoTextMsg_t' struct to send the path name.
//
// The 'endExpectFileName' bool determines if the CLI provided pathname
// information ending in 'dir/filename' or '.../directory/'. Both are legal.
// It depends on the type of request. A file list request doesn't contain a
// a file name, therefore, it's last character must be '/'. Where as a file
// download must end in a file name, so the last character cannot be '/'.
int hcom_host_process_init_hcom_dnld_share(hcom_dnld_shared_t *dnldShared, const HcomProtoHdrMsg_t *hdrMsg, const size_t packetSize, bool isFileMsgType, bool endExpectFileName)
{
    int ret;
    char *pathName;
    size_t pathNameLength;

    // Ensure any unremoved information is gone
    hcom_dir_mgmt_free_file_info(dnldShared);

#if defined(CONFIG_DIR_MGMT_TESTS)
    syslog(LOG_MTEST, "===> %s@%d-Populating dnldShared information\n", __FILE__, __LINE__);
#endif

    if (isFileMsgType)
    {
        pathNameLength = packetSize - HCOM_PROTOCOL_FILE_MSG_LENGTH;
    }
    else
    {
        pathNameLength = packetSize - HCOM_PROTOCOL_TEXT_MSG_LENGTH;
    }

    pathName = malloc(pathNameLength + 1);
    if (pathName == NULL)
    {
        syslog(LOG_ERR, "%s@%d-allocation failed\n", __FILE__, __LINE__);

        return -ENOMEM;
    }

    // Note: isFileMsgType is only true based for a few request types. These are
    // 3 for stm32f7 and for 1 for ESP32.
    if (isFileMsgType)
    {
        HcomProtoFileMsg_t *fileMsg = (HcomProtoFileMsg_t *) hdrMsg;
        memcpy(pathName, fileMsg->fileInfo.fileName, pathNameLength);
    }
    else
    {
        HcomProtoTextMsg_t *textMsg = (HcomProtoTextMsg_t *) hdrMsg;
        memcpy(pathName, textMsg->textData, pathNameLength);
    }

    pathName[pathNameLength] = '\0'; // Make into C string

#if defined(CONFIG_DIR_MGMT_TESTS)
    if (isFileMsgType)
        syslog(2, "===> %s@%d-Populating dnldShared, FileType? Yes, FileName:%s\n", __FILE__, __LINE__, pathName);
    else
        syslog(2, "===> %s@%d-Populating dnldShared, FileType? No\n", __FILE__, __LINE__);
#endif

    // Construct the proper full path file name
    // Note: This call will allocate memory for all successfully parsed
    // commands, therefore, this must be considered after this point.
    // It returns a negative value on error.
    ret = hcom_dir_mgmt_eval_build_pathname(dnldShared, pathName, pathNameLength, endExpectFileName);
    if (ret < 0)
    {
        syslog(1, "%s@%d-Eval pathname: '%s', ret:%d, errno:%d\n", __FILE__, __LINE__, pathName, ret, errno);
    }

    free(pathName);
    return ret;
}

//===========================================================================
// This function will add any missing directories needed to write the file
// being added
int hcom_dir_mgmt_check_and_add_subdir(hcom_dnld_shared_t *dnldShared)
{
    int ret;
    struct stat statBuf;
    struct stat *pStatBuf;
    char *savePtr;
    char *token;
    char *delimiterOffset;
    uint32_t tokenCount;
    int dirLevel;
    int dirOffset[dnldShared->dnldPathNameEleCount + 1];

    pStatBuf = &statBuf;

    // Allocate a modifiable version of the string
    char *fullFileNamePath = malloc(strlen(dnldShared->dnldFullPathName) + 1);
    if (fullFileNamePath == NULL)
    {
        syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
        return -ENOMEM;
    }

    strcpy(fullFileNamePath, dnldShared->dnldFullPathName);

    token = strtok_r(fullFileNamePath, "/", &savePtr);
    dirOffset[0] = 0;
    tokenCount = 0;

    // This loop will tokenize the directories and filename. We don't really
    // care about the tokens, we want the side-effect of this operation which
    // removes the tokens from the original pathname and replaces them with
    // nulls. This allows us to find the offsets of theses "gaps" and then
    // rebuild the directory path one element at a time in the next step.
    while (token != NULL)
    {
        tokenCount++;
        token = strtok_r(NULL, "/", &savePtr);
        dirOffset[tokenCount] = (token - fullFileNamePath);
    }

    // fullFileNamePath now contains all the subdirectory elements as NULL
    // separated C strings.
    // This loop will replace 1 NULL with a '/' on each pass to eventually
    // reconstruct the entire path. As each element is added, stat() will
    // determine if this element exist. if not it will be created.
    // The number of directories is 1 less than the number of elements, so we -1.
    for (dirLevel = 0; dirLevel < dnldShared->dnldPathNameEleCount - 1; dirLevel++)
    {
        delimiterOffset = fullFileNamePath + dirOffset[dirLevel];

        if (dirLevel != 0)
        {
            // Restore the token ()'/') for next element
            *(delimiterOffset - 1) = '/';
        }

        ret = stat(fullFileNamePath, pStatBuf);
        if (ret < 0)
        {
            // No Entry?
            if (errno == ENOENT)
            {
                // Make the missing directory
                // 0644 owner has read and write permission, group and others read
                // 0777 everyone has read write and execute permission.
                ret = mkdir(fullFileNamePath, 0777);
                if (ret < 0)
                {
                    syslog(LOG_ERR, "%s@%d-mkdir of '%s' failed with, ret:%d, errno:%d\n", __FILE__, __LINE__, fullFileNamePath, ret, errno);

                    char *hostMsg = malloc(HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH);
                    if (hostMsg == NULL)
                    {
                        syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
                        free(fullFileNamePath);
                        return -ENOMEM;
                    }

                    snprintf_chk(hostMsg, HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH, "Create directory '%s' failed, ret:%d, errno:%d\n", fullFileNamePath, ret, errno);
                    hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, hostMsg, __FILE__, __LINE__);
                    free(hostMsg);
                    free(fullFileNamePath);

                    return ret;
                }

                // Don't move to next directory, re-evaluate this new one, then move
                // forward.
                dirLevel--;
                continue;
            }

            // Some failure other than "doesn't exist yet" -- nothing to recover,
            // report it and give up.
            syslog(LOG_ERR, "%s@%d-Error from stat() call, ret:%d, errno:%d\n", __FILE__, __LINE__, ret, errno);
            free(fullFileNamePath);
            return ret;
        }

        // stat() succeeded, the entry exists. Every element this loop walks
        // must be a directory (the filename itself is handled separately, by
        // the caller, once this function returns) -- if it isn't, that's an
        // error.
        if (!S_ISDIR(statBuf.st_mode))
        {
            // All entries must be a directory, if not, it's an error
            char *hostMsg = malloc(HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH);
            if (hostMsg == NULL)
            {
                syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
                free(fullFileNamePath);
                return -ENOMEM;
            }

            snprintf_chk(hostMsg, HCOM_MED_SHORT_HOST_STRING_BUFF_LENGTH, "Pathname '%s' is invalid, last element not a directory\n", fullFileNamePath);
            hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_ERROR, 0, hostMsg, __FILE__, __LINE__);
            free(hostMsg);
            free(fullFileNamePath);
            return -ENOTDIR;
        }

#if defined(CONFIG_DIR_MGMT_TESTS)
        syslog(LOG_MTEST, "===> %s@%d- Searching FS found '%s' which is:\n", __FILE__, __LINE__, fullFileNamePath);

        if (S_ISREG(statBuf.st_mode))
            syslog(LOG_MTEST, "type: File\n");
        else if (S_ISDIR(statBuf.st_mode))
            syslog(LOG_MTEST, "type: Directory\n");
        else if (S_ISCHR(statBuf.st_mode))
            syslog(LOG_MTEST, "type: Character driver\n");
        else if (S_ISBLK(statBuf.st_mode))
            syslog(LOG_MTEST, "type: Block driver\n");
        else if (S_ISMQ(statBuf.st_mode))
            syslog(LOG_MTEST, "type: Message queue\n");
        else if (S_ISSEM(statBuf.st_mode))
            syslog(LOG_MTEST, "type: Named semaphore\n");
        else if (S_ISSHM(statBuf.st_mode))
            syslog(LOG_MTEST, "type: Shared memory\n");
        else if (S_ISSOCK(statBuf.st_mode))
            syslog(LOG_MTEST, "type: Socket\n");
        else if (S_ISMTD(statBuf.st_mode))
            syslog(LOG_MTEST, "type: Named MTD driver\n");
        else if (S_ISLNK(statBuf.st_mode))
            syslog(LOG_MTEST, "type: Symbolic link\n");
        else
            syslog(LOG_MTEST, "type: Unknown\n");

        usleep(30 * 1000);
#endif
    }

    free(fullFileNamePath);
    return OK;
}
