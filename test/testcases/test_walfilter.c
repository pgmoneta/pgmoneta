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

#include <shmem.h>
#include <pgmoneta.h>
#include <mctf.h>
#include <tscommon.h>
#include <tswalfilter.h>
#include <tswalinfo.h>
#include <tswalutils.h>
#include <walfile.h>
#include <walfile/pg_control.h>
#include <walfile/rm_heap.h>
#include <walfile/rmgr.h>
#include <utils.h>
#include <yaml_utils.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#define WALFILTER_TEST_SUBDIR "/walfilter"

static int
create_mock_wal_file(char* path, struct walfile** wf_out)
{
   struct walfile* wf = NULL;

   wf = pgmoneta_test_generate_check_point_shutdown_v17();
   if (wf == NULL)
   {
      return 1;
   }

   if (pgmoneta_write_walfile(wf, -1, path) != 0)
   {
      pgmoneta_destroy_walfile(wf);
      return 1;
   }

   *wf_out = wf;
   return 0;
}

static int
ensure_directory(const char* dir)
{
   if (access(dir, F_OK) != 0)
   {
      if (mkdir(dir, 0700) != 0)
      {
         return 1;
      }
   }
   return 0;
}

static int
write_yaml_config(const char* yaml_path, const char* source_dir, const char* target_dir,
                  const char** operations, int op_count, const int* xids, int xid_count)
{
   FILE* f = NULL;

   if (yaml_path == NULL || source_dir == NULL || target_dir == NULL)
   {
      return 1;
   }

   f = fopen(yaml_path, "w");
   if (f == NULL)
   {
      return 1;
   }

   fprintf(f, "source_dir: %s\n", source_dir);
   fprintf(f, "target_dir: %s\n", target_dir);

   if ((op_count > 0 && operations != NULL) || (xid_count > 0 && xids != NULL))
   {
      fprintf(f, "rules:\n");

      if (op_count > 0 && operations != NULL)
      {
         fprintf(f, "  - operations:\n");
         for (int i = 0; i < op_count; i++)
         {
            fprintf(f, "    - %s\n", operations[i]);
         }
      }

      if (xid_count > 0 && xids != NULL)
      {
         fprintf(f, "  - xids:\n");
         for (int i = 0; i < xid_count; i++)
         {
            fprintf(f, "    - %d\n", xids[i]);
         }
      }
   }

   fclose(f);
   return 0;
}

static bool shmem_allocated = false;

MCTF_MODULE_SETUP(walfilter)
{
   if (shmem == NULL)
   {
      pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem);
      memset(shmem, 0, sizeof(struct main_configuration));
      shmem_allocated = true;
   }
}

MCTF_MODULE_TEARDOWN(walfilter)
{
   if (shmem_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
      shmem_allocated = false;
   }
}

MCTF_TEST(test_walfilter_cli_usage)
{
   char* output = NULL;
   int exit_code = 1;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(pgmoneta_walfilter_cli(NULL, NULL, &output, &exit_code), 0,
                      cleanup, "Failed to execute walfilter CLI");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walfilter usage should return 0, output: %s",
                      output ? output : "<null>");
   MCTF_ASSERT(strstr(output, "pgmoneta-walfilter") != NULL, cleanup,
               "Expected 'pgmoneta-walfilter' in usage output");
   MCTF_ASSERT(strstr(output, "yaml_config_file") != NULL, cleanup,
               "Expected 'yaml_config_file' in usage output");
   MCTF_ASSERT(strstr(output, "Usage") != NULL, cleanup,
               "Expected 'Usage' in usage output");

cleanup:
   free(output);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walfilter_cli_passthrough)
{
   char base_dir[MAX_PATH];
   char source_dir[MAX_PATH];
   char target_dir[MAX_PATH];
   char wal_path[MAX_PATH];
   char yaml_path[MAX_PATH];
   char* output = NULL;
   char* walinfo_output = NULL;
   int exit_code = 1;
   int walinfo_exit = 1;
   struct walfile* wf = NULL;

   pgmoneta_test_setup();

   memset(base_dir, 0, sizeof(base_dir));
   memset(source_dir, 0, sizeof(source_dir));
   memset(target_dir, 0, sizeof(target_dir));
   memset(wal_path, 0, sizeof(wal_path));
   memset(yaml_path, 0, sizeof(yaml_path));

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s%s", TEST_BASE_DIR, WALFILTER_TEST_SUBDIR);
   pgmoneta_snprintf(source_dir, sizeof(source_dir), "%s/source", base_dir);
   pgmoneta_snprintf(target_dir, sizeof(target_dir), "%s/target", base_dir);
   pgmoneta_snprintf(wal_path, sizeof(wal_path), "%s%s", source_dir, RANDOM_WALFILE_NAME);
   pgmoneta_snprintf(yaml_path, sizeof(yaml_path), "%s/passthrough.yaml", base_dir);

   MCTF_ASSERT_INT_EQ(ensure_directory(base_dir), 0, cleanup, "Failed to create base directory");
   MCTF_ASSERT_INT_EQ(ensure_directory(source_dir), 0, cleanup, "Failed to create source directory");

   MCTF_ASSERT_INT_EQ(create_mock_wal_file(wal_path, &wf), 0, cleanup, "Failed to create mock WAL file");
   MCTF_ASSERT_INT_EQ(write_yaml_config(yaml_path, source_dir, target_dir, NULL, 0, NULL, 0), 0,
                      cleanup, "Failed to write YAML config");

   MCTF_ASSERT_INT_EQ(pgmoneta_walfilter_cli(yaml_path, NULL, &output, &exit_code), 0,
                      cleanup, "Failed to execute walfilter CLI");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup,
                      "walfilter passthrough should return 0, output: %s", output ? output : "<null>");

   MCTF_ASSERT(pgmoneta_exists(target_dir), cleanup, "Target directory was not created");

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(target_dir, NULL, &walinfo_output, &walinfo_exit), 0,
                      cleanup, "Failed to run walinfo on target directory");
   MCTF_ASSERT_INT_EQ(walinfo_exit, 0, cleanup,
                      "walinfo on target returned non-zero, output: %s", walinfo_output ? walinfo_output : "<null>");
   MCTF_ASSERT(strstr(walinfo_output, "XLOG") != NULL, cleanup,
               "Missing XLOG in filtered output");
   MCTF_ASSERT(strstr(walinfo_output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup,
               "Missing CHECKPOINT_SHUTDOWN in filtered output");

cleanup:
   free(walinfo_output);
   free(output);
   if (pgmoneta_exists(target_dir))
   {
      pgmoneta_delete_directory(target_dir);
   }
   if (pgmoneta_exists(yaml_path))
   {
      unlink(yaml_path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   if (pgmoneta_exists(wal_path))
   {
      unlink(wal_path);
   }
   if (pgmoneta_exists(source_dir))
   {
      pgmoneta_delete_directory(source_dir);
   }
   if (pgmoneta_exists(base_dir))
   {
      pgmoneta_delete_directory(base_dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int
write_raw_yaml(const char* yaml_path, const char* source_dir, const char* target_dir, const char* rules)
{
   FILE* f = fopen(yaml_path, "w");

   if (f == NULL)
   {
      return 1;
   }

   fprintf(f, "source_dir: %s\n", source_dir);
   fprintf(f, "target_dir: %s\n", target_dir);
   fprintf(f, "%s", rules);
   fclose(f);
   return 0;
}

MCTF_TEST(test_walfilter_cli_invalid_rules)
{
   char base_dir[MAX_PATH];
   char source_dir[MAX_PATH];
   char target_dir[MAX_PATH];
   char wal_path[MAX_PATH];
   char yaml_path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;
   struct walfile* wf = NULL;
   const char* invalid[] = {
      "rules:\n  - DELETE\n",
      "rule:\n  - xids:\n    - 1000\n",
      "ruls:\n  - xids:\n    - 1000\n",
      "Rules:\n  - xids:\n    - 1000\n",
      "filters:\n  xids: [1000]\n",
      "compresion: zstd\n",
      "rules:\n  - xids: [1000]\nfilters: []\n",
      "rules: ''\n",
      "rules: null\n",
      "rules: DELETE\n",
      "rules:\n  - [DELETE]\n",
      "rules:\n  - xids:\n",
      "rules:\n  - xids: 1000\n",
      "rules:\n  - operations: DELETE\n",
      "rules:\n  xids:\n    - 1000\n",
      "rules:\n  - xid:\n    - 1000\n",
      "rules:\n  - xids: {first: 1000}\n",
      "rules:\n  - xids:\n    - abc\n",
      "rules:\n  - xids:\n    - 0\n",
      "rules:\n  - xids:\n    - -5\n",
      "rules:\n  - xids:\n    - 99999999999\n",
      "rules:\n  - operations:\n    - DELET\n",
   };
   const char* valid[] = {
      "rules:\n",
      "rules:\n  # - xids: [1000]\ncompression: none\n",
      "rules: []\n",
      "rules:\n  - xids:\n    - 1000\n",
   };

   pgmoneta_test_setup();

   memset(base_dir, 0, sizeof(base_dir));
   memset(source_dir, 0, sizeof(source_dir));
   memset(target_dir, 0, sizeof(target_dir));
   memset(wal_path, 0, sizeof(wal_path));
   memset(yaml_path, 0, sizeof(yaml_path));

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s%s", TEST_BASE_DIR, WALFILTER_TEST_SUBDIR);
   pgmoneta_snprintf(source_dir, sizeof(source_dir), "%s/source", base_dir);
   pgmoneta_snprintf(target_dir, sizeof(target_dir), "%s/target", base_dir);
   pgmoneta_snprintf(wal_path, sizeof(wal_path), "%s%s", source_dir, RANDOM_WALFILE_NAME);
   pgmoneta_snprintf(yaml_path, sizeof(yaml_path), "%s/invalid_rules.yaml", base_dir);

   MCTF_ASSERT_INT_EQ(ensure_directory(base_dir), 0, cleanup, "Failed to create base directory");
   MCTF_ASSERT_INT_EQ(ensure_directory(source_dir), 0, cleanup, "Failed to create source directory");
   MCTF_ASSERT_INT_EQ(create_mock_wal_file(wal_path, &wf), 0, cleanup, "Failed to create mock WAL file");

   for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
   {
      if (pgmoneta_exists(target_dir))
      {
         pgmoneta_delete_directory(target_dir);
      }

      MCTF_ASSERT_INT_EQ(write_raw_yaml(yaml_path, source_dir, target_dir, invalid[i]), 0,
                         cleanup, "Failed to write YAML config");

      exit_code = 0;
      MCTF_ASSERT_INT_EQ(pgmoneta_walfilter_cli(yaml_path, NULL, &output, &exit_code), 0,
                         cleanup, "Failed to execute walfilter CLI");
      MCTF_ASSERT_INT_EQ(exit_code != 0, 1, cleanup, "walfilter should reject rules: %s output: %s",
                         invalid[i], output ? output : "<null>");
      MCTF_ASSERT(!pgmoneta_exists(target_dir), cleanup, "No filtered WAL should be written for invalid rules");

      free(output);
      output = NULL;
   }

   for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++)
   {
      MCTF_ASSERT_INT_EQ(write_raw_yaml(yaml_path, source_dir, target_dir, valid[i]), 0,
                         cleanup, "Failed to write YAML config");
      exit_code = 1;
      MCTF_ASSERT_INT_EQ(pgmoneta_walfilter_cli(yaml_path, NULL, &output, &exit_code), 0,
                         cleanup, "Failed to execute walfilter CLI");
      MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walfilter should accept rules: %s output: %s",
                         valid[i], output ? output : "<null>");
      MCTF_ASSERT(pgmoneta_exists(target_dir), cleanup, "Expected a WAL output directory");

      free(output);
      output = NULL;
      pgmoneta_delete_directory(target_dir);
   }

cleanup:
   free(output);
   if (pgmoneta_exists(target_dir))
   {
      pgmoneta_delete_directory(target_dir);
   }
   if (pgmoneta_exists(yaml_path))
   {
      unlink(yaml_path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   if (pgmoneta_exists(wal_path))
   {
      unlink(wal_path);
   }
   if (pgmoneta_exists(source_dir))
   {
      pgmoneta_delete_directory(source_dir);
   }
   if (pgmoneta_exists(base_dir))
   {
      pgmoneta_delete_directory(base_dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walfilter_cli_operation_delete)
{
   char base_dir[MAX_PATH];
   char source_dir[MAX_PATH];
   char target_dir[MAX_PATH];
   char wal_path[MAX_PATH];
   char yaml_path[MAX_PATH];
   char* output = NULL;
   char* walinfo_output = NULL;
   int exit_code = 1;
   int walinfo_exit = 1;
   struct walfile* wf = NULL;
   const char* operations[] = {"DELETE"};

   pgmoneta_test_setup();

   memset(base_dir, 0, sizeof(base_dir));
   memset(source_dir, 0, sizeof(source_dir));
   memset(target_dir, 0, sizeof(target_dir));
   memset(wal_path, 0, sizeof(wal_path));
   memset(yaml_path, 0, sizeof(yaml_path));

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s%s", TEST_BASE_DIR, WALFILTER_TEST_SUBDIR);
   pgmoneta_snprintf(source_dir, sizeof(source_dir), "%s/source_delete", base_dir);
   pgmoneta_snprintf(target_dir, sizeof(target_dir), "%s/target_delete", base_dir);
   pgmoneta_snprintf(wal_path, sizeof(wal_path), "%s%s", source_dir, RANDOM_WALFILE_NAME);
   pgmoneta_snprintf(yaml_path, sizeof(yaml_path), "%s/delete_filter.yaml", base_dir);

   MCTF_ASSERT_INT_EQ(ensure_directory(base_dir), 0, cleanup, "Failed to create base directory");
   MCTF_ASSERT_INT_EQ(ensure_directory(source_dir), 0, cleanup, "Failed to create source directory");

   wf = pgmoneta_test_generate_mixed_heap_wal_v17();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "Failed to generate mixed heap WAL file");
   MCTF_ASSERT_INT_EQ(pgmoneta_write_walfile(wf, -1, wal_path), 0, cleanup, "Failed to write mixed heap WAL file");

   MCTF_ASSERT_INT_EQ(write_yaml_config(yaml_path, source_dir, target_dir, operations, 1, NULL, 0), 0,
                      cleanup, "Failed to write YAML config with DELETE operation");

   MCTF_ASSERT_INT_EQ(pgmoneta_walfilter_cli(yaml_path, NULL, &output, &exit_code), 0,
                      cleanup, "Failed to execute walfilter CLI with DELETE filter");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup,
                      "walfilter DELETE filter should return 0, output: %s", output ? output : "<null>");

   MCTF_ASSERT(pgmoneta_exists(target_dir), cleanup, "Target directory was not created");

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(target_dir, NULL, &walinfo_output, &walinfo_exit), 0,
                      cleanup, "Failed to run walinfo on DELETE-filtered target");
   MCTF_ASSERT_INT_EQ(walinfo_exit, 0, cleanup,
                      "walinfo on DELETE-filtered target returned non-zero, output: %s",
                      walinfo_output ? walinfo_output : "<null>");
   MCTF_ASSERT(strstr(walinfo_output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup,
               "CHECKPOINT_SHUTDOWN should remain after DELETE filter");
   MCTF_ASSERT(strstr(walinfo_output, "INSERT") != NULL, cleanup,
               "HEAP INSERT should remain after DELETE filter");
   MCTF_ASSERT(strstr(walinfo_output, "DELETE") == NULL, cleanup,
               "HEAP DELETE should have been filtered out (converted to NOOP)");

cleanup:
   free(walinfo_output);
   free(output);
   if (pgmoneta_exists(target_dir))
   {
      pgmoneta_delete_directory(target_dir);
   }
   if (pgmoneta_exists(yaml_path))
   {
      unlink(yaml_path);
   }
   if (pgmoneta_exists(wal_path))
   {
      unlink(wal_path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   if (pgmoneta_exists(source_dir))
   {
      pgmoneta_delete_directory(source_dir);
   }
   if (pgmoneta_exists(base_dir))
   {
      pgmoneta_delete_directory(base_dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static bool
directory_has_file(const char* dir)
{
   DIR* d = opendir(dir);
   struct dirent* entry = NULL;
   bool found = false;

   if (d == NULL)
   {
      return false;
   }

   while (!found && (entry = readdir(d)) != NULL)
   {
      found = entry->d_name[0] != '.';
   }

   closedir(d);
   return found;
}

/**
 * Run walfilter on a WAL file with a filtered DELETE followed by the given
 * record, using a DELETE rule or an XID 200 rule.
 *
 * @param later The record after the DELETE
 * @param by_xid Filter by XID 200 instead of by operation
 * @param exit_code The walfilter exit code
 * @param written Whether filtered WAL was written to the target directory
 * @return 0 if walfilter could be run, otherwise 1
 */
static int
run_conflict_case(enum walfilter_later_record later, bool by_xid, int* exit_code, bool* written)
{
   char base_dir[MAX_PATH];
   char source_dir[MAX_PATH];
   char target_dir[MAX_PATH];
   char wal_path[MAX_PATH];
   char yaml_path[MAX_PATH];
   char* output = NULL;
   struct walfile* wf = NULL;
   const char* operations[] = {"DELETE"};
   const int xids[] = {200};
   int ret = 1;

   *exit_code = -1;
   *written = false;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s%s", TEST_BASE_DIR, WALFILTER_TEST_SUBDIR);
   pgmoneta_snprintf(source_dir, sizeof(source_dir), "%s/source_conflict", base_dir);
   pgmoneta_snprintf(target_dir, sizeof(target_dir), "%s/target_conflict", base_dir);
   pgmoneta_snprintf(wal_path, sizeof(wal_path), "%s%s", source_dir, RANDOM_WALFILE_NAME);
   pgmoneta_snprintf(yaml_path, sizeof(yaml_path), "%s/conflict.yaml", base_dir);

   if (pgmoneta_exists(target_dir))
   {
      pgmoneta_delete_directory(target_dir);
   }

   if (ensure_directory(base_dir) || ensure_directory(source_dir))
   {
      goto cleanup;
   }

   wf = pgmoneta_test_generate_walfilter_conflict_wal_v17(later);
   if (wf == NULL || pgmoneta_write_walfile(wf, -1, wal_path))
   {
      goto cleanup;
   }

   if (write_yaml_config(yaml_path, source_dir, target_dir,
                         by_xid ? NULL : operations, by_xid ? 0 : 1,
                         by_xid ? xids : NULL, by_xid ? 1 : 0))
   {
      goto cleanup;
   }

   if (pgmoneta_walfilter_cli(yaml_path, NULL, &output, exit_code))
   {
      goto cleanup;
   }

   *written = directory_has_file(target_dir);
   ret = 0;

cleanup:
   free(output);
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   if (pgmoneta_exists(target_dir))
   {
      pgmoneta_delete_directory(target_dir);
   }
   if (pgmoneta_exists(yaml_path))
   {
      unlink(yaml_path);
   }
   if (pgmoneta_exists(source_dir))
   {
      pgmoneta_delete_directory(source_dir);
   }
   return ret;
}

#define CONFLICT_TEST(name, later, by_xid, expect_fail)                                      \
   MCTF_TEST(name)                                                                           \
   {                                                                                         \
      int exit_code = -1;                                                                    \
      bool written = false;                                                                  \
                                                                                             \
      pgmoneta_test_setup();                                                                 \
      MCTF_ASSERT_INT_EQ(run_conflict_case(later, by_xid, &exit_code, &written), 0, cleanup, \
                         "Failed to run walfilter");                                         \
      if (expect_fail)                                                                       \
      {                                                                                      \
         MCTF_ASSERT(exit_code != 0, cleanup, "walfilter should refuse to filter");          \
         MCTF_ASSERT(!written, cleanup, "walfilter should not write filtered WAL");          \
      }                                                                                      \
      else                                                                                   \
      {                                                                                      \
         MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walfilter should succeed");              \
         MCTF_ASSERT(written, cleanup, "walfilter should write filtered WAL");               \
      }                                                                                      \
                                                                                             \
cleanup:                                                                                     \
      pgmoneta_test_teardown();                                                              \
      MCTF_FINISH();                                                                         \
   }

/* A later prune of the deleted tuple would remove it again during replay */
CONFLICT_TEST(test_walfilter_delete_then_prune_fails, WALFILTER_LATER_PRUNE_SAME, false, true)
/* A prune of another tuple on the same block is harmless */
CONFLICT_TEST(test_walfilter_delete_then_prune_other_passes, WALFILTER_LATER_PRUNE_OTHER, false, false)
/* A later full-page image of the block can carry the delete and its hint bits */
CONFLICT_TEST(test_walfilter_delete_then_image_fails, WALFILTER_LATER_IMAGE, false, true)
/* A B-tree DELETE whose conflict horizon covers the deleting XID removed index entries for its tuples */
CONFLICT_TEST(test_walfilter_delete_then_btree_delete_fails, WALFILTER_LATER_BTREE_NEWER, false, true)
/* A B-tree DELETE with an older conflict horizon is unrelated */
CONFLICT_TEST(test_walfilter_delete_then_older_btree_delete_passes, WALFILTER_LATER_BTREE_OLDER, false, false)
/* Nothing touches the deleted tuple later */
CONFLICT_TEST(test_walfilter_delete_without_conflict_passes, WALFILTER_LATER_NONE, false, false)
/* Filtering by XID has the same problem */
CONFLICT_TEST(test_walfilter_xid_then_prune_fails, WALFILTER_LATER_PRUNE_SAME, true, true)
CONFLICT_TEST(test_walfilter_xid_without_conflict_passes, WALFILTER_LATER_NONE, true, false)

MCTF_TEST(test_walfilter_cli_version_flag)
{
   char* output = NULL;
   int exit_code = 1;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(pgmoneta_walfilter_cli(NULL, "-V", &output, &exit_code), 0,
                      cleanup, "Failed to execute walfilter CLI with -V");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walfilter -V should exit successfully, output: %s", output ? output : "<null>");
   MCTF_ASSERT(output != NULL && strstr(output, "pgmoneta-walfilter") != NULL, cleanup, "Expected tool name in version output");
   MCTF_ASSERT(strstr(output, VERSION) != NULL, cleanup, "Expected version string in output");

cleanup:
   free(output);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walfilter_cli_help_flag)
{
   char* output = NULL;
   int exit_code = 1;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(pgmoneta_walfilter_cli(NULL, "--help", &output, &exit_code), 0,
                      cleanup, "Failed to execute walfilter CLI with --help");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walfilter --help should exit successfully, output: %s", output ? output : "<null>");
   MCTF_ASSERT(output != NULL && strstr(output, "Usage:") != NULL, cleanup, "Expected usage in help output");
   MCTF_ASSERT(strstr(output, "--version") != NULL, cleanup, "Expected --version in help output");

cleanup:
   free(output);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walfilter_cli_operation_delete_preserves_nonuser_deletes)
{
   char base_dir[MAX_PATH];
   char source_dir[MAX_PATH];
   char target_dir[MAX_PATH];
   char wal_path[MAX_PATH];
   char target_wal_path[MAX_PATH];
   char yaml_path[MAX_PATH];
   char* output = NULL;
   char* out_name = NULL;
   int exit_code = 1;
   struct walfile* wf = NULL;
   struct walfile* filtered_wf = NULL;
   struct deque_iterator* iter = NULL;
   const char* operations[] = {"DELETE"};
   int insert_101 = 0, delete_101 = 0, noop_101 = 0;
   int insert_102 = 0, delete_102 = 0, noop_102 = 0;
   int insert_103 = 0, delete_103 = 0, noop_103 = 0;
   int insert_104 = 0, delete_104 = 0, noop_104 = 0;

   pgmoneta_test_setup();

   memset(base_dir, 0, sizeof(base_dir));
   memset(source_dir, 0, sizeof(source_dir));
   memset(target_dir, 0, sizeof(target_dir));
   memset(wal_path, 0, sizeof(wal_path));
   memset(target_wal_path, 0, sizeof(target_wal_path));
   memset(yaml_path, 0, sizeof(yaml_path));

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s%s", TEST_BASE_DIR, WALFILTER_TEST_SUBDIR);
   pgmoneta_snprintf(source_dir, sizeof(source_dir), "%s/source_nonuser_delete", base_dir);
   pgmoneta_snprintf(target_dir, sizeof(target_dir), "%s/target_nonuser_delete", base_dir);
   pgmoneta_snprintf(wal_path, sizeof(wal_path), "%s%s", source_dir, RANDOM_WALFILE_NAME);
   pgmoneta_snprintf(yaml_path, sizeof(yaml_path), "%s/nonuser_delete_filter.yaml", base_dir);

   if (pgmoneta_exists(target_dir))
   {
      pgmoneta_delete_directory(target_dir);
   }

   MCTF_ASSERT_INT_EQ(ensure_directory(base_dir), 0, cleanup, "Failed to create base directory");
   MCTF_ASSERT_INT_EQ(ensure_directory(source_dir), 0, cleanup, "Failed to create source directory");

   wf = pgmoneta_test_generate_walfilter_nonuser_delete_wal_v17();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "Failed to generate non-user DELETE WAL file");
   MCTF_ASSERT_INT_EQ(pgmoneta_write_walfile(wf, -1, wal_path), 0, cleanup, "Failed to write non-user DELETE WAL file");

   MCTF_ASSERT_INT_EQ(write_yaml_config(yaml_path, source_dir, target_dir, operations, 1, NULL, 0), 0,
                      cleanup, "Failed to write YAML config with DELETE operation");

   MCTF_ASSERT_INT_EQ(pgmoneta_walfilter_cli(yaml_path, NULL, &output, &exit_code), 0,
                      cleanup, "Failed to execute walfilter CLI with DELETE filter");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup,
                      "walfilter DELETE filter should return 0, output: %s", output ? output : "<null>");

   out_name = pgmoneta_wal_file_name(wf->long_phd->std.xlp_tli,
                                     (size_t)(wf->long_phd->std.xlp_pageaddr / wf->long_phd->xlp_seg_size),
                                     wf->long_phd->xlp_seg_size);
   MCTF_ASSERT_PTR_NONNULL(out_name, cleanup, "Failed to compute filtered WAL file name");
   pgmoneta_snprintf(target_wal_path, sizeof(target_wal_path), "%s/%s", target_dir, out_name);
   free(out_name);
   out_name = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_read_walfile(-1, target_wal_path, &filtered_wf), 0,
                      cleanup, "Failed to read filtered WAL file");
   MCTF_ASSERT_PTR_NONNULL(filtered_wf, cleanup, "Filtered walfile should not be NULL");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(filtered_wf->records, &iter), 0,
                      cleanup, "Failed to create record iterator");

   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
      uint8_t info = rec->header.xl_info & ~XLR_INFO_MASK;

      if (rec->header.xl_rmid == RM_HEAP_ID)
      {
         info &= XLOG_HEAP_OPMASK;
         if (info == XLOG_HEAP_INSERT)
         {
            if (rec->header.xl_xid == 101)
               insert_101++;
            else if (rec->header.xl_xid == 102)
               insert_102++;
            else if (rec->header.xl_xid == 103)
               insert_103++;
            else if (rec->header.xl_xid == 104)
               insert_104++;
         }
         else if (info == XLOG_HEAP_DELETE)
         {
            if (rec->header.xl_xid == 101)
               delete_101++;
            else if (rec->header.xl_xid == 102)
               delete_102++;
            else if (rec->header.xl_xid == 103)
               delete_103++;
            else if (rec->header.xl_xid == 104)
               delete_104++;
         }
      }
      else if (rec->header.xl_rmid == RM_XLOG_ID && info == XLOG_NOOP)
      {
         if (rec->header.xl_xid == 101)
            noop_101++;
         else if (rec->header.xl_xid == 102)
            noop_102++;
         else if (rec->header.xl_xid == 103)
            noop_103++;
         else if (rec->header.xl_xid == 104)
            noop_104++;
      }
   }

   MCTF_ASSERT_INT_EQ(insert_101, 1, cleanup, "Partition-move INSERT should be preserved");
   MCTF_ASSERT_INT_EQ(delete_101, 1, cleanup, "Partition-move DELETE should be preserved");
   MCTF_ASSERT_INT_EQ(noop_101, 0, cleanup, "Partition-move transaction should have no NOOPs");

   MCTF_ASSERT_INT_EQ(insert_102, 1, cleanup, "Speculative-abort INSERT should be preserved");
   MCTF_ASSERT_INT_EQ(delete_102, 1, cleanup, "Speculative-abort DELETE should be preserved");
   MCTF_ASSERT_INT_EQ(noop_102, 0, cleanup, "Speculative-abort transaction should have no NOOPs");

   MCTF_ASSERT_INT_EQ(insert_103, 1, cleanup, "Catalog-delete transaction INSERT should be preserved");
   MCTF_ASSERT_INT_EQ(delete_103, 1, cleanup, "Catalog-delete Heap/DELETE should be preserved");
   MCTF_ASSERT_INT_EQ(noop_103, 0, cleanup, "Catalog-delete transaction should have no NOOPs");

   MCTF_ASSERT_INT_EQ(insert_104, 0, cleanup, "User DELETE transaction INSERT should be filtered");
   MCTF_ASSERT_INT_EQ(delete_104, 0, cleanup, "User DELETE record should be filtered");
   MCTF_ASSERT_INT_EQ(noop_104, 2, cleanup, "User DELETE transaction should be converted to NOOP");

cleanup:
   pgmoneta_deque_iterator_destroy(iter);
   if (filtered_wf != NULL)
   {
      pgmoneta_destroy_walfile(filtered_wf);
   }
   free(output);
   if (pgmoneta_exists(target_dir))
   {
      pgmoneta_delete_directory(target_dir);
   }
   if (pgmoneta_exists(yaml_path))
   {
      unlink(yaml_path);
   }
   if (pgmoneta_exists(wal_path))
   {
      unlink(wal_path);
   }
   if (pgmoneta_exists(source_dir))
   {
      pgmoneta_delete_directory(source_dir);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walfilter_malformed_yaml_returns_error)
{
   char base_dir[MAX_PATH];
   char yaml_path[MAX_PATH];
   config_t config;
   FILE* f = NULL;

   pgmoneta_test_setup();

   memset(base_dir, 0, sizeof(base_dir));
   memset(yaml_path, 0, sizeof(yaml_path));
   memset(&config, 0, sizeof(config));

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s%s", TEST_BASE_DIR, WALFILTER_TEST_SUBDIR);
   pgmoneta_snprintf(yaml_path, sizeof(yaml_path), "%s/malformed.yaml", base_dir);

   MCTF_ASSERT_INT_EQ(ensure_directory(base_dir), 0, cleanup, "Failed to create base directory");

   f = fopen(yaml_path, "w");
   MCTF_ASSERT(f != NULL, cleanup, "Failed to open malformed YAML file");
   fprintf(f, "source_dir: [unterminated\n");
   fclose(f);
   f = NULL;

   MCTF_ASSERT(pgmoneta_parse_yaml_config(yaml_path, &config) != 0, cleanup,
               "Malformed YAML should return non-zero error");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   cleanup_config(&config);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
