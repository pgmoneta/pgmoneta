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
 *
 */

#include <shmem.h>
#include <pgmoneta.h>
#include <aes.h>
#include <configuration.h>
#include <mctf.h>
#include <json.h>
#include <tscommon.h>
#include <tswalutils.h>
#include <tswalinfo.h>
#include <wal.h>
#include <walfile.h>
#include <walfile/rm_database.h>
#include <walfile/rm_heap.h>
#include <walfile/rm_replorigin.h>
#include <walfile/rm_tablespace.h>
#include <walfile/rmgr.h>
#include <walfile/wal_reader.h>
#include <utils.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define WAL_TEST_SUBDIR         "/walfiles"

#define WALINFO_AES_TEST_SUBDIR "/walinfo_aes"

/*
 * master.key contents from `pgmoneta-admin user master-key` (two lines, same as fputs order in admin.c).
 * Line 1: base64(master password). Line 2: base64(16-byte PBKDF2 salt). No embedded newlines in the macros.
 */
#define WALINFO_TEST_MASTER_KEY "cmVwbHBhc3M=\nCDpKWSBhtVbm+PkViwZONw==\n"

/**
 * Creates the master key and the encrypted WAL file.
 * @param master_key_path Full path to ~/.pgmoneta/master.key
 * @param wf WAL to write (caller owns; not destroyed here)
 * @param plain_wal_path Path for the unencrypted WAL segment
 * @param aes_wal_path Destination path for the encrypted WAL (typically plain + ".aes" or ".zstd.aes")
 * @param compress If non-zero, compress plain with zstd to plain.zstd then encrypt that file (requires zstd in PATH)
 * @return 0 on success, 1 on failure
 */
static int
create_master_key_and_encrypted_wal(const char* master_key_path, struct walfile* wf,
                                    char* plain_wal_path, char* aes_wal_path, int compress)
{
   FILE* f = NULL;
   char zstd_path[MAX_PATH];
   char* zstd_out = NULL;
   int zstd_exit = 1;
   char compress_cmd[MAX_PATH * 2];

   memset(zstd_path, 0, sizeof(zstd_path));

   // /* Drop cached master key/salt so encrypt matches this file (also clears security cache). */
   pgmoneta_clear_aes_cache();

   /* Invalid arguments: nothing to unlink (avoid unlink(NULL)). */
   if (master_key_path == NULL || wf == NULL || plain_wal_path == NULL || aes_wal_path == NULL)
   {
      return 1;
   }

   f = fopen(master_key_path, "w");
   if (f == NULL)
   {
      goto error;
   }
   if (fputs(WALINFO_TEST_MASTER_KEY, f) == EOF)
   {
      goto error;
   }
   /* After fclose, never pass f to fclose again (even if fclose returns non-zero). */
   if (fclose(f) != 0)
   {
      f = NULL;
      goto error;
   }
   f = NULL;

   if (chmod(master_key_path, 0600) != 0)
   {
      goto error;
   }

   if (pgmoneta_write_walfile(wf, 0, plain_wal_path) != 0)
   {
      goto error;
   }

   if (compress)
   {
      pgmoneta_snprintf(zstd_path, sizeof(zstd_path), "%s.zstd", plain_wal_path);
      memset(compress_cmd, 0, sizeof(compress_cmd));
      pgmoneta_snprintf(compress_cmd, sizeof(compress_cmd), "zstd -f -q \"%s\" -o \"%s\"", plain_wal_path,
                        zstd_path);
      if (pgmoneta_test_exec_command(compress_cmd, &zstd_out, &zstd_exit) != 0 || zstd_exit != 0)
      {
         goto error;
      }
      free(zstd_out);
      zstd_out = NULL;
      if (unlink(plain_wal_path) != 0)
      {
         goto error;
      }
      if (pgmoneta_encrypt_file(zstd_path, aes_wal_path, NULL) != 0)
      {
         goto error;
      }
   }
   else
   {
      if (pgmoneta_encrypt_file(plain_wal_path, aes_wal_path, NULL) != 0)
      {
         goto error;
      }
   }

   return 0;

error:
   free(zstd_out);
   zstd_out = NULL;
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   if (master_key_path != NULL)
   {
      unlink(master_key_path);
   }
   if (plain_wal_path != NULL && pgmoneta_exists(plain_wal_path))
   {
      unlink(plain_wal_path);
   }
   if (zstd_path[0] != '\0' && pgmoneta_exists(zstd_path))
   {
      unlink(zstd_path);
   }
   if (aes_wal_path != NULL && pgmoneta_exists(aes_wal_path))
   {
      unlink(aes_wal_path);
   }
   return 1;
}

/**
 * @return 0 on success, 1 on failure
 */
static int
create_directories_for_encrypted_wal(char* base_dir, char* hidden_dir, char* master_key_path,
                                     char* wal_dir, char* plain_wal, char* aes_wal)
{
   if (base_dir == NULL || hidden_dir == NULL || master_key_path == NULL || wal_dir == NULL ||
       plain_wal == NULL || aes_wal == NULL)
   {
      return 1;
   }

   pgmoneta_snprintf(base_dir, MAX_PATH, "%s%s", TEST_BASE_DIR, WALINFO_AES_TEST_SUBDIR);
   pgmoneta_snprintf(hidden_dir, MAX_PATH, "%s/.pgmoneta", base_dir);
   pgmoneta_snprintf(master_key_path, MAX_PATH, "%s/master.key", hidden_dir);
   pgmoneta_snprintf(wal_dir, MAX_PATH, "%s%s", base_dir, WAL_TEST_SUBDIR);
   pgmoneta_snprintf(plain_wal, MAX_PATH, "%s%s", wal_dir, RANDOM_WALFILE_NAME);
   pgmoneta_snprintf(aes_wal, MAX_PATH, "%s.aes", plain_wal);

   if (pgmoneta_exists(base_dir))
   {
      pgmoneta_delete_directory(base_dir);
   }

   if (pgmoneta_mkdir(base_dir) != 0)
   {
      return 1;
   }
   if (pgmoneta_mkdir(hidden_dir) != 0)
   {
      return 1;
   }
   if (chmod(hidden_dir, 0700) != 0)
   {
      return 1;
   }
   if (pgmoneta_mkdir(wal_dir) != 0)
   {
      return 1;
   }

   return 0;
}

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
prepare_wal_test_path(char* path, size_t size)
{
   char wal_dir[MAX_PATH];

   if (path == NULL || size == 0)
   {
      return 1;
   }

   memset(wal_dir, 0, sizeof(wal_dir));
   pgmoneta_snprintf(wal_dir, sizeof(wal_dir), "%s%s", TEST_BASE_DIR, WAL_TEST_SUBDIR);

   if (access(wal_dir, F_OK) != 0)
   {
      if (mkdir(wal_dir, 0700) != 0)
      {
         return 1;
      }
   }

   memset(path, 0, size);
   pgmoneta_snprintf(path, size, "%s%s", wal_dir, RANDOM_WALFILE_NAME);
   return 0;
}

#define PREPARE_AND_CREATE_WAL(path, wf)                                                                              \
   do                                                                                                                 \
   {                                                                                                                  \
      MCTF_ASSERT_INT_EQ(prepare_wal_test_path((path), sizeof(path)), 0, cleanup, "Failed to prepare WAL test path"); \
      MCTF_ASSERT_INT_EQ(create_mock_wal_file((path), &(wf)), 0, cleanup, "Failed to create mock WAL file");          \
   }                                                                                                                  \
   while (0)

static bool shmem_allocated = false;

MCTF_MODULE_SETUP(walinfo)
{
   if (shmem == NULL)
   {
      pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem);
      memset(shmem, 0, sizeof(struct main_configuration));
      shmem_allocated = true;
   }
}

MCTF_MODULE_TEARDOWN(walinfo)
{
   if (shmem_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
      shmem_allocated = false;
   }
}

MCTF_TEST(test_walinfo_describe)
{
   char path[MAX_PATH];
   char* output = NULL;
   struct walfile* wf = NULL;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);

   // Describe the WAL file using direct function calls
   MCTF_ASSERT_INT_EQ(pgmoneta_tswalinfo_describe(path, &output), 0, cleanup, "Failed to describe WAL");
   MCTF_ASSERT_PTR_NONNULL(output, cleanup, "Output is NULL");

   // Verify the output containing expected record type
   MCTF_ASSERT(strstr(output, "XLOG") != NULL, cleanup, "Missing XLOG in output");
   MCTF_ASSERT(strstr(output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup, "Missing CHECKPOINT_SHUTDOWN in output");

cleanup:
   free(output);
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }

   pgmoneta_test_teardown();

   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_describe_null_path)
{
   char* output = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(pgmoneta_tswalinfo_describe(NULL, &output), 1, cleanup, "NULL path should fail");
   MCTF_ASSERT_PTR_NULL(output, cleanup, "Output should remain NULL on NULL path");

cleanup:
   free(output);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_describe_null_output)
{
   char path[MAX_PATH];

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(prepare_wal_test_path(path, sizeof(path)), 0, cleanup, "Failed to prepare WAL test path");

   MCTF_ASSERT_INT_EQ(pgmoneta_tswalinfo_describe(path, NULL), 1, cleanup, "NULL output pointer should fail");

cleanup:
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_walinfo_describe_nonexistent_path)
{
   char path[MAX_PATH];
   char* output = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(prepare_wal_test_path(path, sizeof(path)), 0, cleanup, "Failed to prepare WAL test path");

   if (pgmoneta_exists(path))
   {
      unlink(path);
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_tswalinfo_describe(path, &output), 1, cleanup, "Nonexistent WAL path should fail");
   MCTF_ASSERT_PTR_NULL(output, cleanup, "Output should remain NULL when describe fails");

cleanup:
   free(output);
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_filter_rmgr_include_xlog)
{
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 1;
   struct walfile* wf = NULL;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);
   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(path, "-r XLOG", &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI returned non-zero exit code, output: %s", output ? output : "<null>");
   MCTF_ASSERT(strstr(output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup, "Expected record missing with --rmgr XLOG");

cleanup:
   free(output);
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_filter_rmgr_exclude_xlog)
{
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 1;
   struct walfile* wf = NULL;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);
   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(path, "-r Transaction", &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI returned non-zero exit code, output: %s", output ? output : "<null>");
   MCTF_ASSERT(strstr(output, "CHECKPOINT_SHUTDOWN") == NULL, cleanup, "Record should be excluded with --rmgr Transaction");

cleanup:
   free(output);
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_filter_xid)
{
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 1;
   struct walfile* wf = NULL;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(path, "-x 0", &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI with --xid 0");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI with --xid 0 returned non-zero exit code, output: %s", output ? output : "<null>");
   MCTF_ASSERT(strstr(output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup, "xid 0 should include record");

   free(output);
   output = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(path, "-x 42", &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI with --xid 42");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI with --xid 42 returned non-zero exit code, output: %s", output ? output : "<null>");
   MCTF_ASSERT(strstr(output, "CHECKPOINT_SHUTDOWN") == NULL, cleanup, "xid 42 should exclude record");

cleanup:
   free(output);
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int
walinfo_lsn_filter_includes_checkpoint(char* path, char* opt, uint64_t lsn, bool* found)
{
   char args[64];
   char* output = NULL;
   int exit_code = 1;

   pgmoneta_snprintf(args, sizeof(args), "%s %X/%X", opt, (uint32_t)(lsn >> 32), (uint32_t)lsn);
   if (pgmoneta_walinfo_cli(path, args, &output, &exit_code) != 0 || exit_code != 0 || output == NULL)
   {
      free(output);
      return 1;
   }

   *found = strstr(output, "CHECKPOINT_SHUTDOWN") != NULL;
   free(output);
   return 0;
}

MCTF_TEST(test_walinfo_cli_filter_lsn_range)
{
   char path[MAX_PATH];
   struct walfile* wf = NULL;
   struct walfile* read_wf = NULL;
   struct decoded_xlog_record* rec = NULL;
   uint64_t start = 0;
   uint64_t end = 0;
   bool found = false;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);

   MCTF_ASSERT_INT_EQ(pgmoneta_read_walfile(-1, path, &read_wf), 0, cleanup, "Failed to read back the mock WAL file");
   MCTF_ASSERT(read_wf != NULL && read_wf->records != NULL, cleanup, "Mock WAL file has no records");
   rec = (struct decoded_xlog_record*)pgmoneta_deque_peek(read_wf->records, NULL);
   MCTF_ASSERT(rec != NULL, cleanup, "Mock WAL file has no first record");

   /* The mock record fits in one page, so it ends at its start plus its length */
   start = rec->lsn;
   end = rec->lsn + rec->header.xl_tot_len;

   /* -s at the record's own LSN includes it */
   MCTF_ASSERT_INT_EQ(walinfo_lsn_filter_includes_checkpoint(path, "-s", start, &found), 0, cleanup, "walinfo -s failed");
   MCTF_ASSERT(found, cleanup, "-s at the record start should include the record");

   /* -s past the record's start excludes it */
   MCTF_ASSERT_INT_EQ(walinfo_lsn_filter_includes_checkpoint(path, "-s", start + 1, &found), 0, cleanup, "walinfo -s failed");
   MCTF_ASSERT(!found, cleanup, "-s after the record start should exclude the record");

   /* -e at the record's end includes it */
   MCTF_ASSERT_INT_EQ(walinfo_lsn_filter_includes_checkpoint(path, "-e", end, &found), 0, cleanup, "walinfo -e failed");
   MCTF_ASSERT(found, cleanup, "-e at the record end should include the record");

   /* -e inside the record excludes it, like pg_waldump */
   MCTF_ASSERT_INT_EQ(walinfo_lsn_filter_includes_checkpoint(path, "-e", end - 1, &found), 0, cleanup, "walinfo -e failed");
   MCTF_ASSERT(!found, cleanup, "-e inside the record should exclude the record");

   /* -e at the record's start excludes it */
   MCTF_ASSERT_INT_EQ(walinfo_lsn_filter_includes_checkpoint(path, "-e", start, &found), 0, cleanup, "walinfo -e failed");
   MCTF_ASSERT(!found, cleanup, "-e at the record start should exclude the record");

cleanup:
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (read_wf != NULL)
   {
      pgmoneta_destroy_walfile(read_wf);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_usage_without_wal_argument)
{
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(NULL, NULL, &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI without arguments");
   MCTF_ASSERT(exit_code != 0, cleanup, "walinfo without WAL argument should exit non-zero");
   MCTF_ASSERT(strstr(output, "Usage:") != NULL, cleanup, "Expected Usage output is missing");
   MCTF_ASSERT(strstr(output, "pgmoneta-walinfo") != NULL, cleanup, "Expected tool name is missing in help output");

cleanup:
   free(output);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_version_flag)
{
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(NULL, "-V", &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI with -V");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo -V should exit successfully");
   MCTF_ASSERT(strstr(output, "pgmoneta-walinfo") != NULL, cleanup, "Expected tool name in version output");
   MCTF_ASSERT(strstr(output, VERSION) != NULL, cleanup, "Expected version string in output");

cleanup:
   free(output);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_compressed_wal_file)
{
   char path[MAX_PATH];
   char compressed_path[MAX_PATH];
   char* output = NULL;
   char* compress_output = NULL;
   int exit_code = 1;
   int compress_exit = 1;
   struct walfile* wf = NULL;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);

   memset(compressed_path, 0, sizeof(compressed_path));
   pgmoneta_snprintf(compressed_path, sizeof(compressed_path), "%s.zstd", path);

   {
      char compress_cmd[MAX_PATH * 2];
      memset(compress_cmd, 0, sizeof(compress_cmd));
      pgmoneta_snprintf(compress_cmd, sizeof(compress_cmd), "zstd -f -q \"%s\" -o \"%s\"", path, compressed_path);
      MCTF_ASSERT_INT_EQ(pgmoneta_test_exec_command(compress_cmd, &compress_output, &compress_exit), 0,
                         cleanup, "Failed to run zstd compression command");
      MCTF_ASSERT_INT_EQ(compress_exit, 0, cleanup, "zstd compression failed, output: %s",
                         compress_output ? compress_output : "<null>");
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(compressed_path, NULL, &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI on compressed file");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI on compressed file returned non-zero exit code, output: %s",
                      output ? output : "<null>");
   MCTF_ASSERT(strstr(output, "XLOG") != NULL, cleanup, "Missing XLOG in compressed WAL output");
   MCTF_ASSERT(strstr(output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup, "Missing CHECKPOINT_SHUTDOWN in compressed WAL output");

cleanup:
   free(output);
   free(compress_output);
   if (pgmoneta_exists(compressed_path))
   {
      unlink(compressed_path);
   }
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_tar_archive)
{
   char path[MAX_PATH];
   char tar_dir[MAX_PATH];
   char tar_path[MAX_PATH];
   char* output = NULL;
   char* tar_output = NULL;
   int exit_code = 1;
   int tar_exit = 1;
   struct walfile* wf = NULL;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);

   memset(tar_dir, 0, sizeof(tar_dir));
   pgmoneta_snprintf(tar_dir, sizeof(tar_dir), "%s%s/tar_test", TEST_BASE_DIR, WAL_TEST_SUBDIR);

   memset(tar_path, 0, sizeof(tar_path));
   pgmoneta_snprintf(tar_path, sizeof(tar_path), "%s%s/wal_archive.tar", TEST_BASE_DIR, WAL_TEST_SUBDIR);

   {
      char cmd[MAX_PATH * 3];

      memset(cmd, 0, sizeof(cmd));
      pgmoneta_snprintf(cmd, sizeof(cmd), "mkdir -p \"%s\"", tar_dir);
      MCTF_ASSERT_INT_EQ(pgmoneta_test_exec_command(cmd, &tar_output, &tar_exit), 0,
                         cleanup, "Failed to create tar staging directory");
      MCTF_ASSERT_INT_EQ(tar_exit, 0, cleanup, "mkdir failed, output: %s", tar_output ? tar_output : "<null>");
      free(tar_output);
      tar_output = NULL;

      memset(cmd, 0, sizeof(cmd));
      pgmoneta_snprintf(cmd, sizeof(cmd), "cp \"%s\" \"%s/\"", path, tar_dir);
      MCTF_ASSERT_INT_EQ(pgmoneta_test_exec_command(cmd, &tar_output, &tar_exit), 0,
                         cleanup, "Failed to copy WAL file into tar staging directory");
      MCTF_ASSERT_INT_EQ(tar_exit, 0, cleanup, "cp failed, output: %s", tar_output ? tar_output : "<null>");
      free(tar_output);
      tar_output = NULL;

      memset(cmd, 0, sizeof(cmd));
      pgmoneta_snprintf(cmd, sizeof(cmd), "tar cf \"%s\" -C \"%s\" .", tar_path, tar_dir);
      MCTF_ASSERT_INT_EQ(pgmoneta_test_exec_command(cmd, &tar_output, &tar_exit), 0,
                         cleanup, "Failed to create tar archive");
      MCTF_ASSERT_INT_EQ(tar_exit, 0, cleanup, "tar failed, output: %s", tar_output ? tar_output : "<null>");
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(tar_path, NULL, &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI on tar archive");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI on tar archive returned non-zero exit code, output: %s",
                      output ? output : "<null>");
   MCTF_ASSERT(strstr(output, "XLOG") != NULL, cleanup, "Missing XLOG in tar archive WAL output");
   MCTF_ASSERT(strstr(output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup, "Missing CHECKPOINT_SHUTDOWN in tar archive WAL output");

cleanup:
   free(output);
   free(tar_output);
   if (pgmoneta_exists(tar_path))
   {
      unlink(tar_path);
   }
   if (pgmoneta_exists(tar_dir))
   {
      pgmoneta_delete_directory(tar_dir);
   }
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_directory)
{
   char path[MAX_PATH];
   char wal_dir[MAX_PATH];
   char* output = NULL;
   int exit_code = 1;
   struct walfile* wf = NULL;

   pgmoneta_test_setup();

   memset(wal_dir, 0, sizeof(wal_dir));
   pgmoneta_snprintf(wal_dir, sizeof(wal_dir), "%s%s", TEST_BASE_DIR, WAL_TEST_SUBDIR);

   PREPARE_AND_CREATE_WAL(path, wf);

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(wal_dir, NULL, &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI on directory");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI on directory returned non-zero exit code, output: %s",
                      output ? output : "<null>");
   MCTF_ASSERT(strstr(output, "XLOG") != NULL, cleanup, "Missing XLOG in directory WAL output");
   MCTF_ASSERT(strstr(output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup, "Missing CHECKPOINT_SHUTDOWN in directory WAL output");

cleanup:
   free(output);
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_directory_json)
{
   char path[MAX_PATH] = {0};
   char second_path[MAX_PATH] = {0};
   char wal_dir[MAX_PATH];
   char* output = NULL;
   int exit_code = 1;
   struct walfile* wf = NULL;
   struct json* root = NULL;
   struct json* records = NULL;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);
   pgmoneta_snprintf(wal_dir, sizeof(wal_dir), "%s%s", TEST_BASE_DIR, WAL_TEST_SUBDIR);
   pgmoneta_snprintf(second_path, sizeof(second_path), "%s/00000001000000000000001E", wal_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_write_walfile(wf, -1, second_path), 0, cleanup, "Failed to write second WAL file");

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(wal_dir, "-F json", &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI on directory");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI failed: %s", output ? output : "<null>");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_parse_string(output, &root), 0, cleanup, "Failed to parse directory JSON output");
   records = (struct json*)pgmoneta_json_get(root, "WAL");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(records), 2, cleanup, "Expected both records in one WAL array");

cleanup:
   pgmoneta_json_destroy(root);
   free(output);
   unlink(second_path);
   unlink(path);
   pgmoneta_destroy_walfile(wf);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_summary_flag)
{
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 1;
   struct walfile* wf = NULL;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(path, "-S", &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI with -S");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI with -S returned non-zero exit code, output: %s",
                      output ? output : "<null>");

   MCTF_ASSERT(strstr(output, "XLOG") != NULL, cleanup, "Expected XLOG resource manager in summary output");
   MCTF_ASSERT(strstr(output, "100.00%") != NULL, cleanup, "Expected 100.00%% in summary output");
   MCTF_ASSERT(strstr(output, "Total") != NULL, cleanup, "Expected Total row in summary output");

cleanup:
   free(output);
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_summary_flag_with_json_output)
{
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 1;
   struct walfile* wf = NULL;
   struct json* root = NULL;
   struct json* wal_stats = NULL;
   struct json_iterator* iter = NULL;
   struct json* first_row = NULL;
   int count = 0;

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(path, "-S -F json", &output, &exit_code), 0,
                      cleanup, "Failed to execute walinfo CLI with -S -F json");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo CLI with -S -F json returned non-zero exit code, output: %s",
                      output ? output : "<null>");

   MCTF_ASSERT_INT_EQ(pgmoneta_json_parse_string(output, &root), 0, cleanup, "Failed to parse summary JSON output");
   MCTF_ASSERT_PTR_NONNULL(root, cleanup, "Parsed summary JSON is NULL");

   wal_stats = (struct json*)pgmoneta_json_get(root, "wal_stats");
   MCTF_ASSERT_PTR_NONNULL(wal_stats, cleanup, "Missing wal_stats array in summary JSON");

   MCTF_ASSERT_INT_EQ(pgmoneta_json_iterator_create(wal_stats, &iter), 0, cleanup, "Failed to create JSON iterator");
   MCTF_ASSERT(pgmoneta_json_iterator_next(iter), cleanup, "wal_stats array is empty");
   MCTF_ASSERT_PTR_NONNULL(iter->value, cleanup, "wal_stats first entry value is NULL");
   first_row = (struct json*)iter->value->data;
   MCTF_ASSERT_PTR_NONNULL(first_row, cleanup, "wal_stats first entry JSON object is NULL");

   count = (int)pgmoneta_json_get(first_row, "count");
   MCTF_ASSERT_INT_EQ(count, 1, cleanup, "Expected summary count to be 1");

cleanup:
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_json_destroy(root);
   free(output);
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_encrypted_wal)
{
   struct walfile* wf = NULL;
   struct main_configuration* config = NULL;
   char saved_home[MAX_PATH];
   int saved_encryption = ENCRYPTION_NONE;
   char base_dir[MAX_PATH];
   char hidden_dir[MAX_PATH];
   char master_key_path[MAX_PATH];
   char wal_dir[MAX_PATH];
   char plain_wal[MAX_PATH];
   char aes_wal[MAX_PATH];
   char walinfo_bin[MAX_PATH];
   char cmd[MAX_PATH * 4];
   char* output = NULL;
   int exit_code = 1;

   pgmoneta_test_setup();

   memset(saved_home, 0, sizeof(saved_home));
   memset(base_dir, 0, sizeof(base_dir));
   memset(hidden_dir, 0, sizeof(hidden_dir));
   memset(master_key_path, 0, sizeof(master_key_path));
   memset(wal_dir, 0, sizeof(wal_dir));
   memset(plain_wal, 0, sizeof(plain_wal));
   memset(aes_wal, 0, sizeof(aes_wal));

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   memcpy(saved_home, config->common.home_dir, sizeof(saved_home));
   saved_encryption = config->common.encryption;

   MCTF_ASSERT_INT_EQ(pgmoneta_test_resolve_binary_path("pgmoneta-walinfo", walinfo_bin), 0, cleanup,
                      "pgmoneta-walinfo binary not found or not executable");

   MCTF_ASSERT_INT_EQ(create_directories_for_encrypted_wal(base_dir, hidden_dir, master_key_path, wal_dir, plain_wal,
                                                           aes_wal),
                      0, cleanup, "creating required directories for encrypted WAL test failed");

   memset(config->common.home_dir, 0, sizeof(config->common.home_dir));
   pgmoneta_snprintf(config->common.home_dir, sizeof(config->common.home_dir), "%s", base_dir);
   config->common.encryption = ENCRYPTION_AES_256_GCM;

   wf = pgmoneta_test_generate_mixed_heap_wal_v17();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "failed to generate walfile");

   MCTF_ASSERT_INT_EQ(create_master_key_and_encrypted_wal(master_key_path, wf, plain_wal, aes_wal, 0), 0, cleanup,
                      "master key + plain WAL + encrypted WAL creation failed");

   MCTF_ASSERT(pgmoneta_exists(aes_wal), cleanup, "encrypted WAL missing");
   MCTF_ASSERT(!pgmoneta_exists(plain_wal), cleanup, "plain WAL should be removed after encrypt");

   pgmoneta_snprintf(cmd, sizeof(cmd), "env HOME=\"%s\" \"%s\" \"%s\"", base_dir, walinfo_bin, aes_wal);

   MCTF_ASSERT_INT_EQ(pgmoneta_test_exec_command(cmd, &output, &exit_code), 0, cleanup,
                      "failed to run pgmoneta-walinfo on .aes file");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo on .aes failed, output: %s",
                      output != NULL ? output : "<null>");
   MCTF_ASSERT(output != NULL && strstr(output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup,
               "expected CHECKPOINT_SHUTDOWN in walinfo output, got: %s", output != NULL ? output : "<null>");

   free(output);
   output = NULL;

   if (pgmoneta_exists(aes_wal))
   {
      unlink(aes_wal);
   }
   /* Test compressed + encrypted WAL */
   pgmoneta_snprintf(aes_wal, sizeof(aes_wal), "%s.zstd.aes", plain_wal);

   MCTF_ASSERT_INT_EQ(create_master_key_and_encrypted_wal(master_key_path, wf, plain_wal, aes_wal, 1), 0, cleanup,
                      "master key + zstd + encrypted WAL creation failed");

   MCTF_ASSERT(pgmoneta_exists(aes_wal), cleanup, "encrypted compressed WAL missing");
   MCTF_ASSERT(!pgmoneta_exists(plain_wal), cleanup, "plain WAL should be removed after zstd");

   pgmoneta_snprintf(cmd, sizeof(cmd), "env HOME=\"%s\" \"%s\" \"%s\"", base_dir, walinfo_bin, aes_wal);

   MCTF_ASSERT_INT_EQ(pgmoneta_test_exec_command(cmd, &output, &exit_code), 0, cleanup,
                      "failed to run pgmoneta-walinfo on .zstd.aes file");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo on .zstd.aes failed, output: %s",
                      output != NULL ? output : "<null>");
   MCTF_ASSERT(output != NULL && strstr(output, "CHECKPOINT_SHUTDOWN") != NULL, cleanup,
               "expected CHECKPOINT_SHUTDOWN in .zstd.aes walinfo output, got: %s",
               output != NULL ? output : "<null>");

cleanup:
   free(output);

   memcpy(config->common.home_dir, saved_home, sizeof(config->common.home_dir));
   config->common.encryption = saved_encryption;

   if (base_dir[0] != '\0' && pgmoneta_exists(base_dir))
   {
      pgmoneta_delete_directory(base_dir);
   }

   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }

   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_record_end_lsn)
{
   struct decoded_xlog_record* rec = NULL;

   pgmoneta_test_setup();

   rec = calloc(1, sizeof(struct decoded_xlog_record));
   MCTF_ASSERT(rec != NULL, cleanup, "Failed to allocate record");
   rec->block_size = 8192;

   /* Fits in one page */
   rec->lsn = 0x0F000028;
   rec->header.xl_tot_len = 30;
   MCTF_ASSERT(pgmoneta_wal_record_end_lsn(rec) == 0x0F000046ULL, cleanup, "Record in one page");

   /* Ends exactly at a page boundary: no page header is added */
   rec->lsn = 0x0F043FE0;
   rec->header.xl_tot_len = 32;
   MCTF_ASSERT(pgmoneta_wal_record_end_lsn(rec) == 0x0F044000ULL, cleanup, "Record ending at a page boundary");

   /* Crosses a page: the short page header is counted (pg_waldump: 0/F0431D8, 5269 bytes) */
   rec->lsn = 0x0F0431D8;
   rec->header.xl_tot_len = 5269;
   MCTF_ASSERT(pgmoneta_wal_record_end_lsn(rec) == 0x0F044685ULL, cleanup, "Record crossing a page");

   /* Crosses a segment: the long page header is counted */
   rec->lsn = 0x0FFFFFC0;
   rec->header.xl_tot_len = 100;
   MCTF_ASSERT(pgmoneta_wal_record_end_lsn(rec) == 0x1000004CULL, cleanup, "Record crossing a segment");

   /* A 1 MiB segment starts at 0/300000, so the continuation has a long header. */
   rec->segment_size = 1024 * 1024;
   rec->lsn = 0x2FFFD0;
   rec->header.xl_tot_len = 72;
   MCTF_ASSERT(pgmoneta_wal_record_end_lsn(rec) == 0x300040ULL, cleanup, "Record crossing a 1 MiB segment");

   /* With 32 MiB segments, 0/1000000 is an ordinary page boundary. */
   rec->segment_size = 32 * 1024 * 1024;
   rec->lsn = 0xFFFFD0;
   MCTF_ASSERT(pgmoneta_wal_record_end_lsn(rec) == 0x1000030ULL, cleanup, "Record within a 32 MiB segment");

cleanup:
   free(rec);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_cli_invalid_values)
{
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;
   struct walfile* wf = NULL;
   char* invalid[] = {"-x abc", "-x 99999999999", "-l abc", "-s garbage", "-e 12abc", "-s 0/1zz", "-F xml", "-s 100000000/0", "-e 0/100000000", "-s 0/+1", "-s 0x1/2", "-e '1/ 2'", "-l 4294967296"};
   char* valid[] = {"-x 0", "-l 1", "-s 0", "-F raw", "-F json"};

   pgmoneta_test_setup();

   PREPARE_AND_CREATE_WAL(path, wf);

   for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
   {
      exit_code = 0;
      MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(path, invalid[i], &output, &exit_code), 0,
                         cleanup, "Failed to execute walinfo CLI with %s", invalid[i]);
      MCTF_ASSERT_INT_EQ(exit_code != 0, 1, cleanup, "walinfo %s should fail, output: %s",
                         invalid[i], output ? output : "<null>");
      free(output);
      output = NULL;
   }

   for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++)
   {
      exit_code = 1;
      MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_cli(path, valid[i], &output, &exit_code), 0,
                         cleanup, "Failed to execute walinfo CLI with %s", valid[i]);
      MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walinfo %s should succeed, output: %s",
                         valid[i], output ? output : "<null>");
      free(output);
      output = NULL;
   }

cleanup:
   free(output);
   if (pgmoneta_exists(path))
   {
      unlink(path);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_included_objects_oid_match)
{
   char map_path[MAX_PATH];
   char out_path[MAX_PATH];
   int map_fd = -1;
   int out_fd = -1;
   bool unlink_map = false;
   bool unlink_out = false;
   FILE* mf = NULL;
   FILE* of = NULL;
   struct server srv;
   struct server* saved_server_config = server_config;
   struct xl_dbase_create_file_copy_rec xlrec;
   struct xl_tblspc_drop_rec ts_xlrec;
   struct xl_replorigin_set repl_xlrec;
   struct xl_heap_new_cid tid_xlrec;
   struct decoded_xlog_record rec;
   struct decoded_xlog_record ts_rec;
   struct decoded_xlog_record repl_rec;
   struct decoded_xlog_record tid_rec;
   char* included_objects[] = {"otherdb", "mydb", NULL};
   char* prefix_objects[] = {"prefixdb", NULL};
   char* ts_objects[] = {"myts", NULL};
   char* postgres_objects[] = {"postgres", NULL};
   struct column_widths widths;
   char out_buf[1024];
   size_t n = 0;

   pgmoneta_test_setup();

   memset(&srv, 0, sizeof(srv));
   srv.version = 17;
   server_config = &srv;

   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/pgmoneta-oid-map-XXXXXX", TEST_BASE_DIR);
   map_fd = mkstemp(map_path);
   MCTF_ASSERT(map_fd != -1, cleanup, "mkstemp map_path failed");
   mf = fdopen(map_fd, "w");
   MCTF_ASSERT_PTR_NONNULL(mf, cleanup, "fdopen map_path failed");
   map_fd = -1;
   unlink_map = true;
   fputs("{\"tablespaces\":{\"16999\":\"myts\"},\"databases\":{\"5\":\"postgres\",\"16384\":\"mydb\",\"1638\":\"prefixdb\"},\"relations\":{}}\n", mf);
   fclose(mf);
   mf = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_read_mappings_from_json(map_path), 0, cleanup, "read_mappings_from_json failed");

   pgmoneta_snprintf(out_path, sizeof(out_path), "%s/pgmoneta-wal-out-XXXXXX", TEST_BASE_DIR);
   out_fd = mkstemp(out_path);
   MCTF_ASSERT(out_fd != -1, cleanup, "mkstemp out_path failed");
   of = fdopen(out_fd, "w");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fdopen out_path failed");
   out_fd = -1;
   unlink_out = true;

   memset(&xlrec, 0, sizeof(xlrec));
   xlrec.db_id = 16384;
   xlrec.tablespace_id = 1663;
   xlrec.src_db_id = 1;
   xlrec.src_tablespace_id = 1663;

   memset(&rec, 0, sizeof(rec));
   rec.lsn = 0x1000000;
   rec.header.xl_tot_len = SIZE_OF_XLOG_RECORD + sizeof(xlrec);
   rec.header.xl_rmid = RM_DBASE_ID;
   rec.header.xl_info = XLOG_DBASE_CREATE_FILE_COPY;
   rec.main_data = (char*)&xlrec;
   rec.main_data_len = sizeof(xlrec);
   rec.max_block_id = -1;

   memset(&widths, 0, sizeof(widths));
   pgmoneta_wal_record_display(&rec, WAL_MAGIC_V17, ValueString, of, false, false,
                               NULL, 0, 0, NULL, 0, included_objects, &widths, NULL);
   fclose(of);
   of = NULL;

   of = fopen(out_path, "r");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fopen out_path failed");
   n = fread(out_buf, 1, sizeof(out_buf) - 1, of);
   fclose(of);
   of = NULL;
   out_buf[n] = '\0';

   MCTF_ASSERT_PTR_NONNULL(strstr(out_buf, "16384"), cleanup,
                           "WAL record matching second included_objects entry should be included");

   of = fopen(out_path, "w");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fopen out_path for prefix check failed");
   memset(&widths, 0, sizeof(widths));
   pgmoneta_wal_record_display(&rec, WAL_MAGIC_V17, ValueString, of, false, false,
                               NULL, 0, 0, NULL, 0, prefix_objects, &widths, NULL);
   fclose(of);
   of = NULL;

   of = fopen(out_path, "r");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fopen out_path for prefix read failed");
   n = fread(out_buf, 1, sizeof(out_buf) - 1, of);
   fclose(of);
   of = NULL;
   out_buf[n] = '\0';

   MCTF_ASSERT_PTR_NULL(strstr(out_buf, "16384"), cleanup,
                        "OID 1638 must not substring-match database OID 16384");

   memset(&ts_xlrec, 0, sizeof(ts_xlrec));
   ts_xlrec.ts_id = 16999;

   memset(&ts_rec, 0, sizeof(ts_rec));
   ts_rec.lsn = 0x1000000;
   ts_rec.header.xl_tot_len = SIZE_OF_XLOG_RECORD + sizeof(ts_xlrec);
   ts_rec.header.xl_rmid = RM_TBLSPC_ID;
   ts_rec.header.xl_info = XLOG_TBLSPC_DROP;
   ts_rec.main_data = (char*)&ts_xlrec;
   ts_rec.main_data_len = sizeof(ts_xlrec);
   ts_rec.max_block_id = -1;

   of = fopen(out_path, "w");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fopen out_path for tblspc check failed");
   memset(&widths, 0, sizeof(widths));
   pgmoneta_wal_record_display(&ts_rec, WAL_MAGIC_V17, ValueString, of, false, false,
                               NULL, 0, 0, NULL, 0, ts_objects, &widths, NULL);
   fclose(of);
   of = NULL;

   of = fopen(out_path, "r");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fopen out_path for tblspc read failed");
   n = fread(out_buf, 1, sizeof(out_buf) - 1, of);
   fclose(of);
   of = NULL;
   out_buf[n] = '\0';

   MCTF_ASSERT_PTR_NONNULL(strstr(out_buf, "16999"), cleanup,
                           "XLOG_TBLSPC_DROP record matching tablespace OID should be included");

   memset(&repl_xlrec, 0, sizeof(repl_xlrec));
   repl_xlrec.remote_lsn = 0x501A2B3C8;
   repl_xlrec.node_id = 1;
   repl_xlrec.force = false;

   memset(&repl_rec, 0, sizeof(repl_rec));
   repl_rec.lsn = 0x1000000;
   repl_rec.header.xl_tot_len = SIZE_OF_XLOG_RECORD + sizeof(repl_xlrec);
   repl_rec.header.xl_rmid = RM_REPLORIGIN_ID;
   repl_rec.header.xl_info = XLOG_REPLORIGIN_SET;
   repl_rec.main_data = (char*)&repl_xlrec;
   repl_rec.main_data_len = sizeof(repl_xlrec);
   repl_rec.max_block_id = -1;

   of = fopen(out_path, "w");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fopen out_path for LSN check failed");
   memset(&widths, 0, sizeof(widths));
   pgmoneta_wal_record_display(&repl_rec, WAL_MAGIC_V17, ValueString, of, false, false,
                               NULL, 0, 0, NULL, 0, postgres_objects, &widths, NULL);
   fclose(of);
   of = NULL;

   of = fopen(out_path, "r");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fopen out_path for LSN read failed");
   n = fread(out_buf, 1, sizeof(out_buf) - 1, of);
   fclose(of);
   of = NULL;
   out_buf[n] = '\0';

   MCTF_ASSERT_PTR_NULL(strstr(out_buf, "5/1A2B3C8"), cleanup,
                        "LSN 5/1A2B3C8 must not match database OID 5");

   memset(&tid_xlrec, 0, sizeof(tid_xlrec));
   tid_xlrec.target_node.spcNode = 1663;
   tid_xlrec.target_node.dbNode = 1;
   tid_xlrec.target_node.relNode = 99999;
   tid_xlrec.target_tid.ip_blkid.bi_hi = 0;
   tid_xlrec.target_tid.ip_blkid.bi_lo = 16384;
   tid_xlrec.target_tid.ip_posid = 3;

   memset(&tid_rec, 0, sizeof(tid_rec));
   tid_rec.lsn = 0x1000000;
   tid_rec.header.xl_tot_len = SIZE_OF_XLOG_RECORD + sizeof(tid_xlrec);
   tid_rec.header.xl_rmid = RM_HEAP2_ID;
   tid_rec.header.xl_info = XLOG_HEAP2_NEW_CID;
   tid_rec.main_data = (char*)&tid_xlrec;
   tid_rec.main_data_len = sizeof(tid_xlrec);
   tid_rec.max_block_id = -1;

   of = fopen(out_path, "w");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fopen out_path for TID check failed");
   memset(&widths, 0, sizeof(widths));
   pgmoneta_wal_record_display(&tid_rec, WAL_MAGIC_V17, ValueString, of, false, false,
                               NULL, 0, 0, NULL, 0, included_objects, &widths, NULL);
   fclose(of);
   of = NULL;

   of = fopen(out_path, "r");
   MCTF_ASSERT_PTR_NONNULL(of, cleanup, "fopen out_path for TID read failed");
   n = fread(out_buf, 1, sizeof(out_buf) - 1, of);
   fclose(of);
   of = NULL;
   out_buf[n] = '\0';

   MCTF_ASSERT_PTR_NULL(strstr(out_buf, "16384/3"), cleanup,
                        "TID 16384/3 must not match database OID 16384");

cleanup:
   pgmoneta_free_oid_mappings();
   server_config = saved_server_config;
   if (mf != NULL)
   {
      fclose(mf);
   }
   if (of != NULL)
   {
      fclose(of);
   }
   if (map_fd != -1)
   {
      close(map_fd);
   }
   if (out_fd != -1)
   {
      close(out_fd);
   }
   if (unlink_map)
   {
      unlink(map_path);
   }
   if (unlink_out)
   {
      unlink(out_path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
