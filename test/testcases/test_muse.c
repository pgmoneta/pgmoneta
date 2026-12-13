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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MUSE_BACKUP_ID "20260101-000000F"

#define MUSE_FULL_1    "20260101-000000F"
#define MUSE_FULL_2    "20260102-000000F"
#define MUSE_CHILD_1   "20260101-000000F_20260101-010000I"
#define MUSE_CHILD_2   "20260102-000000F_20260102-010000I"
#define MUSE_DIFF_1    "20260101-000000F_20260101-010000D"
#define MUSE_DIFF_2    "20260101-000000F_20260101-020000D"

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
 * A pgBackRest repository with the directory of the backup but without its
 * backup.info, so pgmoneta-muse gets past its argument checks and then fails
 */
static int
prepare_muse(char* conf, size_t size, char* password)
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
                     "%s%s%s"
                     "source_tool = pgbackrest\n"
                     "source_data_dir = %s/source/repo\n"
                     "source_wal_dir = %s/source/wal\n",
                     muse_dir, muse_dir,
                     password != NULL ? "source_password = " : "",
                     password != NULL ? password : "",
                     password != NULL ? "\n" : "",
                     muse_dir, muse_dir);

   return write_file(conf, content);
}

static int
add_backup(char* info, size_t size, char* id, char* type, char* prior, int start)
{
   char path[MAX_PATH];
   char line[2 * MAX_PATH];

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/%s", muse_dir, id);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(line, sizeof(line),
                     "%s={\"backup-archive-start\":\"000000010000000000000002\","
                     "\"backup-archive-stop\":\"000000010000000000000002\","
                     "\"backup-info-size\":1000,"
                     "\"backup-lsn-start\":\"0/2000028\",\"backup-lsn-stop\":\"0/2000100\","
                     "%s%s%s%s%s"
                     "\"backup-timestamp-start\":%d,\"backup-type\":\"%s\"}\n",
                     id,
                     prior != NULL ? "\"backup-prior\":\"" : "",
                     prior != NULL ? prior : "",
                     prior != NULL ? "\",\"backup-reference\":[\"" : "",
                     prior != NULL ? prior : "",
                     prior != NULL ? "\"]," : "",
                     1767225600 + start, type);

   if (strlen(info) + strlen(line) >= size)
   {
      return 1;
   }
   strcat(info, line);

   return 0;
}

static int
write_backup_info(char* info)
{
   char path[MAX_PATH];

   pgmoneta_snprintf(path, sizeof(path), "%s/source/repo/backup.info", muse_dir);
   return write_file(path, info);
}

static bool
log_contains(char* text)
{
   char path[MAX_PATH];
   char line[4 * MAX_PATH];
   bool found = false;
   FILE* f = NULL;

   pgmoneta_snprintf(path, sizeof(path), "%s/pgmoneta_muse.log", muse_dir);
   if ((f = fopen(path, "r")) == NULL)
   {
      return false;
   }

   while (!found && fgets(line, sizeof(line), f) != NULL)
   {
      found = strstr(line, text) != NULL;
   }
   fclose(f);

   return found;
}

static int
run_muse_with(char* conf, char* backup_ids, bool dry_run, int* exit_code)
{
   char muse[MAX_PATH];
   char command[3 * MAX_PATH];
   char* output = NULL;
   int ret = 1;

   if (pgmoneta_test_resolve_binary_path("pgmoneta-muse", muse))
   {
      return 1;
   }

   pgmoneta_snprintf(command, sizeof(command), "%s -c %s -s primary -b %s%s", muse, conf, backup_ids, dry_run ? " -d" : "");
   ret = pgmoneta_test_exec_command(command, &output, exit_code);
   free(output);

   return ret;
}

static int
run_muse(char* conf, int* exit_code)
{
   return run_muse_with(conf, MUSE_BACKUP_ID, false, exit_code);
}

MCTF_TEST(test_muse_failed_migration_keeps_existing_data)
{
   char conf[MAX_PATH];
   char backup[MAX_PATH];
   char wal[MAX_PATH];
   char path[MAX_PATH];
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), "wrong"), cleanup, "could not prepare the migration");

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

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), "wrong"), cleanup, "could not prepare the migration");

   MCTF_ASSERT(!run_muse(conf, &exit_code), cleanup, "could not run pgmoneta-muse");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "a migration that failed its checks wrote into the target");
   MCTF_ASSERT(exit_code != 0, cleanup, "a failed migration exited with 0");

cleanup:
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_intersecting_chains_refused)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   char info[8192] = "[backup:current]\n";
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), NULL), cleanup, "could not prepare the migration");
   MCTF_ASSERT(!add_backup(info, sizeof(info), MUSE_FULL_1, "full", NULL, 0), cleanup, "could not add the full backup");
   MCTF_ASSERT(!add_backup(info, sizeof(info), MUSE_DIFF_1, "diff", MUSE_FULL_1, 3600), cleanup, "could not add the first diff backup");
   MCTF_ASSERT(!add_backup(info, sizeof(info), MUSE_DIFF_2, "diff", MUSE_FULL_1, 7200), cleanup, "could not add the second diff backup");
   MCTF_ASSERT(!write_backup_info(info), cleanup, "could not write backup.info");

   MCTF_ASSERT(!run_muse_with(conf, MUSE_DIFF_1 "," MUSE_DIFF_2, false, &exit_code), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code != 0, cleanup, "intersecting chains were migrated");
   MCTF_ASSERT(log_contains("share " MUSE_FULL_1), cleanup, "the intersection was not reported");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "intersecting chains wrote into the target");

cleanup:
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_disjoint_chains_check)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   char info[8192] = "[backup:current]\n";
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_muse(conf, sizeof(conf), NULL), cleanup, "could not prepare the migration");
   MCTF_ASSERT(!add_backup(info, sizeof(info), MUSE_FULL_1, "full", NULL, 0), cleanup, "could not add the first full backup");
   MCTF_ASSERT(!add_backup(info, sizeof(info), MUSE_CHILD_1, "incr", MUSE_FULL_1, 3600), cleanup, "could not add the first incremental backup");
   MCTF_ASSERT(!add_backup(info, sizeof(info), MUSE_FULL_2, "full", NULL, 86400), cleanup, "could not add the second full backup");
   MCTF_ASSERT(!add_backup(info, sizeof(info), MUSE_CHILD_2, "incr", MUSE_FULL_2, 90000), cleanup, "could not add the second incremental backup");
   MCTF_ASSERT(!write_backup_info(info), cleanup, "could not write backup.info");

   MCTF_ASSERT(!run_muse_with(conf, MUSE_CHILD_1 "," MUSE_CHILD_2, true, &exit_code), cleanup, "could not run pgmoneta-muse");

   MCTF_ASSERT(exit_code == 0, cleanup, "disjoint chains were refused");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", muse_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "a dry run wrote into the target");

cleanup:
   pgmoneta_delete_directory(muse_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}
