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
#include <verify.h>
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
create_mock_backup(char* label, char* lsn, int timeline, int status)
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
      fprintf(file, "START_TIMELINE=%d\n", timeline);
      fprintf(file, "PGMONETA_VERSION=0.22.0\n");
      fflush(file);
      fclose(file);
   }
   free(info_path);
   free(path);
   free(server_path);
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
   create_mock_backup("20250101000000", "0/1000", 1, 1);
   // Backup 2: 20250101010000, LSN 0/2000
   create_mock_backup("20250101010000", "0/2000", 1, 1);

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
   create_mock_backup("20250101000000", "0/1000", 1, 1);
   // Backup 2: 20250101010000, LSN 0/2000
   create_mock_backup("20250101010000", "0/2000", 1, 1);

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

MCTF_TEST(test_backup_identifier_time)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   // Backup 1: 20230101000000
   create_mock_backup("20230101000000", "0/1000", 1, 1);
   // Backup 2: 20230101020000
   create_mock_backup("20230101020000", "0/2000", 1, 1);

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

MCTF_TEST(test_backup_identifier_tli)
{
   struct art* nodes = NULL;
   char label[MAX_PATH];
   char identifier[MAX_PATH];
   int ret = 0;

   pgmoneta_art_create(&nodes);

   // Backup 1: TLI 1
   create_mock_backup("20230101000000", "0/1000", 1, 1);
   // Backup 2: TLI 2
   create_mock_backup("20230101010000", "0/2000", 2, 1);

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

/* Write a backup.info for a chain test; parent NULL leaves PARENT out */
static int
write_chain_backup(char* label, int type, char* parent)
{
   char* d = pgmoneta_get_server_backup(PRIMARY_SERVER);
   char* p = NULL;
   FILE* f = NULL;
   int ret = 1;

   p = pgmoneta_format_and_append(NULL, "%s/%s", d, label);
   pgmoneta_mkdir(p);
   p = pgmoneta_append(p, "/backup.info");
   f = fopen(p, "w");
   if (f != NULL)
   {
      fprintf(f, "LABEL=%s\nSTATUS=1\nTYPE=%d\n", label, type);
      if (parent != NULL)
      {
         fprintf(f, "PARENT=%s\n", parent);
      }
      ret = fclose(f) != 0;
   }

   free(p);
   free(d);
   return ret;
}

/* Give a backup a data file whose backup.sha512 hash does not match, so any
 * hashing of the backup records a failure */
static int
write_mismatched_sha512(char* label)
{
   char* d = pgmoneta_get_server_backup(PRIMARY_SERVER);
   char* p = NULL;
   FILE* f = NULL;
   int ret = 1;

   p = pgmoneta_format_and_append(NULL, "%s/%s/data", d, label);
   f = fopen(p, "w");
   if (f != NULL && fputs("data\n", f) >= 0 && fclose(f) == 0)
   {
      free(p);
      p = pgmoneta_format_and_append(NULL, "%s/%s/backup.sha512", d, label);
      f = fopen(p, "w");
      if (f != NULL)
      {
         fprintf(f, "%0128d *./data\n", 0);
         ret = fclose(f) != 0;
      }
   }

   free(p);
   free(d);
   return ret;
}

/* Get the chain of label as one "a,b,c" string (caller frees), or NULL */
static char*
chain_string(char* label, char* oldest, char** problem)
{
   struct deque* chain = NULL;
   struct deque_iterator* iter = NULL;
   char* str = NULL;

   if (pgmoneta_get_backup_chain(PRIMARY_SERVER, label, oldest, &chain, problem))
   {
      pgmoneta_deque_destroy(chain);
      return NULL;
   }

   if (!pgmoneta_deque_iterator_create(chain, &iter))
   {
      while (pgmoneta_deque_iterator_next(iter))
      {
         if (str != NULL)
         {
            str = pgmoneta_append_char(str, ',');
         }
         str = pgmoneta_append(str, (char*)iter->value->data);
      }
      pgmoneta_deque_iterator_destroy(iter);
   }

   pgmoneta_deque_destroy(chain);
   return str;
}

/* The chain runs from the backup to its full backup, or to oldest_label, and
 * a missing parent, a dangling incremental, a cycle or an oldest_label outside
 * the chain is an error */
MCTF_TEST(test_get_backup_chain)
{
   char* problem = NULL;
   char* str = NULL;

   cleanup_mock_backups();
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101000000", TYPE_FULL, NULL), 0, cleanup, "write full");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101010000", TYPE_INCREMENTAL, "20250101000000"), 0, cleanup, "write incremental");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101020000", TYPE_INCREMENTAL, "20250101010000"), 0, cleanup, "write incremental");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101030000", TYPE_FULL, NULL), 0, cleanup, "write other full");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250102000000", TYPE_INCREMENTAL, "20241231000000"), 0, cleanup, "write orphan");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250103000000", TYPE_INCREMENTAL, NULL), 0, cleanup, "write dangling");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250104000000", TYPE_INCREMENTAL, "20250104010000"), 0, cleanup, "write cycle");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250104010000", TYPE_INCREMENTAL, "20250104000000"), 0, cleanup, "write cycle");

   str = chain_string("20250101000000", NULL, &problem);
   MCTF_ASSERT(str != NULL && strcmp(str, "20250101000000") == 0, cleanup, "a full backup is its own chain");
   free(str);
   str = chain_string("20250101020000", NULL, &problem);
   MCTF_ASSERT(str != NULL && strcmp(str, "20250101020000,20250101010000,20250101000000") == 0, cleanup,
               "chain must run from the backup to the full backup");
   free(str);
   str = chain_string("20250101020000", "20250101010000", &problem);
   MCTF_ASSERT(str != NULL && strcmp(str, "20250101020000,20250101010000") == 0, cleanup,
               "chain must stop at oldest_label");
   free(str);
   str = NULL;
   MCTF_ASSERT_PTR_NULL(problem, cleanup, "no problem for sound chains");

   MCTF_ASSERT_PTR_NULL(chain_string("20250101020000", "20250101030000", &problem), cleanup, "oldest_label outside the chain must fail");
   MCTF_ASSERT(problem != NULL && strstr(problem, "not in the chain") != NULL, cleanup, "oldest_label outside the chain reported");
   free(problem);
   problem = NULL;

   MCTF_ASSERT_PTR_NULL(chain_string("20250102000000", NULL, &problem), cleanup, "a missing parent must fail");
   MCTF_ASSERT(problem != NULL && strstr(problem, "20241231000000 is missing") != NULL, cleanup, "missing parent reported");
   free(problem);
   problem = NULL;

   MCTF_ASSERT_PTR_NULL(chain_string("20250103000000", NULL, &problem), cleanup, "an incremental without a parent must fail");
   MCTF_ASSERT(problem != NULL && strstr(problem, "dangling") != NULL, cleanup, "dangling chain reported");
   free(problem);
   problem = NULL;

   MCTF_ASSERT_PTR_NULL(chain_string("20250104000000", NULL, &problem), cleanup, "a cyclic chain must fail");
   MCTF_ASSERT(problem != NULL && strstr(problem, "20250104000000 appears twice") != NULL, cleanup,
               "a cycle must be found at the first repeated backup");

cleanup:
   free(str);
   free(problem);
   cleanup_mock_backups();
   MCTF_FINISH();
}

/* A cyclic chain must fail before any backup in it is hashed */
MCTF_TEST_NEGATIVE(test_verify_sha512_chain_cycle)
{
   struct deque* failed = NULL;
   int ret = 0;

   cleanup_mock_backups();
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101000000", TYPE_INCREMENTAL, "20250101010000"), 0, cleanup, "write cycle");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101010000", TYPE_INCREMENTAL, "20250101000000"), 0, cleanup, "write cycle");
   MCTF_ASSERT_INT_EQ(write_mismatched_sha512("20250101000000"), 0, cleanup, "write sha512");
   MCTF_ASSERT_INT_EQ(write_mismatched_sha512("20250101010000"), 0, cleanup, "write sha512");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &failed), 0, cleanup, "deque");

   alarm(20);
   ret = pgmoneta_verify_sha512_chain(PRIMARY_SERVER, "20250101000000", true, false, failed);
   alarm(0);
   MCTF_ASSERT_INT_EQ(ret, 1, cleanup, "cyclic chain must fail");
   MCTF_ASSERT_INT_EQ((int)pgmoneta_deque_size(failed), 0, cleanup, "no backup may be hashed for a cyclic chain");

cleanup:
   alarm(0);
   pgmoneta_deque_destroy(failed);
   cleanup_mock_backups();
   MCTF_FINISH();
}

/* The root of a broken chain is an error, not a hang or an empty backup */
MCTF_TEST_NEGATIVE(test_get_backup_root_broken_chain)
{
   char* d = pgmoneta_get_server_backup(PRIMARY_SERVER);
   struct backup* bck = NULL;
   struct backup* root = NULL;

   cleanup_mock_backups();
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101000000", TYPE_INCREMENTAL, "20250101010000"), 0, cleanup, "write cycle");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101010000", TYPE_INCREMENTAL, "20250101000000"), 0, cleanup, "write cycle");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250102000000", TYPE_INCREMENTAL, "20241231000000"), 0, cleanup, "write orphan");

   MCTF_ASSERT_INT_EQ(pgmoneta_load_info(d, "20250101000000", &bck), 0, cleanup, "load cycle");
   alarm(20);
   MCTF_ASSERT_INT_EQ(pgmoneta_get_backup_root(PRIMARY_SERVER, bck, &root), 1, cleanup, "root of a cyclic chain must fail");
   alarm(0);
   MCTF_ASSERT_PTR_NULL(root, cleanup, "no root for a cyclic chain");
   free(bck);
   bck = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_load_info(d, "20250102000000", &bck), 0, cleanup, "load orphan");
   MCTF_ASSERT_INT_EQ(pgmoneta_get_backup_root(PRIMARY_SERVER, bck, &root), 1, cleanup, "root with a missing parent must fail");
   MCTF_ASSERT_PTR_NULL(root, cleanup, "no root with a missing parent");

cleanup:
   alarm(0);
   free(root);
   free(bck);
   free(d);
   cleanup_mock_backups();
   MCTF_FINISH();
}

/* Give a backup an empty backup.sha512, so retain sees it as a valid backup */
static int
write_empty_sha512(char* label)
{
   char* d = pgmoneta_get_server_backup(PRIMARY_SERVER);
   char* p = pgmoneta_format_and_append(NULL, "%s/%s/backup.sha512", d, label);
   FILE* f = p != NULL ? fopen(p, "w") : NULL;
   int ret = f == NULL || fclose(f) != 0;

   free(p);
   free(d);
   return ret;
}

static bool
is_kept(char* label)
{
   char* d = pgmoneta_get_server_backup(PRIMARY_SERVER);
   struct backup* bck = NULL;
   bool kept = false;

   if (!pgmoneta_load_info(d, label, &bck) && bck != NULL)
   {
      kept = bck->keep;
   }

   free(bck);
   free(d);
   return kept;
}

/* Retain with cascade keeps the whole chain, and on a broken or cyclic chain
 * keeps the backups that can be reached, each once, instead of hanging */
MCTF_TEST(test_retain_cascade_chain)
{
   char* labels[] = {"20250101000000", "20250101010000", "20250102010000", "20250102020000", "20250104000000", "20250104010000"};

   cleanup_mock_backups();
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101000000", TYPE_FULL, NULL), 0, cleanup, "write full");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250101010000", TYPE_INCREMENTAL, "20250101000000"), 0, cleanup, "write incremental");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250102010000", TYPE_INCREMENTAL, "20241231000000"), 0, cleanup, "write orphan");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250102020000", TYPE_INCREMENTAL, "20250102010000"), 0, cleanup, "write orphan child");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250104000000", TYPE_INCREMENTAL, "20250104010000"), 0, cleanup, "write cycle");
   MCTF_ASSERT_INT_EQ(write_chain_backup("20250104010000", TYPE_INCREMENTAL, "20250104000000"), 0, cleanup, "write cycle");
   for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++)
   {
      MCTF_ASSERT_INT_EQ(write_empty_sha512(labels[i]), 0, cleanup, "write sha512");
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_tsclient_retain("primary", "20250101010000", true, 0), 0, cleanup, "retain sound chain");
   MCTF_ASSERT(is_kept("20250101010000") && is_kept("20250101000000"), cleanup, "the whole sound chain must be kept");

   MCTF_ASSERT_INT_EQ(pgmoneta_tsclient_retain("primary", "20250102020000", true, 0), 0, cleanup, "retain chain with a missing parent");
   MCTF_ASSERT(is_kept("20250102020000") && is_kept("20250102010000"), cleanup, "the reachable backups must be kept");

   alarm(30);
   MCTF_ASSERT_INT_EQ(pgmoneta_tsclient_retain("primary", "20250104000000", true, 0), 0, cleanup, "retain cyclic chain");
   alarm(0);
   MCTF_ASSERT(is_kept("20250104000000") && is_kept("20250104010000"), cleanup, "the backups of a cycle must be kept");

   MCTF_ASSERT_INT_EQ(pgmoneta_tsclient_expunge("primary", "20250102020000", true, 0), 0, cleanup, "expunge chain with a missing parent");
   MCTF_ASSERT(!is_kept("20250102020000") && !is_kept("20250102010000"), cleanup, "the reachable backups must be released");

cleanup:
   alarm(0);
   cleanup_mock_backups();
   MCTF_FINISH();
}
