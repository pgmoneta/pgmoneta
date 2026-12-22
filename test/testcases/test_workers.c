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
#include <workers.h>
#include <tscommon.h>
#include <mctf.h>

#include <signal.h>
#include <stdbool.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

MCTF_TEST(test_workers_initialize_invalid_and_cleanup)
{
   struct workers* workers = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_workers_initialize(0, &workers) != 0, cleanup, "expected error for 0 workers");
   MCTF_ASSERT_PTR_NULL(workers, cleanup, "workers should remain NULL on error");

   MCTF_ASSERT(pgmoneta_workers_initialize(-1, &workers) != 0, cleanup, "expected error for negative workers");
   MCTF_ASSERT_PTR_NULL(workers, cleanup, "workers should remain NULL on error");

   MCTF_ASSERT_INT_EQ(pgmoneta_workers_initialize(2, &workers), 0, cleanup, "expected success for 2 workers");
   MCTF_ASSERT_PTR_NONNULL(workers, cleanup, "workers should be non-NULL");
   pgmoneta_workers_destroy(workers);
   workers = NULL;

cleanup:
   if (workers != NULL)
   {
      pgmoneta_workers_destroy(workers);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_workers_initialize_rlimit_nproc)
{
   struct main_configuration* config = NULL;
   int old_level = PGMONETA_LOGGING_LEVEL_INFO;
   pid_t pid = -1;
   int status = 0;
   bool finished = false;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   /* Suppress ERROR backtrace logging so Debug builds do not hit #2088 when fork() fails under RLIMIT_NPROC. */
   old_level = config->common.log_level;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_FATAL;

   pid = fork();
   if (pid == 0)
   {
      struct workers* workers = NULL;
      int ret;
#ifdef RLIMIT_NPROC
      struct rlimit rl = {0, 0};
      setrlimit(RLIMIT_NPROC, &rl);
#endif
      ret = pgmoneta_workers_initialize(4, &workers);
      if (ret == 0 && workers != NULL)
      {
         pgmoneta_workers_destroy(workers);
         _exit(0);
      }
      _exit(workers == NULL ? 0 : 1);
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

   MCTF_ASSERT(finished, cleanup, "pgmoneta_workers_initialize hung or failed cleanup under RLIMIT_NPROC");

cleanup:
   if (pid > 0)
   {
      kill(pid, SIGKILL);
      waitpid(pid, NULL, 0);
   }
   if (config != NULL)
   {
      config->common.log_level = old_level;
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
