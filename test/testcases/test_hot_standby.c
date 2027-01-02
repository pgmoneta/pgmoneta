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
 */

#include <pgmoneta.h>
#include <aes.h>
#include <art.h>
#include <compression.h>
#include <configuration.h>
#include <hot_standby.h>
#include <info.h>
#include <logging.h>
#include <management.h>
#include <mctf.h>
#include <restore.h>
#include <shmem.h>
#include <tsclient.h>
#include <tsclient_helpers.h>
#include <tscommon.h>
#include <utils.h>
#include <workflow.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static int run_queries(char* queries[]);
static int relation_in_standby(char* standby_dir, char* relation);
static bool standby_has(char* standby_dir, char* relative);
static int create_file(char* dir, char* name);
static int set_primary_hot_standby(char* path, char* value);

static int
check_files_recursive(const char* dir_path, int* found_files)
{
   DIR* dir;
   struct dirent* entry;
   char path[MAX_PATH];

   if (!(dir = opendir(dir_path)))
   {
      goto error;
   }

   while ((entry = readdir(dir)) != NULL)
   {
      if (entry->d_type == DT_DIR)
      {
         if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
         {
            continue;
         }
         pgmoneta_snprintf(path, sizeof(path), "%s/%s", dir_path, entry->d_name);
         if (check_files_recursive(path, found_files))
         {
            goto error;
         }
      }
      else
      {
         (*found_files)++;
         if (pgmoneta_is_encrypted(entry->d_name))
         {
            pgmoneta_log_error("File %s/%s is encrypted (.aes)", dir_path, entry->d_name);
            goto error;
         }
         if (pgmoneta_is_compressed(entry->d_name))
         {
            pgmoneta_log_error("File %s/%s is compressed", dir_path, entry->d_name);
            goto error;
         }
      }
   }

   closedir(dir);
   return 0;

error:
   if (dir != NULL)
   {
      closedir(dir);
   }
   return 1;
}

MCTF_TEST(test_pgmoneta_hot_standby_basic)
{
   char standby_dir[MAX_PATH];
   char pg_version_file[MAX_PATH];
   int found_files = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   pgmoneta_snprintf(standby_dir, sizeof(standby_dir), "%s/primary", TEST_HOT_STANDBY_DIR);
   MCTF_ASSERT(pgmoneta_exists(standby_dir), cleanup, "hot standby directory does not exist: %s", standby_dir);

   pgmoneta_snprintf(pg_version_file, sizeof(pg_version_file), "%s/PG_VERSION", standby_dir);
   MCTF_ASSERT(pgmoneta_exists(pg_version_file), cleanup, "PG_VERSION file missing in hot standby");

   MCTF_ASSERT(check_files_recursive(standby_dir, &found_files) == 0, cleanup, "Found encrypted or compressed files in hot standby");
   MCTF_ASSERT(found_files > 0, cleanup, "No files found in hot standby directory");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_hot_standby_overrides)
{
   char overrides_dir[MAX_PATH];
   char override_src[MAX_PATH];
   char override_dst[MAX_PATH];
   char standby_dir[MAX_PATH];
   int found_files = 0;
   FILE* f = NULL;

   pgmoneta_test_setup();

   /* Prepare overrides source directory and file */
   pgmoneta_snprintf(overrides_dir, sizeof(overrides_dir), "%s/overrides", TEST_HOT_STANDBY_DIR);
   pgmoneta_mkdir(overrides_dir);

   pgmoneta_snprintf(override_src, sizeof(override_src), "%s/override_marker.txt", overrides_dir);
   f = fopen(override_src, "w");
   MCTF_ASSERT(f != NULL, cleanup, "Failed to create override source file: %s", override_src);
   fprintf(f, "hot-standby-override");
   fclose(f);
   f = NULL;

   /* Create a backup which should trigger hot_standby and overrides handling */
   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed during setup - check server is online and backup configuration");

   /* Standby destination for the primary server */
   pgmoneta_snprintf(standby_dir, sizeof(standby_dir), "%s/primary", TEST_HOT_STANDBY_DIR);
   MCTF_ASSERT(pgmoneta_exists(standby_dir), cleanup, "hot standby directory does not exist: %s", standby_dir);

   /* The override file should have been copied into the standby destination */
   pgmoneta_snprintf(override_dst, sizeof(override_dst), "%s/override_marker.txt", standby_dir);
   MCTF_ASSERT(pgmoneta_exists(override_dst), cleanup, "override file missing in hot standby: %s", override_dst);

   /* Ensure there are no encrypted or compressed files in the final standby layout */
   MCTF_ASSERT(check_files_recursive(standby_dir, &found_files) == 0, cleanup, "Found encrypted or compressed files in hot standby (overrides)");
   MCTF_ASSERT(found_files > 0, cleanup, "No files found in hot standby directory (overrides)");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_hot_standby_update)
{
   char standby_dir[MAX_PATH];
   char relative[MAX_PATH];
   char* pg_version_str = NULL;
   bool pg17 = false;
   char* old_db = NULL;
   char* new_db = NULL;
   char* dropped = NULL;
   int found_files = 0;
   char* before[] = {
      "CREATE TABLE hs_dropped (i int); INSERT INTO hs_dropped VALUES (1)",
      "CREATE DATABASE hs_old_db",
      NULL};
   char* after[] = {
      "DROP TABLE hs_dropped",
      "DROP DATABASE hs_old_db",
      "CREATE DATABASE hs_new_db",
      "CREATE TABLE hs_added (i int); INSERT INTO hs_added SELECT generate_series(1, 1000)",
      NULL};
   char* cleanup_queries[] = {
      "DROP TABLE IF EXISTS hs_dropped, hs_added, hs_in_ts1",
      "DROP DATABASE IF EXISTS hs_old_db",
      "DROP DATABASE IF EXISTS hs_new_db",
      NULL};

   pgmoneta_test_setup();

   pg_version_str = getenv("TEST_PG_VERSION");
   pg17 = pg_version_str != NULL && atoi(pg_version_str) == 17;

   pgmoneta_snprintf(standby_dir, sizeof(standby_dir), "%s/primary", TEST_HOT_STANDBY_DIR);

   MCTF_ASSERT(run_queries(before) == 0, cleanup, "failed to prepare the first backup");
   MCTF_ASSERT(pgmoneta_test_superuser_query("SELECT oid FROM pg_database WHERE datname = 'hs_old_db'", &old_db) == 0, cleanup, "failed to get the hs_old_db oid");
   MCTF_ASSERT(pgmoneta_test_superuser_query("SELECT pg_relation_filepath('hs_dropped')", &dropped) == 0, cleanup, "failed to get the hs_dropped path");
   if (pg17)
   {
      MCTF_ASSERT(pgmoneta_test_superuser_query("CREATE TABLE hs_in_ts1 (i int) TABLESPACE ts1; INSERT INTO hs_in_ts1 VALUES (1)", NULL) == 0, cleanup, "failed to create hs_in_ts1");
   }

   /* First backup: full copy into the hot standby */
   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "first backup failed");
   MCTF_ASSERT(create_file(standby_dir, "hs_marker") == 0, cleanup, "failed to create the marker");

   MCTF_ASSERT(run_queries(after) == 0, cleanup, "failed to prepare the second backup");
   MCTF_ASSERT(pgmoneta_test_superuser_query("SELECT oid FROM pg_database WHERE datname = 'hs_new_db'", &new_db) == 0, cleanup, "failed to get the hs_new_db oid");
   if (pg17)
   {
      MCTF_ASSERT(pgmoneta_test_superuser_query("INSERT INTO hs_in_ts1 SELECT generate_series(1, 1000)", NULL) == 0, cleanup, "failed to update hs_in_ts1");
   }

   /* Second backup: update path, with compression and encryption */
   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "second backup failed");

   MCTF_ASSERT(standby_has(standby_dir, "hs_marker"), cleanup, "hot standby was not updated in place");
   MCTF_ASSERT(check_files_recursive(standby_dir, &found_files) == 0, cleanup, "Found encrypted or compressed files in hot standby (update)");
   MCTF_ASSERT(relation_in_standby(standby_dir, "hs_added") == 0, cleanup, "added file missing or wrong size in hot standby");
   MCTF_ASSERT(!standby_has(standby_dir, dropped), cleanup, "deleted file still in hot standby: %s", dropped);

   pgmoneta_snprintf(relative, sizeof(relative), "base/%s", new_db);
   MCTF_ASSERT(standby_has(standby_dir, relative), cleanup, "added database missing in hot standby: %s", relative);
   pgmoneta_snprintf(relative, sizeof(relative), "base/%s", old_db);
   MCTF_ASSERT(!standby_has(standby_dir, relative), cleanup, "deleted database still in hot standby: %s", relative);

   if (pg17)
   {
      MCTF_ASSERT(relation_in_standby(standby_dir, "hs_in_ts1") == 0, cleanup, "tablespace file missing or wrong size in hot standby");
   }

cleanup:
   run_queries(cleanup_queries);
   free(old_db);
   free(new_db);
   free(dropped);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_hot_standby_incremental)
{
   char standby_dir[MAX_PATH];
   char overrides_dir[MAX_PATH];
   char override_src[MAX_PATH];
   char override_dst[MAX_PATH];
   char* added_queries[] = {
      "CREATE TABLE hs_incremental_added (i int); INSERT INTO hs_incremental_added SELECT generate_series(1, 1000)",
      NULL};
   char* second_added_queries[] = {
      "CREATE TABLE hs_incremental_added2 (i int); INSERT INTO hs_incremental_added2 SELECT generate_series(1, 1000)",
      NULL};
   int found_files = 0;
   FILE* f = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(standby_dir, sizeof(standby_dir), "%s/primary", TEST_HOT_STANDBY_DIR);

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "full backup failed");

   pgmoneta_snprintf(overrides_dir, sizeof(overrides_dir), "%s/overrides", TEST_HOT_STANDBY_DIR);
   pgmoneta_mkdir(overrides_dir);
   pgmoneta_snprintf(override_src, sizeof(override_src), "%s/override_marker_inc.txt", overrides_dir);
   f = fopen(override_src, "w");
   MCTF_ASSERT(f != NULL, cleanup, "Failed to create override source file: %s", override_src);
   fprintf(f, "hot-standby-incremental-override");
   fclose(f);
   f = NULL;

   MCTF_ASSERT(run_queries(added_queries) == 0, cleanup, "failed to create the first incremental relation");
   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0) == 0, cleanup, "first incremental backup failed");

   pgmoneta_snprintf(override_dst, sizeof(override_dst), "%s/override_marker_inc.txt", standby_dir);
   MCTF_ASSERT(pgmoneta_exists(override_dst), cleanup, "override file added after the full backup is missing in hot standby");
   MCTF_ASSERT(relation_in_standby(standby_dir, "hs_incremental_added") == 0, cleanup, "relation added after the full backup is missing or has the wrong size in hot standby");

   MCTF_ASSERT(run_queries(second_added_queries) == 0, cleanup, "failed to create the second incremental relation");
   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0) == 0, cleanup, "second incremental backup failed");
   MCTF_ASSERT(relation_in_standby(standby_dir, "hs_incremental_added2") == 0, cleanup, "relation added before the second incremental backup is missing or has the wrong size in hot standby");

   MCTF_ASSERT(check_files_recursive(standby_dir, &found_files) == 0, cleanup, "Found encrypted or compressed files in hot standby (incremental)");
   MCTF_ASSERT(found_files > 0, cleanup, "No files found in hot standby directory (incremental)");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   pgmoneta_test_superuser_query("DROP TABLE IF EXISTS hs_incremental_added, hs_incremental_added2", NULL);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_hot_standby_tablespace)
{
   char standby_dir[MAX_PATH];
   char relative[MAX_PATH];
   char* pg_version_str = NULL;
   char* oid = NULL;
   char* create[] = {
      "COPY (SELECT 1) TO PROGRAM 'mkdir -p /tmp/pgmoneta_tblspc/hs_ts'",
      "CREATE TABLESPACE hs_ts LOCATION '/tmp/pgmoneta_tblspc/hs_ts'",
      "CREATE TABLE hs_tst (i int) TABLESPACE hs_ts; INSERT INTO hs_tst SELECT generate_series(1, 1000)",
      NULL};
   char* drop[] = {
      "DROP TABLE IF EXISTS hs_tst",
      "DROP TABLESPACE IF EXISTS hs_ts",
      NULL};

   pgmoneta_test_setup();

   pg_version_str = getenv("TEST_PG_VERSION");
   if (pg_version_str == NULL || atoi(pg_version_str) != 17)
   {
      MCTF_SKIP("tablespaces are set up for PostgreSQL 17 only; TEST_PG_VERSION=%s", pg_version_str != NULL ? pg_version_str : "(unset)");
   }

   pgmoneta_snprintf(standby_dir, sizeof(standby_dir), "%s/primary", TEST_HOT_STANDBY_DIR);

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "first backup failed");

   /* A new tablespace makes the next backup take the full copy path */
   MCTF_ASSERT(create_file(standby_dir, "hs_marker") == 0, cleanup, "failed to create the marker");
   MCTF_ASSERT(run_queries(create) == 0, cleanup, "failed to create the hs_ts tablespace");
   MCTF_ASSERT(pgmoneta_test_superuser_query("SELECT oid FROM pg_tablespace WHERE spcname = 'hs_ts'", &oid) == 0, cleanup, "failed to get the hs_ts oid");
   pgmoneta_snprintf(relative, sizeof(relative), "pg_tblspc/%s", oid);

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "second backup failed");
   MCTF_ASSERT(!standby_has(standby_dir, "hs_marker"), cleanup, "added tablespace did not force a full copy");
   MCTF_ASSERT(standby_has(standby_dir, relative), cleanup, "added tablespace missing in hot standby: %s", relative);
   MCTF_ASSERT(relation_in_standby(standby_dir, "hs_tst") == 0, cleanup, "tablespace file missing or wrong size in hot standby");

   /* A dropped tablespace also makes the next backup take the full copy path */
   MCTF_ASSERT(create_file(standby_dir, "hs_marker") == 0, cleanup, "failed to create the marker");
   MCTF_ASSERT(run_queries(drop) == 0, cleanup, "failed to drop the hs_ts tablespace");

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "third backup failed");
   MCTF_ASSERT(!standby_has(standby_dir, "hs_marker"), cleanup, "dropped tablespace did not force a full copy");
   MCTF_ASSERT(!standby_has(standby_dir, relative), cleanup, "dropped tablespace still in hot standby: %s", relative);

cleanup:
   run_queries(drop);
   pgmoneta_test_superuser_query("COPY (SELECT 1) TO PROGRAM 'rmdir /tmp/pgmoneta_tblspc/hs_ts'", NULL);
   /* The hot standby copy of the tablespace, default mapping is <location>hs */
   pgmoneta_delete_directory("/tmp/pgmoneta_tblspc/hs_tshs");
   free(oid);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_hot_standby_two_directories)
{
   char standby_dir[MAX_PATH];
   char second_dir[MAX_PATH];
   char value[MAX_PATH * 2];
   int found_files = 0;
   struct main_configuration* config = NULL;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;

   pgmoneta_snprintf(standby_dir, sizeof(standby_dir), "%s/primary", TEST_HOT_STANDBY_DIR);
   pgmoneta_snprintf(second_dir, sizeof(second_dir), "%s/hs2/primary", TEST_HOT_STANDBY_DIR);

   /* Other servers, such as [replica] on PostgreSQL 17, may follow [primary] */
   pgmoneta_snprintf(value, sizeof(value), "%s,%s/hs2", TEST_HOT_STANDBY_DIR, TEST_HOT_STANDBY_DIR);
   MCTF_ASSERT(set_primary_hot_standby(config->common.configuration_path, value) == 0, cleanup, "failed to set hot_standby in %s", config->common.configuration_path);
   MCTF_ASSERT(pgmoneta_tsclient_reload(0) == 0, cleanup, "failed to reload pgmoneta");

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "first backup failed");

   /* First directory takes the update path, the second one a full copy */
   MCTF_ASSERT(create_file(standby_dir, "hs_marker") == 0, cleanup, "failed to create the marker");
   pgmoneta_delete_directory(second_dir);

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "second backup failed");
   MCTF_ASSERT(standby_has(standby_dir, "hs_marker"), cleanup, "first hot standby was not updated in place");
   MCTF_ASSERT(standby_has(second_dir, "PG_VERSION"), cleanup, "PG_VERSION missing in second hot standby");
   MCTF_ASSERT(!standby_has(second_dir, "backup.info"), cleanup, "second hot standby holds the backup directory");
   MCTF_ASSERT(check_files_recursive(second_dir, &found_files) == 0, cleanup, "Found encrypted or compressed files in second hot standby");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_hot_standby_reset)
{
   char standby_dir[MAX_PATH];
   char global_dir[MAX_PATH];

   pgmoneta_test_setup();

   pgmoneta_snprintf(standby_dir, sizeof(standby_dir), "%s/primary", TEST_HOT_STANDBY_DIR);
   pgmoneta_snprintf(global_dir, sizeof(global_dir), "%s/global", standby_dir);

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "first backup failed");

   /* A file in place of global/ makes the update path fail */
   MCTF_ASSERT(pgmoneta_delete_directory(global_dir) == 0, cleanup, "failed to delete %s", global_dir);
   MCTF_ASSERT(create_file(standby_dir, "global") == 0, cleanup, "failed to create %s", global_dir);

   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", NULL, false, NULL, MANAGEMENT_ERROR_BACKUP_EXECUTE) == 0, cleanup, "second backup did not fail");
   MCTF_ASSERT(!pgmoneta_exists(standby_dir), cleanup, "failed hot standby was not removed");

   /* The next backup takes the full copy path */
   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "third backup failed");
   MCTF_ASSERT(standby_has(standby_dir, "PG_VERSION"), cleanup, "PG_VERSION missing in hot standby");
   MCTF_ASSERT(pgmoneta_is_directory(global_dir), cleanup, "global is not a directory in hot standby");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

/*
 * A failed copy during a hot standby must be reported, even when workers are
 * disabled (the default). pgmoneta_copy_postgresql_hotstandby() used to ignore
 * the return of pgmoneta_copy_directory()/pgmoneta_copy_file(), so a failure
 * was only caught when workers were in use.
 */
MCTF_TEST_NEGATIVE(test_pgmoneta_hot_standby_copy_reports_failure)
{
   void* mem = NULL;
   void* saved_shmem = shmem;
   size_t size = sizeof(struct main_configuration);
   char base[] = "/tmp/pgmoneta-hs-XXXXXX";
   char from[MAX_PATH];
   char parent[MAX_PATH];
   char to[MAX_PATH];
   char file[MAX_PATH];
   FILE* fp = NULL;
   int rc;

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_create_shared_memory(size, HUGEPAGE_OFF, &mem) == 0, cleanup, "failed to create shared memory");
   pgmoneta_init_main_configuration(mem);
   shmem = mem;

   MCTF_ASSERT(mkdtemp(base) != NULL, cleanup, "mkdtemp failed");

   pgmoneta_snprintf(from, sizeof(from), "%s/from", base);
   pgmoneta_snprintf(parent, sizeof(parent), "%s/parent", base);
   pgmoneta_snprintf(to, sizeof(to), "%s/parent/dest", base);
   pgmoneta_snprintf(file, sizeof(file), "%s/from/data", base);

   MCTF_ASSERT(mkdir(from, 0700) == 0, cleanup, "failed to create source directory");
   fp = fopen(file, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "failed to create source file");
   fputs("hot standby", fp);
   fclose(fp);
   fp = NULL;

   /* A regular file in place of the destination parent makes every copy into
      it fail with ENOTDIR, which root cannot bypass either. */
   fp = fopen(parent, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "failed to create blocking file");
   fputs("x", fp);
   fclose(fp);
   fp = NULL;

   rc = pgmoneta_copy_postgresql_hotstandby(0, from, to, NULL, NULL, NULL);
   MCTF_ASSERT(rc != 0, cleanup, "hot standby copy should report failure when a copy fails and workers are disabled");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   if (base[0] != '\0' && pgmoneta_exists(base))
   {
      pgmoneta_delete_directory(base);
   }
   if (mem != NULL)
   {
      shmem = saved_shmem;
      pgmoneta_destroy_shared_memory(mem, size);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_hot_standby_update_encrypted_uncompressed)
{
   void* mem = NULL;
   void* saved_shmem = shmem;
   size_t size = sizeof(struct main_configuration);
   struct main_configuration* config = NULL;
   char base[] = "/tmp/pgmoneta-hs-enc-XXXXXX";
   char backup_root[MAX_PATH];
   char hs_root[MAX_PATH];
   char hs_dest[MAX_PATH];
   char hs_sub[MAX_PATH];
   char hs_file[MAX_PATH];
   char hs_aes[MAX_PATH];
   char hs_added_file[MAX_PATH];
   char hs_added_aes[MAX_PATH];
   char b1_dir[MAX_PATH];
   char b1_data[MAX_PATH];
   char b1_sub[MAX_PATH];
   char b1_plain[MAX_PATH];
   char b1_enc[MAX_PATH];
   char b1_manifest[MAX_PATH];
   char b2_dir[MAX_PATH];
   char b2_data[MAX_PATH];
   char b2_sub[MAX_PATH];
   char b2_wal[MAX_PATH];
   char b2_plain[MAX_PATH];
   char b2_enc[MAX_PATH];
   char b2_added_plain[MAX_PATH];
   char b2_added_enc[MAX_PATH];
   char b2_manifest[MAX_PATH];
   char b2_data_manifest[MAX_PATH];
   struct backup b1;
   struct backup b2;
   struct workflow* wf = NULL;
   struct art* nodes = NULL;
   FILE* fp = NULL;
   char buf[16];
   size_t n = 0;

   pgmoneta_test_setup();

   MCTF_ASSERT(mkdtemp(base) != NULL, cleanup, "mkdtemp failed");

   MCTF_ASSERT(pgmoneta_create_shared_memory(size, HUGEPAGE_OFF, &mem) == 0, cleanup, "failed to create shared memory");
   pgmoneta_init_main_configuration(mem);
   config = (struct main_configuration*)mem;
   config->compression_type = COMPRESSION_NONE;
   config->common.encryption = ENCRYPTION_AES_256_GCM;
   config->common.number_of_servers = 1;
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s/base", base);
   config->common.servers[0].number_of_hot_standbys = 1;
   pgmoneta_snprintf(hs_root, sizeof(hs_root), "%s/hs", base);
   pgmoneta_snprintf(config->common.servers[0].hot_standby[0],
                     sizeof(config->common.servers[0].hot_standby[0]), "%s", hs_root);
   config->common.servers[0].workers = 0;
   shmem = mem;

   pgmoneta_snprintf(backup_root, sizeof(backup_root), "%s/base/primary/backup/", base);
   pgmoneta_snprintf(b1_dir, sizeof(b1_dir), "%s20260101000000", backup_root);
   pgmoneta_snprintf(b1_data, sizeof(b1_data), "%s/data", b1_dir);
   pgmoneta_snprintf(b1_sub, sizeof(b1_sub), "%s/pg_commit_ts", b1_data);
   pgmoneta_snprintf(b1_plain, sizeof(b1_plain), "%s/0000", b1_sub);
   pgmoneta_snprintf(b1_enc, sizeof(b1_enc), "%s.aes", b1_plain);
   pgmoneta_snprintf(b1_manifest, sizeof(b1_manifest), "%s/backup.manifest", b1_dir);

   pgmoneta_snprintf(b2_dir, sizeof(b2_dir), "%s20260101000100", backup_root);
   pgmoneta_snprintf(b2_data, sizeof(b2_data), "%s/data", b2_dir);
   pgmoneta_snprintf(b2_sub, sizeof(b2_sub), "%s/pg_commit_ts", b2_data);
   pgmoneta_snprintf(b2_wal, sizeof(b2_wal), "%s/pg_wal", b2_data);
   pgmoneta_snprintf(b2_plain, sizeof(b2_plain), "%s/0000", b2_sub);
   pgmoneta_snprintf(b2_enc, sizeof(b2_enc), "%s.aes", b2_plain);
   pgmoneta_snprintf(b2_added_plain, sizeof(b2_added_plain), "%s/0001", b2_sub);
   pgmoneta_snprintf(b2_added_enc, sizeof(b2_added_enc), "%s.aes", b2_added_plain);
   pgmoneta_snprintf(b2_manifest, sizeof(b2_manifest), "%s/backup.manifest", b2_dir);
   pgmoneta_snprintf(b2_data_manifest, sizeof(b2_data_manifest), "%s/backup_manifest", b2_data);

   pgmoneta_snprintf(hs_dest, sizeof(hs_dest), "%s/primary", hs_root);
   pgmoneta_snprintf(hs_sub, sizeof(hs_sub), "%s/pg_commit_ts", hs_dest);
   pgmoneta_snprintf(hs_file, sizeof(hs_file), "%s/0000", hs_sub);
   pgmoneta_snprintf(hs_aes, sizeof(hs_aes), "%s.aes", hs_file);
   pgmoneta_snprintf(hs_added_file, sizeof(hs_added_file), "%s/0001", hs_sub);
   pgmoneta_snprintf(hs_added_aes, sizeof(hs_added_aes), "%s.aes", hs_added_file);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b1_sub), 0, cleanup, "mkdir b1_sub failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b2_sub), 0, cleanup, "mkdir b2_sub failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b2_wal), 0, cleanup, "mkdir b2_wal failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(hs_sub), 0, cleanup, "mkdir hs_sub failed");

   memset(&b1, 0, sizeof(b1));
   pgmoneta_snprintf(b1.label, sizeof(b1.label), "20260101000000");
   b1.valid = VALID_TRUE;
   b1.major_version = 18;
   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_root, &b1), 0, cleanup, "save b1 info failed");

   memset(&b2, 0, sizeof(b2));
   pgmoneta_snprintf(b2.label, sizeof(b2.label), "20260101000100");
   b2.valid = VALID_TRUE;
   b2.major_version = 18;
   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_root, &b2), 0, cleanup, "save b2 info failed");

   fp = fopen(b1_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b1_manifest failed");
   fprintf(fp, "pg_commit_ts/0000,hash_v1\n");
   fclose(fp);
   fp = NULL;

   fp = fopen(b2_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b2_manifest failed");
   fprintf(fp, "pg_commit_ts/0000,hash_v2\n");
   fprintf(fp, "pg_commit_ts/0001,hash_added\n");
   fclose(fp);
   fp = NULL;

   fp = fopen(b2_data_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b2_data_manifest failed");
   fprintf(fp, "{\"PostgreSQL-Backup-Manifest-Version\": 2}\n");
   fclose(fp);
   fp = NULL;

   fp = fopen(b1_plain, "wb");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b1_plain failed");
   fputs("v1", fp);
   fclose(fp);
   fp = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_encrypt_file(b1_plain, b1_enc, NULL), 0, cleanup, "encrypt b1 failed");
   unlink(b1_plain);

   fp = fopen(b2_plain, "wb");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b2_plain failed");
   fputs("v2", fp);
   fclose(fp);
   fp = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_encrypt_file(b2_plain, b2_enc, NULL), 0, cleanup, "encrypt b2 failed");
   unlink(b2_plain);

   fp = fopen(b2_added_plain, "wb");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b2_added_plain failed");
   fputs("a1", fp);
   fclose(fp);
   fp = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_encrypt_file(b2_added_plain, b2_added_enc, NULL), 0, cleanup, "encrypt b2_added failed");
   unlink(b2_added_plain);

   /* Simulate hot standby already populated and decrypted from first full backup,
    * plus an added file already present on standby (e.g. replayed or from an incremental). */
   fp = fopen(hs_file, "wb");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open hs_file failed");
   fputs("v1", fp);
   fclose(fp);
   fp = NULL;

   fp = fopen(hs_added_file, "wb");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open hs_added_file failed");
   fputs("a0", fp);
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "art create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_SERVER_ID, 0, ValueInt32), 0, cleanup, "art insert server failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)b2.label, ValueString), 0, cleanup, "art insert label failed");

   wf = pgmoneta_create_hot_standby();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "create hot standby workflow failed");
   MCTF_ASSERT_INT_EQ(wf->execute(NULL, nodes), 0, cleanup,
                      "hot_standby execute must succeed when updating encrypted uncompressed standby");

   MCTF_ASSERT(pgmoneta_exists(hs_file), cleanup, "updated plaintext file missing from hot standby");
   MCTF_ASSERT(!pgmoneta_exists(hs_aes), cleanup, "encrypted .aes file must not remain in hot standby");
   MCTF_ASSERT(pgmoneta_exists(hs_added_file), cleanup, "added plaintext file missing from hot standby");
   MCTF_ASSERT(!pgmoneta_exists(hs_added_aes), cleanup, "added encrypted .aes file must not remain in hot standby");

   memset(buf, 0, sizeof(buf));
   fp = fopen(hs_file, "rb");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open updated hs_file failed");
   n = fread(buf, 1, sizeof(buf) - 1, fp);
   fclose(fp);
   fp = NULL;
   MCTF_ASSERT_INT_EQ((int)n, 2, cleanup, "unexpected updated file length");
   MCTF_ASSERT_STR_EQ(buf, "v2", cleanup, "hot standby file content was not updated");

   memset(buf, 0, sizeof(buf));
   fp = fopen(hs_added_file, "rb");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open added hs_added_file failed");
   n = fread(buf, 1, sizeof(buf) - 1, fp);
   fclose(fp);
   fp = NULL;
   MCTF_ASSERT_INT_EQ((int)n, 2, cleanup, "unexpected added file length");
   MCTF_ASSERT_STR_EQ(buf, "a1", cleanup, "hot standby added file content was not updated");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   free(wf);
   pgmoneta_art_destroy(nodes);
   if (base[0] != '\0' && pgmoneta_exists(base))
   {
      pgmoneta_delete_directory(base);
   }
   if (mem != NULL)
   {
      shmem = saved_shmem;
      pgmoneta_destroy_shared_memory(mem, size);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_hot_standby_update_missing_source_fails)
{
   void* mem = NULL;
   void* saved_shmem = shmem;
   size_t size = sizeof(struct main_configuration);
   struct main_configuration* config = NULL;
   char base[] = "/tmp/pgmoneta-hs-miss-XXXXXX";
   char backup_root[MAX_PATH];
   char hs_root[MAX_PATH];
   char hs_sub[MAX_PATH];
   char hs_file[MAX_PATH];
   char b1_dir[MAX_PATH];
   char b1_sub[MAX_PATH];
   char b1_plain[MAX_PATH];
   char b1_enc[MAX_PATH];
   char b1_manifest[MAX_PATH];
   char b2_dir[MAX_PATH];
   char b2_sub[MAX_PATH];
   char b2_wal[MAX_PATH];
   char b2_manifest[MAX_PATH];
   char b2_data_manifest[MAX_PATH];
   struct backup b1;
   struct backup b2;
   struct workflow* wf = NULL;
   struct art* nodes = NULL;
   FILE* fp = NULL;

   pgmoneta_test_setup();

   MCTF_ASSERT(mkdtemp(base) != NULL, cleanup, "mkdtemp failed");
   MCTF_ASSERT(pgmoneta_create_shared_memory(size, HUGEPAGE_OFF, &mem) == 0, cleanup, "failed to create shared memory");
   pgmoneta_init_main_configuration(mem);
   config = (struct main_configuration*)mem;
   config->compression_type = COMPRESSION_NONE;
   config->common.encryption = ENCRYPTION_AES_256_GCM;
   config->common.number_of_servers = 1;
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s/base", base);
   config->common.servers[0].number_of_hot_standbys = 1;
   pgmoneta_snprintf(hs_root, sizeof(hs_root), "%s/hs", base);
   pgmoneta_snprintf(config->common.servers[0].hot_standby[0],
                     sizeof(config->common.servers[0].hot_standby[0]), "%s", hs_root);
   config->common.servers[0].workers = 0;
   shmem = mem;

   pgmoneta_snprintf(backup_root, sizeof(backup_root), "%s/base/primary/backup/", base);
   pgmoneta_snprintf(b1_dir, sizeof(b1_dir), "%s20260101000000", backup_root);
   pgmoneta_snprintf(b1_sub, sizeof(b1_sub), "%s/data/pg_commit_ts", b1_dir);
   pgmoneta_snprintf(b1_plain, sizeof(b1_plain), "%s/0000", b1_sub);
   pgmoneta_snprintf(b1_enc, sizeof(b1_enc), "%s.aes", b1_plain);
   pgmoneta_snprintf(b1_manifest, sizeof(b1_manifest), "%s/backup.manifest", b1_dir);

   pgmoneta_snprintf(b2_dir, sizeof(b2_dir), "%s20260101000100", backup_root);
   pgmoneta_snprintf(b2_sub, sizeof(b2_sub), "%s/data/pg_commit_ts", b2_dir);
   pgmoneta_snprintf(b2_wal, sizeof(b2_wal), "%s/data/pg_wal", b2_dir);
   pgmoneta_snprintf(b2_manifest, sizeof(b2_manifest), "%s/backup.manifest", b2_dir);
   pgmoneta_snprintf(b2_data_manifest, sizeof(b2_data_manifest), "%s/data/backup_manifest", b2_dir);

   pgmoneta_snprintf(hs_sub, sizeof(hs_sub), "%s/primary/pg_commit_ts", hs_root);
   pgmoneta_snprintf(hs_file, sizeof(hs_file), "%s/0000", hs_sub);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b1_sub), 0, cleanup, "mkdir b1_sub failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b2_sub), 0, cleanup, "mkdir b2_sub failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(b2_wal), 0, cleanup, "mkdir b2_wal failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(hs_sub), 0, cleanup, "mkdir hs_sub failed");

   memset(&b1, 0, sizeof(b1));
   pgmoneta_snprintf(b1.label, sizeof(b1.label), "20260101000000");
   b1.valid = VALID_TRUE;
   b1.major_version = 18;
   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_root, &b1), 0, cleanup, "save b1 info failed");

   memset(&b2, 0, sizeof(b2));
   pgmoneta_snprintf(b2.label, sizeof(b2.label), "20260101000100");
   b2.valid = VALID_TRUE;
   b2.major_version = 18;
   MCTF_ASSERT_INT_EQ(pgmoneta_save_info(backup_root, &b2), 0, cleanup, "save b2 info failed");

   fp = fopen(b1_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b1_manifest failed");
   fprintf(fp, "pg_commit_ts/0000,hash_v1\n");
   fclose(fp);
   fp = NULL;

   /* Reference 0000 in b2's manifest without creating 0000.aes in b2/data */
   fp = fopen(b2_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b2_manifest failed");
   fprintf(fp, "pg_commit_ts/0000,hash_v2\n");
   fclose(fp);
   fp = NULL;

   fp = fopen(b2_data_manifest, "w");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b2_data_manifest failed");
   fprintf(fp, "{\"PostgreSQL-Backup-Manifest-Version\": 2}\n");
   fclose(fp);
   fp = NULL;

   fp = fopen(b1_plain, "wb");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open b1_plain failed");
   fputs("v1", fp);
   fclose(fp);
   fp = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_encrypt_file(b1_plain, b1_enc, NULL), 0, cleanup, "encrypt b1 failed");
   unlink(b1_plain);

   fp = fopen(hs_file, "wb");
   MCTF_ASSERT_PTR_NONNULL(fp, cleanup, "open hs_file failed");
   fputs("v1", fp);
   fclose(fp);
   fp = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "art create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_SERVER_ID, 0, ValueInt32), 0, cleanup, "art insert server failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)b2.label, ValueString), 0, cleanup, "art insert label failed");

   wf = pgmoneta_create_hot_standby();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "create hot standby workflow failed");
   MCTF_ASSERT(wf->execute(NULL, nodes) != 0, cleanup,
               "hot_standby execute must fail when copy_entry() fails on missing source file");

cleanup:
   if (fp != NULL)
   {
      fclose(fp);
   }
   free(wf);
   pgmoneta_art_destroy(nodes);
   if (base[0] != '\0' && pgmoneta_exists(base))
   {
      pgmoneta_delete_directory(base);
   }
   if (mem != NULL)
   {
      shmem = saved_shmem;
      pgmoneta_destroy_shared_memory(mem, size);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

/*
 * Set hot_standby in the [primary] section of a configuration file.
 * An existing hot_standby line is replaced, otherwise one is added
 * at the end of the section.
 */
static int
set_primary_hot_standby(char* path, char* value)
{
   FILE* in = NULL;
   FILE* out = NULL;
   char tmp[MAX_PATH];
   char line[MAX_PATH * 2];
   bool in_primary = false;
   bool done = false;
   char* p = NULL;

   pgmoneta_snprintf(tmp, sizeof(tmp), "%s.tmp", path);

   in = fopen(path, "r");
   if (in == NULL)
   {
      goto error;
   }
   out = fopen(tmp, "w");
   if (out == NULL)
   {
      goto error;
   }

   while (fgets(line, sizeof(line), in) != NULL)
   {
      p = line;
      while (*p == ' ' || *p == '\t')
      {
         p++;
      }

      if (*p == '[')
      {
         if (in_primary && !done)
         {
            fprintf(out, "hot_standby = %s\n", value);
            done = true;
         }
         in_primary = strncmp(p, "[primary]", 9) == 0;
      }
      else if (in_primary && !done && strncmp(p, "hot_standby", 11) == 0 &&
               (p[11] == ' ' || p[11] == '\t' || p[11] == '='))
      {
         fprintf(out, "hot_standby = %s\n", value);
         done = true;
         continue;
      }

      fputs(line, out);
   }

   if (in_primary && !done)
   {
      fprintf(out, "hot_standby = %s\n", value);
      done = true;
   }

   if (!done || fclose(out) != 0)
   {
      out = NULL;
      goto error;
   }
   out = NULL;
   fclose(in);
   in = NULL;

   if (rename(tmp, path) != 0)
   {
      goto error;
   }

   return 0;

error:
   if (in != NULL)
   {
      fclose(in);
   }
   if (out != NULL)
   {
      fclose(out);
   }
   remove(tmp);
   return 1;
}

static int
run_queries(char* queries[])
{
   int ret = 0;

   for (int i = 0; queries[i] != NULL; i++)
   {
      if (pgmoneta_test_superuser_query(queries[i], NULL))
      {
         ret = 1;
      }
   }

   return ret;
}

static int
relation_in_standby(char* standby_dir, char* relation)
{
   char query[MAX_PATH];
   char path[MAX_PATH];
   char* result = NULL;
   char* size = NULL;
   int ret = 1;

   pgmoneta_snprintf(query, sizeof(query), "SELECT pg_relation_filepath('%s') || '|' || pg_relation_size('%s')", relation, relation);

   if (pgmoneta_test_superuser_query(query, &result) || (size = strchr(result, '|')) == NULL)
   {
      goto cleanup;
   }

   *size = '\0';
   size++;

   pgmoneta_snprintf(path, sizeof(path), "%s/%s", standby_dir, result);

   if (pgmoneta_exists(path) && pgmoneta_get_file_size(path) == strtoull(size, NULL, 10))
   {
      ret = 0;
   }

cleanup:
   free(result);

   return ret;
}

static bool
standby_has(char* standby_dir, char* relative)
{
   char path[MAX_PATH];

   pgmoneta_snprintf(path, sizeof(path), "%s/%s", standby_dir, relative);

   return pgmoneta_exists(path);
}

static int
create_file(char* dir, char* name)
{
   char path[MAX_PATH];
   FILE* f = NULL;

   pgmoneta_snprintf(path, sizeof(path), "%s/%s", dir, name);

   f = fopen(path, "w");
   if (f == NULL)
   {
      return 1;
   }

   fclose(f);

   return 0;
}
