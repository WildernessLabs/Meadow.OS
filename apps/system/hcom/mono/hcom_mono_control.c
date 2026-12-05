/****************************************************************************
 * apps/system/hcom/mono/hcom_mono_control.c
 *
 *   Copyright (C) 2020-2026 Wilderness Labs. All rights reserved.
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

// This module controls the execution of mono

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include "../hcom_common.h"

#include <nuttx/sched.h>
#include <sys/wait.h>

#include <meadow/hcom_protocol.h>
#include <meadow/hcom_bbreg_defn.h>
#include <meadow/hcom_shared_common.h>
#include <meadow/hcom_upd_shared.h>
#include <meadow/meadow_hw_version.h>
#include <meadow/meadow_os.h>
#include <meadow/meadow_apps_core_share.h>

#include <string.h>

#include <termios.h>

#include "../diag/hcom_diag_gpio.h"

#ifdef CONFIG_HCOM_MONO_REMOTE_DEBUGGING
    #include <sys/socket.h>
    #include <sys/un.h>
#endif

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/****************************************************************************
 * Local type definitions.
 ****************************************************************************/

/**
 *  @brief Structure holding information about a valid option and an indictor
 *         to show it the option is present in the configuration file.
 */
struct valid_mono_options_s
{
    /**
     * @brief Valid Mono option name.
     */
    char *option;

    /**
     *  @brief Is this an exact match or a partial match of the option name.
     */
    bool match_full_option_name;
};
typedef struct valid_mono_options_s valid_mono_options_t;

/****************************************************************************
 * Private Data
 ****************************************************************************/

/**
 *  @brief Table of the valid options that can be passed through to Mono.
 */
static valid_mono_options_t _mono_options[] = {{"--optimize=", false},      {"--gc-params=", false}, {MONO_OPTION_INTERP, true}, {MONO_OPTION_INTERP "=", false}, {MONO_OPTION_AOT, true}, {MONO_OPTION_JIT, true}, {"-v", true}, {"--llvmonly", true},
                                               {"--llvmonly-interp", true}, {"--trace=", false},     {"--debug", true},          {"--soft-breakpoints", true},    {"--profile=", false}};

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

int meadow_mono_main(int argc, char *argv[]);

static bool hcom_mono_ctrl_are_needed_files_here(void);
static bool hcom_mono_ctrl_should_mono_run(void);
static bool hcom_mono_ctrl_did_mono_run_last_time(void);
static bool hcom_mono_ctrl_do_versions_matched(void);
#ifdef CONFIG_HCOM_MONO_REMOTE_DEBUGGING
static int hcom_mono_remote_dbg_open_mono_sock(void);
static int mono_main_proxy(int argcX, char *argvX[]);
#endif

/****************************************************************************
 * Public Functions
 ****************************************************************************/

//====================================================================
int hcom_mono_ctrl_mono_main_setup()
{
    return OK;
}

//
//  TODO: Add stricmp and strnicmp to the standard library.
//
static int stricmp(FAR const char *cs, FAR const char *ct)
{
    register int result;
    for (;;)
    {
        result = tolower(*cs) - tolower(*ct);
        if ((result != 0) || (*cs == '\0'))
        {
            break;
        }

        cs++;
        ct++;
    }

    return result;
}

int strnicmp(const char *cs, const char *ct, size_t nb)
{
    int result = 0;
    for (; nb > 0; nb--)
    {
        result = tolower(*cs) - tolower(*ct);
        if ((result != 0) || (*cs == '\0'))
        {
            break;
        }

        cs++;
        ct++;
    }

    return result;
}

/****************************************************************************
 * Name: hcom_mono_ctrl_add_command_line_option
 *
 * Description:
 *  Add a command line option to the array of options expanding the array in
 *  the process.
 *
 * Input Parameters:
 *  current_options - Current list of known options
 *  option - Option to be added.
 *  option_count - Pointer to the current option count.
 *
 * Returned Value:
 *  Pointer to the array of options or NULL if the allocation failed.  On
 *  failure current_options is unchanged and still owned by the caller.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
char **hcom_mono_ctrl_add_command_line_option(char **current_options, char *option, int *option_count)
{
    //
    //  Duplicate the option before growing the array so that a failure
    //  leaves current_options valid (realloc may move it).
    //
    char *option_copy = strdup(option);
    if (option_copy == NULL)
    {
        return (NULL);
    }
    char **result = (char **) realloc((void *) current_options, (*option_count + 2) * sizeof(char *));
    if (result == NULL)
    {
        free(option_copy);
    }
    else
    {
        result[*option_count] = option_copy;
        (*option_count)++;
        result[*option_count] = NULL;
    }
    return (result);
}

/****************************************************************************
 * Name: hcom_mono_ctrl_free_options
 *
 * Description:
 *  Free an array of options (and each string it holds) built up by
 *  hcom_mono_ctrl_add_command_line_option().
 *
 * Input Parameters:
 *  options - Array of options to free. May be NULL.
 *  option_count - Number of valid (non-NULL) entries in the array.
 *
 * Returned Value:
 *  None.
 *
 * Assumptions/Limitations:
 *  None.
 *
 ****************************************************************************/
static void hcom_mono_ctrl_free_options(char **options, int option_count)
{
    if (options != NULL)
    {
        for (int index = 0; index < option_count; index++)
        {
            free(options[index]);
        }
        free((void *) options);
    }
}

/****************************************************************************
 * Name: hcom_mono_ctrl_extract_mono_options
 *
 * Description:
 *  Process the mono options string splitting the options into components
 *  so that they can be used by Mono.
 *
 * Input Parameters:
 *  options - String of options from the configuration file.
 *  count - Pointer to the count of options found.
 *
 * Returned Value:
 *  Pointer the an array of string that are the options to be passed to Mono.
 *
 * Assumptions/Limitations:
 *  List of valid option prefixes is configured (see the head of this file).
 *
 ****************************************************************************/
static char **hcom_mono_ctrl_extract_mono_options(char *options, int *count)
{
    *count = 0;

    int option_count = 0;
    char **result = (char **) zalloc((option_count + 1) * sizeof(char *));
    if (result == NULL)
    {
        return (NULL);
    }

    char *run_method = MONO_OPTION_JIT;
    if ((options != NULL) && (strlen(options) > 0))
    {
        bool jit = false;
        bool aot = false;
        bool interp = false;
        if (result != NULL)
        {
            result[0] = NULL;

            char *saved_pointer;
            char *option = strtok_r(options, " ", &saved_pointer);
            while (option != NULL)
            {
                for (int index = 0; index < (sizeof(_mono_options) / sizeof(_mono_options[0])); index++)
                {
                    bool match = false;
                    if (_mono_options[index].match_full_option_name)
                    {
                        match = (stricmp(_mono_options[index].option, option) == 0);
                    }
                    else
                    {
                        match = (strnicmp(_mono_options[index].option, option, strlen(_mono_options[index].option)) == 0);
                    }

                    if (match)
                    {
                        if (stricmp(option, MONO_OPTION_AOT) == 0)
                        {
                            aot = true;
                        }
                        else
                        {
                            if (stricmp(option, MONO_OPTION_JIT) == 0)
                            {
                                jit = true;
                            }
                            else
                            {
                                if (stricmp(option, MONO_OPTION_INTERP) == 0)
                                {
                                    interp = true;
                                }
                                else
                                {
                                    //
                                    //  --interp=<options> passes options to the interpreter (for example
                                    //  jit=<class> for mixed mode).  Mono stores them but does not switch to the
                                    //  interpreter for this form, so it also selects the interpreter: the
                                    //  --interp added below does that.
                                    //
                                    if (strnicmp(option, MONO_OPTION_INTERP "=", strlen(MONO_OPTION_INTERP "=")) == 0)
                                    {
                                        interp = true;
                                    }
                                    char **new_result = hcom_mono_ctrl_add_command_line_option(result, option, &option_count);
                                    if (new_result == NULL)
                                    {
                                        hcom_mono_ctrl_free_options(result, option_count);
                                    }
                                    result = new_result;
                                }
                            }
                        }
                        break;
                    }
                }
                if (result != NULL)
                {
                    option = strtok_r(NULL, " ", &saved_pointer);
                }
                else
                {
                    break;
                }
            }
        }
        //
        //  Now work out if the run method has been specified.  The default was set at the top of the method.
        //    Default is JIT.
        //    If all three are specified then JIT is used.
        //    If only one is specified then the requested method is used.
        //
        if (((int) jit + (int) aot + (int) interp) == 1)
        {
            if (!jit)
            {
                if (aot)
                {
                    run_method = MONO_OPTION_AOT;
                }
                else
                {
                    run_method = MONO_OPTION_INTERP;
                }
                char **new_result = hcom_mono_ctrl_add_command_line_option(result, run_method, &option_count);
                if (new_result == NULL)
                {
                    hcom_mono_ctrl_free_options(result, option_count);
                }
                result = new_result;
            }
        }
    }
    *count = (result == NULL) ? 0 : option_count;
    return (result);
}

// Thread function to monitor the mono_pid task
static void *monitor_mono_task(void *arg)
{
    int mono_pid = *((int *) arg);
    int status;

    free(arg);

#if HCOM_DIAG_OUTPUT_SYSLOG_PID_OF_NEW_THREADS > 0
    syslog(LOG_MDIAG, "New pthread [Thrd:%d][Task:%d] %s\n", gettid(), getpid(), "hcom_mono_control");
#endif

    // Wait for the mono_pid task to exit
    waitpid(mono_pid, &status, 0);

    // Induce a device reset
    meadow_os_reset_board(0);
    return NULL;
}

// Function to start the monitoring thread
static void start_monitoring_thread(int mono_pid)
{
    pthread_t monitor_thread;
    pthread_attr_t attr;
    struct sched_param param;
    int ret;
    int *pid_arg = malloc(sizeof(int));

    if (pid_arg == NULL)
    {
        syslog(LOG_CRIT, "%s@%d-no memory for %s\n", __FILE__, __LINE__, HCOM_THREAD_NAME_MONO_MONITOR);
        return;
    }
    *pid_arg = mono_pid;

    param.sched_priority = HCOM_THREAD_PRIORITY_MONO_MONITOR;
    (void) pthread_attr_init(&attr);
    (void) pthread_attr_setschedparam(&attr, &param);
    (void) pthread_attr_setstacksize(&attr, HCOM_THREAD_STACKSIZE_MONO_MONITOR);
    (void) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    // Create the monitoring thread, which frees pid_arg
    ret = pthread_create(&monitor_thread, &attr, monitor_mono_task, pid_arg);
    (void) pthread_attr_destroy(&attr);
    if (ret != 0)
    {
        syslog(LOG_CRIT, "%s@%d-create thread %s, ret:%d\n", __FILE__, __LINE__, HCOM_THREAD_NAME_MONO_MONITOR, ret);
        free(pid_arg);
    }
    else
    {
        (void) pthread_setname_np(monitor_thread, HCOM_THREAD_NAME_MONO_MONITOR);
    }
}

//====================================================================
// This function is called by the startup manager and is thus the bringup thread
// It is responsible to start mono if it is desired and enabled
// Note: This thread is from a different task that hcom
int hcom_mono_ctrl_start_mono_main()
{
    int ret;
    int mono_pid;
    uint32_t blueLedPinDefn;

    if (hcom_via_nx_get_hw_version() == MEADOW_F7_HW_VERSION_NUMB_F7V1)  // NOLINT(bugprone-branch-clone)
    {
        blueLedPinDefn = DEBUG_PIN_V1_BLUE_LED;
    }
    else
    {
        blueLedPinDefn = DEBUG_PIN_V2_BLUE_LED;
    }

    // Config blue LED.
    ret = stm32_configgpio(blueLedPinDefn);
    if (ret < 0)
    {
        syslog(LOG_ERR, "%s@%d-stm32_configgpio:%d\n", __FILE__, __LINE__, ret);
        return -1;
    }

    // Blue LED will stay on if mono doesn't call the appropriate function
    stm32_gpiowrite(blueLedPinDefn, false);

    // Don't start if there's a reason
    if (!hcom_mono_ctrl_should_mono_run())
    {
        // Reason has been reported already, exit here
        return -1;
    }

    //------------------------------------------------------------
    // Set the flag that can identify if mono locks up. It will be
    // cleared by mono once mono is running correctly.
    hcom_bbreg_set_bbr_bits(HCOM_BBREG_MONO_LAST_RUN_LOCKUP_BIT);

    syslog(LOG_NOTICE, "%s@%d-Attempting to start mono\n", __FILE__, __LINE__);

    //------------------------------------------------------------
    // Read some configuration options from the config file.  These
    // values will influence the flags / arguments that will be
    // passed to Mono.
    int argc = 0;
    char **argv = NULL;

    meadow_configuration_t *config = meadow_os_deep_copy_config();
    if (config != NULL)
    {
        argv = hcom_mono_ctrl_extract_mono_options(config->mono_options, &argc);
        meadow_os_config_free_resources(config);
    }

    // Create a task to execute mono. A task will only share stdin, stderr
    // and stdout with the threads running hcom. If this is a new concept look
    // up the nuttx "task group" in the documentaion for details.
    mono_pid = task_create(
        MONO_TASK_NAME, MONO_TASK_PRIORITY, MONO_TASK_STACKSIZE,
#ifdef CONFIG_HCOM_MONO_REMOTE_DEBUGGING
        (main_t) mono_main_proxy,
#elif defined(CONFIG_SYSTEM_MONO)
        (main_t) meadow_mono_main,
#else
        (main_t) NULL, // No runtime in this build (CONFIG_SYSTEM_MONO)
#endif
        (FAR char * const *) argv);
    if (mono_pid > 0)
    {
        syslog(LOG_INFO, "%s@%d-MONO launched [pid:%d, pri:%d, stack size:%d]\n", __FILE__, __LINE__, mono_pid, MONO_TASK_PRIORITY, MONO_TASK_STACKSIZE);

        hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, "Meadow successfully started MONO", __FILE__, __LINE__);

        start_monitoring_thread(mono_pid);

        return OK;
    }

    syslog(LOG_ERR, "%s@%d-The task to run mono failed in create\n", __FILE__, __LINE__);

    hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, "Meadow could not start Mono task", __FILE__, __LINE__);
    return -1;
}

//====================================================================
// This function will test all the reasons to start and not start mono
bool hcom_mono_ctrl_should_mono_run()
{
    // Meadow and mono versions must match
    if (!hcom_mono_ctrl_do_versions_matched())
    {
        return false;
    }

    // For debugging when mono is not desired
#if HCOM_DIAG_PREVENT_MONO_FROM_RUNNING > 0
    syslog(LOG_WARNING, "%s@%d-%s\n", __FILE__, __LINE__, "Mono prevented from running by #define");
    hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, "Mono prevented from running by #define", __FILE__, __LINE__);
    return false;
#endif

    // Is mono enabled?
    if (!hcom_mono_ctrl_is_mono_enabled())
    {
        char *noStartReason = "Mono is disabled";
        syslog(LOG_WARNING, "%s@%d-%s\n", __FILE__, __LINE__, noStartReason);
        hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, noStartReason, __FILE__, __LINE__);
        return false;
    }

    // Are the necessary files in place?
    if (!hcom_mono_ctrl_are_needed_files_here())
    {
        return false;
    }

    // Did mono run correctly the last time?
    bool run_mono = hcom_mono_ctrl_did_mono_run_last_time();
    if (!run_mono)
    {
        char *noStartReason = "Runtime will not start, it did not run correctly last time";
        syslog(LOG_WARNING, "%s@%d-%s\n", __FILE__, __LINE__, noStartReason);
        hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, noStartReason, __FILE__, __LINE__);
        return false;
    }

    return true;
}

//===================================================================
// This bit is set everytime we attempt to start mono. Mono then clears
// it once it's running. If this bit is set when hcom starts, then
// we don't start mono because something is wrong. This solves the
// condition can prevent all host communications.
bool hcom_mono_ctrl_did_mono_run_last_time()
{
    // hcom_bbreg_is_bbr_bits_set_n_clear could be used
    if (hcom_bbreg_is_bbr_bit_set(HCOM_BBREG_MONO_LAST_RUN_LOCKUP_BIT))
    {
        // It should not be set unless mono locked up
        hcom_bbreg_clear_bbr_bits(HCOM_BBREG_MONO_LAST_RUN_LOCKUP_BIT);
        return false;
    }

    return true;
}

//===================================================================
// Check if the necessary files exist in the files system
bool hcom_mono_ctrl_are_needed_files_here()
{
    char missingFiles[128];
    int listOff = 0;
    int offset = 0;
    int listCount = 0;
    char *neededApps[] = {"System.Private.CoreLib.dll", "Meadow.dll", NULL};

    memset(missingFiles, 0, 128);

    while (neededApps[listOff] != NULL)
    {
        char appPath[64];
        snprintf_chk(appPath, 64, "%s/%s", MONO_MEADOW_FILE_SYSTEM_MOUNTED_NAME, neededApps[listOff]);

        int fd = open(appPath, O_RDONLY);
        if (fd == -1)
        {
            listCount++;
            const char *separator = (offset > 0) ? ", " : "";
            int written = snprintf_chk(missingFiles + offset, sizeof(missingFiles) - offset, "%s%s", separator, neededApps[listOff]);
            if (written > 0)
            {
                offset += written;
            }
        }
        else
        {
            close(fd);
        }
        listOff++;
    }

    if (offset == 0)
    {
        return true;
    }

    // Some file(s) is missing
    char *errReason = zalloc(HCOM_LARGE_HOST_STRING_BUFF_LENGTH);

    if (errReason == NULL)
    {
        syslog(LOG_WARNING, "%s@%d-Cannot allocate memory\n", __FILE__, __LINE__);
    }
    else
    {
        snprintf_chk(errReason, HCOM_LARGE_HOST_STRING_BUFF_LENGTH, "Mono will not start - the following file%s %s missing: %s", listCount == 1 ? "" : "s", listCount == 1 ? "is" : "are", missingFiles);
        syslog(LOG_WARNING, "%s@%d-%s\n", __FILE__, __LINE__, errReason);
        hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, errReason, __FILE__, __LINE__);

        free(errReason);
    }

    return false;
}

//====================================================================
// Do versions match?
// The ESP32 version is used but if not available mono can be started
bool hcom_mono_ctrl_do_versions_matched()
{
    bool osVersionMatch = false;

    meadow_configuration_t *config = meadow_os_deep_copy_config();
    if (config == NULL)
    {
        //
        //  This means that there is not enough memory for a configuration object
        //  as an object containing default values is created if the config file
        //  cannot be found or it is empty.
        //
        syslog(LOG_EMERG, "%s@%d-Cannot obtain configuration.\n", __FILE__, __LINE__);
    }
    else
    {
        char *errReason = NULL;
        if ((config->os_version.short_string != NULL) && (config->mono_version.short_string != NULL))
        {
            // Do meadow and mono versions match?
            osVersionMatch = (config->os_version.major == config->mono_version.major) && (config->os_version.minor == config->mono_version.minor) && (config->os_version.revision == config->mono_version.revision) && (config->os_version.build == config->mono_version.build);

            if (!osVersionMatch)
            {
                // Disable mono if version mismatch
                hcom_bbreg_set_bbr_bits(HCOM_BBREG_USER_RQST_MONO_ENABLE_BIT);

                // Meadow and mono versions don't match
                errReason = zalloc(HCOM_LARGE_HOST_STRING_BUFF_LENGTH);
                if (errReason != NULL)
                {
                    snprintf_chk(errReason, HCOM_LARGE_HOST_STRING_BUFF_LENGTH, "Mono will not start - version mismatch: Meadow.OS version %s, Mono version %s, Mono disabled", config->os_version.short_string, config->mono_version.short_string);
                }
                else
                {
                    syslog(LOG_WARNING, "%s@%d-Memory Allocation error\n", __FILE__, __LINE__);
                }
            }
        }
        else
        {
            if (config->mono_version.short_string == NULL)
            {
                errReason = zalloc(HCOM_LARGE_HOST_STRING_BUFF_LENGTH);
                if (errReason == NULL)
                {
                    syslog(LOG_WARNING, "%s@%d-Cannot allocate memory\n", __FILE__, __LINE__);
                }
                else
                {
                    // Disable mono if version not available
                    hcom_bbreg_set_bbr_bits(HCOM_BBREG_USER_RQST_MONO_ENABLE_BIT);

                    snprintf_chk(errReason, HCOM_LARGE_HOST_STRING_BUFF_LENGTH, "Mono will not start - mono version unavailable, Mono disabled (Meadow.OS version %s)", config->os_version.short_string);
                }
            }
        }
        if (errReason != NULL)
        {
            syslog(LOG_WARNING, "%s@%d-%s\n", __FILE__, __LINE__, errReason);
            hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, errReason, __FILE__, __LINE__);

            free(errReason);
        }
    }

    meadow_os_config_free_resources(config);

    return osVersionMatch;
}

//===================================================================
// Determine the state of the mono run flag.
// The bit is set when mono is disabled
// Note: at startup this gets call several times to optimize could
// cache value on first call. However, this would mean a restart
// would be necessary if meadow.cfg changed
bool hcom_mono_ctrl_is_mono_enabled()
{
    return !hcom_bbreg_is_bbr_bit_set(HCOM_BBREG_USER_RQST_MONO_ENABLE_BIT);
}

//=======================================================================================
// The following are called from host
//=======================================================================================
// Called from host to disable Mono from running on next MCU reset
void hcom_mono_ctrl_disable_mono(uint32_t userData)
{
    hcom_bbreg_set_bbr_bits(HCOM_BBREG_USER_RQST_MONO_ENABLE_BIT);

    hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, "Runtime disabled - restarting Meadow", __FILE__, __LINE__);
}

//=======================================================================================
// Called from host to enable Mono to run on next MCU reset
void hcom_mono_ctrl_enable_mono(uint32_t userData)
{
    hcom_bbreg_clear_bbr_bits(HCOM_BBREG_USER_RQST_MONO_ENABLE_BIT);

    hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, "Runtime enabled - restarting Meadow", __FILE__, __LINE__);
}

//======================================================================================
// The host has ask for the mono startup state
void hcom_mono_ctrl_report_mono_enabled_state(uint32_t userData)
{
    char *monoStartupMsg;

    if (hcom_mono_ctrl_is_mono_enabled())
    {
        monoStartupMsg = "Mono is enabled";
    }
    else
    {
        monoStartupMsg = "Mono is disabled";
    }

    hcom_host_send_simple_string_msg(HCOM_HOST_REQUEST_TEXT_INFORMATION, 0, monoStartupMsg, __FILE__, __LINE__);
}

//==================================================================
// Below called from mono_main after it has initialized but before it
// actually starts mono running.
// The main thread of the task that will run Mono calls this function.
// An error here will prevent mono from starting
//==================================================================
int hcom_mono_ctrl_mono_appears_to_be_running()
{
    int ret;
    int nx_access_fd;
    uint32_t blueLedPinDefn;

#ifdef CONFIG_HCOM_MONO_STDERR_STDOUT
    // For Mono apps to forward Console.WriteLine text etc., we must redirect
    // the Mono task's stdout and stderr to fifos which are read by hcom and
    // routes the text to the host PC/CLI and if configured to syslog.
    // This call will do all the work needed to redirect stdout and stderr.
    ret = hcom_mono_stdxxx_redirect();
    if (ret < 0)
    {
        syslog(LOG_ERR, "%s@%d-stdxxx_redirect:%d\n", __FILE__, __LINE__, ret);
        return ret;
    }
#endif

    // For this Mono main thread to access the nuttx side it needs to
    // open, use and close the nx upd driver.
    nx_access_fd = hcom_via_nx_upd_driver_open();
    if (nx_access_fd < 0)
    {
        syslog(LOG_ERR, "%s@%d-setup hcom nx access:%d\n", __FILE__, __LINE__, nx_access_fd);
        return nx_access_fd;
    }

    if (hcom_via_nx_get_hw_version_alt(nx_access_fd) == MEADOW_F7_HW_VERSION_NUMB_F7V1)  // NOLINT(bugprone-branch-clone)
    {
        blueLedPinDefn = DEBUG_PIN_V1_BLUE_LED;
    }
    else
    {
        blueLedPinDefn = DEBUG_PIN_V2_BLUE_LED;
    }

#ifdef CONFIG_RAMLOG_SYSLOG
    // Sets flag so ramlog can restore UART1's proper configuration since
    // mono's internal initialization reconfigured as digital output
    hcom_via_nx_mono_has_started_alt(nx_access_fd);
#endif

    // Must reconfigure because mono may have changed the
    // configuration during startup.
    ret = stm32_configgpio(blueLedPinDefn);
    if (ret < 0)
    {
        syslog(LOG_ERR, "%s@%d-stm32_configgpio:%d\n", __FILE__, __LINE__, ret);
        return -1;
    }

    // Turn off blue LED.
    stm32_gpiowrite(blueLedPinDefn, false);

    // Clear the flag so mono will attempt to start next time.
    hcom_bbreg_clear_bbr_bits_alt(nx_access_fd, HCOM_BBREG_MONO_LAST_RUN_LOCKUP_BIT);

    // Finished interacting with nuttx side
    close(nx_access_fd);

    syslog(LOG_NOTICE, "%s@%d-Mono started successfully\n", __FILE__, __LINE__);
    return OK;
}

#ifdef CONFIG_HCOM_MONO_REMOTE_DEBUGGING
//==================================================================
// Mono debugging requires a socket connection. To save mono from needing
// to open the socket we'll do it here.
// Called from mono_main_proxy() which calls mono_main
int hcom_mono_remote_dbg_open_mono_sock()
{
    struct sockaddr_un myaddr;
    socklen_t addrlen;
    int ret = OK;
    int vsSockFd = -1;

    vsSockFd = socket(PF_LOCAL, SOCK_STREAM, 0);
    if (vsSockFd < 0)
    {
        syslog(LOG_ERR, "%s@%d-Error:Socket creation failed vsSockFd:%d errno:%d\n", __FILE__, __LINE__, vsSockFd, errno);
        return vsSockFd;
    }

    // Connect the socket to the server
    addrlen = strlen(HCOM_MONO_REMOTE_DBG_SOCKET_NAME);
    if (addrlen > UNIX_PATH_MAX - 1)
    {
        addrlen = UNIX_PATH_MAX - 1;
    }

    myaddr.sun_family = AF_LOCAL;
    strncpy(myaddr.sun_path, HCOM_MONO_REMOTE_DBG_SOCKET_NAME, addrlen);
    myaddr.sun_path[addrlen] = '\0';
    addrlen += sizeof(sa_family_t) + 1;

    int attemptCnt = 0;
    do
    {
        attemptCnt++;
        if (attemptCnt > 5)
        {
            break;
        }

        ret = connect(vsSockFd, (struct sockaddr *) &myaddr, addrlen);
        if (ret < 0)
        {
            syslog(LOG_INFO, "%s@%d-Connect attempt failed, will retry, ret: %d, errno:%d attempt:%d\n", __FILE__, __LINE__, ret, errno, attemptCnt);
            usleep(100 * 1000);
        }
    }
    while (ret < 0);

    if (ret < 0)
    {
        syslog(LOG_ERR, "%s@%d-Mono Debug connect attempt failed after %d attempts, ret: %d, errno:%d\n", __FILE__, __LINE__, attemptCnt, ret, errno);
        return ret;
    }
    return vsSockFd;
}

//==================================================================
// In order to provide VS debugging with that proper socket port number
// the newly created mono task calls here so that the main thread of
// the mono task can open the port.
int mono_main_proxy(int argcX, char *argvX[])
{
    int dbgSD;
    int argc;
    int i;
    char **argv;

    if (hcom_mono_remote_dbg_is_active())
    {
        dbgSD = hcom_mono_remote_dbg_open_mono_sock();
        if (dbgSD < 0)
        {
            syslog(LOG_ERR, "%s@%d-Opening remote dbg socket failed\n", __FILE__, __LINE__);
            return dbgSD; // This will terminate this thread and task-> mono won't start
        }

        // Add command line arguments for mono
        argc = 3;
        argv = (char **) malloc(argc * sizeof(char *));
        if (argv == NULL)
        {
            syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
            return -ENOMEM;
        }
        argv[0] = HCOM_MONO_REMOTE_DBG_CMD_LINE_DEBUG;
        argv[1] = (char *) malloc(128);
        if (argv[1] == NULL)
        {
            syslog(LOG_ERR, "%s@%d-malloc returned NULL\n", __FILE__, __LINE__);
            free((void *) argv);
            return -ENOMEM;
        }
        snprintf_chk(argv[1], 128, HCOM_MONO_REMOTE_DBG_CMD_LINE_SD, dbgSD);

        argv[2] = MONO_OPTION_INTERP;
        for (i = 0; i < argcX; i++)
        {
            if ((strcmp(argvX[i], MONO_OPTION_JIT) == 0) || (strcmp(argvX[i], MONO_OPTION_AOT) == 0))
            {
                argv[2] = MONO_OPTION_SDB;
                break;
            }
        }
    }
    else
    {
        //
        //  Work out if there are any arguments to pass on to mono_main.
        //  Note that the first argument will be "mono" and should be ignored.
        //
        argc = 0;
        if (argcX > 1)
        {
            argv = &argvX[1];
            argc = argcX - 1;
        }
        else
        {
            argv = NULL;
        }
    }

    // Launch mono_main (or remote debugging test)
    #if HCOM_VS_DEBUGGING_TESTS_INCLUDE_IN_BUILD > 0
    MonoVsRemoteDebugTestSetup(argc, argv);
    #else
        #ifdef CONFIG_SYSTEM_MONO
    meadow_mono_main(argc, argv);
        #endif
    #endif

    return OK;
}

#endif // #if defined (CONFIG_HCOM_MONO_REMOTE_DEBUGGING)
