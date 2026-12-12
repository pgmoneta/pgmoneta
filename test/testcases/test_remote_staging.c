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
#include <art.h>
#include <configuration.h>
#include <info.h>
#include <mctf.h>
#include <shmem.h>
#include <storage.h>
#include <tscommon.h>
#include <utils.h>
#include <workflow.h>

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool shmem_allocated = false;

static void
configure_test_server(struct main_configuration* config, const char* base_dir)
{
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);
   pgmoneta_snprintf(config->common.servers[0].workspace, sizeof(config->common.servers[0].workspace),
                     "%s/workspace", base_dir);
   config->common.number_of_servers = 1;
   config->storage_engine = STORAGE_ENGINE_S3;
}

MCTF_MODULE_SETUP(remote_staging)
{
   if (shmem == NULL)
   {
      pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem);
      memset(shmem, 0, sizeof(struct main_configuration));
      shmem_allocated = true;
   }
}

MCTF_MODULE_TEARDOWN(remote_staging)
{
   if (shmem_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
      shmem_allocated = false;
   }
}

MCTF_TEST_SETUP(remote_staging)
{
   pgmoneta_test_config_save();
   pgmoneta_memory_init();
}

MCTF_TEST_TEARDOWN(remote_staging)
{
   pgmoneta_memory_destroy();
   pgmoneta_test_config_restore();
}

MCTF_TEST(test_remote_staging_load_backup_info_fallback)
{
   struct main_configuration* config = NULL;
   struct backup bck;
   struct backup* loaded = NULL;
   char base_dir[MAX_PATH];
   char server_backup[MAX_PATH];
   char staged_root[MAX_PATH];
   char staged_lbl[MAX_PATH];
   char local_lbl[MAX_PATH];

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "/tmp/pgmoneta_rstage_info_%d", (int)getpid());
   pgmoneta_snprintf(server_backup, sizeof(server_backup), "%s/primary/backup/", base_dir);
   pgmoneta_snprintf(staged_root, sizeof(staged_root), "%s/staged/", base_dir);
   pgmoneta_snprintf(staged_lbl, sizeof(staged_lbl), "%s20261206010101", staged_root);
   pgmoneta_snprintf(local_lbl, sizeof(local_lbl), "%s20261206010101", server_backup);

   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0,
                      cleanup, "failed to load 02.conf");
   config = (struct main_configuration*)shmem;
   configure_test_server(config, base_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(staged_lbl), 0, cleanup, "failed to create staged label dir");
   memset(&bck, 0, sizeof(bck));
   pgmoneta_snprintf(bck.label, sizeof(bck.label), "20261206010101");
   bck.type = TYPE_FULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(staged_root, &bck), 0, cleanup, "failed to save staged backup.info");

   /* Missing locally and staged_root == NULL must fail */
   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_load_backup_info(0, NULL, "20261206010101", &loaded), 1,
                      cleanup, "expected failure when info is absent locally and staged_root is NULL");
   MCTF_ASSERT(loaded == NULL, cleanup, "loaded must remain NULL on failure");

   /* Fallback to staged_root must succeed */
   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_load_backup_info(0, staged_root, "20261206010101", &loaded), 0,
                      cleanup, "expected fallback to staged_root to succeed");
   MCTF_ASSERT_PTR_NONNULL(loaded, cleanup, "loaded backup must not be NULL");
   MCTF_ASSERT_STR_EQ(loaded->label, "20261206010101", cleanup, "loaded backup label mismatch");
   free(loaded);
   loaded = NULL;

   /* Save locally and confirm lookup succeeds with staged_root == NULL */
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(local_lbl), 0, cleanup, "failed to create local label dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(server_backup, &bck), 0, cleanup, "failed to save local backup.info");
   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_load_backup_info(0, NULL, "20261206010101", &loaded), 0,
                      cleanup, "expected local lookup to succeed");
   MCTF_ASSERT_PTR_NONNULL(loaded, cleanup, "loaded local backup must not be NULL");

cleanup:
   free(loaded);
   if (pgmoneta_exists(base_dir))
   {
      pgmoneta_delete_directory(base_dir);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_remote_staging_resolve_backup_path_fallback)
{
   struct main_configuration* config = NULL;
   char base_dir[MAX_PATH];
   char staged_root[MAX_PATH];
   char staged_sha_dir[MAX_PATH];
   char local_sha_dir[MAX_PATH];
   char file_buf[MAX_PATH];
   char expected_path[MAX_PATH];
   char expected_root[MAX_PATH];
   char* resolved_root = NULL;
   char* resolved_path = NULL;
   FILE* fp = NULL;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "/tmp/pgmoneta_rstage_path_%d", (int)getpid());
   pgmoneta_snprintf(staged_root, sizeof(staged_root), "%s/staged/", base_dir);
   pgmoneta_snprintf(staged_sha_dir, sizeof(staged_sha_dir), "%s20261206020202", staged_root);
   pgmoneta_snprintf(local_sha_dir, sizeof(local_sha_dir), "%s/primary/backup/20261206020202", base_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0,
                      cleanup, "failed to load 02.conf");
   config = (struct main_configuration*)shmem;
   configure_test_server(config, base_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(staged_sha_dir), 0, cleanup, "failed to create staged sha dir");
   pgmoneta_snprintf(file_buf, sizeof(file_buf), "%s/backup.sha512", staged_sha_dir);
   fp = fopen(file_buf, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "failed to create staged backup.sha512");
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_resolve_backup_path(0, staged_root, "20261206020202",
                                                                  "backup.sha512", &resolved_root, &resolved_path),
                      0, cleanup, "resolve backup path failed");
   pgmoneta_snprintf(expected_root, sizeof(expected_root), "%s20261206020202/", staged_root);
   pgmoneta_snprintf(expected_path, sizeof(expected_path), "%s20261206020202/backup.sha512", staged_root);
   MCTF_ASSERT_STR_EQ(resolved_root, expected_root, cleanup, "resolved root did not fall back to staged_root");
   MCTF_ASSERT_STR_EQ(resolved_path, expected_path, cleanup, "resolved path did not fall back to staged_root");
   free(resolved_root);
   free(resolved_path);
   resolved_root = NULL;
   resolved_path = NULL;

   /* Create local backup.sha512 and verify local path takes precedence */
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(local_sha_dir), 0, cleanup, "failed to create local sha dir");
   pgmoneta_snprintf(file_buf, sizeof(file_buf), "%s/backup.sha512", local_sha_dir);
   fp = fopen(file_buf, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "failed to create local backup.sha512");
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_resolve_backup_path(0, staged_root, "20261206020202",
                                                                  "backup.sha512", &resolved_root, &resolved_path),
                      0, cleanup, "resolve local backup path failed");
   MCTF_ASSERT_STR_EQ(resolved_path, file_buf, cleanup, "resolved path should prefer local catalog");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   free(resolved_root);
   free(resolved_path);
   if (pgmoneta_exists(base_dir))
   {
      pgmoneta_delete_directory(base_dir);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_remote_staging_stage_file_local_and_error)
{
   struct main_configuration* config = NULL;
   char base_dir[MAX_PATH];
   char data_dir[MAX_PATH];
   char local_file[MAX_PATH];
   char* staged_dir = NULL;
   char* staged_path = NULL;
   DIR* ws = NULL;
   struct dirent* entry = NULL;
   bool leftover_tmp = false;
   FILE* fp = NULL;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "/tmp/pgmoneta_rstage_file_%d", (int)getpid());
   pgmoneta_snprintf(data_dir, sizeof(data_dir), "%s/primary/backup/20261206030303/data", base_dir);
   pgmoneta_snprintf(local_file, sizeof(local_file), "%s/backup_label", data_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0,
                      cleanup, "failed to load 02.conf");
   config = (struct main_configuration*)shmem;
   configure_test_server(config, base_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(config->common.servers[0].workspace), 0, cleanup, "failed to create workspace");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(data_dir), 0, cleanup, "failed to create local data dir");
   fp = fopen(local_file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "failed to create backup_label");
   fprintf(fp, "START WAL LOCATION: 0/1000028\n");
   fclose(fp);
   fp = NULL;

   /* Local file exists: returns 0 without staging dir */
   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_stage_file(0, "20261206030303", "data/backup_label",
                                                         local_file, &staged_dir, &staged_path),
                      0, cleanup, "expected stage_file to succeed for local file");
   MCTF_ASSERT(staged_dir == NULL, cleanup, "staged_dir must remain NULL for local file");
   MCTF_ASSERT_STR_EQ(staged_path, local_file, cleanup, "staged_path must match local file");
   free(staged_path);
   staged_path = NULL;

   /* Remove local file; S3 has no single-file downloader so stage_file must fail cleanly */
   pgmoneta_delete_file(local_file, NULL);
   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_stage_file(0, "20261206030303", "data/backup_label",
                                                         local_file, &staged_dir, &staged_path),
                      1, cleanup, "expected stage_file to return error when remote download fails");
   MCTF_ASSERT(staged_dir == NULL, cleanup, "staged_dir must remain NULL on failure");
   MCTF_ASSERT(staged_path == NULL, cleanup, "staged_path must remain NULL on failure");

   ws = opendir(config->common.servers[0].workspace);
   MCTF_ASSERT_PTR_NONNULL(ws, cleanup, "failed to open workspace");
   while ((entry = readdir(ws)) != NULL)
   {
      if (strncmp(entry->d_name, ".tmp_file_", 10) == 0)
      {
         leftover_tmp = true;
         break;
      }
   }
   MCTF_ASSERT(!leftover_tmp, cleanup, "stage_file left temporary directory behind on failure");

cleanup:
   if (ws != NULL)
   {
      closedir(ws);
   }
   if (fp != NULL)
   {
      fclose(fp);
   }
   if (staged_dir != NULL)
   {
      pgmoneta_delete_directory(staged_dir);
      free(staged_dir);
   }
   free(staged_path);
   if (pgmoneta_exists(base_dir))
   {
      pgmoneta_delete_directory(base_dir);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_remote_staging_stage_backup_and_unstage)
{
   struct main_configuration* config = NULL;
   struct art* nodes = NULL;
   struct backup bck;
   char base_dir[MAX_PATH];
   char local_data[MAX_PATH];
   char server_backup[MAX_PATH];
   char staged_dir[MAX_PATH];
   char* staging = NULL;

   memset(&bck, 0, sizeof(bck));
   pgmoneta_snprintf(bck.label, sizeof(bck.label), "20261206040404");
   bck.type = TYPE_FULL;

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "/tmp/pgmoneta_rstage_bck_%d", (int)getpid());
   pgmoneta_snprintf(local_data, sizeof(local_data), "%s/primary/backup/20261206040404/data", base_dir);
   pgmoneta_snprintf(server_backup, sizeof(server_backup), "%s/primary/backup/", base_dir);
   pgmoneta_snprintf(staged_dir, sizeof(staged_dir), "%s/workspace/.tmp_manual/", base_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0,
                      cleanup, "failed to load 02.conf");
   config = (struct main_configuration*)shmem;
   configure_test_server(config, base_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(config->common.servers[0].workspace), 0, cleanup, "failed to create workspace");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(local_data), 0, cleanup, "failed to create local data dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "failed to create art");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_BACKUP_DATA, (uintptr_t)local_data, ValueString), 0,
                      cleanup, "failed to insert NODE_BACKUP_DATA");

   /* Local data/ exists -> staging is a no-op */
   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_stage_backup(0, &bck, nodes, &staging), 0,
                      cleanup, "staging should be a no-op when local data exists");
   MCTF_ASSERT(staging == NULL, cleanup, "staging must remain NULL when local data exists");
   MCTF_ASSERT(!pgmoneta_art_contains_key(nodes, NODE_STAGED_ROOT), cleanup,
               "NODE_STAGED_ROOT must not be set on no-op");

   /* Broken incremental chain fails cleanly */
   pgmoneta_delete_directory(local_data);
   bck.type = TYPE_INCREMENTAL;
   pgmoneta_snprintf(bck.parent_label, sizeof(bck.parent_label), "missing_parent");
   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_stage_backup(0, &bck, nodes, &staging), 1,
                      cleanup, "staging incremental backup with missing parent must fail");
   MCTF_ASSERT(staging == NULL, cleanup, "staging must remain NULL on broken incremental chain");

   /* Incremental chain deeper than 256 fails cleanly without UAF */
   for (int d = 0; d < 260; d++)
   {
      struct backup chain_bck;
      char lbl_dir[MAX_PATH];

      memset(&chain_bck, 0, sizeof(chain_bck));
      pgmoneta_snprintf(chain_bck.label, sizeof(chain_bck.label), "chain_%03d", d);
      if (d == 0)
      {
         chain_bck.type = TYPE_FULL;
      }
      else
      {
         chain_bck.type = TYPE_INCREMENTAL;
         pgmoneta_snprintf(chain_bck.parent_label, sizeof(chain_bck.parent_label), "chain_%03d", d - 1);
      }
      pgmoneta_snprintf(lbl_dir, sizeof(lbl_dir), "%s%s", server_backup, chain_bck.label);
      MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(lbl_dir), 0, cleanup, "failed to create chain label dir");
      MCTF_ASSERT_INT_EQ(pgmoneta_save_info(server_backup, &chain_bck), 0, cleanup,
                         "failed to save chain backup info");
      bck = chain_bck;
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_storage_remote_stage_backup(0, &bck, nodes, &staging), 1,
                      cleanup, "staging 260-deep incremental chain must fail");
   MCTF_ASSERT(staging == NULL, cleanup, "staging must remain NULL when depth limit exceeded");

   /* Unstage deletes staging dir and clears NODE_STAGED_ROOT in nodes */
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(staged_dir), 0, cleanup, "failed to create staged_dir");
   staging = strdup(staged_dir);
   MCTF_ASSERT_PTR_NONNULL(staging, cleanup, "failed to duplicate staged_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_STAGED_ROOT, (uintptr_t)staging, ValueString), 0,
                      cleanup, "failed to insert NODE_STAGED_ROOT");
   pgmoneta_storage_remote_unstage(nodes, &staging);
   MCTF_ASSERT(staging == NULL, cleanup, "unstage must clear staging pointer");
   MCTF_ASSERT(!pgmoneta_exists(staged_dir), cleanup, "unstage must remove staging directory");
   MCTF_ASSERT(!pgmoneta_art_contains_key(nodes, NODE_STAGED_ROOT), cleanup,
               "unstage must remove NODE_STAGED_ROOT from nodes");

cleanup:
   if (staging != NULL)
   {
      pgmoneta_delete_directory(staging);
      free(staging);
   }
   if (pgmoneta_exists(base_dir))
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   MCTF_FINISH();
}
