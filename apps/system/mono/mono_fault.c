/****************************************************************************
 * apps/system/mono/mono_fault.c
 *
 *   Copyright (C) 2026 Wilderness Labs. All rights reserved.
 *
 *   Runtime fault recording (issue #978).  When the Mono runtime stops
 *   with a fatal error (g_error, g_assert, other runtime aborts) or an
 *   unhandled managed exception reaches it, this code records as much as
 *   it can and resets the board:
 *
 *     - a report: the message, the managed stack of the failing thread,
 *       the thread, the OS and runtime versions, the up time and the heap;
 *     - the report to syslog, so it is also in the RAMLOG copy that the OS
 *       crash record keeps (Documentation/Plans/CoreDump.md);
 *     - the start of the report in BKPSRAM (4 KB), with the runtime phase
 *       bits in BK29R (FAULT_LOGGING_RT_*), as the Legacy firmware did;
 *     - the whole report in /meadow0/crash/mono_error.txt, the file that
 *       Meadow.Core reports as the runtime crash file;
 *     - _assert(), which writes the OS crash record (RAMLOG and an ELF core
 *       of every thread) and, with CONFIG_BOARD_RESET_ON_ASSERT=2, resets
 *       the board.  boardctl(BOARDIOC_RESET) resets it when _assert()
 *       returns.
 *
 *   The next boot prints the BK29R phase bits and the BKPSRAM text, and
 *   writes the BKPSRAM text to mono_error.txt when the file was not
 *   written (meadow_os_fault_handling.c).
 *
 *   The Legacy firmware used g_assertion_disable_global().  That does not
 *   work with the .NET 10 eglib: once an abort function is set, g_log()
 *   no longer calls the log handler, and the log handler is what calls the
 *   abort function for a fatal message.  The documented hook is the log
 *   handler, mono_trace_set_log_handler(): "if fatal is true, the callback
 *   must abort the current process".
 *
 ****************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>
#include <nuttx/compiler.h>

#include <assert.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/boardctl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <meadow/hcom_shared_common.h>
#include <meadow/hcom_bbreg_defn.h>
#include <meadow/meadow_os_battery_backed_domain.h>

#include "mono_fault.h"

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* Runtime crash file.  Meadow.Core reads the same path
 * (MeadowOS.FileSystem.RuntimeCrashFile).
 */

#define MONO_FAULT_FILE CRASH_DIR "/" "mono_error.txt"

/* Size of the report buffer, allocated when the hooks are installed so
 * that an out of memory fault can still be reported.
 */

#define MONO_FAULT_REPORT_SIZE (16 * 1024)

/* Most managed frames written to the report. */

#define MONO_FAULT_MAX_FRAMES 64

/* Longest piece of a line sent to syslog in one call. */

#define MONO_FAULT_SYSLOG_CHUNK 200

/* If the report has not finished after this long (a lock held by the
 * failing code, for example), a second thread resets the board anyway.
 * It runs above every Mono thread so that a spinning thread cannot stop it.
 */

#define MONO_FAULT_DEADLINE_SECONDS 20
#define MONO_FAULT_DEADLINE_PRIORITY 150
#define MONO_FAULT_DEADLINE_STACKSIZE 2048

/* Message kept in the OS crash record (64 bytes there). */

#define MONO_FAULT_SUMMARY_LENGTH 64

/* All the runtime bits of BK29R. */

#define MONO_FAULT_RT_BITS (0xff << FAULT_LOGGING_RT_BIT_SHIFT)

/****************************************************************************
 * Private Types
 ****************************************************************************/

/* Opaque Mono types used only by the prototypes below. */

typedef struct _MonoMethod MonoMethod;
typedef struct _MonoObject MonoObject;
typedef struct _MonoString MonoString;
typedef int32_t mono_bool;

typedef void (*MonoLogCallback)(const char *log_domain,
                                const char *log_level,
                                const char *message,
                                mono_bool fatal,
                                void *user_data);
typedef void (*MonoUnhandledExceptionFunc)(MonoObject *exc,
                                           void *user_data);
typedef mono_bool (*MonoStackWalk)(MonoMethod *method,
                                   int32_t native_offset,
                                   int32_t il_offset,
                                   mono_bool managed,
                                   void *data);

/* Report being built. */

struct mono_fault_report_s
{
  char *buffer;       /* Report text, NUL terminated */
  size_t size;        /* Size of buffer */
  size_t length;      /* Characters in buffer */
  bool truncated;     /* Something did not fit */
};

/* State of the managed stack walk. */

struct mono_fault_walk_s
{
  struct mono_fault_report_s *report; /* Report the frames go to */
  int frames;         /* Frames written */
  bool truncated;     /* More than MONO_FAULT_MAX_FRAMES frames */
};

/****************************************************************************
 * External Function Prototypes
 ****************************************************************************/

/* Mono public API (runtime/src/native/public/mono). */

extern void mono_trace_set_log_handler(MonoLogCallback callback,
                                       void *user_data);
extern void mono_install_unhandled_exception_hook(
  MonoUnhandledExceptionFunc func, void *user_data);
extern void mono_stack_walk(MonoStackWalk func, void *user_data);
extern char *mono_method_full_name(MonoMethod *method, mono_bool signature);
extern MonoString *mono_object_to_string(MonoObject *obj, MonoObject **exc);
extern char *mono_string_to_utf8(MonoString *string_obj);
extern void mono_free(void *ptr);

/* eglib, for the test hook. */

extern void monoeg_g_log(const char *log_domain, int log_level,
                         const char *format, ...);
extern void mono_assertion_message(const char *file, int line,
                                   const char *condition);
extern MonoObject *mono_get_exception_invalid_operation(const char *msg);
extern void mono_invoke_unhandled_exception_hook(MonoObject *exc);

/* Start of the runtime image: its mono_signature_t (user-space.ld). */

extern const uint8_t _s_mono_signature[];

/* Start-up progress of the Mono task (mono_main.c). */

extern volatile int g_mono_stage;

/****************************************************************************
 * Private Data
 ****************************************************************************/

/* Report buffer, allocated by meadow_mono_fault_install(). */

static char *g_report_buffer;

/* Set by the first thread to start a report. */

static volatile int g_fault_entered;
static pthread_t g_fault_thread;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: report_append
 *
 * Description:
 *   Append formatted text to the report.  Text that does not fit is
 *   dropped and the report is marked as truncated.
 *
 ****************************************************************************/

static void report_append(struct mono_fault_report_s *report,
                          const char *format, ...)
{
  va_list args;
  size_t space;
  int count;

  if ((report->buffer == NULL) || (report->length >= (report->size - 1)))
    {
      report->truncated = true;
      return;
    }

  space = report->size - report->length;
  va_start(args, format);
  count = vsnprintf(report->buffer + report->length, space, format, args);
  va_end(args);

  if (count < 0)
    {
      return;
    }

  if ((size_t)count >= space)
    {
      report->length = report->size - 1;
      report->truncated = true;
    }
  else
    {
      report->length += (size_t)count;
    }
}

/****************************************************************************
 * Name: syslog_text
 *
 * Description:
 *   Send text to syslog one line at a time, splitting long lines, so that
 *   no single syslog() call is very long.
 *
 ****************************************************************************/

static void syslog_text(const char *text)
{
  const char *line = text;

  while ((line != NULL) && (*line != '\0'))
    {
      const char *end = strchr(line, '\n');
      size_t length = (end != NULL) ? (size_t)(end - line) : strlen(line);
      size_t offset = 0;

      do
        {
          size_t chunk = length - offset;

          if (chunk > MONO_FAULT_SYSLOG_CHUNK)
            {
              chunk = MONO_FAULT_SYSLOG_CHUNK;
            }

          syslog(LOG_EMERG, "RT fault: %.*s\n", (int)chunk, line + offset);
          offset += chunk;
        }
      while (offset < length);

      line = (end != NULL) ? (end + 1) : NULL;
    }
}

/****************************************************************************
 * Name: set_rt_status
 *
 * Description:
 *   Replace the runtime bits (8-15) of BK29R.  The OS bits are kept.
 *
 ****************************************************************************/

static void set_rt_status(uint32_t status)
{
  meadow_os_bbd_register_clear_bits(HCOM_NX_MEADOW_RESET_SOURCE_INFO_BBR_NUM,
                                    MONO_FAULT_RT_BITS);
  meadow_os_bbd_register_set_bits(HCOM_NX_MEADOW_RESET_SOURCE_INFO_BBR_NUM,
                                  status & MONO_FAULT_RT_BITS);
}

/****************************************************************************
 * Name: write_file
 *
 * Description:
 *   Write the report to the runtime crash file.
 *
 * Returned Value:
 *   0 if the whole report was written, 1 if it was cut short and -1 if the
 *   file could not be opened.
 *
 ****************************************************************************/

static int write_file(const char *text, size_t length)
{
  size_t offset = 0;
  int fd;

  mkdir(CRASH_DIR, 0777);
  fd = open(MONO_FAULT_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0)
    {
      return -1;
    }

  while (offset < length)
    {
      ssize_t written = write(fd, text + offset, length - offset);

      if (written <= 0)
        {
          break;
        }

      offset += (size_t)written;
    }

  fsync(fd);
  close(fd);
  return (offset == length) ? 0 : 1;
}

/****************************************************************************
 * Name: reset_board
 *
 * Description:
 *   Write the OS crash record and reset the board.  _assert() writes the
 *   crash record (RAMLOG copy and an ELF core of every thread) and, with
 *   CONFIG_BOARD_RESET_ON_ASSERT=2, resets the board.  With a lower value
 *   (the emulator build uses 0) an assert in a user task returns, and the
 *   board is reset with boardctl().  __assert() is not used because it
 *   calls abort() when _assert() returns, which only ends the Mono task.
 *
 ****************************************************************************/

static void reset_board(const char *summary) noreturn_function;
static void reset_board(const char *summary)
{
  _assert(__FILE__, __LINE__, summary, NULL);

#ifdef CONFIG_BOARDCTL_RESET
  syslog(LOG_EMERG, "RT fault: resetting the board\n");
  usleep(100 * 1000);
  boardctl(BOARDIOC_RESET, 0);
#endif

  for (; ; )
    {
      sleep(1);
    }
}

/****************************************************************************
 * Name: deadline_thread
 *
 * Description:
 *   Reset the board if the report has not finished in time.
 *
 ****************************************************************************/

static void *deadline_thread(void *arg)
{
  (void)arg;

  sleep(MONO_FAULT_DEADLINE_SECONDS);
  syslog(LOG_EMERG, "RT fault: the report did not finish in %d s\n",
         MONO_FAULT_DEADLINE_SECONDS);
  reset_board("Mono runtime fault (report timed out)");
  return NULL;
}

/****************************************************************************
 * Name: start_deadline
 ****************************************************************************/

static void start_deadline(void)
{
  pthread_attr_t attr;
  pthread_t thread;
  struct sched_param param =
    {
      .sched_priority = MONO_FAULT_DEADLINE_PRIORITY
    };

  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, MONO_FAULT_DEADLINE_STACKSIZE);
  pthread_attr_setschedparam(&attr, &param);
  if (pthread_create(&thread, &attr, deadline_thread, NULL) == 0)
    {
      pthread_setname_np(thread, "RTFaultDeadline");
      pthread_detach(thread);
    }
  else
    {
      syslog(LOG_EMERG, "RT fault: no deadline thread\n");
    }

  pthread_attr_destroy(&attr);
}

/****************************************************************************
 * Name: stack_frame
 *
 * Description:
 *   mono_stack_walk() callback: add one frame to the report.
 *
 ****************************************************************************/

static mono_bool stack_frame(MonoMethod *method, int32_t native_offset,
                             int32_t il_offset, mono_bool managed,
                             void *data)
{
  struct mono_fault_walk_s *walk = (struct mono_fault_walk_s *)data;
  char *name;

  if (walk->frames >= MONO_FAULT_MAX_FRAMES)
    {
      walk->truncated = true;
      return 1;
    }

  name = (method != NULL) ? mono_method_full_name(method, 1) : NULL;
  if (il_offset >= 0)
    {
      report_append(walk->report, "  at %s [IL 0x%04lx, native 0x%04lx]%s\n",
                    (name != NULL) ? name : "<unknown method>",
                    (unsigned long)il_offset, (unsigned long)native_offset,
                    managed ? "" : " (runtime)");
    }
  else
    {
      report_append(walk->report, "  at %s [native 0x%04lx]%s\n",
                    (name != NULL) ? name : "<unknown method>",
                    (unsigned long)native_offset,
                    managed ? "" : " (runtime)");
    }

  if (name != NULL)
    {
      mono_free(name);
    }

  walk->frames++;
  return 0;
}

/****************************************************************************
 * Name: report_fault
 *
 * Description:
 *   Record a runtime fault and reset the board.  Does not return.
 *
 * Input Parameters:
 *   kind      - What happened, for the report.
 *   domain    - eglib log domain, or NULL.
 *   message   - Message from the runtime, or NULL.
 *   exception - Unhandled managed exception, or NULL.
 *
 ****************************************************************************/

static void report_fault(const char *kind, const char *domain,
                         const char *message, MonoObject *exception)
  noreturn_function;
static void report_fault(const char *kind, const char *domain,
                         const char *message, MonoObject *exception)
{
  static char small_buffer[512];
  struct mono_fault_report_s report;
  struct mono_fault_walk_s walk;
  char summary[MONO_FAULT_SUMMARY_LENGTH];
  char thread_name[CONFIG_TASK_NAME_SIZE + 1];
  char *exception_text = NULL;
  const char *headline;
  struct timespec uptime;
  struct utsname name;
  struct mallinfo heap;
  uint32_t status;
  size_t stack_start;
  int result;

  /* Only one report.  A fault in this code goes straight to the reset; a
   * fault in another thread waits for the first report to reset the board.
   */

  if (__atomic_exchange_n(&g_fault_entered, 1, __ATOMIC_SEQ_CST) != 0)
    {
      if (pthread_equal(g_fault_thread, pthread_self()))
        {
          syslog(LOG_EMERG, "RT fault: fault while reporting a fault: %.*s\n",
                 MONO_FAULT_SYSLOG_CHUNK, (message != NULL) ? message : kind);
          reset_board("Mono runtime fault (nested)");
        }

      syslog(LOG_EMERG, "RT fault: second fault while reporting: %.*s\n",
             MONO_FAULT_SYSLOG_CHUNK, (message != NULL) ? message : kind);
      for (; ; )
        {
          sleep(1);
        }
    }

  g_fault_thread = pthread_self();

  status = FAULT_LOGGING_RT_COMPONENT_ERRORED | FAULT_LOGGING_RT_PHASE1_STARTED;
  set_rt_status(status);
  start_deadline();

  report.buffer = g_report_buffer;
  report.size = MONO_FAULT_REPORT_SIZE;
  if (report.buffer == NULL)
    {
      report.buffer = small_buffer;
      report.size = sizeof(small_buffer);
    }

  report.buffer[0] = '\0';
  report.length = 0;
  report.truncated = false;

  /* Part 1: what happened.  This is the part that must survive, so it is
   * recorded before anything that might fail.
   */

  if (exception != NULL)
    {
      MonoObject *other = NULL;
      MonoString *text = mono_object_to_string(exception, &other);

      if ((text != NULL) && (other == NULL))
        {
          exception_text = mono_string_to_utf8(text);
        }
    }

  thread_name[0] = '\0';
  pthread_getname_np(pthread_self(), thread_name, sizeof(thread_name));
  clock_gettime(CLOCK_MONOTONIC, &uptime);

  report_append(&report, "Mono runtime fault: %s\n", kind);
  report_append(&report, "Thread: %s (tid %d), Mono stage %d, up %lu.%03lu s\n",
                (thread_name[0] != '\0') ? thread_name : "<no name>",
                (int)gettid(), g_mono_stage, (unsigned long)uptime.tv_sec,
                (unsigned long)(uptime.tv_nsec / 1000000));
  if (uname(&name) == 0)
    {
      report_append(&report, "OS: %s %s\n", name.release, name.version);
    }

  if (message != NULL)
    {
      report_append(&report, "Message:\n%s%s%s\n",
                    (domain != NULL) ? domain : "",
                    (domain != NULL) ? ": " : "", message);
    }

  if (exception != NULL)
    {
      report_append(&report, "Exception:\n%s\n",
                    (exception_text != NULL) ? exception_text :
                    "<ToString() failed>");
    }

  syslog_text(report.buffer);
  meadow_os_bbd_strdup_to_sram(report.buffer);
  status |= FAULT_LOGGING_RT_PHASE1_COMPLETED;
  set_rt_status(status);

  /* Part 2: the managed stack of this thread, the runtime and the heap. */

  stack_start = report.length;
  report_append(&report, "Managed stack (this thread):\n");
  walk.report = &report;
  walk.frames = 0;
  walk.truncated = false;
  mono_stack_walk(stack_frame, &walk);
  if (walk.frames == 0)
    {
      report_append(&report, "  <no managed frames>\n");
    }

  if (walk.truncated)
    {
      report_append(&report, "  <more frames not shown>\n");
    }

  {
    /* The runtime image's signature (the version hcom reports).  The
     * runtime's own build string is a placeholder in this build.
     */

    const mono_signature_t *signature =
      (const mono_signature_t *)_s_mono_signature;

    /* The branch name is a string that starts at start_of_branch_string. */

    const char *branch = (const char *)
      &_s_mono_signature[offsetof(mono_signature_t, start_of_branch_string)];

    report_append(&report, "Runtime: %lu.%lu.%lu.%lu, hash %08lx, %.48s\n",
                  (unsigned long)signature->major,
                  (unsigned long)signature->minor,
                  (unsigned long)signature->revision,
                  (unsigned long)signature->build,
                  (unsigned long)signature->hash, branch);
  }

  heap = mallinfo();
  report_append(&report, "Heap: %lu bytes, %lu used, %lu free, "
                "largest free block %lu\n",
                (unsigned long)heap.arena, (unsigned long)heap.uordblks,
                (unsigned long)heap.fordblks, (unsigned long)heap.mxordblk);
  report_append(&report, "The OS crash record written with this fault "
                "(" CRASH_DIR "/os-<n>-*) has the system log and a core "
                "of every thread.\n");
  if (report.truncated)
    {
      report_append(&report, "<report truncated>\n");
    }

  syslog_text(report.buffer + stack_start);

  /* BKPSRAM again, now with the stack (cut at 4 KB). */

  meadow_os_bbd_strdup_to_sram(report.buffer);

  /* Part 3: the whole report to the runtime crash file. */

  status |= FAULT_LOGGING_RT_PHASE2_STARTED;
  set_rt_status(status);
  result = write_file(report.buffer, report.length);
  if (result == 0)
    {
      status |= FAULT_LOGGING_RT_PHASE2_COMPLETED;
    }

  if (result < 0)
    {
      status |= FAULT_LOGGING_RT_FILE_ERROR;
      syslog(LOG_EMERG, "RT fault: cannot open %s\n", MONO_FAULT_FILE);
    }

  set_rt_status(status);

  /* Tell a listening Meadow.CLI. stderr does not block (HCOM FIFO). */

  headline = kind;
  if (exception_text != NULL)
    {
      headline = exception_text;
    }

  if (message != NULL)
    {
      headline = message;
    }

  dprintf(STDERR_FILENO, "Unrecoverable .NET runtime error, Meadow will "
          "restart: %.*s\n", MONO_FAULT_SYSLOG_CHUNK, headline);

  snprintf(summary, sizeof(summary), "Mono: %s", headline);
  reset_board(summary);
}

/****************************************************************************
 * Name: log_handler
 *
 * Description:
 *   Mono log handler.  A fatal message (level "error") is a runtime fault.
 *   Other messages go to stdout in the format of the runtime's own log file
 *   writer (mono_log_write_logfile), so Meadow.CLI shows them as before.
 *
 *   The structured logger passes its header flag as "fatal"
 *   (callback_adapter in mono-logger.c), so the level is checked as well.
 *
 ****************************************************************************/

static void log_handler(const char *log_domain, const char *log_level,
                        const char *message, mono_bool fatal,
                        void *user_data)
{
  (void)user_data;

  if (fatal || ((log_level != NULL) && (strcmp(log_level, "error") == 0)))
    {
      report_fault("fatal runtime error", log_domain, message, NULL);
    }

  printf("%s%s%s\n", (log_domain != NULL) ? log_domain : "",
         (log_domain != NULL) ? ": " : "",
         (message != NULL) ? message : "");
  fflush(stdout);
}

/****************************************************************************
 * Name: unhandled_exception_hook
 *
 * Description:
 *   Called when an unhandled managed exception reaches the runtime.
 *   Meadow.Core handles AppDomain.UnhandledException itself, so this only
 *   sees exceptions that get past it (before Meadow.Core starts, or from
 *   its handler).  The runtime's default ends the Mono task.
 *
 ****************************************************************************/

static void unhandled_exception_hook(MonoObject *exc, void *user_data)
{
  (void)user_data;

  report_fault("unhandled managed exception", NULL, NULL, exc);
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: meadow_mono_fault_install
 ****************************************************************************/

void meadow_mono_fault_install(void)
{
  g_report_buffer = (char *)malloc(MONO_FAULT_REPORT_SIZE);
  if (g_report_buffer == NULL)
    {
      syslog(LOG_WARNING, "Runtime fault report buffer not allocated, "
             "a fault report will be short\n");
    }

  mono_trace_set_log_handler(log_handler, NULL);
  mono_install_unhandled_exception_hook(unhandled_exception_hook, NULL);
}

#ifdef CONFIG_MEADOW_OS_TESTS
/****************************************************************************
 * Name: meadow_mono_fault_test
 ****************************************************************************/

void meadow_mono_fault_test(int32_t kind)
{
  syslog(LOG_NOTICE, "Runtime fault test %ld\n", (long)kind);
  switch (kind)
    {
      case 0:

        /* g_error(): eglib G_LOG_LEVEL_ERROR is 1 << 2. */

        monoeg_g_log(NULL, 1 << 2, "Runtime fault test %d (g_error)",
                     (int)kind);
        break;

      case 1:

        /* g_assert() */

        mono_assertion_message(__FILE__, __LINE__, "runtime fault test 1");
        break;

      case 2:

        /* An unhandled exception reaching the runtime.  Meadow.Core
         * handles AppDomain.UnhandledException before the runtime hook, so
         * a managed throw cannot reach it; call the hook the way the
         * runtime does.
         */

        mono_invoke_unhandled_exception_hook(
          mono_get_exception_invalid_operation("Runtime fault test 2"));
        break;

      default:
        syslog(LOG_ERR, "Runtime fault test %ld is not defined\n",
               (long)kind);
        break;
    }
}
#endif
