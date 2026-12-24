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
 *
 */
#include <pgmoneta.h>
#include <logging.h>
#include <shmem.h>
#include <tscommon.h>
#include <mctf.h>

#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t start_holder(struct main_configuration* config);
static bool can_log(void);
static void stop(pid_t pid);

MCTF_TEST(test_logging_lock_holder_killed)
{
   struct main_configuration* config = NULL;
   pid_t holder = -1;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   /* Killed but not reaped yet: the holder is a zombie */
   holder = start_holder(config);
   MCTF_ASSERT(holder > 0, cleanup, "could not start the lock holder");
   kill(holder, SIGKILL);
   MCTF_ASSERT(can_log(), cleanup, "logging is stuck while the killed holder is a zombie");
   stop(holder);
   holder = -1;

   /* Killed and reaped: the holder is gone */
   holder = start_holder(config);
   MCTF_ASSERT(holder > 0, cleanup, "could not start the lock holder");
   stop(holder);
   holder = -1;
   MCTF_ASSERT(can_log(), cleanup, "logging is stuck after the killed holder was reaped");

   MCTF_ASSERT_INT_EQ(atomic_load(&config->common.log_lock), STATE_FREE, cleanup, "log lock not released");

cleanup:
   if (holder > 0)
   {
      stop(holder);
   }
   if (config != NULL)
   {
      /* Don't leave the lock held for the following tests */
      atomic_store(&config->common.log_lock, STATE_FREE);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_logging_error_under_rlimit_nproc)
{
   struct main_configuration* config = NULL;
   int old_level = PGMONETA_LOGGING_LEVEL_INFO;
   pid_t pid = -1;
   int status = 0;
   bool finished = false;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   old_level = config->common.log_level;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_DEBUG5;

   pid = fork();
   if (pid == 0)
   {
#ifdef RLIMIT_NPROC
      struct rlimit rl = {0, 0};
      setrlimit(RLIMIT_NPROC, &rl);
#endif
      pgmoneta_log_error("test_logging_error_under_rlimit_nproc: error under RLIMIT_NPROC");
      _exit(0);
   }

   MCTF_ASSERT(pid > 0, cleanup, "could not fork child");

   for (int i = 0; i < 500; i++)
   {
      if (waitpid(pid, &status, WNOHANG) == pid)
      {
         finished = WIFEXITED(status) && WEXITSTATUS(status) == 0;
         pid = -1;
         break;
      }
      usleep(10000);
   }

   MCTF_ASSERT(finished, cleanup, "logging error hung under RLIMIT_NPROC");
   MCTF_ASSERT_INT_EQ(atomic_load(&config->common.log_lock), STATE_FREE, cleanup, "log lock not released");

cleanup:
   if (pid > 0)
   {
      stop(pid);
   }
   if (config != NULL)
   {
      config->common.log_level = old_level;
      atomic_store(&config->common.log_lock, STATE_FREE);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

/* Fork a process that takes the log lock and never releases it */
static pid_t
start_holder(struct main_configuration* config)
{
   pid_t pid;
   int waits = 0;

   pid = fork();
   if (pid == 0)
   {
      int expected = STATE_FREE;

      while (!atomic_compare_exchange_strong(&config->common.log_lock, &expected, (int)getpid()))
      {
         expected = STATE_FREE;
         usleep(1000);
      }

      while (true)
      {
         pause();
      }
   }

   if (pid < 0)
   {
      return -1;
   }

   while (atomic_load(&config->common.log_lock) != (int)pid)
   {
      if (waits++ >= 5000)
      {
         stop(pid);
         return -1;
      }
      usleep(1000);
   }

   return pid;
}

/* Log from a new process, which must finish within 5 seconds */
static bool
can_log(void)
{
   pid_t pid;
   int status = 0;

   pid = fork();
   if (pid == 0)
   {
      pgmoneta_log_info("test_logging_lock_holder_killed: logging after the holder was killed");
      _exit(0);
   }

   if (pid < 0)
   {
      return false;
   }

   for (int i = 0; i < 500; i++)
   {
      if (waitpid(pid, &status, WNOHANG) == pid)
      {
         return WIFEXITED(status) && WEXITSTATUS(status) == 0;
      }
      usleep(10000);
   }

   stop(pid);

   return false;
}

static void
stop(pid_t pid)
{
   kill(pid, SIGKILL);
   waitpid(pid, NULL, 0);
}
