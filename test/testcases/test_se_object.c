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

#include <pgmoneta.h>
#include <compression.h>
#include <configuration.h>
#include <http.h>
#include <mctf.h>
#include <se_object.h>
#include <shmem.h>
#include <tscommon.h>
#include <utils.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int mock_get_object_calls = 0;
static bool test_shmem_allocated = false;
static bool config_saved = false;
static int orig_workers = 0;
static int orig_progress = 0;

static void
ensure_test_shmem(void)
{
   struct main_configuration* config = NULL;

   if (shmem == NULL)
   {
      pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem);
      memset(shmem, 0, sizeof(struct main_configuration));
      test_shmem_allocated = true;
   }

   config = (struct main_configuration*)shmem;
   orig_workers = config->common.servers[0].workers;
   orig_progress = config->common.servers[0].progress_enabled;
   config_saved = true;
   config->common.servers[0].workers = 0;
   config->common.servers[0].progress_enabled = 0;
}

static void
cleanup_test_shmem(void)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (config_saved && config != NULL && !test_shmem_allocated)
   {
      config->common.servers[0].workers = orig_workers;
      config->common.servers[0].progress_enabled = orig_progress;
   }
   config_saved = false;

   if (test_shmem_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
      test_shmem_allocated = false;
   }
}

static int
mock_get_object(int server, char* root, char* relative_path, struct http_response** response)
{
   const char* payload = "mock-object-data";
   (void)server;
   (void)root;
   (void)relative_path;

   mock_get_object_calls++;

   if (response == NULL || *response == NULL)
   {
      return 1;
   }

   (*response)->status_code = 200;
   if ((*response)->write_cb != NULL)
   {
      (*response)->write_cb((void*)payload, strlen(payload), (*response)->write_userdata);
   }

   return 0;
}

static const struct object_storage_ops mock_ops = {
   .name = "mock",
   .get_object = mock_get_object,
};

static int
write_manifest(const char* local_root, const char* content)
{
   char manifest_path[MAX_PATH];
   FILE* f = NULL;

   pgmoneta_snprintf(manifest_path, sizeof(manifest_path), "%sbackup.manifest.tmp", local_root);
   f = fopen(manifest_path, "w");
   if (f == NULL)
   {
      return 1;
   }

   fputs(content, f);
   fclose(f);
   return 0;
}

MCTF_TEST_NEGATIVE(test_se_object_download_rejects_traversal_path)
{
   char local_root[MAX_PATH];
   char outside_name[128];
   char outside_path[MAX_PATH];
   char manifest_content[MAX_PATH];

   pgmoneta_test_setup();
   ensure_test_shmem();
   mock_get_object_calls = 0;

   pgmoneta_snprintf(local_root, sizeof(local_root), "%s/se_obj_trav_%d/", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(outside_name, sizeof(outside_name), "se_obj_outside_%d", getpid());
   pgmoneta_snprintf(outside_path, sizeof(outside_path), "%s/%s", pgmoneta_get_tmpdir(), outside_name);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(local_root), 0, cleanup, "failed to create local_root");

   pgmoneta_snprintf(manifest_content, sizeof(manifest_content),
                     "../../%s,deadbeef\n", outside_name);
   MCTF_ASSERT_INT_EQ(write_manifest(local_root, manifest_content), 0, cleanup, "failed to write manifest");

   MCTF_ASSERT_INT_EQ(pgmoneta_object_download_files(&mock_ops, "root", local_root, 0,
                                                     COMPRESSION_NONE, ENCRYPTION_NONE),
                      1, cleanup, "expected traversal manifest path to be rejected");
   MCTF_ASSERT_INT_EQ(mock_get_object_calls, 0, cleanup, "get_object should not be called on invalid manifest");
   MCTF_ASSERT(!pgmoneta_exists(outside_path), cleanup, "file should not be created outside local_root");

cleanup:
   unlink(outside_path);
   pgmoneta_delete_directory(local_root);
   cleanup_test_shmem();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_se_object_download_rejects_absolute_path)
{
   char local_root[MAX_PATH];

   pgmoneta_test_setup();
   ensure_test_shmem();
   mock_get_object_calls = 0;

   pgmoneta_snprintf(local_root, sizeof(local_root), "%s/se_obj_abs_%d/", pgmoneta_get_tmpdir(), getpid());
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(local_root), 0, cleanup, "failed to create local_root");
   MCTF_ASSERT_INT_EQ(write_manifest(local_root, "/etc/passwd,deadbeef\n"), 0, cleanup, "failed to write manifest");

   MCTF_ASSERT_INT_EQ(pgmoneta_object_download_files(&mock_ops, "root", local_root, 0,
                                                     COMPRESSION_NONE, ENCRYPTION_NONE),
                      1, cleanup, "expected absolute manifest path to be rejected");
   MCTF_ASSERT_INT_EQ(mock_get_object_calls, 0, cleanup, "get_object should not be called on absolute path");

cleanup:
   pgmoneta_delete_directory(local_root);
   cleanup_test_shmem();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_se_object_download_rejects_mixed_manifest_before_downloads)
{
   char local_root[MAX_PATH];
   char valid_file[MAX_PATH];

   pgmoneta_test_setup();
   ensure_test_shmem();
   mock_get_object_calls = 0;

   pgmoneta_snprintf(local_root, sizeof(local_root), "%s/se_obj_mix_%d/", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(valid_file, sizeof(valid_file), "%sdata/base/1/1234", local_root);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(local_root), 0, cleanup, "failed to create local_root");
   MCTF_ASSERT_INT_EQ(write_manifest(local_root,
                                     "base/1/1234,hash1\n"
                                     "base/../../outside_file,hash2\n"),
                      0, cleanup, "failed to write manifest");

   MCTF_ASSERT_INT_EQ(pgmoneta_object_download_files(&mock_ops, "root", local_root, 0,
                                                     COMPRESSION_NONE, ENCRYPTION_NONE),
                      1, cleanup, "expected manifest with traversal entry to fail");
   MCTF_ASSERT_INT_EQ(mock_get_object_calls, 0, cleanup, "no objects should be downloaded when manifest is invalid");
   MCTF_ASSERT(!pgmoneta_exists(valid_file), cleanup, "valid file should not be created before manifest validation");

cleanup:
   pgmoneta_delete_directory(local_root);
   cleanup_test_shmem();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_se_object_download_valid_paths)
{
   char local_root[MAX_PATH];
   char f1[MAX_PATH];
   char f2[MAX_PATH];
   char f3[MAX_PATH];

   pgmoneta_test_setup();
   ensure_test_shmem();
   mock_get_object_calls = 0;

   pgmoneta_snprintf(local_root, sizeof(local_root), "%s/se_obj_ok_%d/", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(f1, sizeof(f1), "%sdata/PG_VERSION", local_root);
   pgmoneta_snprintf(f2, sizeof(f2), "%sdata/base/1/1234", local_root);
   pgmoneta_snprintf(f3, sizeof(f3), "%sdata/base/1/file..bak", local_root);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(local_root), 0, cleanup, "failed to create local_root");
   MCTF_ASSERT_INT_EQ(write_manifest(local_root,
                                     "PG_VERSION,hash1\n"
                                     "base/1/1234,hash2\n"
                                     "base/1/file..bak,hash3\n"),
                      0, cleanup, "failed to write manifest");

   MCTF_ASSERT_INT_EQ(pgmoneta_object_download_files(&mock_ops, "root", local_root, 0,
                                                     COMPRESSION_NONE, ENCRYPTION_NONE),
                      0, cleanup, "expected valid manifest paths to download");
   MCTF_ASSERT_INT_EQ(mock_get_object_calls, 3, cleanup, "expected 3 get_object calls");
   MCTF_ASSERT(pgmoneta_exists(f1), cleanup, "PG_VERSION should exist");
   MCTF_ASSERT(pgmoneta_exists(f2), cleanup, "base/1/1234 should exist");
   MCTF_ASSERT(pgmoneta_exists(f3), cleanup, "base/1/file..bak should exist");

cleanup:
   pgmoneta_delete_directory(local_root);
   cleanup_test_shmem();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_se_object_restore_directories_validation)
{
   char local_root[MAX_PATH];
   char dir_ok[MAX_PATH];
   char dir_dots[MAX_PATH];

   pgmoneta_test_setup();
   ensure_test_shmem();

   pgmoneta_snprintf(local_root, sizeof(local_root), "%s/se_obj_dirs_%d/", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(dir_ok, sizeof(dir_ok), "%sdata/base/1", local_root);
   pgmoneta_snprintf(dir_dots, sizeof(dir_dots), "%sdata/base/dir..name", local_root);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(local_root), 0, cleanup, "failed to create local_root");

   MCTF_ASSERT_INT_EQ(write_manifest(local_root, "../../escape/,0\n"), 0, cleanup, "failed to write manifest");
   MCTF_ASSERT_INT_EQ(pgmoneta_object_restore_directories(&mock_ops, local_root), 1, cleanup,
                      "expected traversal directory to be rejected");

   MCTF_ASSERT_INT_EQ(write_manifest(local_root, "/abs_dir/,0\n"), 0, cleanup, "failed to write manifest");
   MCTF_ASSERT_INT_EQ(pgmoneta_object_restore_directories(&mock_ops, local_root), 1, cleanup,
                      "expected absolute directory to be rejected");

   MCTF_ASSERT_INT_EQ(write_manifest(local_root,
                                     "base/1/,0\n"
                                     "base/dir..name/,0\n"),
                      0, cleanup, "failed to write manifest");
   MCTF_ASSERT_INT_EQ(pgmoneta_object_restore_directories(&mock_ops, local_root), 0, cleanup,
                      "expected valid directories to be created");
   MCTF_ASSERT(pgmoneta_exists(dir_ok), cleanup, "base/1 should exist");
   MCTF_ASSERT(pgmoneta_exists(dir_dots), cleanup, "base/dir..name should exist");

cleanup:
   pgmoneta_delete_directory(local_root);
   cleanup_test_shmem();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
