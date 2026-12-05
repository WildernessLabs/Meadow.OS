/****************************************************************************
 * espcp_file_system.c
 *
 *   Copyright (C) 2023 Wilderness Labs. All rights reserved.
 *   Author: Mark Stevens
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

#include <syslog.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <debug.h>

#include "espcp_message.h"
#include "espcp_encoders.h"
#include "espcp_shared_enums.h"
#include "espcp_message_dispatcher.h"

#include "espcp_file_system.h"

// #define USE_MEADOW_DEBUG_HELPERS
#include <meadow/meadow_debug_helpers.h>

/****************************************************************************
 * Definitions
 ****************************************************************************/

/**
 * @brief How many bytes should be output per line when dumping a buffer.
 */
#define DEBUG_BYTES_PER_LINE 16

/****************************************************************************
 * Private Types
 ****************************************************************************/

/****************************************************************************
 * Private Data
 ****************************************************************************/

/****************************************************************************
 * Public Data
 ****************************************************************************/

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: espcp_dump_buffer
 *
 * Description:
 *  Output the contents of a buffer to syslog if USE_MEADOW_DEBUG_HELPERS is
 *  defined.
 *
 * Input Parameters:
 *  buffer - Pointer to the buffer to be dumped.
 *  length - Length of the buffer to be dumped.
 *  bytes_per_line - Number of bytes to output per line (default is 16).
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
static void espcp_dump_buffer(uint8_t *buffer, uint32_t length, uint32_t bytes_per_line)
{
#ifdef USE_MEADOW_DEBUG_HELPERS

    if (bytes_per_line == 0)
    {
        bytes_per_line = 16;
    }

    if ((buffer != NULL) && (length > 0))
    {
        // Line looks something like this:
        // "0x00000000: 00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f\n\0"
        //      "0x00000000: " - 12 bytes.
        //      "00 " - 3 bytes per entry on the line.
        //      "\n\0" - 2 bytes for the new line and null terminator.
        // Strictly speaking we are going to allocate one extra byte but
        // this has been left in the code to keep things simple.
        uint32_t max_length = 12 + (bytes_per_line * 3) + 2;
        char *message = (char *) malloc(max_length);

        if (message != NULL)
        {
            MEADOW_TRACE_INFORMATION("Dumping %d bytes of data:\n", length);

            memset(message, 0, max_length);
            char hex[4];
            for (uint32_t index = 0; index < length; index++)
            {
                if ((index % bytes_per_line) == 0)
                {
                    if (index != 0)
                    {
                        MEADOW_TRACE_INFORMATION("%s\n", message);
                        memset(message, 0, max_length);
                    }
                    snprintf(message, max_length, "0x%08x:", index);
                }
                snprintf(hex, sizeof(hex), " %02x", buffer[index]);
                strcat(message, hex);
            }
            if (strlen(message) > 0)
            {
                MEADOW_TRACE_INFORMATION("%s\n", message);
            }
            free(message);
        }
        else
        {
            MEADOW_TRACE_INFORMATION("Dumping %d bytes of data: (failed to allocate message buffer)", length);
        }
    }
    else
    {
        MEADOW_TRACE_INFORMATION("No data to dump.\n");
    }

#endif
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: espcp_file_system_format
 *
 * Description:
 *  Format the ESP32 file system.
 *
 * Input Parameters:
 *  None.
 *
 * Returned Value:
 *  0 if successful, -1 on error.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
int espcp_file_system_format(void)
{
    int result = -1;

    espcp_message_t *message = espcp_create_message_on_heap(espcp_message_types_header, espcp_esp32_interfaces_system, espcp_system_function_file_system_format, espcp_status_codes_completed_ok, espcp_get_next_message_id(), NULL, 0);
    if (message != NULL)
    {
        if (espcp_queue_message(message, true) == espcp_status_codes_completed_ok)
        {
            if (message->status_code == espcp_status_codes_completed_ok)
            {
                result = 0;
            }
        }
        espcp_delete_message_and_payload(message);
    }

    MEADOW_TRACE_INFORMATION("espcp_file_system_format: %s\n", result == 0 ? "Success" : "Failed");

    return (result);
}

/****************************************************************************
 * Name: espcp_file_system_read_file
 *
 * Description:
 *  Read the contents of the file and place the data in the buffer.
 *
 * Input Parameters:
 *  name - Name of the file to read.
 *  length - Pointer to a signed integer to hold the number of bytes
 *           retrieved.
 *
 * Returned Value:
 *  Pointer to an array holding the contents of the file or NULL if there
 *  was a problem.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
uint8_t *espcp_file_system_read_file(char *name, int32_t *length)
{
    uint8_t *result = NULL;
    int32_t amountRead = 0;

    if ((name != NULL) && (length != NULL))
    {
        espcp_file_name_and_contents_t fileDetails;
        fileDetails.name = name;
        fileDetails.contents = NULL;
        fileDetails.contents_length = 0;
        uint32_t payloadLength = espcp_file_name_and_contents_buffer_size(&fileDetails);
        uint8_t *payload = (uint8_t *) malloc(payloadLength);
        if (payload != NULL)
        {
            espcp_encode_file_name_and_contents(&fileDetails, payload);
            espcp_message_t *message = espcp_create_message_on_heap(espcp_message_types_header, espcp_esp32_interfaces_system, espcp_system_function_file_system_read_file, espcp_status_codes_completed_ok, espcp_get_next_message_id(), payload, payloadLength);

            if (message != NULL)
            {
                if (espcp_queue_message(message, true) == espcp_status_codes_completed_ok)
                {
                    if (message->status_code == espcp_status_codes_completed_ok)
                    {
                        espcp_file_name_and_contents_t *data = espcp_extract_file_name_and_contents(message->payload, message->payload_length);
                        if (data != NULL)
                        {
                            //
                            //  The length comes from the ESP32 and is returned through a signed
                            //  int32_t, so a length that does not fit is treated as a failed read.
                            //
                            if (data->contents_length <= INT32_MAX)
                            {
                                amountRead = (int32_t) data->contents_length;
                                result = data->contents;
                            }
                            else
                            {
                                syslog(LOG_ERR, "espcp_file_system_read_file: Length %" PRIu32 " of file '%s' is too large.\n", data->contents_length, name);
                                free(data->contents);
                            }
                            free(data->name);
                            free(data);
                        }
                    }
                }
                espcp_delete_message_and_payload(message);
            }
            else
            {
                free(payload);
            }
        }
        *length = amountRead;
        MEADOW_TRACE_INFORMATION("espcp_file_system_read_file: Read %" PRId32 " bytes from file '%s'\n", *length, name);
        espcp_dump_buffer(result, amountRead, DEBUG_BYTES_PER_LINE);
    }
    else
    {
        syslog(LOG_ERR, "espcp_file_system_read_file: Invalid parameters.\n");
    }

    return (result);
}

/****************************************************************************
 * Name: espcp_file_system_write_file
 *
 * Description:
 *  Write the data in the buffer to the specified file.
 *
 * Input Parameters:
 *  name - Name of the file to write.
 *  buffer - Buffer holding the data to be written.
 *  length - Number of bytes to write.
 *
 * Returned Value:
 *  0 for success, -1 on failure.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
int espcp_file_system_write_file(char *name, uint8_t *buffer, uint32_t length)
{
    int result = -1;
    espcp_message_t *message = NULL;

    if ((name != NULL) && (buffer != NULL))
    {
        espcp_file_name_and_contents_t fileDetails;
        fileDetails.name = name;
        fileDetails.contents = buffer;
        fileDetails.contents_length = length;
        uint32_t payloadLength = espcp_file_name_and_contents_buffer_size(&fileDetails);
        uint8_t *payload = (uint8_t *) malloc(payloadLength);
        if (payload != NULL)
        {
            espcp_encode_file_name_and_contents(&fileDetails, payload);
            message = espcp_create_message_on_heap(espcp_message_types_header, espcp_esp32_interfaces_system, espcp_system_function_file_system_write_file, espcp_status_codes_completed_ok, espcp_get_next_message_id(), payload, payloadLength);

            if (message != NULL)
            {
                if (espcp_queue_message(message, true) == espcp_status_codes_completed_ok)
                {
                    result = message->status_code == espcp_status_codes_completed_ok ? 0 : -1;
                }
                espcp_delete_message_and_payload(message);
            }
            else
            {
                free(payload);
            }
        }
    }

    MEADOW_TRACE_INFORMATION("espcp_file_system_write_file: %s\n", result == 0 ? "Success" : "Failed");

    return (result);
}

/****************************************************************************
 * Name: espcp_file_system_delete_file
 *
 * Description:
 *  Delete the file from the file system.
 *
 * Input Parameters:
 *  name - Name of the file to delete.
 *
 * Returned Value:
 *  0 on success, -ENOENT if the file did not exist, -1 on any other error.
 *
 * Assumptions/Limitations:
 *  None
 *
 ****************************************************************************/
int espcp_file_system_delete_file(char *name)
{
    int result = -1;
    espcp_message_t *message = NULL;

    if (name != NULL)
    {
        espcp_file_details_t fileDetails;
        fileDetails.name = name;
        uint32_t payloadLength = espcp_file_details_buffer_size(&fileDetails);
        uint8_t *payload = (uint8_t *) malloc(payloadLength);
        if (payload != NULL)
        {
            espcp_encode_file_details(&fileDetails, payload);
            message = espcp_create_message_on_heap(espcp_message_types_header, espcp_esp32_interfaces_system, espcp_system_function_file_system_delete_file, espcp_status_codes_completed_ok, espcp_get_next_message_id(), payload, payloadLength);

            if (message != NULL)
            {
                if (espcp_queue_message(message, true) == espcp_status_codes_completed_ok)
                {
                    switch (message->status_code)
                    {
                        case espcp_status_codes_completed_ok:
                            result = 0;
                            break;
                        case espcp_status_codes_file_not_found:
                            result = -ENOENT;
                            break;
                        default:
                            result = -1;
                            break;
                    }
                }
                espcp_delete_message_and_payload(message);
            }
            else
            {
                free(payload);
                result = -ENOMEM;
            }
        }
    }

    MEADOW_TRACE_INFORMATION("espcp_file_system_delete_file: %s\n", result == 0 ? "Success" : "Failed");

    return (result);
}

/****************************************************************************
 * Name: espcp_file_system_list_files
 *
 * Description:
 *  Get the list of files on the file system.
 *
 * Input Parameters:
 *  None.
 *
 * Returned Value:
 *  Pointer to a espcp_file_system_info_t object holding information about
 *  the files on the file system.
 *
 *  NULL if there was a problem.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
espcp_file_system_info_t *espcp_file_system_list_files(void)
{
    espcp_file_system_info_t *result = NULL;
    espcp_message_t *message = NULL;

    message = espcp_create_message_on_heap(espcp_message_types_header, espcp_esp32_interfaces_system, espcp_system_function_file_system_list_files, espcp_status_codes_completed_ok, espcp_get_next_message_id(), NULL, 0);

    if (message != NULL)
    {
        if (espcp_queue_message(message, true) == espcp_status_codes_completed_ok)
        {
            espcp_file_name_list_t *files = espcp_extract_file_name_list(message->payload);
            if (files != NULL)
            {
                result = (espcp_file_system_info_t *) malloc(sizeof(espcp_file_system_info_t));
                if (result != NULL)
                {
                    memset(result, 0, sizeof(espcp_file_system_info_t));
                    //
                    //  The number of files is supplied by the ESP32.  Each entry takes at
                    //  least a string terminator and a 16 bit length, so it cannot be
                    //  larger than the data that was actually received.
                    //
                    uint32_t minimum_entry_size = 1 + sizeof(uint16_t);
                    uint32_t number_of_files = files->number_of_files;
                    if (number_of_files > (files->file_details_length / minimum_entry_size))
                    {
                        number_of_files = files->file_details_length / minimum_entry_size;
                    }

                    if (number_of_files > 0)
                    {
                        result->files = (espcp_file_system_file_info_t *) calloc(number_of_files, sizeof(espcp_file_system_file_info_t));
                        if (result->files != NULL)
                        {
                            uint8_t *buffer = files->file_details;
                            uint8_t *end = files->file_details + files->file_details_length;
                            for (uint32_t index = 0; index < number_of_files; index++)
                            {
                                if ((end - buffer) < (ptrdiff_t) minimum_entry_size)
                                {
                                    break;
                                }

                                espcp_file_details_t *file = espcp_extract_file_details(buffer, (uint32_t) (end - buffer));
                                if (file == NULL)
                                {
                                    break;
                                }

                                //
                                //  An empty name is extracted as NULL.
                                //
                                uint32_t name_length = (file->name != NULL) ? strlen(file->name) : 0;
                                result->files[index].name = file->name;
                                result->files[index].length = file->length;
                                result->number_of_files++;
                                free(file);
                                buffer += name_length + 1 + sizeof(uint16_t);
                            }
                        }
                    }
                }
                free(files->file_details);
                free(files);
            }
        }
        espcp_delete_message_and_payload(message);
    }

    return (result);
}

/****************************************************************************
 * Name: espcp_file_system_info_dispose
 *
 * Description:
 *  Dispose of an espcp_file_system_info_t object and the associated file
 *  names.  This will also dispose of the info object itself.
 *
 * Input Parameters:
 *  info - Pointer to a espcp_file_system_info_t object.
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
void espcp_file_system_info_dispose(espcp_file_system_info_t *info)
{
    if (info != NULL)
    {
        if (info->number_of_files > 0)
        {
            for (int index = 0; index < info->number_of_files; index++)
            {
                free(info->files[index].name);
            }
            free(info->files);
        }
        free(info);
    }
}