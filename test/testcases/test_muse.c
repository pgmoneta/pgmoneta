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
#include <mctf.h>
#include <tscommon.h>
#include <utils.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>

#define MUSE_BACKUP_ID  "20260101-000000F"
#define MUSE_INCR_ID    "20260101-000000F_20260101-000100I"
#define MUSE_FULL_START 1767225600
#define MUSE_INCR_START 1767225660
#define MUSE_SYSTEM_ID  "7719952366074007570"
#define MUSE_SOURCE(id) "pgbackrest|" id ",pgbackrest_system_id|" MUSE_SYSTEM_ID

static char muse_dir[MAX_PATH];

static int
write_file(char* path, char* content)
{
   FILE* f = NULL;

   if (path == NULL || (f = fopen(path, "w")) == NULL)
   {
      return 1;
   }

   fputs(content, f);
   fclose(f);

   return 0;
}

/*
 * A pgBackRest repository with the directory of the backup. Without the chain
 * it has no backup.info, so pgmoneta-muse gets past its argument checks and
 * then fails
 */
static int
prepare_muse(char* conf, size_t size, bool with_chain)
{
   char path[MAX_PATH];
   char content[4 * MAX_PATH];

   pgmoneta_snprintf(muse_dir, sizeof(muse_dir), "%s/muse", TEST_BASE_DIR);
   pgmoneta_delete_directory(muse_dir);

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s", muse_dir, MUSE_BACKUP_ID);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/wal", muse_dir);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/target", muse_dir);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   /* An unencrypted pgBackRest backup.info with a full and an incremental on top of it */
   if (with_chain)
   {
      pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s", muse_dir, MUSE_INCR_ID);
      if (pgmoneta_mkdir(path))
      {
         return 1;
      }

      pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/backup.info", muse_dir);
      pgmoneta_snprintf(content, sizeof(content),
                        "[backup:current]\n"
                        "%s={\"backup-archive-start\":\"000000010000000000000002\",\"backup-archive-stop\":\"000000010000000000000002\","
                        "\"backup-info-size\":1000,\"backup-lsn-start\":\"0/2000028\",\"backup-lsn-stop\":\"0/2000100\","
                        "\"backup-timestamp-start\":%d,\"backup-type\":\"full\",\"db-id\":1}\n"
                        "%s={\"backup-archive-start\":\"000000010000000000000004\",\"backup-archive-stop\":\"000000010000000000000004\","
                        "\"backup-info-size\":1000,\"backup-lsn-start\":\"0/4000028\",\"backup-lsn-stop\":\"0/4000100\","
                        "\"backup-prior\":\"%s\",\"backup-reference\":[\"%s\"],"
                        "\"backup-timestamp-start\":%d,\"backup-type\":\"incr\",\"db-id\":1}\n"
                        "\n[db:history]\n"
                        "1={\"db-system-id\":" MUSE_SYSTEM_ID ",\"db-version\":\"17\"}\n",
                        MUSE_BACKUP_ID, MUSE_FULL_START, MUSE_INCR_ID, MUSE_BACKUP_ID, MUSE_BACKUP_ID, MUSE_INCR_START);
      if (write_file(path, content))
      {
         return 1;
      }
   }

   pgmoneta_snprintf(conf, size, "%s/pgmoneta.conf", muse_dir);
   pgmoneta_snprintf(content, sizeof(content),
                     "[pgmoneta]\n"
                     "log_type = file\n"
                     "log_level = info\n"
                     "log_path = %s/pgmoneta_muse.log\n"
                     "base_dir = %s/target\n"
                     "compression = none\n"
                     "encryption = none\n"
                     "\n"
                     "[muse]\n"
                     "%s"
                     "source_tool = pgbackrest\n"
                     "source_data_dir = %s/source/repo\n"
                     "source_wal_dir = %s/source/wal\n",
                     muse_dir, muse_dir, with_chain ? "" : "source_password = wrong\n", muse_dir, muse_dir);

   return write_file(conf, content);
}

static int
run_muse_with(char* conf, char* args, int* exit_code, char** output)
{
   char muse[MAX_PATH];
   char command[3 * MAX_PATH];

   if (pgmoneta_test_resolve_binary_path("pgmoneta-muse", muse))
   {
      return 1;
   }

   pgmoneta_snprintf(command, sizeof(command), "%s -c %s -s primary %s", muse, conf, args);
   return pgmoneta_test_exec_command(command, output, exit_code);
}

static int
run_muse(char* conf, int* exit_code)
{
   char* output = NULL;
   int ret = run_muse_with(conf, "-b " MUSE_BACKUP_ID, exit_code, &output);

   free(output);
   return ret;
}

static void
label_of(time_t start, char* label, size_t size)
{
   strftime(label, size, "%Y%m%d%H%M%S", localtime(&start));
}

/* A backup like the ones pgmoneta-muse writes, with the pgBackRest backup it came from */
static int
write_migrated(char* label, char* comments, int compression, char* info, size_t size)
{
   char path[MAX_PATH];
   char content[MAX_PATH];

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data", muse_dir, label);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(info, size, "%s/target/primary/backup/%s/backup.info", muse_dir, label);
   pgmoneta_snprintf(content, sizeof(content),
                     "STATUS=1\nLABEL=%s\nCOMPRESSION=%d\nENCRYPTION=0\nCOMMENTS=%s\n",
                     label, compression, comments);
   return write_file(info, content);
}

static bool
same_content(char* path, char* expected)
{
   char buffer[MAX_PATH];
   size_t n = 0;
   FILE* f = fopen(path, "r");

   if (f == NULL)
   {
      return false;
   }

   n = fread(buffer, 1, sizeof(buffer) - 1, f);
   buffer[n] = '\0';
   fclose(f);

   return strcmp(buffer, expected) == 0;
}

/* Marks a backup in backup.info the way pgBackRest does when it found pages with a bad checksum */
static int
flag_backup_error(char* backup_id)
{
   char path[MAX_PATH];
   char key[MISC_LENGTH];
   char info[4 * MAX_PATH];
   char flagged[5 * MAX_PATH];
   char* at = NULL;
   size_t n = 0;
   FILE* f = NULL;

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/backup.info", muse_dir);
   if ((f = fopen(path, "r")) == NULL)
   {
      return 1;
   }
   n = fread(info, 1, sizeof(info) - 1, f);
   info[n] = '\0';
   fclose(f);

   pgmoneta_snprintf(key, sizeof(key), "%s={", backup_id);
   if ((at = strstr(info, key)) == NULL)
   {
      return 1;
   }
   at += strlen(key);

   pgmoneta_snprintf(flagged, sizeof(flagged), "%.*s\"backup-error\":true,%s", (int)(at - info), info, at);
   return write_file(path, flagged);
}

/* The manifest of the full as pgBackRest writes it when base/5/16384 has bad pages */
static int
write_page_error_manifest(void)
{
   char path[MAX_PATH];

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/backup.manifest", muse_dir, MUSE_BACKUP_ID);
   return write_file(path,
                     "[backup:db]\n"
                     "db-id=1\n"
                     "db-system-id=" MUSE_SYSTEM_ID "\n"
                     "db-version=\"17\"\n"
                     "\n[backup:option]\n"
                     "option-compress-type=\"none\"\n"
                     "\n[target:file]\n"
                     "pg_data/base/5/16384={\"checksum\":\"ca3e187181eff25b3c3ca4a13e268b954231b3b6\",\"checksum-page\":false,"
                     "\"checksum-page-error\":[[0,2],5],\"size\":73728,\"timestamp\":1767225600}\n"
                     "pg_data/base/5/16385={\"checksum\":\"2cbd5cf8fb22ef627eb539776c5ec7457bdb2890\",\"checksum-page\":true,"
                     "\"size\":8192,\"timestamp\":1767225600}\n"
                     "pg_data/global/pg_control={\"checksum\":\"3530a26a39243f8bb19a96cffd4b17da19e84793\",\"size\":8192,\"timestamp\":1767225600}\n"
                     "\n[target:path]\n"
                     "pg_data={}\n"
                     "pg_data/base={}\n"
                     "pg_data/base/5={}\n"
                     "pg_data/global={}\n");
}

MCTF_TEST(test_muse_failed_migration_keeps_existing_data)
{
   char conf[MAX_PATH];
   char backup[MAX_PATH];
   char wal[MAX_PATH];
   char path[MAX_PATH];
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), false), cleanup, "could not prepare the migration");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/20200101000000", muse_dir);
   MCTF_ASSERT(!pgmoneta_mkdir(path), cleanup, "could not create the existing backup");
   pgmoneta_snprintf(backup, sizeof(backup), "%s/backup.info", path);
   MCTF_ASSERT(!write_file(backup, "status=1\n"), cleanup, "could not create the existing backup.info");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal", muse_dir);
   MCTF_ASSERT(!pgmoneta_mkdir(path), cleanup, "could not create the existing WAL directory");
   pgmoneta_snprintf(wal, sizeof(wal), "%s/000000010000000000000001", path);
   MCTF_ASSERT(!write_file(wal, "wal"), cleanup, "could not create the existing WAL segment");

   MCTF_ASSERT(!run_muse(conf, &exit_code), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(pgmoneta_exists(backup), cleanup, "the failed migration removed an existing backup");
   MCTF_ASSERT(pgmoneta_exists(wal), cleanup, "the failed migration removed an existing WAL segment");
   MCTF_ASSERT(exit_code != 0, cleanup, "a failed migration exited with 0");

cleanup:
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_failed_check_writes_nothing)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), false), cleanup, "could not prepare the migration");

   MCTF_ASSERT(!run_muse(conf, &exit_code), cleanup, "could not run pgmoneta-muse");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "a migration that failed its checks wrote into the target");
   MCTF_ASSERT(exit_code != 0, cleanup, "a failed migration exited with 0");

cleanup:
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_reuses_migrated_full)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char incr[MISC_LENGTH];
   char info[MAX_PATH];
   char content[MAX_PATH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   label_of(MUSE_FULL_START, full, sizeof(full));
   label_of(MUSE_INCR_START, incr, sizeof(incr));
   /* Annotated after the migration, so the source isn't the only comment */
   MCTF_ASSERT(!write_migrated(full, "note|kept," MUSE_SOURCE(MUSE_BACKUP_ID), COMPRESSION_NONE, info, sizeof(info)), cleanup, "could not create the migrated full");

   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code == 0, cleanup, "the incremental on top of a migrated full can't be migrated");
   MCTF_ASSERT(output != NULL && strstr(output, MUSE_BACKUP_ID ": would be reused") != NULL, cleanup, "the migrated full isn't reused");
   MCTF_ASSERT(strstr(output, MUSE_INCR_ID ": would be migrated as") != NULL, cleanup, "the incremental isn't migrated");
   pgmoneta_snprintf(content, sizeof(content), "STATUS=1\nLABEL=%s\nCOMPRESSION=0\nENCRYPTION=0\nCOMMENTS=note|kept,%s\n", full, MUSE_SOURCE(MUSE_BACKUP_ID));
   MCTF_ASSERT(same_content(info, content), cleanup, "the dry run changed the migrated full");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s", muse_dir, incr);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "the dry run wrote the incremental");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_refuses_backup_from_other_source)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char info[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   label_of(MUSE_FULL_START, full, sizeof(full));

   /* Migrated before the source was recorded */
   MCTF_ASSERT(!write_migrated(full, "", COMPRESSION_NONE, info, sizeof(info)), cleanup, "could not create the existing backup");
   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "a backup without its source was reused");
   free(output);
   output = NULL;

   MCTF_ASSERT(!write_migrated(full, "pgbackrest|20250101-000000F,pgbackrest_system_id|" MUSE_SYSTEM_ID, COMPRESSION_NONE, info, sizeof(info)), cleanup, "could not create the existing backup");
   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "a backup from another pgBackRest backup was reused");
   free(output);
   output = NULL;

   /* The same pgBackRest backup id, from another database system */
   MCTF_ASSERT(!write_migrated(full, "pgbackrest|" MUSE_BACKUP_ID ",pgbackrest_system_id|7719952366074007571", COMPRESSION_NONE, info, sizeof(info)), cleanup, "could not create the existing backup");
   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "a backup from another database system was reused");
   free(output);
   output = NULL;

   MCTF_ASSERT(!write_migrated(full, MUSE_SOURCE(MUSE_BACKUP_ID), COMPRESSION_CLIENT_ZSTD, info, sizeof(info)), cleanup, "could not create the existing backup");
   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "a backup with another compression was reused");
   MCTF_ASSERT(pgmoneta_exists(info), cleanup, "the refused migration removed the existing backup");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_migrates_incomplete_backup_again)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char info[MAX_PATH];
   char other[MAX_PATH];
   char marker[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   label_of(MUSE_FULL_START, full, sizeof(full));
   MCTF_ASSERT(!write_migrated(full, "", COMPRESSION_NONE, info, sizeof(info)), cleanup, "could not create the unfinished backup");
   pgmoneta_snprintf(marker, sizeof(marker), "%s/target/primary/backup/%s.incomplete", muse_dir, full);
   MCTF_ASSERT(!write_file(marker, ""), cleanup, "could not create the marker");

   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code == 0, cleanup, "a chain with an unfinished migration can't be migrated");
   MCTF_ASSERT(output != NULL && strstr(output, MUSE_BACKUP_ID ": would be migrated again") != NULL, cleanup, "the unfinished backup isn't migrated again");
   MCTF_ASSERT(pgmoneta_exists(marker) && pgmoneta_exists(info), cleanup, "the dry run removed the unfinished backup");
   free(output);
   output = NULL;

   /* The fixture has no archive.info, so a real run fails right after it removed the
    * unfinished backup and before it migrates anything */
   MCTF_ASSERT(!write_migrated("20200101000000", "", COMPRESSION_NONE, other, sizeof(other)), cleanup, "could not create the other backup");
   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code != 0, cleanup, "a migration without a WAL archive exited with 0");
   MCTF_ASSERT(!pgmoneta_exists(info) && !pgmoneta_exists(marker), cleanup, "the unfinished backup wasn't removed");
   MCTF_ASSERT(pgmoneta_exists(other), cleanup, "removing the unfinished backup removed another backup");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_refuses_concurrent_run)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char info[MAX_PATH];
   char marker[MAX_PATH];
   char target[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;
   int fd = -1;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   label_of(MUSE_FULL_START, full, sizeof(full));
   MCTF_ASSERT(!write_migrated(full, "", COMPRESSION_NONE, info, sizeof(info)), cleanup, "could not create the backup being written");
   pgmoneta_snprintf(marker, sizeof(marker), "%s/target/primary/backup/%s.incomplete", muse_dir, full);
   MCTF_ASSERT(!write_file(marker, ""), cleanup, "could not create the marker");

   /* Holds the lock like a pgmoneta-muse that is still writing that backup */
   pgmoneta_snprintf(target, sizeof(target), "%s/target", muse_dir);
   fd = open(target, O_RDONLY | O_DIRECTORY);
   MCTF_ASSERT(fd != -1 && flock(fd, LOCK_EX | LOCK_NB) == 0, cleanup, "could not lock the target");

   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code != 0, cleanup, "a second pgmoneta-muse on the same target exited with 0");
   MCTF_ASSERT(pgmoneta_exists(info) && pgmoneta_exists(marker), cleanup, "a second pgmoneta-muse removed a backup that is being written");

cleanup:
   if (fd != -1)
   {
      close(fd);
   }
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_already_migrated_writes_nothing)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char incr[MISC_LENGTH];
   char info[MAX_PATH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   label_of(MUSE_FULL_START, full, sizeof(full));
   label_of(MUSE_INCR_START, incr, sizeof(incr));
   MCTF_ASSERT(!write_migrated(full, MUSE_SOURCE(MUSE_BACKUP_ID), COMPRESSION_NONE, info, sizeof(info)), cleanup, "could not create the migrated full");
   MCTF_ASSERT(!write_migrated(incr, MUSE_SOURCE(MUSE_INCR_ID), COMPRESSION_NONE, info, sizeof(info)), cleanup, "could not create the migrated incremental");

   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code == 0, cleanup, "migrating a backup that is already migrated failed");
   MCTF_ASSERT(output != NULL && strstr(output, "already migrated") != NULL, cleanup, "pgmoneta-muse didn't say the backup is already migrated");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "pgmoneta-muse wrote into the target");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_refuses_backup_with_page_errors)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   MCTF_ASSERT(!flag_backup_error(MUSE_BACKUP_ID) && !write_page_error_manifest(), cleanup, "could not give the full bad pages");

   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code != 0, cleanup, "the dry run passed for a chain with bad pages");
   MCTF_ASSERT(output != NULL && strstr(output, MUSE_BACKUP_ID ": base/5/16384 has pages with a bad checksum") != NULL, cleanup, "the file with bad pages isn't named");
   MCTF_ASSERT(strstr(output, "16385") == NULL && strstr(output, "pg_control") == NULL, cleanup, "a file without bad pages is named");
   free(output);
   output = NULL;

   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code != 0, cleanup, "a chain with bad pages was migrated");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "the refused migration wrote into the target");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_ignores_page_errors_of_other_backups)
{
   char conf[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   MCTF_ASSERT(!flag_backup_error(MUSE_INCR_ID), cleanup, "could not give the incremental bad pages");

   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_BACKUP_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code == 0, cleanup, "bad pages in a later backup stop the migration of the full");
   MCTF_ASSERT(output != NULL && strstr(output, MUSE_BACKUP_ID ": would be migrated as") != NULL, cleanup, "the full isn't migrated");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}
