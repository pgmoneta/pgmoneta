/*
 * Copyright (C) 2026 The pgmoneta community
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this list
 * of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice, this
 * list of conditions and the following disclaimer in the documentation and/or other
 * materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its contributors may
 * be used to endorse or promote products derived from this software without specific
 * prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
 * OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR
 * TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/* pgmoneta */
#include <pgmoneta.h>
#include <logging.h>
#include <prometheus.h>
#include <utils.h>

/* system */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#if defined(HAVE_OSX)
#include <sys/sysctl.h>
#endif
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define LINE_LENGTH 32
#define MAX_LENGTH  4096

FILE* log_file = NULL;

time_t next_log_rotation_age; /* number of seconds at which the next location will happen */

char current_log_path[MAX_PATH]; /* the current log file */

static atomic_ullong log_identity = 0; /* the identity of this process for the log lock */

static bool log_rotation_enabled(void);
static void log_rotation_disable(void);
static bool log_rotation_required(void);
static bool log_rotation_set_next_rotation_age(void);
static int log_file_open(void);
static void log_file_rotate(void);

static void output_log_line(char* l);

static pid_t log_lock_acquire(struct common_configuration* config);
static unsigned long long log_lock_identity(void);
static void log_lock_identity_reset(void);
static bool log_lock_holder_dead(unsigned long long owner);
static bool process_running(pid_t pid, uint32_t* start_time);

// clang-format off
static char* levels[] =
{
   "TRACE",
   "DEBUG",
   "INFO",
   "WARN",
   "ERROR",
   "FATAL"
};
// clang-format on

// clang-format off
static char* colors[] =
{
   "\x1b[37m",
   "\x1b[36m",
   "\x1b[32m",
   "\x1b[91m",
   "\x1b[31m",
   "\x1b[35m"
};
// clang-format on

/**
 *
 */
int
pgmoneta_start_logging(void)
{
   struct common_configuration* config;

   config = (struct common_configuration*)shmem;

   if (config->log_type == PGMONETA_LOGGING_TYPE_FILE && !log_file)
   {
      log_file_open();

      if (!log_file)
      {
         printf("Failed to open log file %s due to %s\n", strlen(config->log_path) > 0 ? config->log_path : "pgmoneta.log", strerror(errno));
         errno = 0;
         log_rotation_disable();
         return 1;
      }
   }
   else if (config->log_type == PGMONETA_LOGGING_TYPE_SYSLOG)
   {
      openlog("pgmoneta", LOG_CONS | LOG_PERROR | LOG_PID, LOG_USER);
   }

   return 0;
}

/**
 *
 */
int
pgmoneta_stop_logging(void)
{
   struct common_configuration* config;

   config = (struct common_configuration*)shmem;

   if (config->log_type == PGMONETA_LOGGING_TYPE_FILE)
   {
      if (log_file != NULL)
      {
         fclose(log_file);
         errno = 0;
         log_file = NULL;
      }
   }
   else if (config->log_type == PGMONETA_LOGGING_TYPE_SYSLOG)
   {
      closelog();
   }

   return 0;
}

bool
pgmoneta_log_is_enabled(int level)
{
   struct common_configuration* config;

   config = (struct common_configuration*)shmem;

   if (level >= config->log_level)
   {
      return true;
   }

   return false;
}

void
pgmoneta_log_line(int level, char* file, int line, char* fmt, ...)
{
   FILE* output = NULL;
   pid_t previous = 0;
   struct common_configuration* config;

   config = (struct common_configuration*)shmem;

   if (config == NULL)
   {
      return;
   }

   if (level >= config->log_level)
   {
      switch (level)
      {
         case PGMONETA_LOGGING_LEVEL_INFO:
            pgmoneta_prometheus_logging(PGMONETA_LOGGING_LEVEL_INFO);
            break;
         case PGMONETA_LOGGING_LEVEL_WARN:
            pgmoneta_prometheus_logging(PGMONETA_LOGGING_LEVEL_WARN);
            break;
         case PGMONETA_LOGGING_LEVEL_ERROR:
            pgmoneta_prometheus_logging(PGMONETA_LOGGING_LEVEL_ERROR);
            break;
         case PGMONETA_LOGGING_LEVEL_FATAL:
            pgmoneta_prometheus_logging(PGMONETA_LOGGING_LEVEL_FATAL);
            break;
         default:
            break;
      }

      if (config->log_type == PGMONETA_LOGGING_TYPE_CONSOLE)
      {
         output = stdout;
      }
      else if (config->log_type == PGMONETA_LOGGING_TYPE_FILE)
      {
         if (log_file == NULL)
         {
            if (pgmoneta_start_logging())
            {
               return;
            }
         }
         output = log_file;
      }

      previous = log_lock_acquire(config);
      char buf[1024];
      va_list vl;
      struct tm* tm;
      time_t t;
      char* filename;

      t = time(NULL);
      tm = localtime(&t);

      filename = strrchr(file, '/');
      if (filename != NULL)
      {
         filename = filename + 1;
      }
      else
      {
         filename = file;
      }

      if (strlen(config->log_line_prefix) == 0)
      {
         memcpy(config->log_line_prefix, PGMONETA_LOGGING_DEFAULT_LOG_LINE_PREFIX, strlen(PGMONETA_LOGGING_DEFAULT_LOG_LINE_PREFIX));
      }

      memset(&buf[0], 0, sizeof(buf));

#ifdef DEBUG
      if (level > 4)
      {
         char* bt = NULL;
         pgmoneta_backtrace_string(&bt);
         if (bt != NULL)
         {
            fprintf(output, "%s", bt);
            fflush(output);
         }
         free(bt);
         memset(&buf[0], 0, sizeof(buf));
      }
#endif

      va_start(vl, fmt);

      if (config->log_type == PGMONETA_LOGGING_TYPE_CONSOLE)
      {
         buf[strftime(buf, sizeof(buf), config->log_line_prefix, tm)] = '\0';
         fprintf(output, "%s %s%-5s\x1b[0m \x1b[90m%s:%d\x1b[0m ",
                 buf, colors[level - 1], levels[level - 1],
                 filename, line);
         vfprintf(output, fmt, vl);
         fprintf(output, "\n");
         fflush(output);
      }
      else if (config->log_type == PGMONETA_LOGGING_TYPE_FILE)
      {
         buf[strftime(buf, sizeof(buf), config->log_line_prefix, tm)] = '\0';
         if (log_file != NULL)
         {
            fprintf(output, "%s %-5s %s:%d ",
                    buf, levels[level - 1], filename, line);
            vfprintf(output, fmt, vl);
            fprintf(output, "\n");
            fflush(output);

            if (log_rotation_required())
            {
               log_file_rotate();
            }
         }
         else
         {
            fprintf(stderr, "%s %-5s %s:%d ",
                    buf, levels[level - 1], filename, line);
            vfprintf(stderr, fmt, vl);
            fprintf(stderr, "\n");
            fflush(stderr);
         }
      }
      else if (config->log_type == PGMONETA_LOGGING_TYPE_SYSLOG)
      {
         switch (level)
         {
            case PGMONETA_LOGGING_LEVEL_DEBUG5:
               vsyslog(LOG_DEBUG, fmt, vl);
               break;
            case PGMONETA_LOGGING_LEVEL_DEBUG1:
               vsyslog(LOG_DEBUG, fmt, vl);
               break;
            case PGMONETA_LOGGING_LEVEL_INFO:
               vsyslog(LOG_INFO, fmt, vl);
               break;
            case PGMONETA_LOGGING_LEVEL_WARN:
               vsyslog(LOG_WARNING, fmt, vl);
               break;
            case PGMONETA_LOGGING_LEVEL_ERROR:
               vsyslog(LOG_ERR, fmt, vl);
               break;
            case PGMONETA_LOGGING_LEVEL_FATAL:
               vsyslog(LOG_CRIT, fmt, vl);
               break;
            default:
               vsyslog(LOG_INFO, fmt, vl);
               break;
         }
      }

      va_end(vl);

      atomic_store(&config->log_lock, STATE_FREE);

      if (previous != 0)
      {
         pgmoneta_log_warn("Took over the log lock from process %d, which no longer exists", (int)previous);
      }
   }
}

void
pgmoneta_log_mem(void* data, size_t size)
{
   struct common_configuration* config;
   pid_t previous = 0;

   config = (struct common_configuration*)shmem;

   if (config == NULL)
   {
      return;
   }

   if (size > 0)
   {
      if (config->log_level == PGMONETA_LOGGING_LEVEL_DEBUG5 &&
          (config->log_type == PGMONETA_LOGGING_TYPE_CONSOLE || config->log_type == PGMONETA_LOGGING_TYPE_FILE))
      {
         previous = log_lock_acquire(config);
         if (size > MAX_LENGTH)
         {
            int index = 0;
            size_t count = 0;

            /* Display the first 1024 bytes */
            index = 0;
            count = 1024;
            while (count > 0)
            {
               char* t = NULL;
               char* n = NULL;
               char* l = NULL;

               for (int i = 0; i < LINE_LENGTH; i++)
               {
                  signed char c;
                  char buf[3] = {0};

                  c = (signed char)*((char*)data + index + i);
                  pgmoneta_snprintf(&buf[0], sizeof(buf), "%02X", c);

                  l = pgmoneta_append(l, &buf[0]);

                  if (c >= 32)
                  {
                     n = pgmoneta_append_char(n, c);
                  }
                  else
                  {
                     n = pgmoneta_append_char(n, '?');
                  }
               }

               t = pgmoneta_append(t, l);
               t = pgmoneta_append_char(t, ' ');
               t = pgmoneta_append(t, n);

               output_log_line(t);

               free(t);
               t = NULL;

               free(l);
               l = NULL;

               free(n);
               n = NULL;

               count -= LINE_LENGTH;
               index += LINE_LENGTH;
            }

            output_log_line("---------------------------------------------------------------- --------------------------------");

            /* Display the last 1024 bytes */
            index = size - 1024;
            count = 1024;
            while (count > 0)
            {
               char* t = NULL;
               char* n = NULL;
               char* l = NULL;

               for (int i = 0; i < LINE_LENGTH; i++)
               {
                  signed char c;
                  char buf[3] = {0};

                  c = (signed char)*((char*)data + index + i);
                  pgmoneta_snprintf(&buf[0], sizeof(buf), "%02X", c);

                  l = pgmoneta_append(l, &buf[0]);

                  if (c >= 32)
                  {
                     n = pgmoneta_append_char(n, c);
                  }
                  else
                  {
                     n = pgmoneta_append_char(n, '?');
                  }
               }

               t = pgmoneta_append(t, l);
               t = pgmoneta_append_char(t, ' ');
               t = pgmoneta_append(t, n);

               output_log_line(t);

               free(t);
               t = NULL;

               free(l);
               l = NULL;

               free(n);
               n = NULL;

               count -= LINE_LENGTH;
               index += LINE_LENGTH;
            }
         }
         else
         {
            size_t offset = 0;
            size_t remaining = size;
            bool full_line = false;

            while (remaining > 0)
            {
               char* t = NULL;
               char* n = NULL;
               char* l = NULL;
               size_t count = MIN((int)remaining, (int)LINE_LENGTH);

               for (size_t i = 0; i < count; i++)
               {
                  signed char c;
                  char buf[3] = {0};

                  c = (signed char)*((char*)data + offset + i);
                  pgmoneta_snprintf(&buf[0], sizeof(buf), "%02X", c);

                  l = pgmoneta_append(l, &buf[0]);

                  if (c >= 32)
                  {
                     n = pgmoneta_append_char(n, c);
                  }
                  else
                  {
                     n = pgmoneta_append_char(n, '?');
                  }
               }

               /* pgmoneta_append() returns its input on allocation
                  failure, so l is still NULL if the first append failed. */
               if (l == NULL)
               {
                  free(n);
                  n = NULL;
                  break;
               }

               if (strlen(l) == LINE_LENGTH * 2)
               {
                  full_line = true;
               }
               else if (full_line)
               {
                  if (strlen(l) < LINE_LENGTH * 2)
                  {
                     size_t chars_missing = (LINE_LENGTH * 2) - strlen(l);
                     for (size_t i = 0; i < chars_missing; i++)
                     {
                        l = pgmoneta_append_char(l, ' ');
                     }
                  }
               }

               t = pgmoneta_append(t, l);
               t = pgmoneta_append_char(t, ' ');
               t = pgmoneta_append(t, n);

               output_log_line(t);

               free(t);
               t = NULL;

               free(l);
               l = NULL;

               free(n);
               n = NULL;

               remaining -= count;
               offset += count;
            }
         }

         atomic_store(&config->log_lock, STATE_FREE);

         if (previous != 0)
         {
            pgmoneta_log_warn("Took over the log lock from process %d, which no longer exists", (int)previous);
         }
      }
   }
}

static void
output_log_line(char* l)
{
   struct common_configuration* config;

   config = (struct common_configuration*)shmem;

   if (config->log_type == PGMONETA_LOGGING_TYPE_CONSOLE)
   {
      fprintf(stdout, "%s", l);
      fprintf(stdout, "\n");
      fflush(stdout);
   }
   else if (config->log_type == PGMONETA_LOGGING_TYPE_FILE)
   {
      fprintf(log_file, "%s", l);
      fprintf(log_file, "\n");
      fflush(log_file);
   }
}

void
pgmoneta_print_bytes_binary(void* ptr, size_t n)
{
   unsigned char* p = (unsigned char*)ptr;
   for (size_t i = 0; i < n; i++)
   {
      for (int bit = 7; bit >= 0; bit--)
      {
         putchar((p[i] & (1 << bit)) ? '1' : '0');
      }
      putchar(' ');
   }
   putchar('\n');
}

static bool
log_rotation_enabled(void)
{
   struct common_configuration* config;
   config = (struct common_configuration*)shmem;

   // disable log rotation in the case
   // logging is not to a file
   if (config->log_type != PGMONETA_LOGGING_TYPE_FILE)
   {
      log_rotation_disable();
      return false;
   }

   // log rotation is enabled if either log_rotation_age or
   // log_rotation_size is enabled
   return pgmoneta_time_is_valid(config->log_rotation_age) || config->log_rotation_size != PGMONETA_LOGGING_ROTATION_DISABLED;
}

static void
log_rotation_disable(void)
{
   struct common_configuration* config;
   config = (struct common_configuration*)shmem;

   config->log_rotation_age = PGMONETA_TIME_DISABLED;
   config->log_rotation_size = PGMONETA_LOGGING_ROTATION_DISABLED;
   next_log_rotation_age = 0;
}

static bool
log_rotation_required(void)
{
   struct stat log_stat;
   struct common_configuration* config;

   config = (struct common_configuration*)shmem;

   if (!log_rotation_enabled())
   {
      return false;
   }

   if (stat(current_log_path, &log_stat))
   {
      return false;
   }

   if (config->log_rotation_size > 0 && log_stat.st_size >= config->log_rotation_size)
   {
      return true;
   }

   if (pgmoneta_time_is_valid(config->log_rotation_age) && next_log_rotation_age > 0 && next_log_rotation_age <= log_stat.st_ctime)
   {
      return true;
   }

   return false;
}

static bool
log_rotation_set_next_rotation_age(void)
{
   struct common_configuration* config;
   time_t now;

   config = (struct common_configuration*)shmem;

   if (config->log_type == PGMONETA_LOGGING_TYPE_FILE && pgmoneta_time_is_valid(config->log_rotation_age))
   {
      now = time(NULL);
      if (!now)
      {
         config->log_rotation_age = PGMONETA_TIME_DISABLED;
         return false;
      }

      next_log_rotation_age = now + pgmoneta_time_convert(config->log_rotation_age, FORMAT_TIME_S);
      return true;
   }
   else
   {
      config->log_rotation_age = PGMONETA_TIME_DISABLED;
      return false;
   }
}

static int
log_file_open(void)
{
   struct common_configuration* config;
   time_t htime;
   struct tm* tm;

   config = (struct common_configuration*)shmem;
   if (config->log_type == PGMONETA_LOGGING_TYPE_FILE)
   {
      htime = time(NULL);
      if (!htime)
      {
         goto error;
      }

      tm = localtime(&htime);
      if (tm == NULL)
      {
         goto error;
      }

      if (strftime(current_log_path, sizeof(current_log_path), config->log_path, tm) <= 0)
      {
         // cannot parse the format string, fallback to default logging
         memcpy(current_log_path, "pgmoneta.log", strlen("pgmoneta.log"));
         log_rotation_disable();
      }

      log_file = fopen(current_log_path, (config->log_mode == PGMONETA_LOGGING_MODE_CREATE && log_file == NULL) ? "w" : "a");

      if (!log_file)
      {
         goto error;
      }

      log_rotation_set_next_rotation_age();
   }

   return 0;

error:

   if (log_file != NULL)
   {
      fclose(log_file);
      errno = 0;
      log_file = NULL;
   }
   return 1;
}

static void
log_file_rotate(void)
{
   if (log_rotation_enabled())
   {
      fflush(log_file);
      fclose(log_file);
      log_file = NULL;
      log_file_open();
   }
}

/**
 * Take the log lock, which holds the identity of its holder. A process killed
 * while it holds the lock never releases it, so take the lock over when its
 * holder has exited, or is a zombie that its parent has not reaped yet.
 * @param config The configuration
 * @return The pid the lock was taken over from, or 0
 */
static pid_t
log_lock_acquire(struct common_configuration* config)
{
   int saved_errno = errno;
   unsigned long long self = log_lock_identity();
   unsigned long long owner;
   int spins = 0;

   while (true)
   {
      owner = STATE_FREE;
      if (atomic_compare_exchange_strong(&config->log_lock, &owner, self))
      {
         owner = STATE_FREE;
         break;
      }

      /* Check the holder only once every 1000 iterations (about a second), so
       * a slow holder does not make every waiter read /proc each millisecond */
      if (owner != self && ++spins >= 1000)
      {
         spins = 0;
         if (log_lock_holder_dead(owner) &&
             atomic_compare_exchange_strong(&config->log_lock, &owner, self))
         {
            break;
         }
      }

      SLEEP(1000000L);
   }

   errno = saved_errno;

   return (pid_t)(owner >> 32);
}

/**
 * Get the identity of this process for the log lock: the pid in the high
 * 32 bits and the start time in the low 32 bits. The pid alone is not enough,
 * since it can be reused after the holder has exited.
 * @return The identity
 */
static unsigned long long
log_lock_identity(void)
{
   unsigned long long identity = atomic_load(&log_identity);
   uint32_t start_time = 0;

   if (identity == 0)
   {
      process_running(getpid(), &start_time);
      identity = ((unsigned long long)getpid() << 32) | start_time;

      /* A child process must not use the identity of its parent */
      if (pthread_atfork(NULL, NULL, log_lock_identity_reset) == 0)
      {
         atomic_store(&log_identity, identity);
      }
   }

   return identity;
}

/**
 * Forget the identity of the parent process after a fork
 */
static void
log_lock_identity_reset(void)
{
   atomic_store(&log_identity, 0);
}

/**
 * Is the holder of the log lock gone, a zombie, or is its pid used by
 * another process now
 * @param owner The identity of the holder
 * @return True if the holder no longer runs, otherwise false
 */
static bool
log_lock_holder_dead(unsigned long long owner)
{
   uint32_t owner_start_time = (uint32_t)owner;
   uint32_t start_time = 0;

   if (!process_running((pid_t)(owner >> 32), &start_time))
   {
      return true;
   }

   return owner_start_time != 0 && start_time != 0 && owner_start_time != start_time;
}

/**
 * Is the process running, so neither gone nor a zombie
 * @param pid The pid
 * @param start_time The low 32 bits of the start time, or 0 if it is unknown
 * @return True if it is running, otherwise false
 */
static bool
process_running(pid_t pid, uint32_t* start_time)
{
#if defined(HAVE_LINUX)
   char path[64];
   char buf[512];
   char* p = NULL;
   size_t n;
   FILE* f = NULL;
#elif defined(HAVE_OSX)
   int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
   struct kinfo_proc kp;
   size_t len = sizeof(kp);
#endif

   *start_time = 0;

   if (kill(pid, 0) == -1 && errno == ESRCH)
   {
      return false;
   }

#if defined(HAVE_LINUX)
   pgmoneta_snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
   f = fopen(path, "r");
   if (f == NULL)
   {
      return errno != ENOENT;
   }

   n = fread(buf, 1, sizeof(buf) - 1, f);
   fclose(f);
   buf[n] = '\0';

   /* The state follows the command name, which is in parentheses */
   p = strrchr(buf, ')');
   if (p == NULL || p[1] != ' ')
   {
      return true;
   }

   if (p[2] == 'Z')
   {
      return false;
   }

   /* The state is field 3, and the start time is field 22 */
   p += 2;
   for (int i = 3; i < 22 && p != NULL; i++)
   {
      p = strchr(p, ' ');
      if (p != NULL)
      {
         p++;
      }
   }

   if (p != NULL)
   {
      *start_time = (uint32_t)strtoull(p, NULL, 10);
   }

   return true;
#elif defined(HAVE_OSX)
   memset(&kp, 0, sizeof(kp));
   if (sysctl(mib, 4, &kp, &len, NULL, 0) == -1)
   {
      return true;
   }

   if (len == 0 || kp.kp_proc.p_stat == SZOMB)
   {
      return false;
   }

   /* In milliseconds */
   *start_time = (uint32_t)((uint64_t)kp.kp_proc.p_starttime.tv_sec * 1000 + (uint64_t)kp.kp_proc.p_starttime.tv_usec / 1000);

   return true;
#else
   return true;
#endif
}
