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
#include <backup.h>
#include <info.h>
#include <utils.h>
#include <mctf.h>
#include <tsclient.h>
#include <tscommon.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

static void
create_mock_backup_full(char* label, char* lsn, char* end_lsn, int timeline, int status, double elapsed)
{
   char* server_path = pgmoneta_get_server_backup(PRIMARY_SERVER);
   char* path = NULL;
   char* info_path = NULL;
   FILE* file = NULL;

   path = pgmoneta_append(path, server_path);
   path = pgmoneta_append(path, "/");
   path = pgmoneta_append(path, label);
   pgmoneta_mkdir(path);

   info_path = pgmoneta_append(info_path, path);
   info_path = pgmoneta_append(info_path, "/backup.info");
   file = fopen(info_path, "w");
   if (file)
   {
      fprintf(file, "LABEL=%s\n", label);
      fprintf(file, "STATUS=%d\n", status);
      fprintf(file, "START_WALPOS=%s\n", lsn);
      if (end_lsn != NULL)
      {
         fprintf(file, "END_WALPOS=%s\n", end_lsn);
      }
      fprintf(file, "START_TIMELINE=%d\n", timeline);
      if (elapsed >= 0)
      {
         fprintf(file, "BASEBACKUP_ELAPSED=%.4f\n", elapsed);
      }
      fprintf(file, "PGMONETA_VERSION=0.22.0\n");
      fflush(file);
      fclose(file);
   }
   free(info_path);
   free(path);
   free(server_path);
}

static void
create_mock_backup(char* label, char* lsn, int timeline, int status, double elapsed)
{
   create_mock_backup_full(label, lsn, lsn, timeline, status, elapsed);
}

static void
cleanup_mock_backups(void)
{
   char* backup_dir = pgmoneta_get_server_backup(PRIMARY_SERVER);
   if (backup_dir != NULL)
   {
      pgmoneta_delete_directory(backup_dir);
      pgmoneta_mkdir(backup_dir);
      free(backup_dir);
   }
}

MCTF_TEST_SETUP(backup_identifier)
{
   pgmoneta_test_setup();
   cleanup_mock_backups();
}

MCTF_TEST_TEARDOWN(backup_identifier)
{
   cleanup_mock_backups();
   pgmoneta_test_teardown();
}

MCTF_TEST(test_backup_identifier_lsn)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   // Setup: Create 2 backups
   // Backup 1: 20250101000000, LSN 0/1000
   create_mock_backup("20250101000000", "0/1000", 1, 1, 0);
   // Backup 2: 20250101010000, LSN 0/2000
   create_mock_backup("20250101010000", "0/2000", 1, 1, 0);

   // Test 1: Target LSN between backups (0/1500) -> Should pick Backup 1 (0/1000)
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-lsn:0/1500");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 1");
   MCTF_ASSERT_STR_EQ(label, "20250101000000", cleanup, "label mismatch 1");

   // Test 2: Target LSN after Backup 2 (0/3000) -> Should pick Backup 2 (0/2000)
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-lsn:0/3000");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 2");
   MCTF_ASSERT_STR_EQ(label, "20250101010000", cleanup, "label mismatch 2");

cleanup:
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_backup_identifier_lsn_before_first_backup)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   // Setup: Create 2 backups
   // Backup 1: 20250101000000, LSN 0/1000
   create_mock_backup("20250101000000", "0/1000", 1, 1, 0);
   // Backup 2: 20250101010000, LSN 0/2000
   create_mock_backup("20250101010000", "0/2000", 1, 1, 0);

   // Target LSN before Backup 1 (0/500) -> Should fail
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-lsn:0/500");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT(ret != 0, cleanup, "ret should adhere to logic");

cleanup:
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_backup_identifier_lsn_legacy_metadata)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   // Omit END_WALPOS to emulate old backup metadata
   create_mock_backup_full("20230101120000", "0/1000", NULL, 1, 1, 300);
   create_mock_backup_full("20250101135000", "0/2000", NULL, 1, 1, 1200);

   // Target between start LSNs -> falls back to START_WALPOS and picks older backup
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-lsn:0/1500");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 1");
   MCTF_ASSERT_STR_EQ(label, "20230101120000", cleanup, "label mismatch 1");

   // Target after both start LSNs -> picks newer backup
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-lsn:0/2500");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 2");
   MCTF_ASSERT_STR_EQ(label, "20250101135000", cleanup, "label mismatch 2");

cleanup:
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_backup_identifier_lsn_backup_finished)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   create_mock_backup_full("20230101120000", "0/1000", "0/1500", 1, 1, 300);
   // Starts 13:50, ends 14:10
   create_mock_backup_full("20250101135000", "0/2000", "0/3000", 1, 1, 1200);

   // Target before the newer backup ended -> use the older completed backup
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-lsn:0/2500");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 1");
   MCTF_ASSERT_STR_EQ(label, "20230101120000", cleanup, "label mismatch 1");

   // Target exactly at the newer backup end -> newer backup is considered complete
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-lsn:0/3000");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 2");
   MCTF_ASSERT_STR_EQ(label, "20250101135000", cleanup, "label mismatch 2");

   // Target after the newer backup ended -> use it
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-lsn:0/3500");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 3");
   MCTF_ASSERT_STR_EQ(label, "20250101135000", cleanup, "label mismatch 3");

cleanup:
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_backup_identifier_time)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   // Backup 1: 20230101000000
   create_mock_backup("20230101000000", "0/1000", 1, 1, 0);
   // Backup 2: 20230101020000
   create_mock_backup("20230101020000", "0/2000", 1, 1, 0);

   // Target Time: 2023-01-01 01:00:00 -> Should pick Backup 1
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-time:2023-01-01 01:00:00");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch");
   MCTF_ASSERT_STR_EQ(label, "20230101000000", cleanup, "label mismatch");

cleanup:
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_backup_identifier_time_backup_finished)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   create_mock_backup("20230101120000", "0/1000", 1, 1, 300);
   // Starts 13:50, runs 1200s -> finishes ~14:10
   create_mock_backup("20250101135000", "0/2000", 1, 1, 1200);

   // Target before calculated completion (14:10) -> use the older completed backup
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-time:2025-01-01 14:00:00");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 1");
   MCTF_ASSERT_STR_EQ(label, "20230101120000", cleanup, "label mismatch 1");

   // Target exactly at calculated completion -> newer backup is considered complete
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-time:2025-01-01 14:10:00");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 2");
   MCTF_ASSERT_STR_EQ(label, "20250101135000", cleanup, "label mismatch 2");

   // Target after the newer backup finished -> use it
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-time:2025-01-01 14:11:00");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 3");
   MCTF_ASSERT_STR_EQ(label, "20250101135000", cleanup, "label mismatch 3");

cleanup:
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_backup_identifier_time_legacy_metadata)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   // Omit BASEBACKUP_ELAPSED to emulate old backup metadata
   create_mock_backup("20230101000000", "0/1000", 1, 1, -1);
   create_mock_backup("20230101020000", "0/2000", 1, 1, -1);

   pgmoneta_snprintf(identifier, sizeof(identifier), "target-time:2023-01-01 01:00:00");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 1");
   MCTF_ASSERT_STR_EQ(label, "20230101000000", cleanup, "label mismatch 1");

   pgmoneta_snprintf(identifier, sizeof(identifier), "target-time:2023-01-01 03:00:00");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch 2");
   MCTF_ASSERT_STR_EQ(label, "20230101020000", cleanup, "label mismatch 2");

cleanup:
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_backup_identifier_tli)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   // Backup 1: TLI 1
   create_mock_backup("20230101000000", "0/1000", 1, 1, 0);
   // Backup 2: TLI 2
   create_mock_backup("20230101010000", "0/2000", 2, 1, 0);

   // Target TLI: 1
   pgmoneta_snprintf(identifier, sizeof(identifier), "target-tli:1");
   memset(label, 0, MAX_PATH);
   ret = pgmoneta_get_backup_identifier(PRIMARY_SERVER, identifier, nodes, label);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "ret mismatch");
   MCTF_ASSERT_STR_EQ(label, "20230101000000", cleanup, "label mismatch");

cleanup:
   if (nodes != NULL)
   {
      pgmoneta_art_destroy(nodes);
   }
   MCTF_FINISH();
}
