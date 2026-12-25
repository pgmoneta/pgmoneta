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
#include <deque.h>
#include <info.h>
#include <management.h>
#include <restore.h>
#include <shmem.h>
#include <tsclient.h>
#include <tscommon.h>
#include <utils.h>
#include <verify.h>
#include <workflow.h>
#include <workflow_funcs.h>
#include <mctf.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

MCTF_TEST(test_pgmoneta_restore_full)
{
   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", "current", false, 0) == 0, cleanup, "restore operation failed");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_restore_incremental_chain)
{
   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup_chain() == 0, cleanup, "backup chain failed during setup - check server is online and backup configuration");

   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", "current", false, 0) == 0, cleanup, "restore operation failed");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_restore_no_workers_copy_failure)
{
   char* backup_dir = NULL;
   char* label_file = NULL;
   int number_of_backups = 0;
   struct backup** backups = NULL;

   if (geteuid() == 0)
   {
      MCTF_SKIP("file permissions are not enforced for root");
   }

   pgmoneta_test_setup();

   /* Without workers every file is copied synchronously */
   MCTF_ASSERT(pgmoneta_tsclient_conf_set("server.primary.workers", "0", 0) == 0, cleanup, "failed to set workers = 0");

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   backup_dir = pgmoneta_get_server_backup(PRIMARY_SERVER);
   MCTF_ASSERT(pgmoneta_load_infos(backup_dir, &number_of_backups, &backups) == 0 && number_of_backups == 1, cleanup, "failed to load the backup");

   label_file = pgmoneta_get_server_backup_identifier_data(PRIMARY_SERVER, backups[0]->label);
   label_file = pgmoneta_append(label_file, "backup_label");
   MCTF_ASSERT(chmod(label_file, 0) == 0, cleanup, "failed to make backup_label unreadable");

   /* the file can't be read, so the check against backup.sha512 refuses the restore before the copy */
   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", "current", false, MANAGEMENT_ERROR_RESTORE_ERROR) == 0, cleanup, "restore must fail when a file cannot be read");

cleanup:
   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);
   free(backup_dir);
   free(label_file);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

static int
file_has_line(char* path, char* expected)
{
   FILE* f = NULL;
   char buffer[2048];
   int found = 0;

   f = fopen(path, "r");
   if (f == NULL)
   {
      return 0;
   }

   while (fgets(buffer, sizeof(buffer), f) != NULL)
   {
      buffer[strcspn(buffer, "\r\n")] = '\0';
      if (strcmp(buffer, expected) == 0)
      {
         found = 1;
         break;
      }
   }

   fclose(f);

   return found;
}

MCTF_TEST(test_pgmoneta_restore_position_quote)
{
   char* backup_dir = NULL;
   char path[MAX_PATH];
   int number_of_backups = 0;
   struct backup** backups = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   /* A restore point name can hold a quote, which has to survive postgresql.auto.conf */
   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", "name=before it's deployed", false, 0) == 0, cleanup, "restore operation failed");

   backup_dir = pgmoneta_get_server_backup(PRIMARY_SERVER);
   MCTF_ASSERT(pgmoneta_load_infos(backup_dir, &number_of_backups, &backups) == 0 && number_of_backups == 1, cleanup, "failed to load the backup");

   pgmoneta_snprintf(path, sizeof(path), "%s/primary-%s/postgresql.auto.conf", TEST_RESTORE_DIR, backups[0]->label);
   MCTF_ASSERT(file_has_line(path, "recovery_target_name = 'before it''s deployed'"), cleanup, "the restore point name is not quoted in %s", path);

cleanup:
   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);
   free(backup_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_restore_position_line_break)
{
   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   /* A line break would start a new setting in postgresql.auto.conf */
   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", "name=x\nshared_preload_libraries=evil", false, MANAGEMENT_ERROR_RESTORE_ERROR) == 0, cleanup, "restore must fail when the position has a line break");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_restore_position_too_long)
{
   char position[1024];

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   /* The position is parsed into fixed size buffers */
   memset(position, 0, sizeof(position));
   memcpy(position, "name=", 5);
   memset(position + 5, 'a', 700);

   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", position, false, MANAGEMENT_ERROR_RESTORE_ERROR) == 0, cleanup, "restore must fail when the position is too long");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_restore_without_sha512)
{
   char* backup_dir = NULL;
   char* sha512_file = NULL;
   int number_of_backups = 0;
   struct backup** backups = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   backup_dir = pgmoneta_get_server_backup(PRIMARY_SERVER);
   MCTF_ASSERT(pgmoneta_load_infos(backup_dir, &number_of_backups, &backups) == 0 && number_of_backups == 1, cleanup, "failed to load the backup");

   /* a migrated backup has no backup.sha512 */
   sha512_file = pgmoneta_get_server_backup_identifier(PRIMARY_SERVER, backups[0]->label);
   sha512_file = pgmoneta_append(sha512_file, "backup.sha512");
   MCTF_ASSERT(remove(sha512_file) == 0, cleanup, "failed to remove %s", sha512_file);

   /* rewriting backup.info creates backup.sha512 with only the backup.info entry */
   MCTF_ASSERT(pgmoneta_save_info(backup_dir, backups[0]) == 0, cleanup, "failed to save backup.info");

   MCTF_ASSERT(pgmoneta_verify_sha512(PRIMARY_SERVER, backups[0]->label, false, NULL) == 0, cleanup, "the new backup.sha512 does not verify");

   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", "current", false, 0) == 0, cleanup, "restore operation failed");

cleanup:
   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);
   free(backup_dir);
   free(sha512_file);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_copy_postgresql_restore_excludes_last_files)
{
   char base[] = "test_restore_excl";
   char src[] = "test_restore_excl/src";
   char global[] = "test_restore_excl/src/global";
   char dst[] = "test_restore_excl/dst";
   char* files[] = {"test_restore_excl/src/PG_VERSION", "test_restore_excl/src/postgresql.conf",
                    "test_restore_excl/src/pg_hba.conf", "test_restore_excl/src/global/pg_control", NULL};
   struct backup bck;
   FILE* f = NULL;

   memset(&bck, 0, sizeof(bck));
   pgmoneta_delete_directory(base);
   pgmoneta_mkdir(base);
   pgmoneta_mkdir(src);
   pgmoneta_mkdir(global);

   for (int i = 0; files[i] != NULL; i++)
   {
      f = fopen(files[i], "w");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "could not create %s", files[i]);
      fprintf(f, "data");
      fclose(f);
      f = NULL;
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_copy_postgresql_restore(-1, "test_restore_excl/src/", dst, base, "lbl", &bck, NULL), 0, cleanup, "copy_postgresql_restore failed");
   MCTF_ASSERT(pgmoneta_exists("test_restore_excl/dst/PG_VERSION"), cleanup, "PG_VERSION should be copied");
   MCTF_ASSERT(!pgmoneta_exists("test_restore_excl/dst/postgresql.conf"), cleanup, "postgresql.conf should be excluded");
   MCTF_ASSERT(!pgmoneta_exists("test_restore_excl/dst/pg_hba.conf"), cleanup, "pg_hba.conf should be excluded");
   MCTF_ASSERT(!pgmoneta_exists("test_restore_excl/dst/global/pg_control"), cleanup, "global/pg_control should be excluded");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   pgmoneta_delete_directory(base);
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_hot_standby_tablespace_mappings)
{
   char base[] = "test_hs_tblspc";
   char src[] = "test_hs_tblspc/src";
   char dst[] = "test_hs_tblspc/dst";
   char src_ts1[] = "test_hs_tblspc/src/pg_tblspc/16385";
   char src_ts2[] = "test_hs_tblspc/src/pg_tblspc/16386";
   char* files[] = {"test_hs_tblspc/src/pg_tblspc/16385/f1", "test_hs_tblspc/src/pg_tblspc/16386/f2", NULL};
   char mappings[] = "16385->test_hs_tblspc/mapped/pg-ts1, test_hs_tblspc/orig-ts2->test_hs_tblspc/mapped/pg-ts2";
   char link_target[MAX_PATH];
   ssize_t link_len;
   struct backup bck;
   FILE* f = NULL;

   pgmoneta_test_setup();

   memset(&bck, 0, sizeof(bck));
   bck.number_of_tablespaces = 2;
   pgmoneta_snprintf(bck.tablespaces_oids[0], MISC_LENGTH, "16385");
   pgmoneta_snprintf(bck.tablespaces_paths[0], MAX_PATH, "test_hs_tblspc/orig-ts1");
   pgmoneta_snprintf(bck.tablespaces_oids[1], MISC_LENGTH, "16386");
   pgmoneta_snprintf(bck.tablespaces_paths[1], MAX_PATH, "test_hs_tblspc/orig-ts2");

   pgmoneta_delete_directory(base);
   pgmoneta_mkdir(src_ts1);
   pgmoneta_mkdir(src_ts2);

   for (int i = 0; files[i] != NULL; i++)
   {
      f = fopen(files[i], "w");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "could not create %s", files[i]);
      fprintf(f, "data");
      fclose(f);
      f = NULL;
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_copy_postgresql_hotstandby(0, src, dst, mappings, &bck, NULL), 0, cleanup,
                      "pgmoneta_copy_postgresql_hotstandby failed");

   MCTF_ASSERT(pgmoneta_exists("test_hs_tblspc/mapped/pg-ts1/f1"), cleanup,
               "first hyphenated tablespace mapping target missing file");
   MCTF_ASSERT(pgmoneta_exists("test_hs_tblspc/mapped/pg-ts2/f2"), cleanup,
               "second hyphenated tablespace mapping target missing file");
   MCTF_ASSERT(!pgmoneta_exists("test_hs_tblspc/mapped/pg"), cleanup,
               "hyphenated tablespace target must not be truncated");
   MCTF_ASSERT(!pgmoneta_exists("test_hs_tblspc/orig-ts2hs"), cleanup,
               "second tablespace mapping must not fall back to default path");

   memset(link_target, 0, sizeof(link_target));
   link_len = readlink("test_hs_tblspc/dst/pg_tblspc/16385", link_target, sizeof(link_target) - 1);
   MCTF_ASSERT(link_len > 0, cleanup, "readlink failed for tablespace 16385");
   MCTF_ASSERT_STR_EQ(link_target, "test_hs_tblspc/mapped/pg-ts1", cleanup, "symlink mismatch for 16385");

   memset(link_target, 0, sizeof(link_target));
   link_len = readlink("test_hs_tblspc/dst/pg_tblspc/16386", link_target, sizeof(link_target) - 1);
   MCTF_ASSERT(link_len > 0, cleanup, "readlink failed for tablespace 16386");
   MCTF_ASSERT_STR_EQ(link_target, "test_hs_tblspc/mapped/pg-ts2", cleanup, "symlink mismatch for 16386");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   pgmoneta_delete_directory(base);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

// Older versions saved the history file in lower case, the restore writes the name PostgreSQL reads
MCTF_TEST(test_pgmoneta_restore_history_file_name)
{
   struct main_configuration* config = calloc(1, sizeof(struct main_configuration));
   struct backup* backup = calloc(1, sizeof(struct backup));
   void* saved_shmem = shmem;
   struct workflow* wf = NULL;
   struct art* nodes = NULL;
   struct deque* files = NULL;
   char base[] = "/tmp/pgmoneta-history-XXXXXX";
   char path[MAX_PATH];
   FILE* file = NULL;
   bool created = false;
   bool initialized = false;

   MCTF_ASSERT(config != NULL && backup != NULL, cleanup, "allocation failed");
   shmem = config;
   MCTF_ASSERT_INT_EQ(pgmoneta_init_main_configuration(config), 0, cleanup, "configuration init failed");
   pgmoneta_test_setup();
   initialized = true;
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(base), cleanup, "mkdtemp failed");
   created = true;
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base);
   config->common.number_of_servers = 1;
   pgmoneta_snprintf(config->common.servers[0].name, MISC_LENGTH, "primary");

   pgmoneta_snprintf(path, sizeof(path), "%s/primary/wal", base);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "mkdir wal failed");
   pgmoneta_snprintf(path, sizeof(path), "%s/primary/wal/0000000a.history", base);
   file = fopen(path, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "history file failed");
   fclose(file);
   pgmoneta_snprintf(path, sizeof(path), "%s/primary-1/pg_wal", base);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "mkdir pg_wal failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "nodes failed");
   pgmoneta_art_insert(nodes, NODE_COPY_WAL, (uintptr_t)true, ValueBool);
   pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)0, ValueInt32);
   pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)"1", ValueString);
   pgmoneta_art_insert(nodes, NODE_TARGET_ROOT, (uintptr_t)base, ValueString);
   pgmoneta_art_insert(nodes, NODE_BACKUP, (uintptr_t)backup, ValueRef);

   wf = pgmoneta_create_copy_wal();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "workflow failed");
   MCTF_ASSERT_INT_EQ(wf->execute(wf->name(), nodes), 0, cleanup, "copy of the WAL failed");

   /* Read the name from the directory, so a file system that ignores case can't hide a wrong one */
   MCTF_ASSERT_INT_EQ(pgmoneta_get_files(PGMONETA_FILE_TYPE_ALL, path, false, &files), 0, cleanup, "listing pg_wal failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_size(files), 1, cleanup, "expected one file");
   MCTF_ASSERT_STR_EQ((char*)pgmoneta_deque_peek(files, NULL), "0000000A.history", cleanup, "wrong history file name");

cleanup:
   pgmoneta_deque_destroy(files);
   pgmoneta_art_destroy(nodes);
   free(wf);
   if (created)
   {
      pgmoneta_delete_directory(base);
   }
   if (initialized)
   {
      pgmoneta_test_teardown();
   }
   shmem = saved_shmem;
   free(backup);
   free(config);
   MCTF_FINISH();
}
