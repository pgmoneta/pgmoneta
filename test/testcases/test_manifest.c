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
#include <manifest.h>
#include <mctf.h>
#include <tscommon.h>
#include <utils.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

MCTF_TEST(test_manifest_compare_basic)
{
   char old_path[MAX_PATH];
   char new_path[MAX_PATH];
   FILE* f_old = NULL;
   FILE* f_new = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(old_path, sizeof(old_path), "%s/manifest_old_%d.csv", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(new_path, sizeof(new_path), "%s/manifest_new_%d.csv", pgmoneta_get_tmpdir(), getpid());

   f_old = fopen(old_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_old, cleanup, "Failed to create old manifest file");
   fprintf(f_old, "base/1/1234,hash_old_1\n");
   fprintf(f_old, "base/1/1235,hash_shared\n");
   fprintf(f_old, "base/1/1236,hash_to_change\n");
   fclose(f_old);
   f_old = NULL;

   f_new = fopen(new_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_new, cleanup, "Failed to create new manifest file");
   fprintf(f_new, "base/1/1235,hash_shared\n");
   fprintf(f_new, "base/1/1236,hash_changed\n");
   fprintf(f_new, "base/1/1237,hash_new\n");
   fclose(f_new);
   f_new = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_path, new_path, &deleted, &changed, &added), 0, cleanup,
                      "pgmoneta_compare_manifests failed");

   MCTF_ASSERT_PTR_NONNULL(deleted, cleanup, "deleted tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(changed, cleanup, "changed tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(added, cleanup, "added tree is NULL");

   /* base/1/1234 was deleted */
   MCTF_ASSERT(pgmoneta_art_contains_key(deleted, "base/1/1234"), cleanup,
               "deleted tree missing base/1/1234");
   MCTF_ASSERT(!pgmoneta_art_contains_key(deleted, "base/1/1235"), cleanup,
               "deleted tree should not contain shared file");

   /* base/1/1236 was changed, plus backup_manifest */
   MCTF_ASSERT(pgmoneta_art_contains_key(changed, "base/1/1236"), cleanup,
               "changed tree missing base/1/1236");
   MCTF_ASSERT(pgmoneta_art_contains_key(changed, "backup_manifest"), cleanup,
               "changed tree missing backup_manifest");

   /* base/1/1237 was added */
   MCTF_ASSERT(pgmoneta_art_contains_key(added, "base/1/1237"), cleanup,
               "added tree missing base/1/1237");

cleanup:
   if (f_old != NULL)
   {
      fclose(f_old);
   }
   if (f_new != NULL)
   {
      fclose(f_new);
   }
   unlink(old_path);
   unlink(new_path);
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_compare_identical)
{
   char old_path[MAX_PATH];
   char new_path[MAX_PATH];
   FILE* f_old = NULL;
   FILE* f_new = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(old_path, sizeof(old_path), "%s/manifest_ident_old_%d.csv", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(new_path, sizeof(new_path), "%s/manifest_ident_new_%d.csv", pgmoneta_get_tmpdir(), getpid());

   f_old = fopen(old_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_old, cleanup, "Failed to create identical old manifest file");
   fprintf(f_old, "base/1/1235,hash_shared\n");
   fclose(f_old);
   f_old = NULL;

   f_new = fopen(new_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_new, cleanup, "Failed to create identical new manifest file");
   fprintf(f_new, "base/1/1235,hash_shared\n");
   fclose(f_new);
   f_new = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_path, new_path, &deleted, &changed, &added), 0, cleanup,
                      "pgmoneta_compare_manifests failed on identical manifests");

   MCTF_ASSERT_PTR_NONNULL(deleted, cleanup, "deleted tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(changed, cleanup, "changed tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(added, cleanup, "added tree is NULL");

   MCTF_ASSERT_INT_EQ(deleted->size, 0, cleanup, "deleted size should be 0");
   MCTF_ASSERT_INT_EQ(changed->size, 0, cleanup, "changed size should be 0");
   MCTF_ASSERT_INT_EQ(added->size, 0, cleanup, "added size should be 0");

cleanup:
   if (f_old != NULL)
   {
      fclose(f_old);
   }
   if (f_new != NULL)
   {
      fclose(f_new);
   }
   unlink(old_path);
   unlink(new_path);
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_compare_multiple_chunks)
{
   char old_path[MAX_PATH] = {0};
   char new_path[MAX_PATH] = {0};
   char last_path[MAX_PATH] = {0};
   FILE* f_old = NULL;
   FILE* f_new = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(old_path, sizeof(old_path), "%s/manifest_multi_old_%d.csv", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(new_path, sizeof(new_path), "%s/manifest_multi_new_%d.csv", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(last_path, sizeof(last_path), "base/1/%d", MANIFEST_CHUNK_SIZE + 1);

   f_old = fopen(old_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_old, cleanup, "Failed to create old multi-chunk manifest");
   fprintf(f_old, "base/1/1,hash_shared\n");
   fclose(f_old);
   f_old = NULL;

   f_new = fopen(new_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_new, cleanup, "Failed to create new multi-chunk manifest");
   for (int i = 1; i <= MANIFEST_CHUNK_SIZE + 1; i++)
   {
      fprintf(f_new, "base/1/%d,%s\n", i, i == 1 ? "hash_shared" : "hash_added");
   }
   fclose(f_new);
   f_new = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_path, new_path, &deleted, &changed, &added), 0, cleanup,
                      "pgmoneta_compare_manifests failed across chunk boundary");

   MCTF_ASSERT_PTR_NONNULL(deleted, cleanup, "deleted tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(changed, cleanup, "changed tree is NULL");
   MCTF_ASSERT_PTR_NONNULL(added, cleanup, "added tree is NULL");
   MCTF_ASSERT_INT_EQ(deleted->size, 0, cleanup, "deleted size should be 0");
   MCTF_ASSERT_INT_EQ(changed->size, 1, cleanup, "changed tree should contain only backup_manifest");
   MCTF_ASSERT_INT_EQ(added->size, MANIFEST_CHUNK_SIZE, cleanup, "added tree size should match the extra manifest rows");
   MCTF_ASSERT(pgmoneta_art_contains_key(added, last_path), cleanup,
               "added tree missing the last row after the chunk boundary");

cleanup:
   if (f_old != NULL)
   {
      fclose(f_old);
   }
   if (f_new != NULL)
   {
      fclose(f_new);
   }
   if (old_path[0] != '\0')
   {
      unlink(old_path);
   }
   if (new_path[0] != '\0')
   {
      unlink(new_path);
   }
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_manifest_compare_invalid_paths)
{
   char old_path[MAX_PATH] = {0};
   FILE* f_old = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;

   pgmoneta_test_setup();

   pgmoneta_snprintf(old_path, sizeof(old_path), "%s/manifest_error_%d.csv", pgmoneta_get_tmpdir(), getpid());
   f_old = fopen(old_path, "w");
   MCTF_ASSERT_PTR_NONNULL(f_old, cleanup, "Failed to create old manifest for error-path test");
   fprintf(f_old, "base/1/1234,hash_old\n");
   fclose(f_old);
   f_old = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_compare_manifests(old_path,
                                                 "/nonexistent/manifest2.csv",
                                                 &deleted, &changed, &added),
                      1, cleanup,
                      "pgmoneta_compare_manifests should fail for nonexistent paths");

   MCTF_ASSERT_PTR_NULL(deleted, cleanup, "deleted should be NULL on error");
   MCTF_ASSERT_PTR_NULL(changed, cleanup, "changed should be NULL on error");
   MCTF_ASSERT_PTR_NULL(added, cleanup, "added should be NULL on error");

cleanup:
   if (f_old != NULL)
   {
      fclose(f_old);
   }
   if (old_path[0] != '\0')
   {
      unlink(old_path);
   }
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_wal_ranges)
{
   struct json* ranges = NULL;
   struct json_iterator* iter = NULL;
   struct json* range = NULL;
   char history[MAX_PATH];
   FILE* file = NULL;

   pgmoneta_test_setup();
   snprintf(history, sizeof(history), "%s/manifest_history_%d", pgmoneta_get_tmpdir(), getpid());
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_build_wal_ranges("0/100", "0/300", 1, 1, NULL, &ranges), 0, cleanup, "same timeline range failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(ranges), 1, cleanup, "expected one range");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_iterator_create(ranges, &iter), 0, cleanup, "iterator failed");
   MCTF_ASSERT(pgmoneta_json_iterator_next(iter), cleanup, "missing range");
   range = (struct json*)pgmoneta_value_data(iter->value);
   MCTF_ASSERT(pgmoneta_compare_string((char*)pgmoneta_json_get(range, "Start-LSN"), "0/100"), cleanup, "start LSN changed");
   MCTF_ASSERT(pgmoneta_compare_string((char*)pgmoneta_json_get(range, "End-LSN"), "0/300"), cleanup, "end LSN changed");
   pgmoneta_json_iterator_destroy(iter);
   iter = NULL;
   pgmoneta_json_destroy(ranges);
   ranges = NULL;
   file = fopen(history, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "history open failed");
   fprintf(file, "1\t0/00000200\ttest promotion\n");
   fclose(file);
   file = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_build_wal_ranges("0/100", "0/300", 1, 2, history, &ranges), 0, cleanup, "history range failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(ranges), 2, cleanup, "expected two ranges");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_iterator_create(ranges, &iter), 0, cleanup, "iterator failed");
   MCTF_ASSERT(pgmoneta_json_iterator_next(iter), cleanup, "missing first range");
   range = (struct json*)pgmoneta_value_data(iter->value);
   MCTF_ASSERT_INT_EQ(pgmoneta_json_get(range, "Timeline"), 1, cleanup, "first timeline changed");
   MCTF_ASSERT(pgmoneta_compare_string((char*)pgmoneta_json_get(range, "End-LSN"), "0/00000200"), cleanup, "switch LSN changed");
   MCTF_ASSERT(pgmoneta_json_iterator_next(iter), cleanup, "missing second range");
   range = (struct json*)pgmoneta_value_data(iter->value);
   MCTF_ASSERT_INT_EQ(pgmoneta_json_get(range, "Timeline"), 2, cleanup, "second timeline changed");
   MCTF_ASSERT(pgmoneta_compare_string((char*)pgmoneta_json_get(range, "Start-LSN"), "0/00000200"), cleanup, "switch LSN changed");
cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   unlink(history);
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_json_destroy(ranges);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_manifest_add_file)
{
   struct json* files = NULL;
   struct json* references = NULL;
   struct json* file = NULL;
   struct json* borrowed = NULL;
   struct csv_writer* writer = NULL;
   FILE* input = NULL;
   char path[MAX_PATH];
   char line[64];

   pgmoneta_test_setup();
   snprintf(path, sizeof(path), "%s/manifest_add_%d.csv", pgmoneta_get_tmpdir(), getpid());
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&files), 0, cleanup, "files allocation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&references), 0, cleanup, "references allocation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_create(&file), 0, cleanup, "file allocation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_put(file, MANIFEST_FILE_KEY_PATH, (uintptr_t)"base/1/file", ValueString), 0, cleanup, "path insertion failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_put(file, MANIFEST_FILE_KEY_CHECKSUM, (uintptr_t)"checksum", ValueString), 0, cleanup, "checksum insertion failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_csv_writer_init(path, &writer), 0, cleanup, "writer failed");
   borrowed = file;
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_add_file(files, file, writer, false), 0, cleanup, "owned file failed");
   file = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_add_file(references, borrowed, writer, true), 0, cleanup, "referenced file failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(files), 1, cleanup, "owned file missing");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(references), 1, cleanup, "referenced file missing");
   pgmoneta_csv_writer_destroy(writer);
   writer = NULL;
   input = fopen(path, "r");
   MCTF_ASSERT_PTR_NONNULL(input, cleanup, "CSV read failed");
   for (size_t i = 0; i < 2; i++)
   {
      MCTF_ASSERT_PTR_NONNULL(fgets(line, sizeof(line), input), cleanup, "CSV row missing");
      MCTF_ASSERT(pgmoneta_compare_string(line, "base/1/file,checksum\n"), cleanup, "CSV row changed");
   }
cleanup:
   if (input != NULL)
   {
      fclose(input);
   }
   if (writer != NULL)
   {
      pgmoneta_csv_writer_destroy(writer);
   }
   unlink(path);
   pgmoneta_json_destroy(file);
   pgmoneta_json_destroy(references);
   pgmoneta_json_destroy(files);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_manifest_wal_ranges_missing_history)
{
   struct json* ranges = NULL;

   pgmoneta_test_setup();
   MCTF_ASSERT_INT_EQ(pgmoneta_manifest_build_wal_ranges("0/100", "0/300", 1, 2, NULL, &ranges), 1, cleanup, "missing history accepted");
   MCTF_ASSERT_PTR_NULL(ranges, cleanup, "failed range was published");
cleanup:
   pgmoneta_json_destroy(ranges);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
