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

#include <configuration.h>
#include <delete.h>
#include <files.h>
#include <info.h>
#include <management.h>
#include <pgmoneta.h>
#include <server.h>
#include <shmem.h>
#include <storage.h>
#include <tsclient.h>
#include <tsclient_helpers.h>
#include <tscommon.h>
#include <utils.h>
#include <mctf.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int create_table(char** file);
static int damage_and_delete(char* file, int index, int newest, bool repeat);

MCTF_TEST(test_pgmoneta_delete_full)
{
   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(pgmoneta_tsclient_delete("primary", "oldest", false, 0) == 0, cleanup, "delete failed");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_delete_retained_backup_rejects_delete)
{
   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(!pgmoneta_tsclient_retain("primary", "oldest", false, 0), cleanup, "failed to retain backup");
   MCTF_ASSERT(pgmoneta_tsclient_delete("primary", "oldest", false, 0) != 0, cleanup, "delete should fail for retained backup");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_delete_retained_backup)
{
   struct json* response = NULL;
   int num_backups = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(!pgmoneta_tsclient_retain("primary", "oldest", false, 0), cleanup, "failed to retain backup");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response, 0), cleanup, "list backup failed");
   num_backups = pgmoneta_tsclient_get_backup_count(response);
   MCTF_ASSERT_INT_EQ(num_backups, 1, cleanup, "expected 1 backup after retain");
   pgmoneta_json_destroy(response);
   response = NULL;

   MCTF_ASSERT(!pgmoneta_tsclient_expunge("primary", "oldest", false, 0), cleanup, "failed to expunge backup");
   MCTF_ASSERT(!pgmoneta_tsclient_delete("primary", "oldest", false, 0), cleanup, "failed to delete after expunge");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response, 0), cleanup, "list backup failed after delete");
   num_backups = pgmoneta_tsclient_get_backup_count(response);
   MCTF_ASSERT_INT_EQ(num_backups, 0, cleanup, "expected 0 backups after delete");
   pgmoneta_json_destroy(response);
   response = NULL;

cleanup:
   if (response != NULL)
   {
      pgmoneta_json_destroy(response);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_delete_force_retained_backup_rejects_regular_delete)
{
   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(!pgmoneta_tsclient_retain("primary", "oldest", false, 0), cleanup, "failed to retain backup");
   MCTF_ASSERT(pgmoneta_tsclient_delete("primary", "oldest", false, 0) != 0, cleanup, "delete should fail for retained backup");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_delete_force_retained_backup)
{
   struct json* response = NULL;
   int num_backups = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(!pgmoneta_tsclient_retain("primary", "oldest", false, 0), cleanup, "failed to retain backup");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response, 0), cleanup, "list backup failed");
   num_backups = pgmoneta_tsclient_get_backup_count(response);
   MCTF_ASSERT_INT_EQ(num_backups, 1, cleanup, "expected 1 backup after retain");
   pgmoneta_json_destroy(response);
   response = NULL;

   MCTF_ASSERT(!pgmoneta_tsclient_force_delete("primary", "oldest", 0), cleanup, "failed to force delete retained backup");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response, 0), cleanup, "list backup failed after force delete");
   num_backups = pgmoneta_tsclient_get_backup_count(response);
   MCTF_ASSERT_INT_EQ(num_backups, 0, cleanup, "expected 0 backups after force delete");
   pgmoneta_json_destroy(response);
   response = NULL;

cleanup:
   if (response != NULL)
   {
      pgmoneta_json_destroy(response);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_delete_chain_last)
{
   struct json* response_before = NULL;
   struct json* response_after = NULL;
   int num_bck_before = 0;
   int num_bck_after = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup_chain() == 0, cleanup, "backup chain failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response_before, 0), cleanup, "list backup before failed");
   num_bck_before = pgmoneta_tsclient_get_backup_count(response_before);
   MCTF_ASSERT_INT_EQ(num_bck_before, 3, cleanup, "expected 3 backups before deletion");
   pgmoneta_json_destroy(response_before);
   response_before = NULL;

   MCTF_ASSERT(pgmoneta_tsclient_delete("primary", "newest", false, 0) == 0, cleanup, "delete operation failed");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response_after, 0), cleanup, "list backup after failed");
   num_bck_after = pgmoneta_tsclient_get_backup_count(response_after);
   MCTF_ASSERT_INT_EQ(num_bck_after, 2, cleanup, "expected 2 backups after deletion");
   pgmoneta_json_destroy(response_after);
   response_after = NULL;

cleanup:
   if (response_before != NULL)
   {
      pgmoneta_json_destroy(response_before);
   }
   if (response_after != NULL)
   {
      pgmoneta_json_destroy(response_after);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_delete_chain_middle)
{
   struct json* response_before = NULL;
   struct json* response_after = NULL;
   struct json* backup_target = NULL;
   char* label_to_delete = NULL;
   int num_bck_before = 0;
   int num_bck_after = 0;
   struct json* b_after_0 = NULL;
   struct json* b_after_1 = NULL;
   struct json* b_before_2 = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup_chain() == 0, cleanup, "backup chain failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response_before, 0), cleanup, "list backup before failed");
   num_bck_before = pgmoneta_tsclient_get_backup_count(response_before);
   MCTF_ASSERT_INT_EQ(num_bck_before, 3, cleanup, "expected 3 backups before deletion");

   backup_target = pgmoneta_tsclient_get_backup(response_before, 1);
   MCTF_ASSERT_PTR_NONNULL(backup_target, cleanup, "backup[1] not found");
   label_to_delete = pgmoneta_tsclient_get_backup_label(backup_target);
   MCTF_ASSERT_PTR_NONNULL(label_to_delete, cleanup, "label is null");

   MCTF_ASSERT(pgmoneta_tsclient_delete("primary", label_to_delete, false, 0) == 0, cleanup, "delete operation failed");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response_after, 0), cleanup, "list backup after failed");
   num_bck_after = pgmoneta_tsclient_get_backup_count(response_after);
   MCTF_ASSERT_INT_EQ(num_bck_after, 2, cleanup, "expected 2 backups after deletion");

   b_after_0 = pgmoneta_tsclient_get_backup(response_after, 0);
   b_after_1 = pgmoneta_tsclient_get_backup(response_after, 1);

   MCTF_ASSERT_PTR_NONNULL(b_after_0, cleanup, "backup[0] after null");
   MCTF_ASSERT_PTR_NONNULL(b_after_1, cleanup, "backup[1] after null");

   MCTF_ASSERT_STR_EQ(pgmoneta_tsclient_get_backup_type(b_after_0), "FULL", cleanup, "expected FULL");
   MCTF_ASSERT_STR_EQ(pgmoneta_tsclient_get_backup_type(b_after_1), "INCREMENTAL", cleanup, "expected INCREMENTAL");

   b_before_2 = pgmoneta_tsclient_get_backup(response_before, 2);
   MCTF_ASSERT_STR_EQ(pgmoneta_tsclient_get_backup_label(b_before_2), pgmoneta_tsclient_get_backup_label(b_after_1), cleanup, "label mismatch");

cleanup:
   if (response_before != NULL)
   {
      pgmoneta_json_destroy(response_before);
   }
   if (response_after != NULL)
   {
      pgmoneta_json_destroy(response_after);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_delete_chain_root)
{
   struct json* response_before = NULL;
   struct json* response_after = NULL;
   int num_bck_before = 0;
   int num_bck_after = 0;
   struct json* b_after_0 = NULL;
   struct json* b_after_1 = NULL;
   struct json* b_before_1 = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup_chain() == 0, cleanup, "backup chain failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response_before, 0), cleanup, "list backup before failed");
   num_bck_before = pgmoneta_tsclient_get_backup_count(response_before);
   MCTF_ASSERT_INT_EQ(num_bck_before, 3, cleanup, "expected 3 backups before deletion");

   MCTF_ASSERT(pgmoneta_tsclient_delete("primary", "oldest", false, 0) == 0, cleanup, "delete operation failed");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response_after, 0), cleanup, "list backup after failed");
   num_bck_after = pgmoneta_tsclient_get_backup_count(response_after);
   MCTF_ASSERT_INT_EQ(num_bck_after, 2, cleanup, "expected 2 backups after deletion");

   b_after_0 = pgmoneta_tsclient_get_backup(response_after, 0);
   b_after_1 = pgmoneta_tsclient_get_backup(response_after, 1);

   MCTF_ASSERT_PTR_NONNULL(b_after_0, cleanup, "backup[0] after null");
   MCTF_ASSERT_PTR_NONNULL(b_after_1, cleanup, "backup[1] after null");

   MCTF_ASSERT_STR_EQ(pgmoneta_tsclient_get_backup_type(b_after_0), "FULL", cleanup, "expected FULL");
   MCTF_ASSERT_STR_EQ(pgmoneta_tsclient_get_backup_type(b_after_1), "INCREMENTAL", cleanup, "expected INCREMENTAL");

   b_before_1 = pgmoneta_tsclient_get_backup(response_before, 1);
   MCTF_ASSERT_STR_EQ(pgmoneta_tsclient_get_backup_label(b_before_1), pgmoneta_tsclient_get_backup_label(b_after_0), cleanup, "label mismatch");

cleanup:
   if (response_before != NULL)
   {
      pgmoneta_json_destroy(response_before);
   }
   if (response_after != NULL)
   {
      pgmoneta_json_destroy(response_after);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_s3_delete_without_s3_engine_fails_early)
{
   struct json* response = NULL;
   struct json* backup = NULL;
   char* label = NULL;
   int num_backups = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   /* The default suite runs with storage_engine = local (no S3):
    * resolve a real label to keep the request realistic. */
   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response, 0), cleanup, "list backup failed");
   backup = pgmoneta_tsclient_get_backup(response, 0);
   MCTF_ASSERT_PTR_NONNULL(backup, cleanup, "backup[0] not found");
   label = pgmoneta_tsclient_get_backup_label(backup);
   MCTF_ASSERT_PTR_NONNULL(label, cleanup, "label is null");

   /* s3 delete must fail early with the S3 error code ... */
   MCTF_ASSERT(pgmoneta_tsclient_s3_delete("primary", label, MANAGEMENT_ERROR_DELETE_S3_ERROR) == 0, cleanup, "s3 delete without S3 engine did not report 3503");
   pgmoneta_json_destroy(response);
   response = NULL;

   /* ... and the local backup must stay listed */
   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response, 0), cleanup, "list backup failed after refused s3 delete");
   num_backups = pgmoneta_tsclient_get_backup_count(response);
   MCTF_ASSERT_INT_EQ(num_backups, 1, cleanup, "expected 1 backup after refused s3 delete");
   pgmoneta_json_destroy(response);
   response = NULL;

cleanup:
   if (response != NULL)
   {
      pgmoneta_json_destroy(response);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

// The newest backup takes the new hash of a file it links to, and the delete fails if that isn't possible
MCTF_TEST_NEGATIVE(test_pgmoneta_delete_updates_linked_sha512)
{
   const char* labels[] = {"20261201000000", "20261202000000", "20261203000000"};
   const char* hashes[] = {"old", "new", "old"};
   struct main_configuration* config = calloc(1, sizeof(struct main_configuration));
   void* saved_shmem = shmem;
   char base[] = "/tmp/pgmoneta-delete-sha512-XXXXXX";
   char label[] = "20261201000000";
   char path[MAX_PATH];
   char oldest[MAX_PATH];
   char blocker[MAX_PATH];
   char saved[MAX_PATH];
   char line[64];
   FILE* file = NULL;
   bool created = false;
   bool initialized = false;

   memset(line, 0, sizeof(line));

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   shmem = config;
   MCTF_ASSERT_INT_EQ(pgmoneta_init_main_configuration(config), 0, cleanup, "configuration init failed");
   pgmoneta_test_setup();
   initialized = true;
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(base), cleanup, "mkdtemp failed");
   created = true;
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base);
   config->storage_engine = STORAGE_ENGINE_LOCAL;
   config->common.number_of_servers = 1;
   pgmoneta_snprintf(config->common.servers[0].name, MISC_LENGTH, "primary");
   pgmoneta_snprintf(oldest, sizeof(oldest), "%s/primary/backup/%s/data/a", base, labels[0]);

   for (int i = 0; i < 3; i++)
   {
      pgmoneta_snprintf(path, sizeof(path), "%s/primary/backup/%s/data", base, labels[i]);
      MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "mkdir failed");

      pgmoneta_snprintf(path, sizeof(path), "%s/primary/backup/%s/backup.info", base, labels[i]);
      file = fopen(path, "w");
      MCTF_ASSERT_PTR_NONNULL(file, cleanup, "backup.info failed");
      fprintf(file, "STATUS=1\nLABEL=%s\n", labels[i]);
      fclose(file);

      pgmoneta_snprintf(path, sizeof(path), "%s/primary/backup/%s/backup.sha512", base, labels[i]);
      file = fopen(path, "w");
      MCTF_ASSERT_PTR_NONNULL(file, cleanup, "backup.sha512 failed");
      fprintf(file, "%s *./data/a\n", hashes[i]);
      fclose(file);
      file = NULL;

      if (i > 0)
      {
         pgmoneta_snprintf(path, sizeof(path), "%s/primary/backup/%s/data/a", base, labels[i]);
         MCTF_ASSERT_INT_EQ(pgmoneta_symlink_file(path, oldest), 0, cleanup, "link failed");
      }
   }

   /* The state after a roll up into the second backup */
   pgmoneta_snprintf(saved, sizeof(saved), "%s/primary/backup/%s/backup.sha512.old", base, labels[1]);
   file = fopen(saved, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "backup.sha512.old failed");
   fprintf(file, "old *./data/a\n");
   fclose(file);

   file = fopen(oldest, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "backup file failed");
   fclose(file);
   file = NULL;

   /* A directory in place of the temporary file makes the update fail, also for root */
   pgmoneta_snprintf(blocker, sizeof(blocker), "%s/primary/backup/%s/backup.sha512.tmp", base, labels[2]);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(blocker), 0, cleanup, "blocking directory failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_delete(0, label), 1, cleanup, "delete ignored that backup.sha512 could not be updated");
   MCTF_ASSERT(pgmoneta_exists(oldest), cleanup, "failed delete removed the backup");
   MCTF_ASSERT(pgmoneta_exists(saved), cleanup, "failed delete removed the saved hashes");

   MCTF_ASSERT_INT_EQ(rmdir(blocker), 0, cleanup, "rmdir failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_delete(0, label), 0, cleanup, "delete retry failed");
   MCTF_ASSERT(!pgmoneta_exists(oldest), cleanup, "delete left the backup");
   MCTF_ASSERT(!pgmoneta_exists(saved), cleanup, "delete left the saved hashes");

   pgmoneta_snprintf(path, sizeof(path), "%s/primary/backup/%s/backup.sha512", base, labels[2]);
   file = fopen(path, "r");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "backup.sha512 is gone");
   MCTF_ASSERT_PTR_NONNULL(fgets(line, sizeof(line), file), cleanup, "backup.sha512 is empty");
   MCTF_ASSERT_STR_EQ(line, "new *./data/a\n", cleanup, "the hash was not updated");

cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   if (created)
   {
      pgmoneta_delete_directory(base);
   }
   if (initialized)
   {
      pgmoneta_test_teardown();
   }
   shmem = saved_shmem;
   free(config);
   MCTF_FINISH();
}

// A delete that fails after the roll up can be repeated, and the newest backup can be restored
MCTF_TEST_NEGATIVE(test_pgmoneta_delete_repeated_keeps_newest_valid)
{
   char* backup_dir = NULL;
   char* blocker = NULL;
   char* file = NULL;
   int number_of_backups = 0;
   struct backup** backups = NULL;

   pgmoneta_test_setup();

   /* The table is new in the second backup, and the roll up writes its free space map again */
   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");
   MCTF_ASSERT(create_table(&file) == 0, cleanup, "failed to create the table");
   for (int i = 0; i < 2; i++)
   {
      MCTF_ASSERT(pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0) == 0, cleanup, "incremental backup failed");
   }

   backup_dir = pgmoneta_get_server_backup(PRIMARY_SERVER);
   MCTF_ASSERT(pgmoneta_load_infos(backup_dir, &number_of_backups, &backups) == 0 && number_of_backups == 3, cleanup, "failed to load the backups");

   blocker = pgmoneta_append(pgmoneta_get_server_backup_identifier(PRIMARY_SERVER, backups[2]->label), "backup.sha512.tmp");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(blocker), 0, cleanup, "blocking directory failed");
   MCTF_ASSERT(pgmoneta_tsclient_delete("primary", "oldest", false, MANAGEMENT_ERROR_DELETE_BACKUP_FULL) == 0, cleanup, "delete ignored that backup.sha512 could not be updated");
   MCTF_ASSERT_INT_EQ(rmdir(blocker), 0, cleanup, "rmdir failed");

   MCTF_ASSERT(pgmoneta_tsclient_delete("primary", "oldest", false, 0) == 0, cleanup, "delete retry failed");
   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", "current", false, 0) == 0, cleanup, "the newest backup can't be restored");

cleanup:
   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);
   free(backup_dir);
   free(blocker);
   free(file);
   pgmoneta_test_superuser_query("DROP TABLE IF EXISTS delete_damage", NULL);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

// A damaged file must not get a new hash in the newest backup, also if the delete is repeated
MCTF_TEST_NEGATIVE(test_pgmoneta_delete_repeated_keeps_damage_visible)
{
   char* file = NULL;
   int step = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(create_table(&file) == 0, cleanup, "failed to create the table");
   MCTF_ASSERT(pgmoneta_test_add_backup_chain() == 0, cleanup, "backup chain failed during setup - check server is online and backup configuration");
   step = damage_and_delete(file, 0, 2, true);
   MCTF_ASSERT_INT_EQ(step, 0, cleanup, "step %d failed", step);

cleanup:
   free(file);
   pgmoneta_test_superuser_query("DROP TABLE IF EXISTS delete_damage", NULL);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

// The same if a damaged full backup is deleted, and then an older full backup
MCTF_TEST_NEGATIVE(test_pgmoneta_delete_older_full_keeps_damage_visible)
{
   char* file = NULL;
   int step = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");
   MCTF_ASSERT(create_table(&file) == 0, cleanup, "failed to create the table");
   MCTF_ASSERT(pgmoneta_test_add_backup_chain() == 0, cleanup, "backup chain failed");
   step = damage_and_delete(file, 1, 3, false);
   MCTF_ASSERT_INT_EQ(step, 0, cleanup, "step %d failed", step);

cleanup:
   free(file);
   pgmoneta_test_superuser_query("DROP TABLE IF EXISTS delete_damage", NULL);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

// The same if a damaged incremental backup is deleted, and then the full backup it is built on
MCTF_TEST_NEGATIVE(test_pgmoneta_delete_parent_keeps_damage_visible)
{
   char* file = NULL;
   int step = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");
   MCTF_ASSERT(create_table(&file) == 0, cleanup, "failed to create the table");
   for (int i = 0; i < 3; i++)
   {
      MCTF_ASSERT(pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0) == 0, cleanup, "incremental backup failed");
   }
   step = damage_and_delete(file, 1, 3, false);
   MCTF_ASSERT_INT_EQ(step, 0, cleanup, "step %d failed", step);

cleanup:
   free(file);
   pgmoneta_test_superuser_query("DROP TABLE IF EXISTS delete_damage", NULL);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

/* An incremental backup has the free space map as a whole file, so newer backups link to it */
static int
create_table(char** file)
{
   return pgmoneta_test_superuser_query("DROP TABLE IF EXISTS delete_damage", NULL) ||
          pgmoneta_test_superuser_query("CREATE TABLE delete_damage AS SELECT generate_series(1, 10000) AS i", NULL) ||
          pgmoneta_test_superuser_query("VACUUM delete_damage", NULL) ||
          pgmoneta_test_superuser_query("SELECT pg_relation_filepath('delete_damage') || '_fsm'", file) ||
          *file == NULL;
}

/* Damage the file in a backup, delete that backup and then the oldest one or, with repeat, the
 * same one again. The newest backup links to the file, so its restore has to fail each time.
 * Returns 0 upon success, otherwise the step that failed */
static int
damage_and_delete(char* file, int index, int newest, bool repeat)
{
   int ret = 0;
   int number_of_backups = 0;
   char* backup_dir = NULL;
   char* deleted = NULL;
   char* damaged = NULL;
   char* link = NULL;
   char* other = NULL;
   char* suffix = NULL;
   char* target = NULL;
   char command[3 * MAX_PATH];
   struct backup** backups = NULL;

   backup_dir = pgmoneta_get_server_backup(PRIMARY_SERVER);
   if (pgmoneta_load_infos(backup_dir, &number_of_backups, &backups) || number_of_backups != newest + 1 ||
       pgmoneta_extraction_get_suffix(backups[index]->compression, backups[index]->encryption, &suffix))
   {
      ret = 1;
      goto done;
   }

   deleted = pgmoneta_get_server_backup_identifier(PRIMARY_SERVER, backups[index]->label);
   damaged = pgmoneta_format_and_append(NULL, "%sdata/%s%s", deleted, file, suffix);
   other = pgmoneta_format_and_append(NULL, "%sdata/pg_hba.conf%s", deleted, suffix);
   link = pgmoneta_get_server_backup_identifier_data(PRIMARY_SERVER, backups[newest]->label);
   link = pgmoneta_format_and_append(link, "%s%s", file, suffix);
   target = pgmoneta_get_symlink(link);
   if (target == NULL || strstr(target, backups[index]->label) == NULL)
   {
      ret = 2;
      goto done;
   }

   /* The content of another file can be decrypted and decompressed, so only the hash shows the damage */
   if (pgmoneta_copy_file(other, damaged, NULL))
   {
      ret = 3;
      goto done;
   }

   if (repeat)
   {
      pgmoneta_snprintf(command, sizeof(command), "cp -a '%s' '%s/deleted'", deleted, TEST_RESTORE_DIR);
      if (system(command) != 0)
      {
         ret = 4;
         goto done;
      }
   }

   if (pgmoneta_tsclient_delete("primary", backups[index]->label, false, 0))
   {
      ret = 5;
      goto done;
   }

   if (pgmoneta_tsclient_restore("primary", "newest", "current", false, MANAGEMENT_ERROR_RESTORE_ERROR))
   {
      ret = 6;
      goto done;
   }

   if (repeat)
   {
      /* As if the first delete had failed to remove the directory */
      pgmoneta_snprintf(command, sizeof(command), "mv '%s/deleted' '%s'", TEST_RESTORE_DIR, deleted);
      if (system(command) != 0)
      {
         ret = 7;
         goto done;
      }
   }

   if (pgmoneta_tsclient_delete("primary", "oldest", false, 0))
   {
      ret = 8;
      goto done;
   }

   if (pgmoneta_tsclient_restore("primary", "newest", "current", false, MANAGEMENT_ERROR_RESTORE_ERROR))
   {
      ret = 9;
   }

done:
   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);
   free(backup_dir);
   free(deleted);
   free(damaged);
   free(link);
   free(other);
   free(suffix);
   free(target);

   return ret;
}
