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
#include <stdint.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned long long identity(pid_t pid, uint32_t start_time);
static pid_t start_holder(struct main_configuration* config, uint32_t start_time);
static bool can_log(void);
static bool finishes(pid_t pid);
static void stop(pid_t pid);

MCTF_TEST(test_logging_lock_holder_killed)
{
   struct main_configuration* config = NULL;
   pid_t holder = -1;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   /* Killed but not reaped yet: the holder is a zombie */
   holder = start_holder(config, 0);
   MCTF_ASSERT(holder > 0, cleanup, "could not start the lock holder");
   kill(holder, SIGKILL);
   MCTF_ASSERT(can_log(), cleanup, "logging is stuck while the killed holder is a zombie");
   stop(holder);
   holder = -1;

   /* Killed and reaped: the holder is gone */
   holder = start_holder(config, 0);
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

MCTF_TEST(test_logging_lock_pid_reused)
{
   struct main_configuration* config = NULL;
   pid_t holder = -1;
   pid_t pid = -1;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   /* The pid is running, but it did not start when the holder did */
   holder = start_holder(config, 1);
   MCTF_ASSERT(holder > 0, cleanup, "could not start the lock holder");
   MCTF_ASSERT(can_log(), cleanup, "logging is stuck when another process has the pid of the holder");
   stop(holder);
   holder = -1;

   /* The process that logs has the pid of the holder itself */
   pid = fork();
   if (pid == 0)
   {
      atomic_store(&config->common.log_lock, identity(getpid(), 1));
      pgmoneta_log_info("test_logging_lock_pid_reused: logging with the pid of the holder");
      _exit(0);
   }
   MCTF_ASSERT(pid > 0, cleanup, "could not fork");
   MCTF_ASSERT(finishes(pid), cleanup, "logging is stuck when this process has the pid of the holder");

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

MCTF_TEST(test_logging_lock_holder_running)
{
   struct main_configuration* config = NULL;
   pid_t holder = -1;
   unsigned long long owner = STATE_FREE;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   /* This process has logged, but the holder must not use its identity */
   pgmoneta_log_info("test_logging_lock_holder_running: logging before the fork");

   /* Get the value that a logging process stores in the lock */
   holder = fork();
   if (holder == 0)
   {
      while (true)
      {
         pgmoneta_log_info("test_logging_lock_holder_running: logging");
      }
   }
   MCTF_ASSERT(holder > 0, cleanup, "could not fork");
   for (int i = 0; i < 50000000 && owner == STATE_FREE; i++)
   {
      owner = atomic_load(&config->common.log_lock);
   }
   kill(holder, SIGSTOP);
   MCTF_ASSERT(owner >> 32 == (unsigned long long)holder, cleanup, "the holder did not take the lock");
#if defined(__linux__) || defined(__APPLE__)
   /* The other platforms have no start time */
   MCTF_ASSERT((uint32_t)owner != 0, cleanup, "the holder did not store its start time");
#endif

   /* The holder is stopped, but it is running, so the lock is still its own */
   atomic_store(&config->common.log_lock, owner);
   MCTF_ASSERT(!can_log(), cleanup, "the lock was taken over from a running holder");

   stop(holder);
   holder = -1;
   MCTF_ASSERT(can_log(), cleanup, "logging is stuck after the holder was killed");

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

/* The value of the log lock: the pid and the start time of the holder */
static unsigned long long
identity(pid_t pid, uint32_t start_time)
{
   return ((unsigned long long)pid << 32) | start_time;
}

/* Fork a process that takes the log lock and never releases it */
static pid_t
start_holder(struct main_configuration* config, uint32_t start_time)
{
   pid_t pid;
   int waits = 0;

   pid = fork();
   if (pid == 0)
   {
      unsigned long long expected = STATE_FREE;

      while (!atomic_compare_exchange_strong(&config->common.log_lock, &expected, identity(getpid(), start_time)))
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

   while (atomic_load(&config->common.log_lock) != identity(pid, start_time))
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

   pid = fork();
   if (pid == 0)
   {
      pgmoneta_log_info("test_logging: logging while the lock is held");
      _exit(0);
   }

   return pid > 0 && finishes(pid);
}

/* Does the process exit with 0 within 5 seconds, otherwise kill it */
static bool
finishes(pid_t pid)
{
   int status = 0;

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
