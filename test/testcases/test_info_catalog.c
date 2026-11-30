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
#include <delete.h>
#include <info.h>
#include <logging.h>
#include <mctf.h>
#include <utils.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

MCTF_TEST(test_info_catalog_empty_and_missing_directory)
{
   char base[] = "/tmp/pgmoneta-catalog-empty-XXXXXX";
   char missing[MAX_PATH];
   struct backup** backups = NULL;
   int count = -1;
   bool created = mkdtemp(base) != NULL;

   MCTF_ASSERT(created, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_load_infos(base, &count, &backups), 0, cleanup);
   MCTF_ASSERT_INT_EQ(count, 0, cleanup);
   MCTF_ASSERT_PTR_NULL(backups, cleanup);
   pgmoneta_snprintf(missing, sizeof(missing), "%s/missing", base);
   MCTF_ASSERT_INT_EQ(pgmoneta_load_infos(missing, &count, &backups), 0, cleanup);
   MCTF_ASSERT_INT_EQ(count, 0, cleanup);
   MCTF_ASSERT_PTR_NULL(backups, cleanup);
   pgmoneta_snprintf(missing, sizeof(missing), "%s/missing/backup", base);
   MCTF_ASSERT_INT_EQ(pgmoneta_load_infos(missing, &count, &backups), 0, cleanup);
   MCTF_ASSERT_INT_EQ(count, 0, cleanup);
   MCTF_ASSERT_PTR_NULL(backups, cleanup);

cleanup:
   for (int i = 0; i < count; i++)
   {
      free(backups[i]);
   }
   free(backups);
   if (created)
   {
      rmdir(base);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_info_catalog_rejects_regular_file)
{
   char path[] = "/tmp/pgmoneta-catalog-file-XXXXXX";
   int fd = mkstemp(path);
   struct backup** backups = NULL;
   int count = -1;

   MCTF_ASSERT(fd >= 0, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_load_infos(path, &count, &backups), 1, cleanup);
   MCTF_ASSERT_INT_EQ(count, 0, cleanup);
   MCTF_ASSERT_PTR_NULL(backups, cleanup);

cleanup:
   for (int i = 0; i < count; i++)
   {
      free(backups[i]);
   }
   free(backups);
   if (fd >= 0)
   {
      close(fd);
      unlink(path);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_info_catalog_unreadable_preserves_wal)
{
   char base[] = "/tmp/pgmoneta-catalog-wal-XXXXXX";
   char backup_dir[MAX_PATH] = {0};
   char label_dir[MAX_PATH];
   char info[MAX_PATH];
   char wal_dir[MAX_PATH];
   char wal[MAX_PATH];
   void* saved_shmem = shmem;
   struct main_configuration* config = NULL;
   struct backup** backups = NULL;
   char** dirs = NULL;
   int count = 0;
   int directory_count = 0;
   int load_result = 0;
   int wal_result = 0;
   FILE* file = NULL;
   bool created = false;

   if (geteuid() == 0)
   {
      MCTF_SKIP("directory permissions do not constrain root");
   }
   config = calloc(1, sizeof(*config));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup);
   shmem = config;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_FATAL + 1;
   config->common.number_of_servers = 1;
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");
   created = mkdtemp(base) != NULL;
   MCTF_ASSERT(created, cleanup);
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base);
   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%s/primary/backup/", base);
   pgmoneta_snprintf(info, sizeof(info), "%s20261130000000/backup.info", backup_dir);
   pgmoneta_snprintf(wal_dir, sizeof(wal_dir), "%s/primary/wal/", base);
   pgmoneta_snprintf(wal, sizeof(wal), "%s000000010000000000000001", wal_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(wal_dir), 0, cleanup);
   pgmoneta_snprintf(label_dir, sizeof(label_dir), "%s20261130000000/", backup_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(label_dir), 0, cleanup);
   file = fopen(info, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup);
   fputs("STATUS=1\nLABEL=20261130000000\nKEEP=0\n", file);
   fclose(file);
   file = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_load_infos(backup_dir, &count, &backups), 0, cleanup);
   MCTF_ASSERT_INT_EQ(count, 1, cleanup);
   MCTF_ASSERT_STR_EQ(backups[0]->label, "20261130000000", cleanup);
   free(backups[0]);
   free(backups);
   backups = NULL;
   count = 0;
   file = fopen(wal, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup);
   fclose(file);
   file = NULL;
   MCTF_ASSERT_INT_EQ(chmod(backup_dir, 0000), 0, cleanup);
   MCTF_ASSERT_INT_EQ(pgmoneta_get_directories(backup_dir, &directory_count, &dirs), 1, cleanup);
   load_result = pgmoneta_load_infos(backup_dir, &count, &backups);
   wal_result = pgmoneta_delete_wal(0);
   MCTF_ASSERT(pgmoneta_exists(wal), cleanup, "catalog failure must not remove WAL");
   MCTF_ASSERT_INT_EQ(load_result, 1, cleanup);
   MCTF_ASSERT_INT_EQ(count, 0, cleanup);
   MCTF_ASSERT_PTR_NULL(backups, cleanup);
   MCTF_ASSERT_INT_EQ(wal_result, 1, cleanup);

cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   for (int i = 0; i < count; i++)
   {
      free(backups[i]);
   }
   free(backups);
   for (int i = 0; i < directory_count; i++)
   {
      free(dirs[i]);
   }
   free(dirs);
   if (created)
   {
      chmod(backup_dir, 0700);
      pgmoneta_delete_directory(base);
   }
   shmem = saved_shmem;
   free(config);
   MCTF_FINISH();
}

MCTF_TEST(test_info_catalog_inaccessible_parent)
{
   char base[] = "/tmp/pgmoneta-catalog-parent-XXXXXX";
   char directory[MAX_PATH];
   struct backup** backups = NULL;
   int count = 0;
   bool created = false;

   if (geteuid() == 0)
   {
      MCTF_SKIP("directory permissions do not constrain root");
   }
   created = mkdtemp(base) != NULL;
   MCTF_ASSERT(created, cleanup);
   pgmoneta_snprintf(directory, sizeof(directory), "%s/backup", base);
   MCTF_ASSERT_INT_EQ(mkdir(directory, 0700), 0, cleanup);
   MCTF_ASSERT_INT_EQ(chmod(base, 0000), 0, cleanup);
   errno = 0;
   MCTF_ASSERT(!pgmoneta_exists(directory), cleanup, "access must fail through an inaccessible parent");
   MCTF_ASSERT_INT_EQ(errno, EACCES, cleanup, "inaccessible is not missing");
   MCTF_ASSERT_INT_EQ(pgmoneta_load_infos(directory, &count, &backups), 1, cleanup);
   MCTF_ASSERT_INT_EQ(count, 0, cleanup);
   MCTF_ASSERT_PTR_NULL(backups, cleanup);

cleanup:
   for (int i = 0; i < count; i++)
   {
      free(backups[i]);
   }
   free(backups);
   if (created)
   {
      chmod(base, 0700);
      rmdir(directory);
      rmdir(base);
   }
   MCTF_FINISH();
}
