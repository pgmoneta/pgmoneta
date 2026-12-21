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

#include <pgmoneta.h>
#include <aes.h>
#include <compression.h>
#include <mctf.h>
#include <tscommon.h>
#include <utils.h>

#include <fcntl.h>
#include <openssl/evp.h>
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
                        "%s={\"backup-archive-start\":\"000000010000000000000004\",\"backup-archive-stop\":\"000000010000000000000006\","
                        "\"backup-info-size\":1000,\"backup-lsn-start\":\"0/4000028\",\"backup-lsn-stop\":\"0/6000100\","
                        "\"backup-prior\":\"%s\",\"backup-reference\":[\"%s\"],"
                        "\"backup-timestamp-start\":%d,\"backup-type\":\"incr\",\"db-id\":1}\n"
                        "\n[db:history]\n"
                        "1={\"db-system-id\":" MUSE_SYSTEM_ID ",\"db-version\":\"17\"}\n",
                        MUSE_BACKUP_ID, MUSE_FULL_START, MUSE_INCR_ID, MUSE_BACKUP_ID, MUSE_BACKUP_ID, MUSE_INCR_START);
      if (write_file(path, content))
      {
         return 1;
      }
      /* The WAL the full and the incremental need, as pgBackRest archives it */
      pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000", muse_dir);
      if (pgmoneta_mkdir(path))
      {
         return 1;
      }
      pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000/000000010000000000000002-abc.gz", muse_dir);
      if (write_file(path, ""))
      {
         return 1;
      }
      pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000/000000010000000000000004-def.gz", muse_dir);
      if (write_file(path, ""))
      {
         return 1;
      }
      pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000/000000010000000000000005-123.gz", muse_dir);
      if (write_file(path, ""))
      {
         return 1;
      }
      pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000/000000010000000000000006-456.gz", muse_dir);
      if (write_file(path, ""))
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
MCTF_TEST(test_muse_dry_run_missing_wal)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   /* A pgBackRest repository with a backup, but nothing in the WAL archive */
   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000", muse_dir);
   pgmoneta_delete_directory(path);

   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_BACKUP_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code != 0, cleanup, "the dry run passed without the WAL the backup needs");
   MCTF_ASSERT(output != NULL && strstr(output, "is missing from") != NULL, cleanup, "the dry run didn't say the WAL is missing");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "the dry run wrote into the target");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_dry_run_missing_wal_in_range)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   /* The incremental needs 04 to 06, and only the segment in the middle is gone */
   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000/000000010000000000000005-123.gz", muse_dir);
   MCTF_ASSERT(!pgmoneta_delete_file(path, NULL), cleanup, "could not remove the WAL segment");

   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code != 0, cleanup, "the dry run passed with a WAL segment missing in the range");
   MCTF_ASSERT(output != NULL && strstr(output, "000000010000000000000005 is missing from") != NULL, cleanup, "the dry run didn't name the missing segment");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "the dry run wrote into the target");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_dry_run_backup_file_is_not_segment)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   /* Segment 05 is gone, and only files that carry its name but aren't it are left */
   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare the migration");
   pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000/000000010000000000000005-123.gz", muse_dir);
   MCTF_ASSERT(!pgmoneta_delete_file(path, NULL), cleanup, "could not remove the WAL segment");
   pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000/000000010000000000000005.00000028.backup", muse_dir);
   MCTF_ASSERT(!write_file(path, ""), cleanup, "could not create the .backup file");
   pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/0000000100000000/000000010000000000000005.partial-789.gz", muse_dir);
   MCTF_ASSERT(!write_file(path, ""), cleanup, "could not create the .partial file");

   MCTF_ASSERT(!run_muse_with(conf, "-d -b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code != 0, cleanup, "the dry run took a .backup or .partial file for the segment");
   MCTF_ASSERT(output != NULL && strstr(output, "000000010000000000000005 is missing from") != NULL, cleanup, "the dry run didn't name the missing segment");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "the dry run wrote into the target");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

static int
write_wal_segment_with_type(char* dir, char* name, char* content, int comp_type, char* suffix)
{
   char raw[MAX_PATH];
   char dst[MAX_PATH];

   pgmoneta_snprintf(raw, sizeof(raw), "%s/%s-0000000000000000000000000000000000000000", dir, name);
   if (write_file(raw, content))
   {
      return 1;
   }

   if (comp_type != COMPRESSION_NONE)
   {
      pgmoneta_snprintf(dst, sizeof(dst), "%s%s", raw, suffix);
      if (pgmoneta_compress_file(raw, dst, comp_type, NULL))
      {
         return 1;
      }
      pgmoneta_delete_file(raw, NULL);
   }

   return 0;
}

static int
prepare_end_to_end_muse_ex(char* conf, size_t size, bool with_incr, bool with_wal_gap,
                           int comp_type, char* pbr_comp, char* pbr_suffix, char* pgmoneta_comp,
                           bool with_history)
{
   char path[MAX_PATH];
   char tmp[MAX_PATH];
   char wal_dir[MAX_PATH];
   char content[4 * MAX_PATH];
   char* archive_stop = with_wal_gap ? "000000010000000000000004" : "000000010000000000000002";

   pgmoneta_snprintf(muse_dir, sizeof(muse_dir), "%s/muse", TEST_BASE_DIR);
   pgmoneta_delete_directory(muse_dir);

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/pg_data/base/1", muse_dir, MUSE_BACKUP_ID);
   pgmoneta_snprintf(wal_dir, sizeof(wal_dir), "%s/source/wal/17-1/0000000100000000", muse_dir);
   if (pgmoneta_mkdir(path) || pgmoneta_mkdir(wal_dir))
   {
      return 1;
   }
   pgmoneta_snprintf(path, sizeof(path), "%s/target", muse_dir);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/pg_data/PG_VERSION", muse_dir, MUSE_BACKUP_ID);
   if (write_file(path, "17\n"))
   {
      return 1;
   }
   if (comp_type != COMPRESSION_NONE)
   {
      pgmoneta_snprintf(tmp, sizeof(tmp), "%s%s", path, pbr_suffix);
      if (pgmoneta_compress_file(path, tmp, comp_type, NULL))
      {
         return 1;
      }
      pgmoneta_delete_file(path, NULL);
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/pg_data/base/1/1259", muse_dir, MUSE_BACKUP_ID);
   if (write_file(path, "rel"))
   {
      return 1;
   }
   if (comp_type != COMPRESSION_NONE)
   {
      pgmoneta_snprintf(tmp, sizeof(tmp), "%s%s", path, pbr_suffix);
      if (pgmoneta_compress_file(path, tmp, comp_type, NULL))
      {
         return 1;
      }
      pgmoneta_delete_file(path, NULL);
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/backup.manifest", muse_dir, MUSE_BACKUP_ID);
   pgmoneta_snprintf(content, sizeof(content),
                     "[backup]\n"
                     "option-compress-type=\"%s\"\n"
                     "\n[backup:db]\n"
                     "db-system-id=" MUSE_SYSTEM_ID "\n"
                     "db-version=\"17\"\n"
                     "\n[target:file]\n"
                     "pg_data/PG_VERSION={\"checksum\":\"0000000000000000000000000000000000000000\",\"size\":3,\"timestamp\":%d}\n"
                     "pg_data/base/1/1259={\"checksum\":\"0000000000000000000000000000000000000000\",\"size\":3,\"timestamp\":%d}\n"
                     "\n[target:path]\n"
                     "pg_data={}\n"
                     "pg_data/base={}\n"
                     "pg_data/base/1={}\n"
                     "pg_data/pg_stat_tmp={}\n",
                     pbr_comp, MUSE_FULL_START, MUSE_FULL_START);
   if (write_file(path, content))
   {
      return 1;
   }

   if (with_incr)
   {
      pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/pg_data", muse_dir, MUSE_INCR_ID);
      if (pgmoneta_mkdir(path))
      {
         return 1;
      }
      pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/pg_data/PG_VERSION", muse_dir, MUSE_INCR_ID);
      if (write_file(path, "17\n"))
      {
         return 1;
      }
      pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/backup.manifest", muse_dir, MUSE_INCR_ID);
      pgmoneta_snprintf(content, sizeof(content),
                        "[backup]\n"
                        "option-compress-type=\"none\"\n"
                        "\n[backup:db]\n"
                        "db-system-id=" MUSE_SYSTEM_ID "\n"
                        "db-version=\"17\"\n"
                        "\n[target:file]\n"
                        "pg_data/PG_VERSION={\"checksum\":\"0000000000000000000000000000000000000000\",\"size\":3,\"timestamp\":%d}\n"
                        "pg_data/base/1/1259={\"checksum\":\"0000000000000000000000000000000000000000\",\"reference\":\"%s\",\"size\":3,\"timestamp\":%d}\n"
                        "\n[target:path]\n"
                        "pg_data={}\n"
                        "pg_data/base={}\n"
                        "pg_data/base/1={}\n",
                        MUSE_INCR_START, MUSE_BACKUP_ID, MUSE_FULL_START);
      if (write_file(path, content))
      {
         return 1;
      }
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/backup.info", muse_dir);
   if (with_incr)
   {
      pgmoneta_snprintf(content, sizeof(content),
                        "[backup:current]\n"
                        "%s={\"backup-archive-start\":\"000000010000000000000002\",\"backup-archive-stop\":\"%s\","
                        "\"backup-info-size\":1000,\"backup-lsn-start\":\"0/2000028\",\"backup-lsn-stop\":\"0/2000100\","
                        "\"backup-timestamp-start\":%d,\"backup-type\":\"full\",\"db-id\":1}\n"
                        "%s={\"backup-archive-start\":\"000000010000000000000004\",\"backup-archive-stop\":\"000000010000000000000004\","
                        "\"backup-info-size\":1000,\"backup-lsn-start\":\"0/4000028\",\"backup-lsn-stop\":\"0/4000100\","
                        "\"backup-prior\":\"%s\",\"backup-reference\":[\"%s\"],"
                        "\"backup-timestamp-start\":%d,\"backup-type\":\"incr\",\"db-id\":1}\n"
                        "\n[db:history]\n"
                        "1={\"db-system-id\":" MUSE_SYSTEM_ID ",\"db-version\":\"17\"}\n",
                        MUSE_BACKUP_ID, archive_stop, MUSE_FULL_START, MUSE_INCR_ID, MUSE_BACKUP_ID, MUSE_BACKUP_ID, MUSE_INCR_START);
   }
   else
   {
      pgmoneta_snprintf(content, sizeof(content),
                        "[backup:current]\n"
                        "%s={\"backup-archive-start\":\"000000010000000000000002\",\"backup-archive-stop\":\"%s\","
                        "\"backup-info-size\":1000,\"backup-lsn-start\":\"0/2000028\",\"backup-lsn-stop\":\"0/2000100\","
                        "\"backup-timestamp-start\":%d,\"backup-type\":\"full\",\"db-id\":1}\n"
                        "\n[db:history]\n"
                        "1={\"db-system-id\":" MUSE_SYSTEM_ID ",\"db-version\":\"17\"}\n",
                        MUSE_BACKUP_ID, archive_stop, MUSE_FULL_START);
   }
   if (write_file(path, content))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/archive.info", muse_dir);
   if (write_file(path, "[db]\n1={\"db-system-id\":" MUSE_SYSTEM_ID ",\"db-version\":\"17\"}\n"))
   {
      return 1;
   }

   if (write_wal_segment_with_type(wal_dir, "000000010000000000000002", "wal2", comp_type, pbr_suffix) ||
       write_wal_segment_with_type(wal_dir, "000000010000000000000002.partial", "partial", comp_type, pbr_suffix))
   {
      return 1;
   }
   if (with_incr || with_wal_gap)
   {
      if (write_wal_segment_with_type(wal_dir, "000000010000000000000004", "wal4", comp_type, pbr_suffix))
      {
         return 1;
      }
   }
   if (with_history)
   {
      pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/17-1/00000002.history", muse_dir);
      if (write_file(path, "1\t0/2000028\tno recovery target specified\n"))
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
                     "compression = %s\n"
                     "encryption = none\n"
                     "\n"
                     "[muse]\n"
                     "source_tool = pgbackrest\n"
                     "source_data_dir = %s/source/repo\n"
                     "source_wal_dir = %s/source/wal/17-1\n",
                     muse_dir, muse_dir, pgmoneta_comp, muse_dir, muse_dir);

   return write_file(conf, content);
}

static int
prepare_end_to_end_muse(char* conf, size_t size, bool with_incr, bool with_wal_gap, bool zstd)
{
   return prepare_end_to_end_muse_ex(conf, size, with_incr, with_wal_gap,
                                     zstd ? COMPRESSION_CLIENT_ZSTD : COMPRESSION_NONE,
                                     zstd ? "zst" : "none",
                                     zstd ? ".zst" : "",
                                     zstd ? "zstd" : "none",
                                     false);
}

MCTF_TEST(test_muse_migrates_full_and_incremental_chain)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char incr[MISC_LENGTH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_end_to_end_muse(conf, sizeof(conf), true, false, false), cleanup, "could not prepare end-to-end fixture");
   label_of(MUSE_FULL_START, full, sizeof(full));
   label_of(MUSE_INCR_START, incr, sizeof(incr));

   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_INCR_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "end-to-end full + incremental migration failed");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/PG_VERSION", muse_dir, full);
   MCTF_ASSERT(same_content(path, "17\n"), cleanup, "migrated full PG_VERSION content mismatch");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/base/1/1259", muse_dir, full);
   MCTF_ASSERT(same_content(path, "rel"), cleanup, "migrated full relation file missing or corrupt");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/pg_stat_tmp", muse_dir, full);
   MCTF_ASSERT(pgmoneta_exists(path), cleanup, "empty directory was not recreated during migration");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s.incomplete", muse_dir, full);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "full backup still has .incomplete marker");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/PG_VERSION", muse_dir, incr);
   MCTF_ASSERT(same_content(path, "17\n"), cleanup, "migrated incremental PG_VERSION content mismatch");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/base/1/1259", muse_dir, incr);
   MCTF_ASSERT(same_content(path, "rel"), cleanup, "incremental reference file missing");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s.incomplete", muse_dir, incr);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "incremental backup still has .incomplete marker");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal/000000010000000000000002", muse_dir);
   MCTF_ASSERT(same_content(path, "wal2"), cleanup, "completed WAL segment was missing or overwritten by .partial");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal/000000010000000000000004", muse_dir);
   MCTF_ASSERT(same_content(path, "wal4"), cleanup, "incremental WAL segment was not migrated");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

static bool
file_contains(char* path, char* needle)
{
   char buffer[16384];
   size_t n = 0;
   bool found = false;
   FILE* f = fopen(path, "r");

   if (f == NULL || needle == NULL)
   {
      if (f != NULL)
      {
         fclose(f);
      }
      return false;
   }

   while ((n = fread(buffer, 1, sizeof(buffer) - 1, f)) > 0)
   {
      buffer[n] = '\0';
      if (strstr(buffer, needle) != NULL)
      {
         found = true;
         break;
      }
   }

   fclose(f);
   return found;
}

static int
verify_compressed_file(char* src, char* tmp_out, int comp_type, char* expected)
{
   if (!pgmoneta_exists(src))
   {
      return 1;
   }

   pgmoneta_delete_file(tmp_out, NULL);
   if (pgmoneta_decompress_file(src, tmp_out, comp_type, NULL))
   {
      return 1;
   }

   return same_content(tmp_out, expected) ? 0 : 1;
}

MCTF_TEST_NEGATIVE(test_muse_fails_on_wal_gap)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_end_to_end_muse(conf, sizeof(conf), false, true, false), cleanup, "could not prepare WAL gap fixture");
   label_of(MUSE_FULL_START, full, sizeof(full));

   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_BACKUP_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "migration succeeded despite missing WAL segment 000000010000000000000003");

   pgmoneta_snprintf(path, sizeof(path), "%s/pgmoneta_muse.log", muse_dir);
   MCTF_ASSERT(file_contains(path, "WAL segment 000000010000000000000003 is missing from the pgBackRest archive"),
               cleanup, "log did not report missing WAL segment 000000010000000000000003");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/backup.info", muse_dir, full);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "failed WAL-gap migration published backup.info");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_migrates_zstd_compressed_repo)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char src[MAX_PATH];
   char dst[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_end_to_end_muse(conf, sizeof(conf), false, false, true), cleanup, "could not prepare zstd fixture");
   label_of(MUSE_FULL_START, full, sizeof(full));

   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_BACKUP_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "zstd repository migration failed");

   pgmoneta_snprintf(dst, sizeof(dst), "%s/decompressed.out", muse_dir);
   pgmoneta_snprintf(src, sizeof(src), "%s/target/primary/backup/%s/data/PG_VERSION.zstd", muse_dir, full);
   MCTF_ASSERT_INT_EQ(verify_compressed_file(src, dst, COMPRESSION_CLIENT_ZSTD, "17\n"), 0,
                      cleanup, "migrated zstd PG_VERSION.zstd missing or content mismatch");
   pgmoneta_snprintf(src, sizeof(src), "%s/target/primary/backup/%s/data/base/1/1259.zstd", muse_dir, full);
   MCTF_ASSERT_INT_EQ(verify_compressed_file(src, dst, COMPRESSION_CLIENT_ZSTD, "rel"), 0,
                      cleanup, "migrated zstd base/1/1259.zstd missing or content mismatch");
   pgmoneta_snprintf(src, sizeof(src), "%s/target/primary/wal/000000010000000000000002.zstd", muse_dir);
   MCTF_ASSERT_INT_EQ(verify_compressed_file(src, dst, COMPRESSION_CLIENT_ZSTD, "wal2"), 0,
                      cleanup, "migrated zstd WAL segment missing or content mismatch");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_migrates_gzip_bzip2_repos)
{
   struct
   {
      int type;
      char* pbr_comp;
      char* pbr_suffix;
      char* pgmoneta_comp;
      char* out_suffix;
   } cases[] = {
      {COMPRESSION_CLIENT_GZIP, "gz", ".gz", "gzip", ".gz"},
      {COMPRESSION_CLIENT_BZIP2, "bz2", ".bz2", "bzip2", ".bz2"},
   };
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char src[MAX_PATH];
   char dst[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
   {
      MCTF_ASSERT(!prepare_end_to_end_muse_ex(conf, sizeof(conf), false, false,
                                              cases[i].type, cases[i].pbr_comp,
                                              cases[i].pbr_suffix, cases[i].pgmoneta_comp, false),
                  cleanup, "could not prepare compressed fixture for %s", cases[i].pgmoneta_comp);
      label_of(MUSE_FULL_START, full, sizeof(full));

      MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_BACKUP_ID, &exit_code, &output),
                  cleanup, "could not run pgmoneta-muse for %s", cases[i].pgmoneta_comp);
      MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "migration failed for compression %s", cases[i].pgmoneta_comp);

      pgmoneta_snprintf(dst, sizeof(dst), "%s/decompressed.out", muse_dir);
      pgmoneta_snprintf(src, sizeof(src), "%s/target/primary/backup/%s/data/PG_VERSION%s",
                        muse_dir, full, cases[i].out_suffix);
      MCTF_ASSERT_INT_EQ(verify_compressed_file(src, dst, cases[i].type, "17\n"), 0,
                         cleanup, "migrated PG_VERSION%s missing or content mismatch", cases[i].out_suffix);
      pgmoneta_snprintf(src, sizeof(src), "%s/target/primary/backup/%s/data/base/1/1259%s",
                        muse_dir, full, cases[i].out_suffix);
      MCTF_ASSERT_INT_EQ(verify_compressed_file(src, dst, cases[i].type, "rel"), 0,
                         cleanup, "migrated base/1/1259%s missing or content mismatch", cases[i].out_suffix);
      pgmoneta_snprintf(src, sizeof(src), "%s/target/primary/wal/000000010000000000000002%s",
                        muse_dir, cases[i].out_suffix);
      MCTF_ASSERT_INT_EQ(verify_compressed_file(src, dst, cases[i].type, "wal2"), 0,
                         cleanup, "migrated WAL segment%s missing or content mismatch", cases[i].out_suffix);

      free(output);
      output = NULL;
   }

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_migrates_timeline_history)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_end_to_end_muse_ex(conf, sizeof(conf), false, false,
                                           COMPRESSION_NONE, "none", "", "none", true),
               cleanup, "could not prepare timeline history fixture");

   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_BACKUP_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "migration with timeline history failed");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal/00000002.history", muse_dir);
   MCTF_ASSERT(same_content(path, "1\t0/2000028\tno recovery target specified\n"),
               cleanup, "timeline history file missing or altered");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_metadata_and_idempotent_rerun)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char info_path[MAX_PATH];
   char manifest_path[MAX_PATH];
   char buf[4 * MAX_PATH];
   FILE* f = NULL;
   size_t n = 0;
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_end_to_end_muse(conf, sizeof(conf), false, false, false), cleanup, "could not prepare fixture");
   label_of(MUSE_FULL_START, full, sizeof(full));

   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_BACKUP_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "initial migration failed");

   pgmoneta_snprintf(info_path, sizeof(info_path), "%s/target/primary/backup/%s/backup.info", muse_dir, full);
   f = fopen(info_path, "r");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "migrated backup.info missing");
   n = fread(buf, 1, sizeof(buf) - 1, f);
   buf[n] = '\0';
   fclose(f);
   f = NULL;

   MCTF_ASSERT(strstr(buf, "STATUS=1") != NULL, cleanup, "backup.info missing STATUS=1");
   MCTF_ASSERT(strstr(buf, "COMPRESSION=0") != NULL, cleanup, "backup.info missing COMPRESSION=0");
   MCTF_ASSERT(strstr(buf, "ENCRYPTION=0") != NULL, cleanup, "backup.info missing ENCRYPTION=0");
   MCTF_ASSERT(strstr(buf, MUSE_SOURCE(MUSE_BACKUP_ID)) != NULL, cleanup, "backup.info missing source metadata comment");

   pgmoneta_snprintf(manifest_path, sizeof(manifest_path), "%s/target/primary/backup/%s/backup.manifest", muse_dir, full);
   MCTF_ASSERT(pgmoneta_exists(manifest_path), cleanup, "migrated backup.manifest missing");

   free(output);
   output = NULL;
   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_BACKUP_ID, &exit_code, &output), cleanup, "could not re-run pgmoneta-muse");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "idempotent rerun failed");
   MCTF_ASSERT(output != NULL && strstr(output, "already migrated") != NULL, cleanup, "rerun did not report already migrated");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_muse_cli_validation)
{
   char muse[MAX_PATH];
   char conf[MAX_PATH];
   char cmd[3 * MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!pgmoneta_test_resolve_binary_path("pgmoneta-muse", muse), cleanup, "could not resolve pgmoneta-muse");
   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), true), cleanup, "could not prepare fixture");

   pgmoneta_snprintf(cmd, sizeof(cmd), "%s --help", muse);
   MCTF_ASSERT(!pgmoneta_test_exec_command(cmd, &output, &exit_code), cleanup, "could not run --help");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "--help should exit 0");
   free(output);
   output = NULL;

   pgmoneta_snprintf(cmd, sizeof(cmd), "%s --version", muse);
   MCTF_ASSERT(!pgmoneta_test_exec_command(cmd, &output, &exit_code), cleanup, "could not run --version");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "--version should exit 0");
   free(output);
   output = NULL;

   pgmoneta_snprintf(cmd, sizeof(cmd), "%s -c %s -b " MUSE_BACKUP_ID, muse, conf);
   MCTF_ASSERT(!pgmoneta_test_exec_command(cmd, &output, &exit_code), cleanup, "could not run without -s");
   MCTF_ASSERT(exit_code != 0, cleanup, "missing -s should fail");
   free(output);
   output = NULL;

   pgmoneta_snprintf(cmd, sizeof(cmd), "%s -c %s -s primary", muse, conf);
   MCTF_ASSERT(!pgmoneta_test_exec_command(cmd, &output, &exit_code), cleanup, "could not run without -b");
   MCTF_ASSERT(exit_code != 0, cleanup, "missing -b should fail");
   free(output);
   output = NULL;

   pgmoneta_snprintf(cmd, sizeof(cmd), "%s -c %s/does_not_exist.conf -s primary -b " MUSE_BACKUP_ID, muse, muse_dir);
   MCTF_ASSERT(!pgmoneta_test_exec_command(cmd, &output, &exit_code), cleanup, "could not run with missing conf");
   MCTF_ASSERT(exit_code != 0, cleanup, "missing config file should fail");
   free(output);
   output = NULL;

   MCTF_ASSERT(!run_muse_with(conf, "-b 20990101-000000F", &exit_code, &output), cleanup, "could not run with unknown backup");
   MCTF_ASSERT(exit_code != 0, cleanup, "unknown backup id should fail");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_muse_fails_on_unknown_manifest_compression)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char path[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_end_to_end_muse_ex(conf, sizeof(conf), false, false,
                                           COMPRESSION_NONE, "xz", "", "none", false),
               cleanup, "could not prepare invalid compression fixture");
   label_of(MUSE_FULL_START, full, sizeof(full));

   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_BACKUP_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "unknown option-compress-type should fail");

   pgmoneta_snprintf(path, sizeof(path), "%s/pgmoneta_muse.log", muse_dir);
   MCTF_ASSERT(file_contains(path, "Unrecognized compression method \"xz\""),
               cleanup, "log did not report unrecognized compression method \"xz\"");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/backup.info", muse_dir, full);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "failed migration published backup.info");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

static int
encrypt_salted_file(char* password, char* path)
{
   unsigned char salt[AES_CBC_SALT_SIZE] = {1, 2, 3, 4, 5, 6, 7, 8};
   unsigned char key[32];
   unsigned char iv[16];
   unsigned char inbuf[4096];
   unsigned char outbuf[4096 + 32];
   char tmp_path[MAX_PATH];
   FILE* in = NULL;
   FILE* out = NULL;
   EVP_CIPHER_CTX* ctx = NULL;
   size_t n = 0;
   int outlen = 0;
   int ret = 1;

   pgmoneta_snprintf(tmp_path, sizeof(tmp_path), "%s.enc", path);

   if (pgmoneta_cbc_derive_key_iv("sha1", salt, (unsigned char*)password, strlen(password), key, iv))
   {
      goto done;
   }

   in = fopen(path, "rb");
   out = fopen(tmp_path, "wb");
   ctx = EVP_CIPHER_CTX_new();
   if (in == NULL || out == NULL || ctx == NULL)
   {
      goto done;
   }

   if (fwrite(AES_CBC_SALTED_MAGIC, 1, AES_CBC_SALTED_MAGIC_SIZE, out) != AES_CBC_SALTED_MAGIC_SIZE ||
       fwrite(salt, 1, AES_CBC_SALT_SIZE, out) != AES_CBC_SALT_SIZE)
   {
      goto done;
   }

   if (EVP_EncryptInit_ex(ctx, EVP_aes_256_cbc(), NULL, key, iv) != 1)
   {
      goto done;
   }

   while ((n = fread(inbuf, 1, sizeof(inbuf), in)) > 0)
   {
      if (EVP_EncryptUpdate(ctx, outbuf, &outlen, inbuf, (int)n) != 1 ||
          fwrite(outbuf, 1, (size_t)outlen, out) != (size_t)outlen)
      {
         goto done;
      }
   }

   if (EVP_EncryptFinal_ex(ctx, outbuf, &outlen) != 1 ||
       fwrite(outbuf, 1, (size_t)outlen, out) != (size_t)outlen)
   {
      goto done;
   }

   fclose(in);
   in = NULL;
   fclose(out);
   out = NULL;

   if (pgmoneta_move_file(tmp_path, path))
   {
      goto done;
   }

   ret = 0;

done:
   if (in != NULL)
   {
      fclose(in);
   }
   if (out != NULL)
   {
      fclose(out);
   }
   if (ctx != NULL)
   {
      EVP_CIPHER_CTX_free(ctx);
   }
   if (ret != 0 && pgmoneta_exists(tmp_path))
   {
      pgmoneta_delete_file(tmp_path, NULL);
   }
   return ret;
}

MCTF_TEST(test_muse_migrates_encrypted_repo)
{
   char conf[MAX_PATH];
   char full[MISC_LENGTH];
   char path[MAX_PATH];
   char content[4 * MAX_PATH];
   char wal_dir[MAX_PATH];
   char* output = NULL;
   int exit_code = 0;
   char* repo_pass = "repopass123";
   char* backup_pass = "backuppass123";

   pgmoneta_test_setup();

   pgmoneta_snprintf(muse_dir, sizeof(muse_dir), "%s/muse", TEST_BASE_DIR);
   pgmoneta_delete_directory(muse_dir);

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/pg_data/base/1", muse_dir, MUSE_BACKUP_ID);
   pgmoneta_snprintf(wal_dir, sizeof(wal_dir), "%s/source/wal/17-1/0000000100000000", muse_dir);
   MCTF_ASSERT(!pgmoneta_mkdir(path) && !pgmoneta_mkdir(wal_dir), cleanup, "could not create encrypted source dirs");
   pgmoneta_snprintf(path, sizeof(path), "%s/target", muse_dir);
   MCTF_ASSERT(!pgmoneta_mkdir(path), cleanup, "could not create target dir");

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/pg_data/PG_VERSION", muse_dir, MUSE_BACKUP_ID);
   MCTF_ASSERT(!write_file(path, "17\n") && !encrypt_salted_file(backup_pass, path),
               cleanup, "could not write encrypted PG_VERSION");

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/pg_data/base/1/1259", muse_dir, MUSE_BACKUP_ID);
   MCTF_ASSERT(!write_file(path, "rel") && !encrypt_salted_file(backup_pass, path),
               cleanup, "could not write encrypted relation file");

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s/backup.manifest", muse_dir, MUSE_BACKUP_ID);
   pgmoneta_snprintf(content, sizeof(content),
                     "[backup]\n"
                     "option-compress-type=\"none\"\n"
                     "\n[cipher]\n"
                     "cipher-pass=\"%s\"\n"
                     "\n[backup:db]\n"
                     "db-system-id=" MUSE_SYSTEM_ID "\n"
                     "db-version=\"17\"\n"
                     "\n[target:file]\n"
                     "pg_data/PG_VERSION={\"checksum\":\"0000000000000000000000000000000000000000\",\"size\":3,\"timestamp\":%d}\n"
                     "pg_data/base/1/1259={\"checksum\":\"0000000000000000000000000000000000000000\",\"size\":3,\"timestamp\":%d}\n"
                     "\n[target:path]\n"
                     "pg_data={}\n"
                     "pg_data/base={}\n"
                     "pg_data/base/1={}\n",
                     backup_pass, MUSE_FULL_START, MUSE_FULL_START);
   MCTF_ASSERT(!write_file(path, content) && !encrypt_salted_file(repo_pass, path),
               cleanup, "could not write encrypted backup.manifest");

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/backup.info", muse_dir);
   pgmoneta_snprintf(content, sizeof(content),
                     "[backup:current]\n"
                     "%s={\"backup-archive-start\":\"000000010000000000000002\",\"backup-archive-stop\":\"000000010000000000000002\","
                     "\"backup-info-size\":1000,\"backup-lsn-start\":\"0/2000028\",\"backup-lsn-stop\":\"0/2000100\","
                     "\"backup-timestamp-start\":%d,\"backup-type\":\"full\",\"db-id\":1}\n"
                     "\n[cipher]\n"
                     "cipher-pass=\"%s\"\n"
                     "\n[db:history]\n"
                     "1={\"db-system-id\":" MUSE_SYSTEM_ID ",\"db-version\":\"17\"}\n",
                     MUSE_BACKUP_ID, MUSE_FULL_START, repo_pass);
   MCTF_ASSERT(!write_file(path, content) && !encrypt_salted_file(repo_pass, path),
               cleanup, "could not write encrypted backup.info");

   pgmoneta_snprintf(path, sizeof(path), "%s/source/wal/archive.info", muse_dir);
   pgmoneta_snprintf(content, sizeof(content),
                     "[cipher]\n"
                     "cipher-pass=\"%s\"\n"
                     "\n[db]\n"
                     "1={\"db-system-id\":" MUSE_SYSTEM_ID ",\"db-version\":\"17\"}\n",
                     backup_pass);
   MCTF_ASSERT(!write_file(path, content) && !encrypt_salted_file(repo_pass, path),
               cleanup, "could not write encrypted archive.info");

   pgmoneta_snprintf(path, sizeof(path), "%s/000000010000000000000002-0000000000000000000000000000000000000000", wal_dir);
   MCTF_ASSERT(!write_file(path, "wal2") && !encrypt_salted_file(backup_pass, path),
               cleanup, "could not write encrypted WAL segment");

   pgmoneta_snprintf(conf, sizeof(conf), "%s/pgmoneta.conf", muse_dir);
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
                     "source_tool = pgbackrest\n"
                     "source_password = %s\n"
                     "source_data_dir = %s/source/repo\n"
                     "source_wal_dir = %s/source/wal/17-1\n",
                     muse_dir, muse_dir, repo_pass, muse_dir, muse_dir);
   MCTF_ASSERT(!write_file(conf, content), cleanup, "could not write encrypted muse config");

   label_of(MUSE_FULL_START, full, sizeof(full));
   MCTF_ASSERT(!run_muse_with(conf, "-b " MUSE_BACKUP_ID, &exit_code, &output), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "encrypted repository migration failed");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/PG_VERSION", muse_dir, full);
   MCTF_ASSERT(same_content(path, "17\n"), cleanup, "decrypted PG_VERSION content mismatch");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/base/1/1259", muse_dir, full);
   MCTF_ASSERT(same_content(path, "rel"), cleanup, "decrypted relation file mismatch");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal/000000010000000000000002", muse_dir);
   MCTF_ASSERT(same_content(path, "wal2"), cleanup, "decrypted WAL segment mismatch");

cleanup:
   free(output);
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}
