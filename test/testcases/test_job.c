/*
 * Copyright (C) 2027 The pgmoneta community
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
#include <configuration.h>
#include <fault_inject.h>
#include <job.h>
#include <json.h>
#include <management.h>
#include <mctf.h>
#include <shmem.h>
#include <tsclient.h>
#include <tscommon.h>
#include <utils.h>
#include <workflow.h>

/* system */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static struct json*
job_metadata(struct json* payload)
{
   struct json* response = NULL;

   response = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_RESPONSE);
   if (response == NULL)
   {
      return NULL;
   }

   return (struct json*)pgmoneta_json_get(response, MANAGEMENT_CATEGORY_JOB);
}

MCTF_TEST(test_job_lifecycle_metadata)
{
   struct main_configuration* config = NULL;
   struct json* response = NULL;
   struct json* job = NULL;
   char path[MAX_EXTRA_PATH] = {0};
   char* id = NULL;
   char* state = NULL;
   char* started_at = NULL;
   char* updated_at = NULL;
   char* finished_at = NULL;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(config->base_dir), 0, cleanup, "failed to create test base directory");
   pgmoneta_snprintf(path, sizeof(path), "%s/%s", config->base_dir, JOBS_DIR);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "failed to create jobs directory");

   MCTF_ASSERT_INT_EQ(pgmoneta_job_init(PRIMARY_SERVER, WORKFLOW_TYPE_ARCHIVE), 0, cleanup, "job initialization failed");
   pgmoneta_job_update_state(PRIMARY_SERVER, JOB_STATE_RUNNING);
   pgmoneta_job_update_phase(PRIMARY_SERVER, PHASE_NONE);

   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&response), 0, cleanup, "failed to create response JSON");
   MCTF_ASSERT_INT_EQ(pgmoneta_job_add_async_data(PRIMARY_SERVER, response), 0, cleanup, "failed to fill job response");
   MCTF_ASSERT(pgmoneta_job_is_active(PRIMARY_SERVER), cleanup, "running job is not active");

   id = (char*)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_JOB_ID);
   state = (char*)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_JOB_STATE);
   MCTF_ASSERT_PTR_NONNULL(id, cleanup, "job response has no id");
   MCTF_ASSERT_STR_EQ(state, "Running", cleanup, "job response has an unexpected state");

   pgmoneta_job_update_state(PRIMARY_SERVER, JOB_STATE_COMPLETED);
   MCTF_ASSERT_INT_EQ(pgmoneta_job_finish(PRIMARY_SERVER, response), 0, cleanup, "job finish failed");
   MCTF_ASSERT(!pgmoneta_job_is_active(PRIMARY_SERVER), cleanup, "finished job is still active");

   job = (struct json*)pgmoneta_json_get(response, MANAGEMENT_CATEGORY_JOB);
   MCTF_ASSERT_PTR_NONNULL(job, cleanup, "persisted job payload has no job metadata");
   started_at = (char*)pgmoneta_json_get(job, MANAGEMENT_ARGUMENT_JOB_START_TIME);
   updated_at = (char*)pgmoneta_json_get(job, MANAGEMENT_ARGUMENT_JOB_UPDATED_TIME);
   finished_at = (char*)pgmoneta_json_get(job, MANAGEMENT_ARGUMENT_JOB_END_TIME);
   MCTF_ASSERT_PTR_NONNULL(started_at, cleanup, "job start timestamp is absent");
   MCTF_ASSERT_PTR_NONNULL(updated_at, cleanup, "job update timestamp is absent");
   MCTF_ASSERT_PTR_NONNULL(finished_at, cleanup, "job end timestamp is absent");

cleanup:
   pgmoneta_json_destroy(response);
   pgmoneta_job_cleanup(PRIMARY_SERVER);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_job_restore_retry_preserves_failed_result)
{
   struct main_configuration* config = NULL;
   struct json* payload = NULL;
   struct json* failed = NULL;
   struct json* completed = NULL;
   struct json* metadata = NULL;
   void* saved_shmem = shmem;
   const char* tmpdir = getenv("TMPDIR");
   char directory[MAX_PATH];
   char jobs[MAX_EXTRA_PATH];
   char path[MAX_EXTRA_PATH];
   char original_id[MISC_LENGTH];
   char retry_id[MISC_LENGTH];
   bool created = false;
   bool same_second = false;
   int length;

   config = calloc(1, sizeof(*config));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   shmem = config;
   MCTF_ASSERT_INT_EQ(pgmoneta_init_main_configuration(config), 0, cleanup, "configuration init failed");
   config->common.number_of_servers = 1;

   length = pgmoneta_snprintf(directory, sizeof(directory), "%s/pgmoneta-job-retry-XXXXXX", tmpdir != NULL ? tmpdir : "/tmp");
   MCTF_ASSERT(length > 0 && (size_t)length < sizeof(directory), cleanup, "temporary directory path is too long");
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(directory), cleanup, "temporary directory creation failed");
   created = true;
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", directory);
   pgmoneta_snprintf(jobs, sizeof(jobs), "%s/%s", directory, JOBS_DIR);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(jobs), 0, cleanup, "jobs directory creation failed");
   MCTF_ASSERT_INT_EQ(chmod(jobs, S_IWUSR | S_IXUSR), 0, cleanup, "could not disable listing the jobs directory");

   for (int attempt = 0; attempt < 5; attempt++)
   {
      time_t start = time(NULL);
      MCTF_ASSERT_INT_EQ(pgmoneta_job_init(0, WORKFLOW_TYPE_RESTORE), 0, cleanup, "original restore job initialization failed");
      pgmoneta_snprintf(original_id, sizeof(original_id), "%s", config->common.servers[0].job.id);
      pgmoneta_job_update_state(0, JOB_STATE_RUNNING);
      pgmoneta_job_owner_exited(getpid());
      MCTF_ASSERT(!pgmoneta_job_is_active(0), cleanup, "failed restore job is still active");

      MCTF_ASSERT_INT_EQ(pgmoneta_job_init(0, WORKFLOW_TYPE_RESTORE), 0, cleanup, "retry restore job initialization failed");
      if (time(NULL) == start)
      {
         same_second = true;
         break;
      }

      pgmoneta_job_cleanup(0);
   }

   MCTF_ASSERT(same_second, cleanup, "could not start both restore jobs in the same second");
   pgmoneta_snprintf(retry_id, sizeof(retry_id), "%s", config->common.servers[0].job.id);
   MCTF_ASSERT(strcmp(original_id, retry_id) != 0, cleanup, "retry reused the original job ID");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&payload), 0, cleanup, "job payload allocation failed");
   pgmoneta_job_update_state(0, JOB_STATE_COMPLETED);
   MCTF_ASSERT_INT_EQ(pgmoneta_job_finish(0, payload), 0, cleanup, "retry job finish failed");

   pgmoneta_snprintf(path, sizeof(path), "%s/%s%s%s", jobs, JOB_FILE_PREFIX, original_id, JOB_FILE_EXTENSION);
   MCTF_ASSERT_INT_EQ(pgmoneta_json_read_file(path, &failed), 0, cleanup, "original job result is missing");
   metadata = (struct json*)pgmoneta_json_get(failed, MANAGEMENT_CATEGORY_JOB);
   MCTF_ASSERT_PTR_NONNULL(metadata, cleanup, "original job metadata is missing");
   MCTF_ASSERT_STR_EQ((char*)pgmoneta_json_get(metadata, MANAGEMENT_ARGUMENT_JOB_STATE), "Failed", cleanup, "original job state changed");

   pgmoneta_snprintf(path, sizeof(path), "%s/%s%s%s", jobs, JOB_FILE_PREFIX, retry_id, JOB_FILE_EXTENSION);
   MCTF_ASSERT_INT_EQ(pgmoneta_json_read_file(path, &completed), 0, cleanup, "retry job result is missing");
   metadata = (struct json*)pgmoneta_json_get(completed, MANAGEMENT_CATEGORY_JOB);
   MCTF_ASSERT_PTR_NONNULL(metadata, cleanup, "retry job metadata is missing");
   MCTF_ASSERT_STR_EQ((char*)pgmoneta_json_get(metadata, MANAGEMENT_ARGUMENT_JOB_STATE), "Completed", cleanup, "retry job did not complete");

cleanup:
   pgmoneta_json_destroy(payload);
   pgmoneta_json_destroy(failed);
   pgmoneta_json_destroy(completed);
   shmem = saved_shmem;
   free(config);
   if (created)
   {
      chmod(jobs, S_IRWXU);
      pgmoneta_delete_directory(directory);
   }
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_job_finish_preserves_result_on_write_failure)
{
   struct main_configuration* config = NULL;
   struct json* payload = NULL;
   struct json* published = NULL;
   void* saved_shmem = shmem;
   struct rlimit original;
   void (*old_handler)(int) = SIG_ERR;
   char directory[] = "/tmp/pgmoneta-job-write-XXXXXX";
   char jobs[MAX_EXTRA_PATH];
   char path[MAX_EXTRA_PATH];
   bool created = false;

   config = calloc(1, sizeof(*config));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   shmem = config;
   MCTF_ASSERT_INT_EQ(pgmoneta_init_main_configuration(config), 0, cleanup, "configuration init failed");
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(directory), cleanup, "temporary directory creation failed");
   created = true;
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", directory);
   pgmoneta_snprintf(jobs, sizeof(jobs), "%s/%s", directory, JOBS_DIR);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(jobs), 0, cleanup, "jobs directory creation failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_job_init(0, WORKFLOW_TYPE_ARCHIVE), 0, cleanup, "job initialization failed");
   pgmoneta_job_update_state(0, JOB_STATE_COMPLETED);
   pgmoneta_snprintf(path, sizeof(path), "%s/%s/%s%s%s", directory, JOBS_DIR, JOB_FILE_PREFIX,
                     config->common.servers[0].job.id, JOB_FILE_EXTENSION);
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&published), 0, cleanup, "existing result allocation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_put(published, "Result", (uintptr_t)"previous", ValueString),
                      0, cleanup, "existing result setup failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_write_file(path, published), 0, cleanup, "existing result write failed");
   pgmoneta_json_destroy(published);
   published = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&payload), 0, cleanup, "job payload allocation failed");

   PGMONETA_FAULT_BEGIN(original, old_handler);
   MCTF_ASSERT(old_handler != SIG_ERR, cleanup, "failed to ignore SIGXFSZ");
   struct rlimit capped = original;
   capped.rlim_cur = 64;
   MCTF_ASSERT_INT_EQ(setrlimit(RLIMIT_FSIZE, &capped), 0, cleanup, "failed to cap file size");
   int result = pgmoneta_job_finish(0, payload);
   PGMONETA_FAULT_END(original, old_handler);

   MCTF_ASSERT_INT_EQ(result, -1, cleanup, "truncated job result was reported as successful");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_read_file(path, &published), 0, cleanup, "existing job result became unreadable");
   MCTF_ASSERT_STR_EQ((char*)pgmoneta_json_get(published, "Result"), "previous", cleanup, "existing job result changed");

cleanup:
   if (old_handler != SIG_ERR)
   {
      PGMONETA_FAULT_END(original, old_handler);
   }
   pgmoneta_json_destroy(payload);
   pgmoneta_json_destroy(published);
   shmem = saved_shmem;
   free(config);
   if (created)
   {
      pgmoneta_delete_directory(directory);
   }
   MCTF_FINISH();
}
