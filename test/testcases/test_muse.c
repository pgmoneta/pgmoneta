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
#include <management.h>
#include <mctf.h>
#include <mctf_container.h>
#include <tscommon.h>
#include <utils.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/wait.h>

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

#define MUSE_PG_PORT       55620
#define MUSE_RESTORED_PORT 55621
#define MUSE_CIPHER_PASS   "pgmonetatestcipherpass"
#define MUSE_FINGERPRINT                                                          \
   "select (select count(*) || ':' || md5(string_agg(id || v, ',' order by id)) " \
   "from t1) || ' ' || (select count(*) || ':' || coalesce(sum(g), 0) from t2)"

struct muse_repo
{
   char* name;  /**< The repository type */
   char* extra; /**< The pgBackRest options of the repository type */
};

static char restore_dir[MAX_PATH];

/**
 * Run a command and keep the first line of its output
 * @param out The buffer for the line
 * @param size The size of out
 * @param command The command
 * @return The exit code of the command
 */
static int
muse_sh_line(char* out, size_t size, const char* command)
{
   char* output = NULL;
   int ret;

   ret = mctf_sh(&output, "%s", command);
   if (output != NULL)
   {
      output[strcspn(output, "\n")] = '\0';
      pgmoneta_snprintf(out, size, "%s", output);
   }
   else
   {
      out[0] = '\0';
   }
   free(output);

   return ret;
}

/**
 * Create and start the PostgreSQL cluster that pgBackRest backs up
 * @param bin_dir The buffer for the PostgreSQL binary directory
 * @param size The size of bin_dir
 * @return 0 upon success, otherwise 1
 */
static int
muse_start_cluster(char* bin_dir, size_t size)
{
   char path[MAX_PATH];
   char version[16];
   FILE* f = NULL;

   if (muse_sh_line(bin_dir, size, "dirname \"$(command -v initdb)\"") != 0 || bin_dir[0] == '\0')
   {
      return 1;
   }

   if (mctf_sh(NULL, "%s/initdb -D %s/pgdata -U postgres -A trust -k", bin_dir, restore_dir) != 0)
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/pgdata/PG_VERSION", restore_dir);
   if ((f = fopen(path, "r")) == NULL || fgets(version, sizeof(version), f) == NULL)
   {
      if (f != NULL)
      {
         fclose(f);
      }
      return 1;
   }
   fclose(f);

   pgmoneta_snprintf(path, sizeof(path), "%s/pgdata/postgresql.conf", restore_dir);
   if ((f = fopen(path, "a")) == NULL)
   {
      return 1;
   }
   fprintf(f,
           "port = %d\n"
           "listen_addresses = 'localhost'\n"
           "unix_socket_directories = '%s'\n"
           "wal_level = replica\n"
           "track_commit_timestamp = on\n"
           "archive_mode = on\n"
           "archive_command = 'pgbackrest --config=%s/pgbackrest.conf --stanza=demo archive-push %%p'\n",
           MUSE_PG_PORT, restore_dir, restore_dir);
   /* summarize_wal exists from PostgreSQL 17, pgmoneta needs it there */
   if (atoi(version) >= 17)
   {
      fprintf(f, "summarize_wal = on\n");
   }
   fclose(f);

   return mctf_sh(NULL, "%s/pg_ctl -D %s/pgdata -l %s/pg.log -w start", bin_dir, restore_dir, restore_dir);
}

/**
 * Back up the cluster with pgBackRest (full, then incremental), migrate the
 * incremental backup with pgmoneta-muse, then restore both migrated backups
 * with pgmoneta, start each one and compare its data with the cluster at
 * the time of its backup
 * @param bin_dir The PostgreSQL binary directory
 * @param repo The pgBackRest repository type
 * @param err The buffer for the error message
 * @param err_size The size of err
 * @return 0 upon success, otherwise 1
 */
static int
muse_restore_repo(char* bin_dir, struct muse_repo* repo, char* err, size_t err_size)
{
   char path[MAX_PATH];
   char muse[MAX_PATH];
   char pgmoneta[MAX_PATH];
   char cli[MAX_PATH];
   char expected[2][256];
   char got[256];
   char cmd[1024];
   char end[64];
   char wal_dir[MAX_PATH];
   char labels[128];
   char label[2][32];
   char* psql = NULL;
   char* output = NULL;
   char active[32];
   pid_t pid = -1;
   FILE* f = NULL;
   int rc = 0;
   int ret = 1;

   if (pgmoneta_test_resolve_binary_path("pgmoneta-muse", muse) ||
       pgmoneta_test_resolve_binary_path("pgmoneta", pgmoneta) ||
       pgmoneta_test_resolve_binary_path("pgmoneta-cli", cli))
   {
      pgmoneta_snprintf(err, err_size, "pgmoneta binaries not found");
      return 1;
   }

   psql = pgmoneta_append(NULL, bin_dir);
   psql = pgmoneta_append(psql, "/psql -h ");
   psql = pgmoneta_append(psql, restore_dir);
   psql = pgmoneta_append(psql, " -U postgres -Atq");

   mctf_sh(NULL, "rm -rf %s/repo %s/pm_base %s/rest", restore_dir, restore_dir, restore_dir);

   pgmoneta_snprintf(path, sizeof(path), "%s/pgbackrest.conf", restore_dir);
   if ((f = fopen(path, "w")) == NULL)
   {
      goto error;
   }
   fprintf(f,
           "[global]\n"
           "log-path=%s\n"
           "lock-path=%s\n"
           "start-fast=y\n"
           "log-level-console=error\n"
           "log-level-file=off\n"
           "repo1-path=%s/repo\n"
           "repo1-retention-full=5\n"
           "%s\n"
           "\n"
           "[demo]\n"
           "pg1-path=%s/pgdata\n"
           "pg1-port=%d\n"
           "pg1-socket-path=%s\n"
           "pg1-user=postgres\n",
           restore_dir, restore_dir, restore_dir, repo->extra, restore_dir, MUSE_PG_PORT, restore_dir);
   fclose(f);

   if (mctf_sh(&output, "pgbackrest --config=%s --stanza=demo stanza-create", path) != 0)
   {
      pgmoneta_snprintf(err, err_size, "stanza-create failed: %s", output != NULL ? output : "");
      goto error;
   }
   free(output);
   output = NULL;

   if (mctf_sh(NULL, "%s -p %d -c 'drop table if exists t1, t2' -c 'create table t1(id int primary key, v text)' "
                     "-c 'insert into t1 select g, md5(g::text) from generate_series(1, 20000) g' -c 'create table t2(g int)'",
               psql, MUSE_PG_PORT) != 0 ||
       mctf_sh(NULL, "pgbackrest --config=%s --stanza=demo --type=full backup", path) != 0)
   {
      pgmoneta_snprintf(err, err_size, "full backup failed");
      goto error;
   }
   pgmoneta_snprintf(cmd, sizeof(cmd), "%s -p %d -c \"%s\"", psql, MUSE_PG_PORT, MUSE_FINGERPRINT);
   muse_sh_line(expected[0], sizeof(expected[0]), cmd);

   if (mctf_sh(NULL, "%s -p %d -c \"update t1 set v = v || 'u' where id %% 7 = 0\" "
                     "-c 'insert into t2 select g from generate_series(1, 1000) g'",
               psql, MUSE_PG_PORT) != 0 ||
       mctf_sh(NULL, "pgbackrest --config=%s --stanza=demo --type=incr backup", path) != 0)
   {
      pgmoneta_snprintf(err, err_size, "incremental backup failed");
      goto error;
   }
   muse_sh_line(expected[1], sizeof(expected[1]), cmd);

   /* Empty or equal fingerprints would let a broken restore compare equal */
   if (expected[0][0] == '\0' || expected[1][0] == '\0' || strcmp(expected[0], expected[1]) == 0)
   {
      pgmoneta_snprintf(err, err_size, "bad source fingerprints [%s] [%s]", expected[0], expected[1]);
      goto error;
   }

   pgmoneta_snprintf(cmd, sizeof(cmd), "ls %s/repo/backup/demo | grep 'I$' | sort | tail -1", restore_dir);
   muse_sh_line(end, sizeof(end), cmd);
   pgmoneta_snprintf(cmd, sizeof(cmd), "ls -d %s/repo/archive/demo/*-1", restore_dir);
   muse_sh_line(wal_dir, sizeof(wal_dir), cmd);

   pgmoneta_snprintf(path, sizeof(path), "%s/pgmoneta.conf", restore_dir);
   if ((f = fopen(path, "w")) == NULL)
   {
      goto error;
   }
   fprintf(f,
           "[pgmoneta]\n"
           "host = localhost\n"
           "base_dir = %s/pm_base\n"
           "compression = zstd\n"
           "encryption = none\n"
           "log_type = file\n"
           "log_level = info\n"
           "log_path = %s/pgmoneta-%s.log\n"
           "unix_socket_dir = %s/sock/\n"
           "workspace = %s/ws/\n"
           "\n"
           "[muse]\n"
           "source_tool = pgbackrest\n"
           "source_data_dir = %s/repo/backup/demo\n"
           "source_wal_dir = %s\n"
           "%s\n"
           "\n"
           "[primary]\n"
           "host = localhost\n"
           "port = %d\n"
           "user = postgres\n"
           "wal_slot = muse_restore\n"
           "create_slot = yes\n",
           restore_dir, restore_dir, repo->name, restore_dir, restore_dir, restore_dir, wal_dir,
           strstr(repo->extra, "cipher") != NULL ? "source_password = " MUSE_CIPHER_PASS : "",
           MUSE_PG_PORT);
   fclose(f);

   if (mctf_sh(&output, "%s -c %s -s primary -b %s", muse, path, end) != 0)
   {
      pgmoneta_snprintf(err, err_size, "pgmoneta-muse failed for %s: %s", end, output != NULL ? output : "");
      goto error;
   }
   free(output);
   output = NULL;

   pgmoneta_snprintf(cmd, sizeof(cmd), "ls %s/pm_base/primary/backup | grep -E '^[0-9]{14}$' | tr '\\n' ' '", restore_dir);
   muse_sh_line(labels, sizeof(labels), cmd);
   if (sscanf(labels, "%31s %31s", label[0], label[1]) != 2)
   {
      pgmoneta_snprintf(err, err_size, "expected two migrated backups, got [%s]", labels);
      goto error;
   }

   /* Its own session: pgmoneta sends SIGTERM to its process group when it shuts down */
   pgmoneta_snprintf(cmd, sizeof(cmd), "%s/users.conf", restore_dir);
   pid = fork();
   if (pid == 0)
   {
      setsid();
      if (freopen("/dev/null", "r", stdin) == NULL || freopen("/dev/null", "w", stdout) == NULL ||
          freopen("/dev/null", "w", stderr) == NULL)
      {
         _exit(1);
      }
      execl(pgmoneta, pgmoneta, "-c", path, "-u", cmd, (char*)NULL);
      _exit(1);
   }
   if (pid < 0)
   {
      pgmoneta_snprintf(err, err_size, "could not start pgmoneta");
      goto error;
   }
   if (mctf_sh(NULL, "for i in $(seq 1 100); do [ -S %s/sock/.s.pgmoneta ] && exit 0; sleep 0.1; done; exit 1",
               restore_dir) != 0)
   {
      pgmoneta_snprintf(err, err_size, "pgmoneta did not start, see %s/pgmoneta-%s.log", restore_dir, repo->name);
      goto error;
   }

   for (int i = 0; i < 2; i++)
   {
      /* The retention run pgmoneta does when it starts holds the repository for a moment */
      pgmoneta_snprintf(active, sizeof(active), "Error: %d", MANAGEMENT_ERROR_RESTORE_ACTIVE);
      for (int try = 0; try < 100; try++)
      {
         free(output);
         output = NULL;
         rc = mctf_sh(&output, "%s -c %s/cli.conf restore primary %s %s/rest", cli, restore_dir, label[i], restore_dir);
         if (rc == 0 || output == NULL || strstr(output, active) == NULL)
         {
            break;
         }
         SLEEP(100000000L);
      }
      if (rc != 0)
      {
         pgmoneta_snprintf(err, err_size, "restore of %s failed: %s", label[i], output != NULL ? output : "");
         goto error;
      }
      free(output);
      output = NULL;

      if (mctf_sh(NULL, "%s/pg_ctl -D %s/rest/primary-%s -l %s/rest-%s.log -w -t 60 "
                        "-o '-p %d -c archive_mode=off -c unix_socket_directories=%s' start",
                  bin_dir, restore_dir, label[i], restore_dir, label[i], MUSE_RESTORED_PORT, restore_dir) != 0)
      {
         pgmoneta_snprintf(err, err_size, "restored backup %s did not start, see %s/rest-%s.log",
                           label[i], restore_dir, label[i]);
         goto error;
      }
      pgmoneta_snprintf(cmd, sizeof(cmd), "%s -p %d -c \"%s\"", psql, MUSE_RESTORED_PORT, MUSE_FINGERPRINT);
      muse_sh_line(got, sizeof(got), cmd);
      mctf_sh(NULL, "%s/pg_ctl -D %s/rest/primary-%s -m fast -w stop", bin_dir, restore_dir, label[i]);

      if (strcmp(got, expected[i]) != 0)
      {
         pgmoneta_snprintf(err, err_size, "restored backup %s has [%s], expected [%s]", label[i], got, expected[i]);
         goto error;
      }
      mctf_sh(NULL, "rm -rf %s/rest", restore_dir);
   }

   ret = 0;

error:
   if (pid > 0)
   {
      mctf_sh(NULL, "%s -c %s/cli.conf shutdown", cli, restore_dir);
      for (int i = 0; i < 100 && waitpid(pid, NULL, WNOHANG) == 0; i++)
      {
         SLEEP(100000000L);
      }
      if (waitpid(pid, NULL, WNOHANG) == 0)
      {
         kill(pid, SIGKILL);
         waitpid(pid, NULL, 0);
      }
   }
   free(output);
   free(psql);

   return ret;
}

MCTF_TEST(test_muse_pgbackrest_restore)
{
   struct muse_repo repos[] = {
      {"none", "compress-type=none"},
      {"gz", "compress-type=gz"},
      {"bz2", "compress-type=bz2"},
      {"zst", "compress-type=zst"},
      {"encrypted", "compress-type=zst\nrepo1-cipher-type=aes-256-cbc\nrepo1-cipher-pass=" MUSE_CIPHER_PASS},
   };
   char bin_dir[MAX_PATH];
   char admin[MAX_PATH];
   char err[1024];
   char version[128];
   int major = 0;
   char* output = NULL;

   if (mctf_sh(NULL, "command -v pgbackrest && command -v initdb && command -v pg_ctl && command -v psql") != 0)
   {
      MCTF_SKIP("pgbackrest and the PostgreSQL binaries must be in PATH");
   }

   /* pgmoneta-muse migrates backups of PostgreSQL 15 and later */
   if (muse_sh_line(version, sizeof(version), "initdb --version") != 0 ||
       sscanf(version, "%*s %*s %d", &major) != 1 || major < 15)
   {
      MCTF_SKIP("pgmoneta-muse needs PostgreSQL 15 or later: %s", version);
   }

   pgmoneta_test_setup();

   bin_dir[0] = '\0';
   pgmoneta_snprintf(restore_dir, sizeof(restore_dir), "%s/muse-restore", TEST_BASE_DIR);

   /* A cluster left running by an earlier run would keep its port */
   mctf_sh(NULL, "for d in %s/pgdata %s/rest/*; do [ -f $d/postmaster.pid ] && pg_ctl -D $d -m immediate -w stop; done; true",
           restore_dir, restore_dir);
   mctf_sh(NULL, "rm -rf %s && mkdir -p %s/sock %s/ws", restore_dir, restore_dir, restore_dir);

   MCTF_ASSERT(!muse_start_cluster(bin_dir, sizeof(bin_dir)), cleanup,
               "could not start the pgBackRest source cluster, see %s/pg.log", restore_dir);

   MCTF_ASSERT(!pgmoneta_test_resolve_binary_path("pgmoneta-admin", admin), cleanup, "pgmoneta-admin not found");
   MCTF_ASSERT(mctf_sh(&output, "%s -f %s/users.conf -U postgres -P postgres user add", admin, restore_dir) == 0,
               cleanup, "could not add the pgmoneta user: %s", output != NULL ? output : "");
   MCTF_ASSERT(mctf_sh(NULL, "printf 'unix_socket_dir = %s/sock/\\nlog_type = file\\nlog_path = %s/cli.log\\n' > %s/cli.conf",
                       restore_dir, restore_dir, restore_dir) == 0,
               cleanup, "could not write the pgmoneta-cli configuration");

   for (size_t i = 0; i < sizeof(repos) / sizeof(repos[0]); i++)
   {
      err[0] = '\0';
      MCTF_ASSERT(!muse_restore_repo(bin_dir, &repos[i], err, sizeof(err)), cleanup,
                  "%s pgBackRest repository: %s", repos[i].name, err);
   }

cleanup:
   if (bin_dir[0] != '\0')
   {
      mctf_sh(NULL, "%s/pg_ctl -D %s/pgdata -m immediate -w stop", bin_dir, restore_dir);
   }
   mctf_sh(NULL, "rm -rf %s", restore_dir);
   free(output);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}
