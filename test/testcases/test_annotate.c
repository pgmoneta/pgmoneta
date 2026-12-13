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
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <pgmoneta.h>
#include <configuration.h>
#include <info.h>
#include <mctf.h>
#include <shmem.h>
#include <tscommon.h>
#include <utils.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
setup_annotate_env(struct main_configuration** cfg_out, void** saved_shmem_out, char* base_dir, size_t base_dir_size, struct backup** bck_out)
{
   struct main_configuration* config = NULL;
   struct backup* bck = NULL;
   char tmpl[] = "/tmp/pgmoneta-annotate-XXXXXX";
   char* dir = NULL;
   char* bck_dir = NULL;

   *cfg_out = NULL;
   *saved_shmem_out = shmem;
   *bck_out = NULL;

   dir = mkdtemp(tmpl);
   if (dir == NULL)
   {
      return 1;
   }
   pgmoneta_snprintf(base_dir, base_dir_size, "%s", dir);

   config = calloc(1, sizeof(struct main_configuration));
   if (config == NULL)
   {
      return 1;
   }

   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);
   config->common.number_of_servers = 1;
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");

   shmem = config;

   bck = calloc(1, sizeof(struct backup));
   if (bck == NULL)
   {
      return 1;
   }

   pgmoneta_snprintf(bck->label, sizeof(bck->label), "20260101000000");
   bck->valid = VALID_TRUE;

   bck_dir = pgmoneta_format_and_append(NULL, "%s/primary/backup/%s", base_dir, bck->label);
   if (pgmoneta_mkdir(bck_dir))
   {
      free(bck_dir);
      free(bck);
      return 1;
   }
   free(bck_dir);

   bck_dir = pgmoneta_get_server_backup(0);
   if (pgmoneta_save_info(bck_dir, bck))
   {
      free(bck_dir);
      free(bck);
      return 1;
   }
   free(bck_dir);

   *cfg_out = config;
   *bck_out = bck;
   return 0;
}

static void
teardown_annotate_env(struct main_configuration* config, void* saved_shmem, const char* base_dir, struct backup* bck)
{
   free(bck);
   shmem = saved_shmem;
   free(config);
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory((char*)base_dir);
   }
}

MCTF_TEST(test_annotate_add_update_remove)
{
   struct main_configuration* config = NULL;
   void* saved_shmem = NULL;
   char base_dir[MAX_PATH] = {0};
   struct backup* bck = NULL;
   struct backup* reloaded = NULL;
   char* bck_dir = NULL;

   pgmoneta_test_setup();
   MCTF_ASSERT(setup_annotate_env(&config, &saved_shmem, base_dir, sizeof(base_dir), &bck) == 0, cleanup, "setup failed");

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k1", "v1") == 0, cleanup, "add k1 failed");
   MCTF_ASSERT_STR_EQ(bck->comments, "k1|v1", cleanup, "unexpected comments after add k1");

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k2", "v2") == 0, cleanup, "add k2 failed");
   MCTF_ASSERT_STR_EQ(bck->comments, "k1|v1,k2|v2", cleanup, "unexpected comments after add k2");

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "update", "k2", "v2_new") == 0, cleanup, "update k2 failed");
   MCTF_ASSERT_STR_EQ(bck->comments, "k1|v1,k2|v2_new", cleanup, "update k2 corrupted comments");

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "update", "k1", "v1_new") == 0, cleanup, "update k1 failed");
   MCTF_ASSERT_STR_EQ(bck->comments, "k1|v1_new,k2|v2_new", cleanup, "update k1 corrupted comments");

   bck_dir = pgmoneta_get_server_backup(0);
   MCTF_ASSERT(pgmoneta_load_info(bck_dir, bck->label, &reloaded) == 0, cleanup, "reload failed");
   MCTF_ASSERT_STR_EQ(reloaded->comments, "k1|v1_new,k2|v2_new", cleanup, "persisted comments mismatch");
   free(reloaded);
   reloaded = NULL;

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "remove", "k1", NULL) == 0, cleanup, "remove k1 failed");
   MCTF_ASSERT_STR_EQ(bck->comments, "k2|v2_new", cleanup, "unexpected comments after remove k1");

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "remove", "k2", NULL) == 0, cleanup, "remove k2 failed");
   MCTF_ASSERT_STR_EQ(bck->comments, "", cleanup, "unexpected comments after remove k2");

cleanup:
   free(bck_dir);
   free(reloaded);
   teardown_annotate_env(config, saved_shmem, base_dir, bck);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_annotate_errors)
{
   struct main_configuration* config = NULL;
   void* saved_shmem = NULL;
   char base_dir[MAX_PATH] = {0};
   struct backup* bck = NULL;

   pgmoneta_test_setup();
   MCTF_ASSERT(setup_annotate_env(&config, &saved_shmem, base_dir, sizeof(base_dir), &bck) == 0, cleanup, "setup failed");

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, NULL, "add", "k1", "v1") != 0, cleanup, "NULL backup should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, NULL, "k1", "v1") != 0, cleanup, "NULL action should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", NULL, "v1") != 0, cleanup, "NULL key should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "", "v1") != 0, cleanup, "empty key should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k1", NULL) != 0, cleanup, "NULL comment on add should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "unknown", "k1", "v1") != 0, cleanup, "unknown action should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k,1", "v1") != 0, cleanup, "comma in key should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k|1", "v1") != 0, cleanup, "pipe in key should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k1", "v,1") != 0, cleanup, "comma in comment should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "update", "k1", "v1") != 0, cleanup, "update on empty should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "remove", "k1", NULL) != 0, cleanup, "remove on empty should fail");

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k1", "v1") == 0, cleanup, "initial add failed");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k1", "v2") != 0, cleanup, "duplicate add should fail");
   MCTF_ASSERT_STR_EQ(bck->comments, "k1|v1", cleanup, "duplicate add mutated comments");

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "update", "missing", "v2") != 0, cleanup, "update missing key should fail");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "remove", "missing", NULL) != 0, cleanup, "remove missing key should fail");
   MCTF_ASSERT_STR_EQ(bck->comments, "k1|v1", cleanup, "failed actions mutated comments");

cleanup:
   teardown_annotate_env(config, saved_shmem, base_dir, bck);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_annotate_malformed_and_overflow)
{
   struct main_configuration* config = NULL;
   void* saved_shmem = NULL;
   char base_dir[MAX_PATH] = {0};
   struct backup* bck = NULL;
   char long_comment[MAX_COMMENT + 64];

   pgmoneta_test_setup();
   MCTF_ASSERT(setup_annotate_env(&config, &saved_shmem, base_dir, sizeof(base_dir), &bck) == 0, cleanup, "setup failed");

   /* Malformed entry lacking '|' must fail cleanly instead of dereferencing NULL */
   pgmoneta_snprintf(bck->comments, sizeof(bck->comments), "malformed_entry");
   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k1", "v1") != 0, cleanup, "malformed comment should fail");
   MCTF_ASSERT_STR_EQ(bck->comments, "malformed_entry", cleanup, "malformed failure mutated comments");

   /* Oversized annotation must fail cleanly without overflowing backup->comments */
   memset(bck->comments, 0, sizeof(bck->comments));
   memset(long_comment, 'a', sizeof(long_comment) - 1);
   long_comment[sizeof(long_comment) - 1] = '\0';

   MCTF_ASSERT(pgmoneta_update_info_annotate(0, bck, "add", "k1", long_comment) != 0, cleanup, "oversized comment should fail");
   MCTF_ASSERT_STR_EQ(bck->comments, "", cleanup, "oversized comment mutated comments");

cleanup:
   teardown_annotate_env(config, saved_shmem, base_dir, bck);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
