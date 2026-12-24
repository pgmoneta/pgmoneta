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
#include <time.h>

#define BARMAN_FULL_ID     "20260101T000000"
#define BARMAN_INCR_ID     "20260101T010000"
#define BARMAN_FULL_EPOCH  1767225600
#define BARMAN_INCR_EPOCH  1767229200
#define BARMAN_WAL_FULL    "000000010000000000000002"
#define BARMAN_WAL_INCR    "000000010000000000000004"
#define BARMAN_WAL_CONTENT "wal segment"

static char barman_dir[MAX_PATH];

static int
write_file(char* path, char* content, size_t size)
{
   FILE* f = NULL;

   if (path == NULL || (f = fopen(path, "wb")) == NULL)
   {
      return 1;
   }

   if (fwrite(content, 1, size, f) != size)
   {
      fclose(f);
      return 1;
   }
   fclose(f);

   return 0;
}

static int
write_text(char* path, char* content)
{
   return write_file(path, content, strlen(content));
}

static bool
file_contains(char* path, char* text)
{
   FILE* f = NULL;
   char buffer[8192];
   size_t n = 0;

   if ((f = fopen(path, "rb")) == NULL)
   {
      return false;
   }
   n = fread(buffer, 1, sizeof(buffer) - 1, f);
   fclose(f);
   buffer[n] = '\0';

   return strstr(buffer, text) != NULL;
}

static void
label_of(time_t epoch, char* label, size_t size)
{
   strftime(label, size, "%Y%m%d%H%M%S", localtime(&epoch));
}

static int
write_backup(char* id, char* begin_time, char* wal, char* parent, char* status, char* encryption)
{
   char path[MAX_PATH];
   char content[4096];

   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/base/%s/data/base/1", barman_dir, id);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }
   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/base/%s/data/global", barman_dir, id);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }
   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/base/%s/data/pg_wal/archive_status", barman_dir, id);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/base/%s/data/PG_VERSION", barman_dir, id);
   if (write_text(path, "17\n"))
   {
      return 1;
   }
   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/base/%s/data/global/pg_control", barman_dir, id);
   if (write_text(path, "control"))
   {
      return 1;
   }
   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/base/%s/data/backup_manifest", barman_dir, id);
   if (write_text(path, "barman manifest"))
   {
      return 1;
   }
   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/base/%s/data/base/1/%s", barman_dir, id,
                     parent != NULL ? "INCREMENTAL.1259" : "1259");
   if (write_text(path, "relation"))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/meta", barman_dir);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }
   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/meta/%s-backup.info", barman_dir, id);
   pgmoneta_snprintf(content, sizeof(content),
                     "backup_label='START WAL LOCATION: 0/%s028 (file %s)\\nCHECKPOINT LOCATION: 0/%s080\\nSTART TIMELINE: 1\\n'\n"
                     "begin_time=%s\n"
                     "begin_wal=%s\n"
                     "begin_xlog=0/%s000028\n"
                     "cluster_size=1000\n"
                     "compression=None\n"
                     "encryption=%s\n"
                     "end_wal=%s\n"
                     "end_xlog=0/%s000100\n"
                     "mode=postgres\n"
                     "parent_backup_id=%s\n"
                     "size=500\n"
                     "status=%s\n"
                     "systemid=7716265549098369130\n"
                     "tablespaces=None\n"
                     "timeline=1\n"
                     "version=170012\n",
                     wal + 23, wal, wal + 23, begin_time, wal, wal + 23, encryption, wal, wal + 23,
                     parent != NULL ? parent : "None", status);

   return write_text(path, content);
}

static int
write_wal(char* name, bool gzip)
{
   char path[MAX_PATH];
   char command[3 * MAX_PATH];
   char* output = NULL;
   int exit_code = 0;

   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/wals/0000000100000000", barman_dir);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/wals/0000000100000000/%s", barman_dir, name);
   if (write_text(path, BARMAN_WAL_CONTENT))
   {
      return 1;
   }

   if (gzip)
   {
      /* Barman keeps compressed WAL without a suffix */
      pgmoneta_snprintf(command, sizeof(command), "gzip -n %s && mv %s.gz %s", path, path, path);
      if (pgmoneta_test_exec_command(command, &output, &exit_code) || exit_code != 0)
      {
         free(output);
         return 1;
      }
      free(output);
   }

   return 0;
}

static int
prepare_barman(char* conf, size_t size)
{
   char path[MAX_PATH];
   char content[4 * MAX_PATH];

   pgmoneta_snprintf(barman_dir, sizeof(barman_dir), "%s/muse_barman", TEST_BASE_DIR);
   pgmoneta_delete_directory(barman_dir);

   if (write_backup(BARMAN_FULL_ID, "2026-01-01 00:00:00.123456+00:00", BARMAN_WAL_FULL, NULL, "DONE", "None") ||
       write_wal(BARMAN_WAL_FULL, true) ||
       write_wal(BARMAN_WAL_INCR, false))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/wals/0000000100000000/%s.00000028.backup", barman_dir, BARMAN_WAL_FULL);
   if (write_text(path, "backup history"))
   {
      return 1;
   }
   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/wals/pg-xlog.db", barman_dir);
   if (write_text(path, "xlog db"))
   {
      return 1;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/target", barman_dir);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }

   pgmoneta_snprintf(conf, size, "%s/pgmoneta.conf", barman_dir);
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
                     "source_tool = barman\n"
                     "source_data_dir = %s/source/pg/base\n"
                     "source_wal_dir = %s/source/pg/wals\n",
                     barman_dir, barman_dir, barman_dir, barman_dir);

   return write_text(conf, content);
}

static int
run_muse(char* conf, char* backup_id, int* exit_code)
{
   char muse[MAX_PATH];
   char command[3 * MAX_PATH];
   char* output = NULL;
   int ret = 1;

   if (pgmoneta_test_resolve_binary_path("pgmoneta-muse", muse))
   {
      return 1;
   }

   pgmoneta_snprintf(command, sizeof(command), "%s -c %s -s primary -b %s", muse, conf, backup_id);
   ret = pgmoneta_test_exec_command(command, &output, exit_code);
   free(output);

   return ret;
}

MCTF_TEST(test_muse_barman_full_backup)
{
   char conf[MAX_PATH];
   char label[32];
   char path[MAX_PATH];
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_barman(conf, sizeof(conf)), cleanup, "could not prepare the Barman repository");
   MCTF_ASSERT(!run_muse(conf, BARMAN_FULL_ID, &exit_code), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code == 0, cleanup, "the migration failed");

   label_of(BARMAN_FULL_EPOCH, label, sizeof(label));

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/backup.info", barman_dir, label);
   MCTF_ASSERT(file_contains(path, "TYPE=0\n"), cleanup, "the backup is not a full backup");
   MCTF_ASSERT(file_contains(path, "WAL=" BARMAN_WAL_FULL "\n"), cleanup, "the backup has the wrong WAL");
   MCTF_ASSERT(file_contains(path, "MAJOR_VERSION=17\n"), cleanup, "the backup has the wrong major version");
   MCTF_ASSERT(file_contains(path, "START_WALPOS=0/2000028\n"), cleanup, "the backup has the wrong start position");
   MCTF_ASSERT(file_contains(path, "CHKPT_WALPOS=0/2080\n"), cleanup, "the backup has the wrong checkpoint");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/base/1/1259", barman_dir, label);
   MCTF_ASSERT(file_contains(path, "relation"), cleanup, "a data file was not migrated");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/backup_manifest", barman_dir, label);
   MCTF_ASSERT(file_contains(path, "PostgreSQL-Backup-Manifest-Version"), cleanup, "the PostgreSQL manifest was not rebuilt");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/pg_wal/%s", barman_dir, label, BARMAN_WAL_FULL);
   MCTF_ASSERT(file_contains(path, BARMAN_WAL_CONTENT), cleanup, "the WAL of the backup is not in its pg_wal");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal/%s", barman_dir, BARMAN_WAL_FULL);
   MCTF_ASSERT(file_contains(path, BARMAN_WAL_CONTENT), cleanup, "the gzip compressed WAL was not migrated");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal/%s", barman_dir, BARMAN_WAL_INCR);
   MCTF_ASSERT(file_contains(path, BARMAN_WAL_CONTENT), cleanup, "the uncompressed WAL was not migrated");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s.incomplete", barman_dir, label);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "the backup is still marked as incomplete");

cleanup:
   pgmoneta_delete_directory(barman_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_barman_incremental_backup)
{
   char conf[MAX_PATH];
   char full[32];
   char incr[32];
   char path[MAX_PATH];
   char parent[64];
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_barman(conf, sizeof(conf)), cleanup, "could not prepare the Barman repository");
   MCTF_ASSERT(!write_backup(BARMAN_INCR_ID, "2026-01-01 01:00:00.5+00:00", BARMAN_WAL_INCR, BARMAN_FULL_ID, "DONE", "None"),
               cleanup, "could not create the incremental backup");
   MCTF_ASSERT(!run_muse(conf, BARMAN_INCR_ID, &exit_code), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code == 0, cleanup, "the migration failed");

   label_of(BARMAN_FULL_EPOCH, full, sizeof(full));
   label_of(BARMAN_INCR_EPOCH, incr, sizeof(incr));

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/backup.info", barman_dir, full);
   MCTF_ASSERT(file_contains(path, "TYPE=0\n"), cleanup, "the parent is not a full backup");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/backup.info", barman_dir, incr);
   pgmoneta_snprintf(parent, sizeof(parent), "PARENT=%s\n", full);
   MCTF_ASSERT(file_contains(path, "TYPE=1\n"), cleanup, "the backup is not incremental");
   MCTF_ASSERT(file_contains(path, parent), cleanup, "the incremental backup has the wrong parent");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s/data/base/1/INCREMENTAL.1259", barman_dir, incr);
   MCTF_ASSERT(pgmoneta_exists(path), cleanup, "the incremental file was not migrated");

cleanup:
   pgmoneta_delete_directory(barman_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_barman_refuses_encrypted_backup)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_barman(conf, sizeof(conf)), cleanup, "could not prepare the Barman repository");
   MCTF_ASSERT(!write_backup(BARMAN_FULL_ID, "2026-01-01 00:00:00+00:00", BARMAN_WAL_FULL, NULL, "DONE", "gpg"),
               cleanup, "could not create the encrypted backup");
   MCTF_ASSERT(!run_muse(conf, BARMAN_FULL_ID, &exit_code), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "an encrypted backup was migrated");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", barman_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "a refused migration wrote into the target");

cleanup:
   pgmoneta_delete_directory(barman_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_barman_refuses_failed_backup)
{
   char conf[MAX_PATH];
   char path[MAX_PATH];
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_barman(conf, sizeof(conf)), cleanup, "could not prepare the Barman repository");
   MCTF_ASSERT(!write_backup(BARMAN_FULL_ID, "2026-01-01 00:00:00+00:00", BARMAN_WAL_FULL, NULL, "FAILED", "None"),
               cleanup, "could not create the failed backup");
   MCTF_ASSERT(!run_muse(conf, BARMAN_FULL_ID, &exit_code), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "a failed backup was migrated");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary", barman_dir);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "a refused migration wrote into the target");

cleanup:
   pgmoneta_delete_directory(barman_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_muse_barman_failed_migration_keeps_existing_data)
{
   char conf[MAX_PATH];
   char label[32];
   char backup[MAX_PATH];
   char wal[MAX_PATH];
   char path[MAX_PATH];
   char encrypted[] = {(char)0x85, 0x01, 0x0c, 0x03};
   int exit_code = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(!prepare_barman(conf, sizeof(conf)), cleanup, "could not prepare the Barman repository");

   pgmoneta_snprintf(path, sizeof(path), "%s/source/pg/wals/0000000100000000/000000010000000000000005", barman_dir);
   MCTF_ASSERT(!write_file(path, encrypted, sizeof(encrypted)), cleanup, "could not create the encrypted WAL");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/20200101000000", barman_dir);
   MCTF_ASSERT(!pgmoneta_mkdir(path), cleanup, "could not create the existing backup");
   pgmoneta_snprintf(backup, sizeof(backup), "%s/backup.info", path);
   MCTF_ASSERT(!write_text(backup, "status=1\n"), cleanup, "could not create the existing backup.info");

   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal", barman_dir);
   MCTF_ASSERT(!pgmoneta_mkdir(path), cleanup, "could not create the existing WAL directory");
   pgmoneta_snprintf(wal, sizeof(wal), "%s/000000010000000000000001", path);
   MCTF_ASSERT(!write_text(wal, "wal"), cleanup, "could not create the existing WAL segment");

   MCTF_ASSERT(!run_muse(conf, BARMAN_FULL_ID, &exit_code), cleanup, "could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "a migration with encrypted WAL exited with 0");

   MCTF_ASSERT(pgmoneta_exists(backup), cleanup, "the failed migration removed an existing backup");
   MCTF_ASSERT(pgmoneta_exists(wal), cleanup, "the failed migration removed an existing WAL segment");

   label_of(BARMAN_FULL_EPOCH, label, sizeof(label));
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/backup/%s", barman_dir, label);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "the failed migration left its backup behind");
   pgmoneta_snprintf(path, sizeof(path), "%s/target/primary/wal/%s", barman_dir, BARMAN_WAL_FULL);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "the failed migration left its WAL behind");

cleanup:
   pgmoneta_delete_directory(barman_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}
