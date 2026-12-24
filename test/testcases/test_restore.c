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
#include <info.h>
#include <management.h>
#include <restore.h>
#include <tsclient.h>
#include <tscommon.h>
#include <utils.h>
#include <verify.h>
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

MCTF_TEST(test_pgmoneta_restore_truncated_after_rollup)
{
   char* zeros = NULL;
   char* rel = NULL;
   char* backup_dir = NULL;
   char* save = NULL;
   int number_of_backups = 0;
   struct backup** backups = NULL;
   char path[MAX_PATH];
   char copy[MAX_PATH];
   char filler[101];
   char page[8192];
   char zero[8192] = {0};
   FILE* restored = NULL;
   int stale = 0;
   const char* version = getenv("TEST_PG_VERSION");

   pgmoneta_test_setup();

   if (version != NULL && atoi(version) < 16)
   {
      MCTF_SKIP("COPY leaves unwritten pages on PostgreSQL 16+; TEST_PG_VERSION=%s", version);
   }

   memset(filler, 'N', sizeof(filler) - 1);
   filler[sizeof(filler) - 1] = '\0';
   pgmoneta_snprintf(copy, sizeof(copy), "COPY trunc_t FROM PROGRAM 'seq -f %%.0f,%s 1000000 1020000' (FORMAT csv)", filler);

   MCTF_ASSERT(pgmoneta_tsclient_mode("primary", "online", 0) == 0, cleanup, "mode online failed");
   MCTF_ASSERT(pgmoneta_test_superuser_query("CREATE TABLE trunc_t (i int, p text) WITH (autovacuum_enabled = off)", NULL) == 0, cleanup, "create table failed");
   MCTF_ASSERT(pgmoneta_test_superuser_query("INSERT INTO trunc_t SELECT g, repeat('S', 100) FROM generate_series(1, 200000) g", NULL) == 0, cleanup, "insert failed");
   MCTF_ASSERT(pgmoneta_test_superuser_query("VACUUM (FREEZE) trunc_t", NULL) == 0, cleanup, "vacuum failed");
   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", NULL, false, NULL, 0) == 0, cleanup, "full backup failed");

   /* the first incremental backup sees the truncated relation */
   MCTF_ASSERT(pgmoneta_test_superuser_query("DELETE FROM trunc_t WHERE i > 120000", NULL) == 0, cleanup, "delete failed");
   MCTF_ASSERT(pgmoneta_test_superuser_query("VACUUM trunc_t", NULL) == 0, cleanup, "vacuum failed");
   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0) == 0, cleanup, "first incremental backup failed");

   /* the second one sees it extended again, COPY leaves pages that were never written */
   MCTF_ASSERT(pgmoneta_test_superuser_query(copy, NULL) == 0, cleanup, "copy failed");
   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0) == 0, cleanup, "second incremental backup failed");

   backup_dir = pgmoneta_get_server_backup(PRIMARY_SERVER);
   MCTF_ASSERT(pgmoneta_load_infos(backup_dir, &number_of_backups, &backups) == 0 && number_of_backups == 3, cleanup, "failed to load the backups");
   MCTF_ASSERT(pgmoneta_tsclient_delete("primary", backups[1]->label, false, 0) == 0, cleanup, "delete of the first incremental backup failed");
   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", "current", false, 0) == 0, cleanup, "restore failed");

   /* pages that are zero in the source must be zero in the restored relation */
   MCTF_ASSERT(pgmoneta_test_superuser_query("SELECT pg_relation_filepath('trunc_t')", &rel) == 0 && rel != NULL, cleanup, "no relation path");
   MCTF_ASSERT(pgmoneta_test_superuser_query("SELECT string_agg(b::text, ',') FROM generate_series(0, pg_relation_size('trunc_t') / 8192 - 1) b "
                                             "WHERE pg_read_binary_file(pg_relation_filepath('trunc_t'), b * 8192, 8192) = decode(repeat('00', 8192), 'hex')",
                                             &zeros) == 0 &&
                  zeros != NULL && zeros[0] >= '0' && zeros[0] <= '9',
               cleanup, "no unwritten page in the relation");

   pgmoneta_snprintf(path, sizeof(path), "%s/primary-%s/%s", TEST_RESTORE_DIR, backups[2]->label, rel);
   restored = fopen(path, "r");
   MCTF_ASSERT_PTR_NONNULL(restored, cleanup, "cannot open %s", path);

   for (char* z = strtok_r(zeros, ",", &save); z != NULL; z = strtok_r(NULL, ",", &save))
   {
      MCTF_ASSERT(fseek(restored, atol(z) * 8192, SEEK_SET) == 0 && fread(page, 1, sizeof(page), restored) == sizeof(page), cleanup, "the restored relation is too short");
      if (memcmp(page, zero, sizeof(zero)))
      {
         stale++;
      }
   }
   MCTF_ASSERT_INT_EQ(stale, 0, cleanup, "pages from before the truncation were restored");

cleanup:
   if (restored != NULL)
   {
      fclose(restored);
   }
   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);
   free(backup_dir);
   free(zeros);
   free(rel);
   pgmoneta_test_superuser_query("DROP TABLE IF EXISTS trunc_t", NULL);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}
