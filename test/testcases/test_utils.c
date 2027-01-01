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
#include <tar.h>
#include <aes.h>
#include <configuration.h>
#include <extraction.h>
#include <logging.h>
#include <management.h>
#include <mctf.h>
#include <shmem.h>
#include <status.h>
#include <tscommon.h>
#include <utils.h>

#include <netinet/in.h>
#include <arpa/inet.h>
#include <limits.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <deque.h>
#include <message.h>
#include <ev.h>

// Forward declaration - will be available in utils.h after rebase
unsigned long pgmoneta_calculate_wal_size(char* directory, char* start);

MCTF_TEST_SETUP(utils)
{
   pgmoneta_test_config_save();
   pgmoneta_memory_init();
}

MCTF_TEST_TEARDOWN(utils)
{
   pgmoneta_memory_destroy();
   pgmoneta_test_config_restore();
}

MCTF_TEST(test_resolve_path_trailing_env_var)
{
   char* resolved = NULL;
   char* env_key = "PGMONETA_TEST_PATH_KEY";
   char* env_value = "PGMONETA_TEST_PATH_VALUE";
   char* expected = "/pgmoneta/PGMONETA_TEST_PATH_VALUE";
   int result;

   setenv(env_key, env_value, 1);

   result = pgmoneta_resolve_path("/pgmoneta/$PGMONETA_TEST_PATH_KEY", &resolved);
   MCTF_ASSERT_INT_EQ(result, 0, cleanup, "resolve_path failed");
   MCTF_ASSERT_PTR_NONNULL(resolved, cleanup, "resolved path is null");
   MCTF_ASSERT_STR_EQ(resolved, expected, cleanup, "resolved path mismatch");

cleanup:
   unsetenv(env_key);
   if (resolved != NULL)
   {
      free(resolved);
      resolved = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_calculate_wal_size)
{
   char wal_dir[] = "test_wal_size_dir";
   char w1[] = "test_wal_size_dir/000000010000000000000001";
   char w2_real[] = "test_wal_size_dir/000000010000000000000002";
   char w3[] = "test_wal_size_dir/000000010000000000000003";
   FILE* f1 = NULL;
   FILE* f2 = NULL;
   FILE* f3 = NULL;
   unsigned long size = 0;

   pgmoneta_mkdir(wal_dir);

   f1 = fopen(w1, "w");
   MCTF_ASSERT_PTR_NONNULL(f1, cleanup, "failed to open w1");
   fprintf(f1, "1234567890");
   fflush(f1);
   fclose(f1); // 10 bytes
   f1 = NULL;

   f2 = fopen(w2_real, "w");
   MCTF_ASSERT_PTR_NONNULL(f2, cleanup, "failed to open w2_real");
   fprintf(f2, "12345678901234567890");
   fflush(f2);
   fclose(f2); // 20 bytes
   f2 = NULL;

   f3 = fopen(w3, "w");
   MCTF_ASSERT_PTR_NONNULL(f3, cleanup, "failed to open w3");
   fprintf(f3, "123456789012345678901234567890");
   fflush(f3);
   fclose(f3); // 30 bytes
   f3 = NULL;

   size = pgmoneta_calculate_wal_size(wal_dir, "000000010000000000000002");
   // Should include w2 and w3. 20 + 30 = 50.
   MCTF_ASSERT_INT_EQ(size, 50, cleanup, "wal size calculation mismatch");

cleanup:
   if (f1 != NULL)
   {
      fclose(f1);
      f1 = NULL;
   }
   if (f2 != NULL)
   {
      fclose(f2);
      f2 = NULL;
   }
   if (f3 != NULL)
   {
      fclose(f3);
      f3 = NULL;
   }
   pgmoneta_delete_directory(wal_dir);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_starts_with)
{
   MCTF_ASSERT(pgmoneta_starts_with("hello world", "hello"), cleanup, "starts_with positive case 1 failed");
   MCTF_ASSERT(pgmoneta_starts_with("hello", "hello"), cleanup, "starts_with positive case 2 failed");
   MCTF_ASSERT(!pgmoneta_starts_with("hello world", "world"), cleanup, "starts_with negative case 1 failed");
   MCTF_ASSERT(!pgmoneta_starts_with("hello", "hello world"), cleanup, "starts_with negative case 2 failed");
   MCTF_ASSERT(!pgmoneta_starts_with(NULL, "hello"), cleanup, "starts_with NULL case 1 failed");
   MCTF_ASSERT(!pgmoneta_starts_with("hello", NULL), cleanup, "starts_with NULL case 2 failed");
   MCTF_ASSERT(!pgmoneta_starts_with(NULL, NULL), cleanup, "starts_with NULL case 3 failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_ends_with)
{
   MCTF_ASSERT(pgmoneta_ends_with("hello world", "world"), cleanup, "ends_with positive case 1 failed");
   MCTF_ASSERT(pgmoneta_ends_with("world", "world"), cleanup, "ends_with positive case 2 failed");
   MCTF_ASSERT(!pgmoneta_ends_with("hello world", "hello"), cleanup, "ends_with negative case 1 failed");
   MCTF_ASSERT(!pgmoneta_ends_with("world", "hello world"), cleanup, "ends_with negative case 2 failed");
   MCTF_ASSERT(!pgmoneta_ends_with(NULL, "world"), cleanup, "ends_with NULL case 1 failed");
   MCTF_ASSERT(!pgmoneta_ends_with("world", NULL), cleanup, "ends_with NULL case 2 failed");
   MCTF_ASSERT(!pgmoneta_ends_with(NULL, NULL), cleanup, "ends_with NULL case 3 failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_has_suffix)
{
   bool out = false;

   MCTF_ASSERT(pgmoneta_has_suffix("base/1/112.zstd", ".zstd", &out) == 0 && out, cleanup, "has_suffix positive case 1 failed");
   MCTF_ASSERT(pgmoneta_has_suffix("base/1/112.zstd.aes", ".zstd.aes", &out) == 0 && out, cleanup, "has_suffix positive case 2 failed");
   MCTF_ASSERT(pgmoneta_has_suffix("base/1/112", ".zstd", &out) == 0 && !out, cleanup, "has_suffix negative case failed");
   MCTF_ASSERT(pgmoneta_has_suffix("base/1/112", "", &out) == 0 && !out, cleanup, "has_suffix empty suffix case failed");
   MCTF_ASSERT(pgmoneta_has_suffix("base/1/112", NULL, &out) == 0 && !out, cleanup, "has_suffix NULL suffix case failed");
   MCTF_ASSERT(pgmoneta_has_suffix(NULL, ".zstd", &out) == 1 && !out, cleanup, "has_suffix NULL string case failed");
   MCTF_ASSERT(pgmoneta_has_suffix("base/1/112.zstd", ".zstd", NULL) == 1, cleanup, "has_suffix NULL out case failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_contains)
{
   MCTF_ASSERT(pgmoneta_contains("hello world", "lo wo"), cleanup, "contains positive case 1 failed");
   MCTF_ASSERT(pgmoneta_contains("hello", "he"), cleanup, "contains positive case 2 failed");
   MCTF_ASSERT(!pgmoneta_contains("hello world", "z"), cleanup, "contains negative case 1 failed");
   MCTF_ASSERT(!pgmoneta_contains(NULL, "hello"), cleanup, "contains NULL case 1 failed");
   MCTF_ASSERT(!pgmoneta_contains("hello", NULL), cleanup, "contains NULL case 2 failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_is_safe_label)
{
   MCTF_ASSERT(pgmoneta_is_safe_label("20260316000957"), cleanup, "timestamp label should be safe");
   MCTF_ASSERT(!pgmoneta_is_safe_label(NULL), cleanup, "NULL label should be rejected");
   MCTF_ASSERT(!pgmoneta_is_safe_label(""), cleanup, "empty label should be rejected");
   MCTF_ASSERT(!pgmoneta_is_safe_label("primary/backup"), cleanup, "slash should be rejected");
   MCTF_ASSERT(!pgmoneta_is_safe_label(".."), cleanup, "dot segments should be rejected");
   MCTF_ASSERT(!pgmoneta_is_safe_label("foo.bar"), cleanup, "dot in label should be rejected");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_compare_string)
{
   MCTF_ASSERT(pgmoneta_compare_string("abc", "abc"), cleanup, "compare_string positive case failed");
   MCTF_ASSERT(!pgmoneta_compare_string("abc", "ABC"), cleanup, "compare_string case sensitive failed");
   MCTF_ASSERT(!pgmoneta_compare_string("abc", "def"), cleanup, "compare_string negative case failed");
   MCTF_ASSERT(!pgmoneta_compare_string(NULL, "abc"), cleanup, "compare_string NULL case 1 failed");
   MCTF_ASSERT(!pgmoneta_compare_string("abc", NULL), cleanup, "compare_string NULL case 2 failed");
   MCTF_ASSERT(pgmoneta_compare_string(NULL, NULL), cleanup, "compare_string NULL case 3 failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_atoi)
{
   MCTF_ASSERT_INT_EQ(pgmoneta_atoi("123"), 123, cleanup, "atoi positive failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_atoi("-123"), -123, cleanup, "atoi negative failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_atoi("0"), 0, cleanup, "atoi zero failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_atoi(NULL), 0, cleanup, "atoi NULL failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_is_number)
{
   MCTF_ASSERT(pgmoneta_is_number("123", 10), cleanup, "is_number positive base10 failed");
   MCTF_ASSERT(pgmoneta_is_number("-123", 10), cleanup, "is_number negative base10 failed");
   MCTF_ASSERT(!pgmoneta_is_number("12a", 10), cleanup, "is_number invalid base10 failed");
   MCTF_ASSERT(!pgmoneta_is_number("abc", 10), cleanup, "is_number invalid base10 2 failed");
   MCTF_ASSERT(pgmoneta_is_number("1A", 16), cleanup, "is_number positive base16 failed");
   MCTF_ASSERT(!pgmoneta_is_number("1Z", 16), cleanup, "is_number invalid base16 failed");
   MCTF_ASSERT(!pgmoneta_is_number(NULL, 10), cleanup, "is_number NULL failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_string_to_uint64_negative)
{
   char* inputs[] = {"-1", "-42", " -1", "\t\n-42", "-18446744073709551615", "-0"};

   for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++)
   {
      for (int strict = 0; strict <= 1; strict++)
      {
         uint64_t number = 123;
         MCTF_ASSERT(pgmoneta_string_to_uint64(inputs[i], strict, &number) != 0,
                     cleanup, "negative unsigned input must be rejected");
         MCTF_ASSERT(number == 123, cleanup, "failed conversion must not overwrite the output");
      }
   }

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_string_to_uint64_valid)
{
   struct
   {
      char* input;
      bool strict;
      uint64_t expected;
   } cases[] = {
      {"0", true, 0},
      {"18446744073709551615", true, UINT64_MAX},
      {" +42", true, 42},
      {"\t42", true, 42},
      {"16.4", false, 16},
      {"42-1", false, 42}};

   for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
   {
      uint64_t number = 0;
      MCTF_ASSERT(pgmoneta_string_to_uint64(cases[i].input, cases[i].strict, &number) == 0,
                  cleanup, "valid unsigned input must be accepted");
      MCTF_ASSERT(number == cases[i].expected, cleanup, "unexpected unsigned value");
   }

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_base64)
{
   char* original = "hello world";
   char* encoded = NULL;
   char* decoded = NULL;
   size_t encoded_length = 0;
   size_t decoded_length = 0;
   size_t original_length = strlen(original);

   MCTF_ASSERT_INT_EQ(pgmoneta_base64_encode(original, original_length, &encoded, &encoded_length), 0, cleanup, "base64_encode failed");
   MCTF_ASSERT_PTR_NONNULL(encoded, cleanup, "encoded is null");
   MCTF_ASSERT(encoded_length > 0, cleanup, "encoded_length should be > 0");

   MCTF_ASSERT_INT_EQ(pgmoneta_base64_decode(encoded, encoded_length, (void**)&decoded, &decoded_length), 0, cleanup, "base64_decode failed");
   MCTF_ASSERT_PTR_NONNULL(decoded, cleanup, "decoded is null");
   MCTF_ASSERT_INT_EQ(decoded_length, original_length, cleanup, "decoded_length mismatch");
   MCTF_ASSERT(memcmp(decoded, original, original_length) == 0, cleanup, "decoded content mismatch");

cleanup:
   if (encoded != NULL)
   {
      free(encoded);
      encoded = NULL;
   }
   if (decoded != NULL)
   {
      free(decoded);
      decoded = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_is_incremental_path)
{
   MCTF_ASSERT(pgmoneta_is_incremental_path("/path/to/backup/INCREMENTAL.20231026120000-20231026110000"), cleanup, "is_incremental_path positive failed");
   MCTF_ASSERT(!pgmoneta_is_incremental_path("/path/to/backup/20231026120000"), cleanup, "is_incremental_path negative 1 failed");
   MCTF_ASSERT(!pgmoneta_is_incremental_path("/path/to/backup"), cleanup, "is_incremental_path negative 2 failed");
   MCTF_ASSERT(!pgmoneta_is_incremental_path(NULL), cleanup, "is_incremental_path NULL failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_strip_extension)
{
   char* name = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_strip_extension("backup.tar", &name), 0, cleanup,
                      "strip_extension failed");
   MCTF_ASSERT_STR_EQ(name, "backup", cleanup, "extension not stripped");
   free(name);
   name = NULL;

   /* Only the last extension goes. */
   MCTF_ASSERT_INT_EQ(pgmoneta_strip_extension("backup.tar.zstd", &name), 0, cleanup,
                      "strip_extension failed");
   MCTF_ASSERT_STR_EQ(name, "backup.tar", cleanup, "stripped more than one extension");
   free(name);
   name = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_strip_extension("/path/to/backup.tar", &name), 0, cleanup,
                      "strip_extension failed");
   MCTF_ASSERT_STR_EQ(name, "/path/to/backup", cleanup, "extension not stripped from a path");
   free(name);
   name = NULL;

   /* A file with no extension keeps its name, even when a directory in the
      path contains a dot. */
   MCTF_ASSERT_INT_EQ(pgmoneta_strip_extension("no_extension", &name), 0, cleanup,
                      "strip_extension failed");
   MCTF_ASSERT_STR_EQ(name, "no_extension", cleanup, "name changed without an extension");
   free(name);
   name = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_strip_extension("/mnt/backups.old/pgmoneta/000001", &name), 0,
                      cleanup, "strip_extension failed");
   MCTF_ASSERT_STR_EQ(name, "/mnt/backups.old/pgmoneta/000001", cleanup,
                      "a dot in a directory was treated as an extension");
   free(name);
   name = NULL;

   /* A real extension is still stripped when the path also has a dotted
      directory. */
   MCTF_ASSERT_INT_EQ(pgmoneta_strip_extension("/mnt/backups.old/wal/000001.aes", &name), 0,
                      cleanup, "strip_extension failed");
   MCTF_ASSERT_STR_EQ(name, "/mnt/backups.old/wal/000001", cleanup,
                      "extension not stripped below a dotted directory");

cleanup:
   free(name);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_get_parent_dir)
{
   char* parent = NULL;

   parent = pgmoneta_get_parent_dir("/a/b/c");
   MCTF_ASSERT_PTR_NONNULL(parent, cleanup, "parent dir is null");
   MCTF_ASSERT_STR_EQ(parent, "/a/b", cleanup, "parent dir mismatch 1");
   free(parent);
   parent = NULL;

   parent = pgmoneta_get_parent_dir("/a");
   MCTF_ASSERT_PTR_NONNULL(parent, cleanup, "parent dir is null");
   MCTF_ASSERT_STR_EQ(parent, "/", cleanup, "parent dir mismatch 2");
   free(parent);
   parent = NULL;

   parent = pgmoneta_get_parent_dir("/");
   MCTF_ASSERT_PTR_NONNULL(parent, cleanup, "parent dir is null");
   MCTF_ASSERT_STR_EQ(parent, "/", cleanup, "parent dir mismatch 3");
   free(parent);
   parent = NULL;

   parent = pgmoneta_get_parent_dir("a");
   MCTF_ASSERT_PTR_NONNULL(parent, cleanup, "parent dir is null");
   MCTF_ASSERT_STR_EQ(parent, ".", cleanup, "parent dir mismatch 4");
   free(parent);
   parent = NULL;

   parent = pgmoneta_get_parent_dir(NULL);
   MCTF_ASSERT_PTR_NULL(parent, cleanup, "parent dir should be null for NULL input");

cleanup:
   if (parent != NULL)
   {
      free(parent);
      parent = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_serialization)
{
   void* data = NULL;
   void* ptr = NULL;
   signed char b = 'a';
   uint8_t u8 = 10;
   int16_t i16 = -20;
   uint16_t u16 = 30;
   int32_t i32 = -400;
   uint32_t u32 = 500;
   int64_t i64 = -6000;
   uint64_t u64 = 7000;
   bool bo = true;
   char* s = "hello";

   data = malloc(1024);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "malloc failed");
   memset(data, 0, 1024);
   ptr = data;

   pgmoneta_write_byte(ptr, b);
   ptr += 1;
   pgmoneta_write_uint8(ptr, u8);
   ptr += 1;
   pgmoneta_write_int16(ptr, i16);
   ptr += 2;
   pgmoneta_write_uint16(ptr, u16);
   ptr += 2;
   pgmoneta_write_int32(ptr, i32);
   ptr += 4;
   pgmoneta_write_uint32(ptr, u32);
   ptr += 4;
   pgmoneta_write_int64(ptr, i64);
   ptr += 8;
   pgmoneta_write_uint64(ptr, u64);
   ptr += 8;
   pgmoneta_write_bool(ptr, bo);
   ptr += 1;
   pgmoneta_write_string(ptr, s);

   ptr = data;
   MCTF_ASSERT_INT_EQ(pgmoneta_read_byte(ptr), b, cleanup, "read_byte mismatch");
   ptr += 1;
   MCTF_ASSERT_INT_EQ(pgmoneta_read_uint8(ptr), u8, cleanup, "read_uint8 mismatch");
   ptr += 1;
   MCTF_ASSERT_INT_EQ(pgmoneta_read_int16(ptr), i16, cleanup, "read_int16 mismatch");
   ptr += 2;
   MCTF_ASSERT_INT_EQ(pgmoneta_read_uint16(ptr), u16, cleanup, "read_uint16 mismatch");
   ptr += 2;
   MCTF_ASSERT_INT_EQ(pgmoneta_read_int32(ptr), i32, cleanup, "read_int32 mismatch");
   ptr += 4;
   MCTF_ASSERT_INT_EQ(pgmoneta_read_uint32(ptr), u32, cleanup, "read_uint32 mismatch");
   ptr += 4;
   MCTF_ASSERT_INT_EQ(pgmoneta_read_int64(ptr), i64, cleanup, "read_int64 mismatch");
   ptr += 8;
   MCTF_ASSERT_INT_EQ(pgmoneta_read_uint64(ptr), u64, cleanup, "read_uint64 mismatch");
   ptr += 8;
   MCTF_ASSERT(pgmoneta_read_bool(ptr) == bo, cleanup, "read_bool mismatch");
   ptr += 1;
   MCTF_ASSERT_STR_EQ(pgmoneta_read_string(ptr), s, cleanup, "read_string mismatch");

cleanup:
   if (data != NULL)
   {
      free(data);
      data = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_append)
{
   char* buffer = NULL;

   buffer = pgmoneta_append(buffer, "hello");
   MCTF_ASSERT_PTR_NONNULL(buffer, cleanup, "append failed");
   MCTF_ASSERT_STR_EQ(buffer, "hello", cleanup, "append result mismatch 1");

   buffer = pgmoneta_append_char(buffer, ' ');
   MCTF_ASSERT_PTR_NONNULL(buffer, cleanup, "append_char failed");
   MCTF_ASSERT_STR_EQ(buffer, "hello ", cleanup, "append result mismatch 2");

   buffer = pgmoneta_append_int(buffer, 123);
   MCTF_ASSERT_PTR_NONNULL(buffer, cleanup, "append_int failed");
   MCTF_ASSERT_STR_EQ(buffer, "hello 123", cleanup, "append result mismatch 3");

   buffer = pgmoneta_append(buffer, " ");
   buffer = pgmoneta_append_ulong(buffer, 456);
   MCTF_ASSERT_PTR_NONNULL(buffer, cleanup, "append_ulong failed");
   MCTF_ASSERT_STR_EQ(buffer, "hello 123 456", cleanup, "append result mismatch 4");

   buffer = pgmoneta_append(buffer, " ");
   buffer = pgmoneta_append_bool(buffer, true);
   MCTF_ASSERT_PTR_NONNULL(buffer, cleanup, "append_bool failed");
   MCTF_ASSERT_STR_EQ(buffer, "hello 123 456 true", cleanup, "append result mismatch 5");

   buffer = pgmoneta_append(buffer, " ");
   buffer = pgmoneta_append_double(buffer, 3.14);
   MCTF_ASSERT_PTR_NONNULL(buffer, cleanup, "append_double failed");
   MCTF_ASSERT_STR_EQ(buffer, "hello 123 456 true 3.140000", cleanup, "append result mismatch 6");

cleanup:
   if (buffer != NULL)
   {
      free(buffer);
      buffer = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_string_manipulation)
{
   char* s = NULL;
   char* res = NULL;

   // test remove_whitespace

   s = strdup(" a b c ");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed");
   res = pgmoneta_remove_whitespace(s);
   MCTF_ASSERT_PTR_NONNULL(res, cleanup, "remove_whitespace failed");
   MCTF_ASSERT_STR_EQ(res, "abc", cleanup, "remove_whitespace result mismatch");
   free(s);
   s = NULL;
   free(res);
   res = NULL;

   // test remove_prefix

   s = strdup("pre_test");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed");
   res = pgmoneta_remove_prefix(s, "pre_");
   MCTF_ASSERT_PTR_NONNULL(res, cleanup, "remove_prefix failed");
   MCTF_ASSERT_STR_EQ(res, "test", cleanup, "remove_prefix result mismatch");
   free(s);
   s = NULL;
   free(res);
   res = NULL;

   // test remove_prefix without a matching prefix

   s = strdup("hello");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed");
   res = pgmoneta_remove_prefix(s, "world");
   MCTF_ASSERT_PTR_NONNULL(res, cleanup, "remove_prefix mismatch failed");
   MCTF_ASSERT_STR_EQ(res, "hello", cleanup, "remove_prefix mismatch result mismatch");
   free(s);
   s = NULL;
   free(res);
   res = NULL;

   // test remove_prefix with a partial prefix match

   s = strdup("data/x");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed");
   res = pgmoneta_remove_prefix(s, "dat0/");
   MCTF_ASSERT_PTR_NONNULL(res, cleanup, "remove_prefix partial match failed");
   MCTF_ASSERT_STR_EQ(res, "data/x", cleanup, "remove_prefix partial match result mismatch");
   free(s);
   s = NULL;
   free(res);
   res = NULL;

   // test remove_suffix

   s = strdup("test.txt");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed");
   res = pgmoneta_remove_suffix(s, ".txt");
   MCTF_ASSERT_PTR_NONNULL(res, cleanup, "remove_suffix failed");
   MCTF_ASSERT_STR_EQ(res, "test", cleanup, "remove_suffix result mismatch");
   free(s);
   s = NULL;
   free(res);
   res = NULL;

   // test indent

   s = strdup("hello");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed");
   res = pgmoneta_indent(s, NULL, 2);
   MCTF_ASSERT_PTR_NONNULL(res, cleanup, "indent failed");
   MCTF_ASSERT_STR_EQ(res, "hello  ", cleanup, "indent result mismatch");
   s = NULL;
   free(res);
   res = NULL;

   // test escape_string

   s = strdup("foo'bar");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed");
   res = pgmoneta_escape_string(s);
   MCTF_ASSERT_PTR_NONNULL(res, cleanup, "escape_string failed");
   MCTF_ASSERT_STR_EQ(res, "foo'bar", cleanup, "escape_string result mismatch");
   free(s);
   s = NULL;
   free(res);
   res = NULL;

cleanup:
   if (s != NULL)
   {
      free(s);
      s = NULL;
   }
   if (res != NULL)
   {
      free(res);
      res = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_math)
{
   MCTF_ASSERT(pgmoneta_get_aligned_size(1) >= 1, cleanup, "get_aligned_size 1 failed");
   MCTF_ASSERT(pgmoneta_get_aligned_size(100) >= 100, cleanup, "get_aligned_size 100 failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_swap(0x12345678), 0x78563412, cleanup, "swap failed");

   char* array[] = {"b", "a", "c"};
   pgmoneta_sort(3, array);
   MCTF_ASSERT_STR_EQ(array[0], "a", cleanup, "sort result 0 mismatch");
   MCTF_ASSERT_STR_EQ(array[1], "b", cleanup, "sort result 1 mismatch");
   MCTF_ASSERT_STR_EQ(array[2], "c", cleanup, "sort result 2 mismatch");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_version)
{
   MCTF_ASSERT_INT_EQ(pgmoneta_version_as_number(1, 2, 3), 10203, cleanup, "version_as_number failed");
   MCTF_ASSERT(pgmoneta_version_ge(0, 0, 0), cleanup, "version_ge positive failed");
   MCTF_ASSERT(!pgmoneta_version_ge(99, 99, 99), cleanup, "version_ge negative failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_bigendian)
{
   int n = 1;
   bool is_little = (*(char*)&n == 1);
   if (is_little)
   {
      MCTF_ASSERT(!pgmoneta_bigendian(), cleanup, "bigendian should be false on little-endian");
   }
   else
   {
      MCTF_ASSERT(pgmoneta_bigendian(), cleanup, "bigendian should be true on big-endian");
   }

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_file_size)
{
   char* s = NULL;

   s = pgmoneta_translate_file_size(100);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "translate_file_size 100 failed");
   MCTF_ASSERT_STR_EQ(s, "100.00B", cleanup, "translate_file_size 100 result mismatch");
   free(s);
   s = NULL;

   s = pgmoneta_translate_file_size(1024);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "translate_file_size 1024 failed");
   MCTF_ASSERT_STR_EQ(s, "1.00kB", cleanup, "translate_file_size 1024 result mismatch");
   free(s);
   s = NULL;

cleanup:
   if (s != NULL)
   {
      free(s);
      s = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_file_ops)
{
   char* path = "test_file_ops.tmp";
   char* dir = "test_dir_ops.tmp";
   FILE* f = NULL;

   f = fopen(path, "w");
   if (f)
   {
      fprintf(f, "test");
      fflush(f);
      fclose(f);
      f = NULL;
   }

   MCTF_ASSERT(pgmoneta_exists(path), cleanup, "file should exist");
   MCTF_ASSERT(pgmoneta_is_file(path), cleanup, "path should be a file");
   MCTF_ASSERT(!pgmoneta_is_directory(path), cleanup, "path should not be a directory");

   pgmoneta_mkdir(dir);
   MCTF_ASSERT(pgmoneta_exists(dir), cleanup, "directory should exist");
   MCTF_ASSERT(pgmoneta_is_directory(dir), cleanup, "dir should be a directory");
   MCTF_ASSERT(!pgmoneta_is_file(dir), cleanup, "dir should not be a file");

   remove(path);
   pgmoneta_delete_directory(dir);

   // remove doesn't check immediate effect usually but here it should be fine

   MCTF_ASSERT(!pgmoneta_exists(dir), cleanup, "directory should be deleted");

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_fopen_secure)
{
   char* path = "test_fopen_secure.tmp";
   FILE* f = NULL;
   struct stat st;

   /* Standard Write Mode "w" (should create) */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(path, "w", &f), 0, cleanup, "standard w failed");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "f is null after w");
   fclose(f);
   f = NULL;

   /* Permission Check (should be 0600) */
   MCTF_ASSERT_INT_EQ(stat(path, &st), 0, cleanup, "stat failed");
   MCTF_ASSERT_INT_EQ(st.st_mode & (S_IRWXU | S_IRWXG | S_IRWXO), S_IRUSR | S_IWUSR, cleanup, "permissions not 0600");

   /* Standard Write Mode "w" on existing file (should truncate) */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(path, "w", &f), 0, cleanup, "standard w update failed");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "f is null after update w");
   fclose(f);
   f = NULL;

   /* Exclusive Write Mode "wx" on existing file (should FAIL with 1) */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(path, "wx", &f), 1, cleanup, "exclusive wx didn't fail on exist");
   MCTF_ASSERT_PTR_NULL(f, cleanup, "f should be null after failed wx");

   /* Standard Read Mode "r" on existing file */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(path, "r", &f), 0, cleanup, "standard r failed");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "f is null after r");
   fclose(f);
   f = NULL;

   /* Cleanup for fresh start */
   pgmoneta_delete_file(path, NULL);

   /* Exclusive Write Mode "wx" on NON-existing file (should succeed) */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(path, "wx", &f), 0, cleanup, "exclusive wx failed on new file");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "f is null after success wx");
   fclose(f);
   f = NULL;

   /* Cleanup for mixed modes */
   pgmoneta_delete_file(path, NULL);

   /* Read/Write Mode "w+" (should create and allow writing/reading) */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(path, "w+", &f), 0, cleanup, "w+ failed");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "f is null after w+");
   MCTF_ASSERT_INT_EQ(fprintf(f, "test"), 4, cleanup, "writing to w+ failed");
   rewind(f);
   char buf[32];
   MCTF_ASSERT_PTR_NONNULL(fgets(buf, sizeof(buf), f), cleanup, "reading from w+ failed");
   MCTF_ASSERT_STR_EQ(buf, "test", cleanup, "content mismatch in w+");
   fclose(f);
   f = NULL;

   /* Exclusive Read/Write Mode "w+x" on NON-existing file (should succeed) */
   pgmoneta_delete_file(path, NULL);
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(path, "w+x", &f), 0, cleanup, "w+x failed on new file");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "f is null after w+x");
   MCTF_ASSERT_INT_EQ(fprintf(f, "exclusive"), 9, cleanup, "writing to w+x failed");
   rewind(f);
   MCTF_ASSERT_PTR_NONNULL(fgets(buf, sizeof(buf), f), cleanup, "reading from w+x failed");
   MCTF_ASSERT_STR_EQ(buf, "exclusive", cleanup, "content mismatch in w+x");
   fclose(f);
   f = NULL;

   /* Exclusive Read/Write Mode "w+x" on existing file (should fail) */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(path, "w+x", &f), 1, cleanup, "w+x should fail on existing file");
   MCTF_ASSERT_PTR_NULL(f, cleanup, "f should be null after failed w+x");

   /* Read/Append Mode "a+" (should allow reading and appending) */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(path, "a+", &f), 0, cleanup, "a+ failed");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "f is null after a+");
   MCTF_ASSERT_INT_EQ(fprintf(f, "-more"), 5, cleanup, "appending to a+ failed");
   rewind(f);
   /* File should now contain "exclusive-more" */
   MCTF_ASSERT_PTR_NONNULL(fgets(buf, sizeof(buf), f), cleanup, "reading from a+ failed");
   MCTF_ASSERT_STR_EQ(buf, "exclusive-more", cleanup, "content mismatch in a+");
   fclose(f);
   f = NULL;

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   pgmoneta_delete_file(path, NULL);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_fopen_secure_nofollow)
{
   char* target = "test_fopen_secure_target.tmp";
   char* link = "test_fopen_secure_link.tmp";
   FILE* f = NULL;

   /* A pre-existing target the symlink points at */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(target, "w", &f), 0, cleanup, "could not create target");
   fclose(f);
   f = NULL;

   unlink(link);
   MCTF_ASSERT_INT_EQ(symlink(target, link), 0, cleanup, "could not create symlink");

   /* Writing through a symlink must be refused (O_NOFOLLOW) */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(link, "w", &f), 2, cleanup, "write followed a symlink");
   MCTF_ASSERT_PTR_NULL(f, cleanup, "f should be null after refused write");

   /* Appending through a symlink must be refused too */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(link, "a", &f), 2, cleanup, "append followed a symlink");
   MCTF_ASSERT_PTR_NULL(f, cleanup, "f should be null after refused append");

   /* Reading is deliberately allowed to follow: pgmoneta_copy_directory()
    * resolves entries with stat(), so symlinked sources are legitimate.
    */
   MCTF_ASSERT_INT_EQ(pgmoneta_fopen_secure(link, "r", &f), 0, cleanup, "read should follow a symlink");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "f is null after read through symlink");
   fclose(f);
   f = NULL;

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   unlink(link);
   pgmoneta_delete_file(target, NULL);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_get_tmpdir)
{
   char* dir = NULL;

   dir = pgmoneta_get_tmpdir();
   MCTF_ASSERT_PTR_NONNULL(dir, cleanup, "tmpdir is null");
   MCTF_ASSERT_INT_EQ(dir[0], '/', cleanup, "tmpdir is not absolute");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_snprintf)
{
   char buf[100];

   pgmoneta_snprintf(buf, 100, "Hello %s", "World");
   MCTF_ASSERT_STR_EQ(buf, "Hello World", cleanup, "pgmoneta_snprintf result 1 mismatch");

   pgmoneta_snprintf(buf, 5, "0123456789");
   MCTF_ASSERT_STR_EQ(buf, "0123", cleanup, "pgmoneta_snprintf truncation failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_string_extras)
{
   char* s = NULL;
   char** results = NULL;
   int count = 0;

   // pgmoneta_remove_first

   s = strdup("abc");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed 1");
   s = pgmoneta_remove_first(s);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "remove_first returned null");
   MCTF_ASSERT_STR_EQ(s, "bc", cleanup, "remove_first result 1 mismatch");
   free(s);
   s = NULL;

   s = strdup("a");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed 2");
   s = pgmoneta_remove_first(s);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "remove_first returned null 2");
   MCTF_ASSERT_STR_EQ(s, "", cleanup, "remove_first result 2 mismatch");
   free(s);
   s = NULL;

   MCTF_ASSERT_PTR_NULL(pgmoneta_remove_first(NULL), cleanup, "remove_first should return NULL for NULL input");

   // pgmoneta_remove_last

   s = strdup("abc");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed 3");
   s = pgmoneta_remove_last(s);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "remove_last returned null");
   MCTF_ASSERT_STR_EQ(s, "ab", cleanup, "remove_last result 1 mismatch");
   free(s);
   s = NULL;

   s = strdup("a");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed 4");
   s = pgmoneta_remove_last(s);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "remove_last returned null 2");
   MCTF_ASSERT_STR_EQ(s, "", cleanup, "remove_last result 2 mismatch");
   free(s);
   s = NULL;

   MCTF_ASSERT_PTR_NULL(pgmoneta_remove_last(NULL), cleanup, "remove_last should return NULL for NULL input");

   // pgmoneta_bytes_to_string

   s = pgmoneta_bytes_to_string(1024);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "bytes_to_string 1024 failed");
   MCTF_ASSERT_STR_EQ(s, "1 KB", cleanup, "bytes_to_string 1024 result mismatch");
   free(s);
   s = NULL;

   s = pgmoneta_bytes_to_string(1024 * 1024);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "bytes_to_string 1MB failed");
   MCTF_ASSERT_STR_EQ(s, "1 MB", cleanup, "bytes_to_string 1MB result mismatch");
   free(s);
   s = NULL;

   s = pgmoneta_bytes_to_string(0);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "bytes_to_string 0 failed");
   MCTF_ASSERT_STR_EQ(s, "0", cleanup, "bytes_to_string 0 result mismatch");
   free(s);
   s = NULL;

   // pgmoneta_lsn_to_string / pgmoneta_string_to_lsn

   uint64_t lsn = 0x123456789ABCDEF0;
   uint64_t parsed_lsn = 0;
   char truncated_lsn[] = "ABC/";

   s = pgmoneta_lsn_to_string(lsn);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "lsn_to_string failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_string_to_lsn(s, &parsed_lsn), 0, cleanup, "string_to_lsn failed");
   MCTF_ASSERT_INT_EQ(parsed_lsn, lsn, cleanup, "string_to_lsn round-trip failed");
   free(s);
   s = NULL;

   parsed_lsn = 1;
   MCTF_ASSERT_INT_EQ(pgmoneta_string_to_lsn(NULL, &parsed_lsn), 1, cleanup, "string_to_lsn NULL should fail");
   MCTF_ASSERT_INT_EQ(parsed_lsn, 0, cleanup, "string_to_lsn NULL should zero the result");

   parsed_lsn = 1;
   MCTF_ASSERT_INT_EQ(pgmoneta_string_to_lsn(truncated_lsn, &parsed_lsn), 1, cleanup, "string_to_lsn should reject a truncated lsn");
   MCTF_ASSERT_INT_EQ(parsed_lsn, 0, cleanup, "string_to_lsn should zero the result on failure");

   // pgmoneta_split

   MCTF_ASSERT_INT_EQ(pgmoneta_split("a,b,c", &results, &count, ','), 0, cleanup, "split failed");
   MCTF_ASSERT_INT_EQ(count, 3, cleanup, "split count mismatch");
   MCTF_ASSERT_PTR_NONNULL(results, cleanup, "split results is null");
   MCTF_ASSERT_STR_EQ(results[0], "a", cleanup, "split result 0 mismatch");
   MCTF_ASSERT_STR_EQ(results[1], "b", cleanup, "split result 1 mismatch");
   MCTF_ASSERT_STR_EQ(results[2], "c", cleanup, "split result 2 mismatch");
   for (int i = 0; i < count; i++)
   {
      if (results[i] != NULL)
      {
         free(results[i]);
         results[i] = NULL;
      }
   }
   free(results);
   results = NULL;

   // pgmoneta_is_substring

   MCTF_ASSERT_INT_EQ(pgmoneta_is_substring("world", "hello world"), 1, cleanup, "is_substring positive failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_is_substring("foo", "bar"), 0, cleanup, "is_substring negative failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_is_substring(NULL, "bar"), 0, cleanup, "is_substring NULL case 1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_is_substring("foo", NULL), 0, cleanup, "is_substring NULL case 2 failed");

   // pgmoneta_format_and_append

   s = strdup("Hello");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "strdup failed 5");
   s = pgmoneta_format_and_append(s, " %s %d", "World", 2025);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "format_and_append failed");
   MCTF_ASSERT_STR_EQ(s, "Hello World 2025", cleanup, "format_and_append result mismatch");
   free(s);
   s = NULL;

cleanup:
   if (s != NULL)
   {
      free(s);
      s = NULL;
   }
   if (results != NULL)
   {
      for (int i = 0; i < count && results[i] != NULL; i++)
      {
         free(results[i]);
         results[i] = NULL;
      }
      free(results);
      results = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_merge_string_arrays)
{
   char* list1[] = {"a", "b", NULL};
   char* list2[] = {"c", "d", NULL};
   char** lists[] = {list1, list2, NULL};
   char** out_list = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_merge_string_arrays(lists, &out_list), 0, cleanup, "merge_string_arrays failed");
   MCTF_ASSERT_PTR_NONNULL(out_list, cleanup, "out_list is null");
   MCTF_ASSERT_STR_EQ(out_list[0], "a", cleanup, "merged array[0] mismatch");
   MCTF_ASSERT_STR_EQ(out_list[1], "b", cleanup, "merged array[1] mismatch");
   MCTF_ASSERT_STR_EQ(out_list[2], "c", cleanup, "merged array[2] mismatch");
   MCTF_ASSERT_STR_EQ(out_list[3], "d", cleanup, "merged array[3] mismatch");
   MCTF_ASSERT_PTR_NULL(out_list[4], cleanup, "merged array[4] should be NULL");

   for (int i = 0; i < 4; i++)
   {
      if (out_list[i] != NULL)
      {
         free(out_list[i]);
         out_list[i] = NULL;
      }
   }
   free(out_list);
   out_list = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_merge_string_arrays(NULL, &out_list), -1, cleanup, "merge_string_arrays NULL should fail");

cleanup:
   if (out_list != NULL)
   {
      for (int i = 0; out_list[i] != NULL; i++)
      {
         free(out_list[i]);
         out_list[i] = NULL;
      }
      free(out_list);
      out_list = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_time)
{
   char short_date[SHORT_TIME_LENGTH];
   char long_date[LONG_TIME_LENGTH];
   char utc_date[UTC_TIME_LENGTH];

   MCTF_ASSERT_INT_EQ(pgmoneta_get_timestamp_ISO8601_format(short_date, long_date), 0, cleanup, "get_timestamp_ISO8601_format failed");
   MCTF_ASSERT_INT_EQ(strlen(short_date), 8, cleanup, "short_date length mismatch");
   MCTF_ASSERT_INT_EQ(strlen(long_date), 16, cleanup, "long_date length mismatch");

   MCTF_ASSERT_INT_EQ(pgmoneta_get_timestamp_UTC_format(utc_date), 0, cleanup, "get_timestamp_UTC_format failed");
   MCTF_ASSERT_INT_EQ(strlen(utc_date), 29, cleanup, "utc_date length mismatch");

   MCTF_ASSERT(pgmoneta_get_current_timestamp() > 0, cleanup, "get_current_timestamp should be > 0");
   MCTF_ASSERT(pgmoneta_get_y2000_timestamp() > 0, cleanup, "get_y2000_timestamp should be > 0");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_file_dir)
{
   char base[MAX_PATH];
   char sub1[MAX_PATH];
   char* file1 = "test_dir_extras/file1.txt";
   int n_dirs = 0;
   char** dirs = NULL;
   struct deque* files = NULL;
   struct deque_iterator* it = NULL;
   FILE* f = NULL;
   bool found_sub1 = false;
   bool found_file1 = false;
   char* file2 = "test_dir_extras/file2.txt";
   char* file3 = "test_dir_extras/file3.txt";
   char* file4 = "test_dir_extras/file4.txt";

   strcpy(base, "test_dir_extras");
   strcpy(sub1, "test_dir_extras/sub1");

   pgmoneta_delete_directory(base);
   pgmoneta_mkdir(base);
   pgmoneta_mkdir(sub1);

   f = fopen(file1, "w");
   if (f)
   {
      fprintf(f, "test content");
      fflush(f);
      fclose(f);
      f = NULL;
   }

   // pgmoneta_get_directories

   MCTF_ASSERT_INT_EQ(pgmoneta_get_directories(base, &n_dirs, &dirs), 0, cleanup, "get_directories failed");
   MCTF_ASSERT(n_dirs >= 1, cleanup, "n_dirs should be >= 1");
   for (int i = 0; i < n_dirs; i++)
   {
      if (dirs[i] != NULL && pgmoneta_contains(dirs[i], "sub1"))
      {
         found_sub1 = true;
      }
      if (dirs[i] != NULL)
      {
         free(dirs[i]);
         dirs[i] = NULL;
      }
   }
   free(dirs);
   dirs = NULL;
   MCTF_ASSERT(found_sub1, cleanup, "sub1 directory not found");

   // pgmoneta_get_files

   MCTF_ASSERT_INT_EQ(pgmoneta_get_files(PGMONETA_FILE_TYPE_ALL, base, false, &files), 0, cleanup, "get_files failed");
   MCTF_ASSERT_PTR_NONNULL(files, cleanup, "files deque is null");
   MCTF_ASSERT(pgmoneta_deque_size(files) >= 1, cleanup, "files size should be >= 1");
   pgmoneta_deque_iterator_create(files, &it);
   MCTF_ASSERT_PTR_NONNULL(it, cleanup, "iterator is null");
   while (pgmoneta_deque_iterator_next(it))
   {
      if (it->value != NULL && it->value->data != 0)
      {
         char* file_path = (char*)it->value->data;
         if (file_path != NULL && pgmoneta_contains(file_path, "file1.txt"))
         {
            found_file1 = true;
         }
      }
   }
   pgmoneta_deque_iterator_destroy(it);
   it = NULL;
   pgmoneta_deque_destroy(files);
   files = NULL;
   MCTF_ASSERT(found_file1, cleanup, "file1.txt not found");

   // pgmoneta_directory_size

   MCTF_ASSERT(pgmoneta_directory_size(base) > 0, cleanup, "directory_size should be > 0");

   // pgmoneta_compare_files

   f = fopen(file2, "w");
   if (f)
   {
      fprintf(f, "test content");
      fflush(f);
      fclose(f);
      f = NULL;
   }
   MCTF_ASSERT(pgmoneta_compare_files(file1, file2), cleanup, "compare_files failed");

   // pgmoneta_copy_file

   MCTF_ASSERT_INT_EQ(pgmoneta_copy_file(file1, file3, NULL), 0, cleanup, "copy_file failed");
   MCTF_ASSERT(pgmoneta_exists(file3), cleanup, "copied file should exist");

   // pgmoneta_move_file

   MCTF_ASSERT_INT_EQ(pgmoneta_move_file(file3, file4), 0, cleanup, "move_file failed");
   MCTF_ASSERT(pgmoneta_exists(file4), cleanup, "moved file should exist");
   MCTF_ASSERT(!pgmoneta_exists(file3), cleanup, "original file should not exist after move");

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   if (it != NULL)
   {
      pgmoneta_deque_iterator_destroy(it);
      it = NULL;
   }
   if (files != NULL)
   {
      pgmoneta_deque_destroy(files);
      files = NULL;
   }
   if (dirs != NULL)
   {
      for (int i = 0; i < n_dirs && dirs[i] != NULL; i++)
      {
         free(dirs[i]);
         dirs[i] = NULL;
      }
      free(dirs);
      dirs = NULL;
   }
   // Clean up

   pgmoneta_delete_directory(base);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_misc)
{
   char* os = NULL;
   int major, minor, patch;
   char buf[1024];
   FILE* f = NULL;

   // pgmoneta_os_kernel_version

   MCTF_ASSERT_INT_EQ(pgmoneta_os_kernel_version(&os, &major, &minor, &patch), 0, cleanup, "os_kernel_version failed");
   MCTF_ASSERT_PTR_NONNULL(os, cleanup, "os is null");
   // On linux it should be "Linux" or similar

   free(os);
   os = NULL;

   // pgmoneta_normalize_path

   f = fopen("/tmp/test.txt", "w");
   if (f)
   {
      fflush(f);
      fclose(f);
      f = NULL;
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_normalize_path("/tmp", "test.txt", "/tmp/default.txt", buf, sizeof(buf)), 0, cleanup, "normalize_path failed 1");
   MCTF_ASSERT(pgmoneta_contains(buf, "/tmp/test.txt"), cleanup, "normalize_path result 1 mismatch");
   remove("/tmp/test.txt");

   // Test with default path

   f = fopen("/tmp/default.txt", "w");
   if (f)
   {
      fflush(f);
      fclose(f);
      f = NULL;
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_normalize_path(NULL, "test.txt", "/tmp/default.txt", buf, sizeof(buf)), 0, cleanup, "normalize_path failed 2");
   MCTF_ASSERT_STR_EQ(buf, "/tmp/default.txt", cleanup, "normalize_path result 2 mismatch");
   remove("/tmp/default.txt");

   // pgmoneta_backtrace_string

   char* bt = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_backtrace_string(&bt), 0, cleanup, "backtrace_string failed");
   MCTF_ASSERT_PTR_NONNULL(bt, cleanup, "backtrace is null");
   free(bt);
   bt = NULL;

cleanup:
   if (os != NULL)
   {
      free(os);
      os = NULL;
   }
   if (bt != NULL)
   {
      free(bt);
      bt = NULL;
   }
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_symlinks)
{
   char base[MAX_PATH];
   char* target = "test_symlinks/target.txt";
   char* slink = "test_symlinks/link.txt";
   FILE* f = NULL;
   char* link_target = NULL;

   strcpy(base, "test_symlinks");

   pgmoneta_delete_directory(base);
   pgmoneta_mkdir(base);

   f = fopen(target, "w");
   if (f)
   {
      fprintf(f, "target content");
      fflush(f);
      fclose(f);
      f = NULL;
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_symlink_file(slink, target), 0, cleanup, "symlink_file failed");
   MCTF_ASSERT(pgmoneta_is_symlink(slink), cleanup, "is_symlink failed");
   MCTF_ASSERT(pgmoneta_is_symlink_valid(slink), cleanup, "is_symlink_valid failed");

   link_target = pgmoneta_get_symlink(slink);
   MCTF_ASSERT_PTR_NONNULL(link_target, cleanup, "get_symlink returned null");
   MCTF_ASSERT_STR_EQ(link_target, target, cleanup, "symlink target mismatch");
   free(link_target);
   link_target = NULL;

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   if (link_target != NULL)
   {
      free(link_target);
      link_target = NULL;
   }
   pgmoneta_delete_directory(base);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_symlink_at_file)
{
   char base[MAX_PATH];
   char* target = "test_symlink_at/target.txt";
   char* slink = "test_symlink_at/link.txt";
   FILE* f = NULL;
   char* link_target = NULL;
   int fd_before = -1;
   int fd_after = -1;
   struct stat st;

   strcpy(base, "test_symlink_at");
   memset(&st, 0, sizeof(st));

   pgmoneta_delete_directory(base);
   pgmoneta_mkdir(base);

   f = fopen(target, "w");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "failed to create target file");
   fprintf(f, "target content");
   fflush(f);
   fclose(f);
   f = NULL;

   fd_before = open("/dev/null", O_RDONLY);
   MCTF_ASSERT(fd_before >= 0, cleanup, "failed to open /dev/null");
   close(fd_before);

   MCTF_ASSERT_INT_EQ(pgmoneta_symlink_at_file(slink, "target.txt"), 0, cleanup,
                      "pgmoneta_symlink_at_file failed for relative path");
   MCTF_ASSERT(pgmoneta_is_symlink(slink), cleanup, "symlink_at did not create symlink");
   MCTF_ASSERT_INT_EQ(stat(slink, &st), 0, cleanup, "symlink_at created broken symlink");

   link_target = pgmoneta_get_symlink(slink);
   MCTF_ASSERT_PTR_NONNULL(link_target, cleanup, "get_symlink returned null");
   MCTF_ASSERT_STR_EQ(link_target, "target.txt", cleanup, "symlink target mismatch");

   fd_after = open("/dev/null", O_RDONLY);
   MCTF_ASSERT(fd_after >= 0, cleanup, "failed to open /dev/null after symlink_at");
   close(fd_after);
   MCTF_ASSERT_INT_EQ(fd_after, fd_before, cleanup, "pgmoneta_symlink_at_file leaked a file descriptor");

   MCTF_ASSERT(pgmoneta_symlink_at_file("/nonexistent_parent_pgmoneta_test/link.txt", "target.txt") != 0,
               cleanup, "pgmoneta_symlink_at_file should fail when parent directory does not exist");

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   free(link_target);
   link_target = NULL;
   pgmoneta_delete_directory(base);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_get_wal_files_suffixes)
{
   char* dir = "test_wal_suffixes";
   char* names[] = {"000000010000000000000001", "000000010000000000000002.partial",
                    "000000010000000000000003.gz", "000000010000000000000004.lz4",
                    "000000010000000000000005.zstd", "000000010000000000000006.bz2",
                    "000000010000000000000007.aes", "000000010000000000000008.gz.aes",
                    "000000010000000000000009.lz4.aes", "00000001000000000000000A.zstd.aes",
                    "00000001000000000000000B.bz2.aes", "00000001000000000000000C.tmp",
                    "0000000100000000000000.aes", NULL};
   char* path = NULL;
   struct deque* files = NULL;
   FILE* f = NULL;

   pgmoneta_delete_directory(dir);
   pgmoneta_mkdir(dir);

   for (int i = 0; names[i] != NULL; i++)
   {
      path = pgmoneta_append(NULL, dir);
      path = pgmoneta_append_char(path, '/');
      path = pgmoneta_append(path, names[i]);
      MCTF_ASSERT_PTR_NONNULL(path, cleanup, "append failed");
      f = fopen(path, "w");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "could not create %s", path);
      fclose(f);
      f = NULL;
      free(path);
      path = NULL;
   }

   /* every suffix pgmoneta writes, including encryption without compression; not the last two */
   MCTF_ASSERT_INT_EQ(pgmoneta_get_wal_files(dir, &files), 0, cleanup, "get_wal_files failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_size(files), 11, cleanup, "wrong number of WAL files");

cleanup:
   free(path);
   pgmoneta_deque_destroy(files);
   pgmoneta_delete_directory(dir);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_get_symlink_long_target)
{
   char* slink = "test_symlinks_long/link.txt";
   char target[1024];
   char* link_target = NULL;

   pgmoneta_delete_directory("test_symlinks_long");
   pgmoneta_mkdir("test_symlinks_long");

   /* The longest target a 1024-byte buffer can hold with its terminator */
   memset(target, 'a', sizeof(target) - 1);
   target[sizeof(target) - 1] = '\0';

   MCTF_ASSERT_INT_EQ(symlink(target, slink), 0, cleanup, "could not create symlink");

   link_target = pgmoneta_get_symlink(slink);
   MCTF_ASSERT_PTR_NONNULL(link_target, cleanup, "get_symlink returned null");
   MCTF_ASSERT_STR_EQ(link_target, target, cleanup, "symlink target mismatch");

cleanup:
   free(link_target);
   link_target = NULL;
   pgmoneta_delete_directory("test_symlinks_long");
   MCTF_FINISH();
}

MCTF_TEST(test_utils_server)
{
   char* s = NULL;

   pgmoneta_test_setup();

   // server 0 is "primary" in minimal config

   s = pgmoneta_get_server(0);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server(0) failed");
   MCTF_ASSERT(pgmoneta_contains(s, "primary"), cleanup, "server should contain 'primary'");
   free(s);
   s = NULL;

   s = pgmoneta_get_server_backup(0);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_backup(0) failed");
   MCTF_ASSERT(pgmoneta_contains(s, "primary/backup"), cleanup, "server backup should contain 'primary/backup'");
   free(s);
   s = NULL;

   s = pgmoneta_get_server_wal(0);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_wal(0) failed");
   MCTF_ASSERT(pgmoneta_contains(s, "primary/wal"), cleanup, "server wal should contain 'primary/wal'");
   free(s);
   s = NULL;

   // Invalid server

   MCTF_ASSERT_PTR_NULL(pgmoneta_get_server(-1), cleanup, "get_server(-1) should return NULL");
   MCTF_ASSERT_PTR_NULL(pgmoneta_get_server(100), cleanup, "get_server(100) should return NULL");

cleanup:
   if (s != NULL)
   {
      free(s);
      s = NULL;
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_utils_libev)
{
   pgmoneta_libev_engines();
   // We cannot check EVBACKEND_* constants easily unless included

   // Let's assume constants are available.

   // Test string conversion

   MCTF_ASSERT_STR_EQ(pgmoneta_libev_engine(EVBACKEND_SELECT), "select", cleanup, "libev_engine SELECT failed");
   MCTF_ASSERT_STR_EQ(pgmoneta_libev_engine(EVBACKEND_POLL), "poll", cleanup, "libev_engine POLL failed");
   MCTF_ASSERT_STR_EQ(pgmoneta_libev_engine(0xFFFFFFFF), "Unknown", cleanup, "libev_engine Unknown failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_extract_error)
{
   struct message* msg = NULL;
   char* p = NULL;
   char* extracted = NULL;

   msg = (struct message*)malloc(sizeof(struct message));
   MCTF_ASSERT_PTR_NONNULL(msg, cleanup, "malloc message failed");
   msg->kind = 'E';
   // Data: [Type:1][Length:4] 'S' "ERROR" \0 'C' "12345" \0 \0

   msg->data = calloc(1, 100);
   MCTF_ASSERT_PTR_NONNULL(msg->data, cleanup, "calloc msg->data failed");
   p = (char*)msg->data;

   pgmoneta_write_byte(p, 'E');
   p += 1;
   pgmoneta_write_int32(p, 0);
   p += 4;

   *p++ = 'S';
   strcpy(p, "ERROR");
   p += 6;
   *p++ = 'C';
   strcpy(p, "12345");
   p += 6;
   *p++ = 0;

   msg->length = (char*)p - (char*)msg->data;

   MCTF_ASSERT_INT_EQ(pgmoneta_extract_error_fields('S', msg, &extracted), 0, cleanup, "extract_error_fields 'S' failed");
   MCTF_ASSERT_PTR_NONNULL(extracted, cleanup, "extracted 'S' is null");
   MCTF_ASSERT_STR_EQ(extracted, "ERROR", cleanup, "extracted 'S' mismatch");
   free(extracted);
   extracted = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_extract_error_fields('C', msg, &extracted), 0, cleanup, "extract_error_fields 'C' failed");
   MCTF_ASSERT_PTR_NONNULL(extracted, cleanup, "extracted 'C' is null");
   MCTF_ASSERT_STR_EQ(extracted, "12345", cleanup, "extracted 'C' mismatch");
   free(extracted);
   extracted = NULL;

   MCTF_ASSERT(pgmoneta_extract_error_fields('X', msg, &extracted) != 0, cleanup, "extract_error_fields 'X' should fail");
   MCTF_ASSERT_PTR_NULL(extracted, cleanup, "extracted 'X' should be null");

cleanup:
   if (extracted != NULL)
   {
      free(extracted);
      extracted = NULL;
   }
   if (msg != NULL)
   {
      if (msg->data != NULL)
      {
         free(msg->data);
         msg->data = NULL;
      }
      free(msg);
      msg = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_extract_error_truncated)
{
   struct message* msg = NULL;
   char* p = NULL;
   char* extracted = NULL;

   msg = (struct message*)malloc(sizeof(struct message));
   MCTF_ASSERT_PTR_NONNULL(msg, cleanup, "malloc message failed");
   memset(msg, 0, sizeof(struct message));
   msg->kind = 'E';

   // Allocate a buffer with NUL bytes after msg->length to detect over-reads
   msg->data = calloc(1, 32);
   MCTF_ASSERT_PTR_NONNULL(msg->data, cleanup, "calloc msg->data failed");
   p = (char*)msg->data;
   pgmoneta_write_byte(p, 'E');
   pgmoneta_write_int32(p + 1, 0);
   p[5] = 'S';
   memcpy(p + 6, "ERROR", 5);

   // Truncated right after field type byte ('S')
   msg->length = 6;
   MCTF_ASSERT(pgmoneta_extract_error_fields('S', msg, &extracted) != 0, cleanup, "extract_error_fields truncated after field type should fail");
   MCTF_ASSERT_PTR_NULL(extracted, cleanup, "extracted should remain NULL");

   // Unterminated field value within msg->length (NUL exists only past msg->length)
   msg->length = 11;
   MCTF_ASSERT(pgmoneta_extract_error_fields('S', msg, &extracted) != 0, cleanup, "extract_error_fields unterminated matching field should fail");
   MCTF_ASSERT_PTR_NULL(extracted, cleanup, "extracted should remain NULL");
   MCTF_ASSERT(pgmoneta_extract_error_fields('C', msg, &extracted) != 0, cleanup, "extract_error_fields unterminated non-matching field should fail");
   MCTF_ASSERT_PTR_NULL(extracted, cleanup, "extracted should remain NULL");

cleanup:
   if (extracted != NULL)
   {
      free(extracted);
      extracted = NULL;
   }
   if (msg != NULL)
   {
      if (msg->data != NULL)
      {
         free(msg->data);
         msg->data = NULL;
      }
      free(msg);
      msg = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_wal_unit)
{
   char* s = NULL;

   s = pgmoneta_wal_file_name(1, 1, 16 * 1024 * 1024);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "wal_file_name failed");
   MCTF_ASSERT_STR_EQ(s, "000000010000000000000001", cleanup, "wal_file_name result mismatch");
   free(s);
   s = NULL;

cleanup:
   if (s != NULL)
   {
      free(s);
      s = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_base32)
{
   unsigned char* hex = NULL;
   // "MZXW6YTBOI======" is base32 for "foobar".
   // for (i = 0; i < base32_length; i++) sprintf(..., "%02x", base32[i]);
   // It creates a HEX representation of the INPUT BYTES directly, treating them as bytes.
   // The implementation iterates i from 0 to length, and prints base32[i] as hex.
   // So if input is "A", hex is "41".

   unsigned char input[] = "A";
   MCTF_ASSERT_INT_EQ(pgmoneta_convert_base32_to_hex(input, 1, &hex), 0, cleanup, "convert_base32_to_hex 1 failed");
   MCTF_ASSERT_PTR_NONNULL(hex, cleanup, "hex is null 1");
   MCTF_ASSERT_STR_EQ((char*)hex, "41", cleanup, "hex result 1 mismatch ('A' in hex is 41)");
   free(hex);
   hex = NULL;

   unsigned char input2[] = "\x01\x02";
   MCTF_ASSERT_INT_EQ(pgmoneta_convert_base32_to_hex(input2, 2, &hex), 0, cleanup, "convert_base32_to_hex 2 failed");
   MCTF_ASSERT_PTR_NONNULL(hex, cleanup, "hex is null 2");
   MCTF_ASSERT_STR_EQ((char*)hex, "0102", cleanup, "hex result 2 mismatch");
   free(hex);
   hex = NULL;

cleanup:
   if (hex != NULL)
   {
      free(hex);
      hex = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_message_parsing)
{
   struct message* msg = NULL;
   struct message* extracted = NULL;
   char* username = NULL;
   char* database = NULL;
   char* appname = NULL;
   int res = 0;
   void* p = NULL;

   msg = (struct message*)malloc(sizeof(struct message));
   MCTF_ASSERT_PTR_NONNULL(msg, cleanup, "malloc message failed 1");
   msg->kind = 0;
   msg->data = calloc(1, 1024);
   MCTF_ASSERT_PTR_NONNULL(msg->data, cleanup, "calloc msg->data failed 1");
   p = msg->data;

   // The utility expects [Length(4)][Protocol(4)][Key][Val]...

   // We write a dummy length first.

   pgmoneta_write_int32(p, 0);
   p += 4;
   pgmoneta_write_int32(p, 196608);
   p += 4;
   pgmoneta_write_string(p, "user");
   p += 5;
   pgmoneta_write_string(p, "myuser");
   p += 7;
   pgmoneta_write_string(p, "database");
   p += 9;
   pgmoneta_write_string(p, "mydb");
   p += 5;
   pgmoneta_write_string(p, "application_name");
   p += 17;
   pgmoneta_write_string(p, "myapp");
   p += 6;
   pgmoneta_write_byte(p, 0);
   p += 1;

   msg->length = (char*)p - (char*)msg->data;

   res = pgmoneta_extract_username_database(msg, &username, &database, &appname);
   MCTF_ASSERT_INT_EQ(res, 0, cleanup, "extract_username_database failed");
   MCTF_ASSERT_PTR_NONNULL(username, cleanup, "username is null");
   MCTF_ASSERT_PTR_NONNULL(database, cleanup, "database is null");
   MCTF_ASSERT_PTR_NONNULL(appname, cleanup, "appname is null");
   MCTF_ASSERT_STR_EQ(username, "myuser", cleanup, "username mismatch");
   MCTF_ASSERT_STR_EQ(database, "mydb", cleanup, "database mismatch");
   MCTF_ASSERT_STR_EQ(appname, "myapp", cleanup, "appname mismatch");

   free(username);
   username = NULL;
   free(database);
   database = NULL;
   free(appname);
   appname = NULL;
   free(msg->data);
   msg->data = NULL;
   free(msg);
   msg = NULL;

   // Test pgmoneta_extract_message (e.g. ErrorResponse 'E')

   // extract_message expects [Type][Length]... in msg->data

   msg = (struct message*)malloc(sizeof(struct message));
   MCTF_ASSERT_PTR_NONNULL(msg, cleanup, "malloc message failed 2");
   msg->kind = 'E';
   msg->data = calloc(1, 1024);
   MCTF_ASSERT_PTR_NONNULL(msg->data, cleanup, "calloc msg->data failed 2");
   p = msg->data;

   pgmoneta_write_byte(p, 'E');
   p += 1;
   pgmoneta_write_int32(p, 4);
   p += 4;
   msg->length = (char*)p - (char*)msg->data;

   res = pgmoneta_extract_message('E', msg, &extracted);
   MCTF_ASSERT_INT_EQ(res, 0, cleanup, "extract_message failed");
   MCTF_ASSERT_PTR_NONNULL(extracted, cleanup, "extracted message is null");
   MCTF_ASSERT_INT_EQ(extracted->kind, 'E', cleanup, "extracted message kind mismatch");

   pgmoneta_free_message(extracted);
   extracted = NULL;

cleanup:
   if (username != NULL)
   {
      free(username);
      username = NULL;
   }
   if (database != NULL)
   {
      free(database);
      database = NULL;
   }
   if (appname != NULL)
   {
      free(appname);
      appname = NULL;
   }
   if (extracted != NULL)
   {
      pgmoneta_free_message(extracted);
      extracted = NULL;
   }
   if (msg != NULL)
   {
      if (msg->data != NULL)
      {
         free(msg->data);
         msg->data = NULL;
      }
      free(msg);
      msg = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_has_message_with_incomplete_trailing_fragment)
{
   char* command_tag = "SELECT 1";
   bool found = false;
   size_t data_capacity = 0;
   size_t len = 0;
   unsigned char* data = NULL;
   void* p = NULL;

   data_capacity = 1 + 4 + strlen(command_tag) + 1 + 1 + 4;
   data = calloc(1, data_capacity);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "failed to allocate test message buffer");

   p = data;

   /* CommandComplete: Byte1('C') Int32(len) String(command tag) */
   pgmoneta_write_byte(p, 'C');
   p += 1;
   pgmoneta_write_int32(p, 4 + strlen(command_tag) + 1);
   p += 4;
   pgmoneta_write_string(p, command_tag);
   p += strlen(command_tag) + 1;

   /* ReadyForQuery: Byte1('Z') Int32(5) Byte1(status), truncated before status byte */
   pgmoneta_write_byte(p, 'Z');
   p += 1;
   pgmoneta_write_int32(p, 5);
   p += 4;

   len = (size_t)((unsigned char*)p - data);

   found = pgmoneta_has_message('C', data, len);
   MCTF_ASSERT(found, cleanup, "expected complete message to be found");

   found = pgmoneta_has_message('Z', data, len);
   MCTF_ASSERT(!found, cleanup, "incomplete trailing message should not be treated as complete");

cleanup:
   if (data != NULL)
   {
      free(data);
      data = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_permissions)
{
   char* dir = "test_perm_dir";
   char* file = "test_perm_dir/file";
   mode_t mode = 0;
   FILE* f = NULL;

   pgmoneta_delete_directory(dir);
   pgmoneta_mkdir(dir);

   f = fopen(file, "w");
   if (f)
   {
      fflush(f);
      fclose(f);
      f = NULL;
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_permission_recursive(dir), 0, cleanup, "permission_recursive failed");

   mode = pgmoneta_get_permission(file);
   MCTF_ASSERT(mode > 0, cleanup, "get_permission should be > 0");

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   pgmoneta_delete_directory(dir);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_space)
{
   unsigned long total_sp = 0;
   char* dir = "test_space_dir";
   char* file1 = "test_space_dir/small";
   char* file2 = "test_space_dir/big";
   FILE* f = NULL;
   unsigned long biggest = 0;

   total_sp = pgmoneta_total_space(".");
   MCTF_ASSERT(total_sp > 0, cleanup, "total_space should be > 0");

   pgmoneta_mkdir(dir);

   f = fopen(file1, "w");
   if (f)
   {
      fprintf(f, "a");
      fflush(f);
      fclose(f);
      f = NULL;
   }
   f = fopen(file2, "w");
   if (f)
   {
      fprintf(f, "aaaaa");
      fflush(f);
      fclose(f);
      f = NULL;
   }

   biggest = pgmoneta_biggest_file(dir);
   MCTF_ASSERT(biggest >= 5, cleanup, "biggest_file should be >= 5");

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   pgmoneta_delete_directory(dir);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_get_dirent_type)
{
   char dir[] = "test_dirent_type";
   char* file = "test_dirent_type/file.txt";
   char subdir[] = "test_dirent_type/subdir";
   char* link = "test_dirent_type/file_link";
   FILE* f = NULL;
   DIR* d = NULL;

   pgmoneta_delete_directory(dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(dir), 0, cleanup,
                      "failed to create directory");

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(subdir), 0, cleanup,
                      "failed to create subdirectory");

   f = fopen(file, "w");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "failed to create file");
   fclose(f);
   f = NULL;

   MCTF_ASSERT_INT_EQ(symlink("file.txt", link), 0, cleanup,
                      "failed to create symlink");

   d = opendir(dir);
   MCTF_ASSERT_PTR_NONNULL(d, cleanup, "failed to open directory");

   MCTF_ASSERT_INT_EQ(
      pgmoneta_get_dirent_type(dirfd(d), dir, "file.txt", DT_UNKNOWN),
      DT_REG, cleanup, "failed to detect regular file");

   MCTF_ASSERT_INT_EQ(
      pgmoneta_get_dirent_type(dirfd(d), dir, "subdir", DT_UNKNOWN),
      DT_DIR, cleanup, "failed to detect directory");

   MCTF_ASSERT_INT_EQ(
      pgmoneta_get_dirent_type(dirfd(d), dir, "file_link", DT_UNKNOWN),
      DT_LNK, cleanup, "failed to detect symbolic link");

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }

   if (d != NULL)
   {
      closedir(d);
      d = NULL;
   }

   unlink(link);
   pgmoneta_delete_directory(dir);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_files_advanced)
{
   char* src = NULL;
   char* dst = NULL;
   char* sub = NULL;
   char* subfile = NULL;
   char* file_src = NULL;
   char* file_dst = NULL;
   FILE* f = NULL;
   char* to_ptr = NULL;

   src = pgmoneta_append(NULL, "test_adv_src");
   MCTF_ASSERT_PTR_NONNULL(src, cleanup, "append src failed");
   dst = pgmoneta_append(NULL, "test_adv_dst");
   MCTF_ASSERT_PTR_NONNULL(dst, cleanup, "append dst failed");
   sub = pgmoneta_append(NULL, src);
   MCTF_ASSERT_PTR_NONNULL(sub, cleanup, "append sub base failed");
   sub = pgmoneta_append(sub, "/sub");
   MCTF_ASSERT_PTR_NONNULL(sub, cleanup, "append sub failed");
   subfile = pgmoneta_append(NULL, sub);
   MCTF_ASSERT_PTR_NONNULL(subfile, cleanup, "append subfile base failed");
   subfile = pgmoneta_append(subfile, "/file.txt");
   MCTF_ASSERT_PTR_NONNULL(subfile, cleanup, "append subfile failed");

   // Setup source

   pgmoneta_delete_directory(src);
   pgmoneta_delete_directory(dst);

   pgmoneta_mkdir(src);
   pgmoneta_mkdir(sub);
   f = fopen(subfile, "w");
   if (f)
   {
      fprintf(f, "data");
      fflush(f);
      fclose(f);
      f = NULL;
   }

   // Test is_wal_file

   MCTF_ASSERT(pgmoneta_is_wal_file("000000010000000000000001"), cleanup, "is_wal_file positive failed");
   MCTF_ASSERT(!pgmoneta_is_wal_file("history"), cleanup, "is_wal_file negative 1 failed");
   MCTF_ASSERT(!pgmoneta_is_wal_file("000000010000000000000001.partial"), cleanup, "is_wal_file negative 2 failed");

   // Test copy_and_extract basic

   file_src = pgmoneta_append(NULL, src);
   MCTF_ASSERT_PTR_NONNULL(file_src, cleanup, "append file_src base failed");
   file_src = pgmoneta_append(file_src, "/plain.txt");
   MCTF_ASSERT_PTR_NONNULL(file_src, cleanup, "append file_src failed");
   file_dst = pgmoneta_append(NULL, dst);
   MCTF_ASSERT_PTR_NONNULL(file_dst, cleanup, "append file_dst base failed");
   file_dst = pgmoneta_append(file_dst, "/plain.txt");
   MCTF_ASSERT_PTR_NONNULL(file_dst, cleanup, "append file_dst failed");

   pgmoneta_mkdir(dst);
   f = fopen(file_src, "w");
   if (f)
   {
      fprintf(f, "plain");
      fflush(f);
      fclose(f);
      f = NULL;
   }

   to_ptr = strdup(file_dst);
   MCTF_ASSERT_PTR_NONNULL(to_ptr, cleanup, "strdup failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_extract_file(file_src, 0, true, NULL, &to_ptr), 0, cleanup, "extract_file copy failed");
   MCTF_ASSERT(pgmoneta_exists(file_dst), cleanup, "copied file should exist");
   free(to_ptr);
   to_ptr = NULL;

   // Test list_directory (just ensure it runs)

   pgmoneta_list_directory(src);

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   if (to_ptr != NULL)
   {
      free(to_ptr);
      to_ptr = NULL;
   }
   if (src != NULL)
   {
      pgmoneta_delete_directory(src);
      free(src);
      src = NULL;
   }
   if (dst != NULL)
   {
      pgmoneta_delete_directory(dst);
      free(dst);
      dst = NULL;
   }
   if (sub != NULL)
   {
      free(sub);
      sub = NULL;
   }
   if (subfile != NULL)
   {
      free(subfile);
      subfile = NULL;
   }
   if (file_src != NULL)
   {
      free(file_src);
      file_src = NULL;
   }
   if (file_dst != NULL)
   {
      free(file_dst);
      file_dst = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_missing_basic)
{
   // Time functions

   struct timespec start = {100, 0};
   struct timespec end = {105, 500000000}; // 5.5 seconds later
   double seconds = 0;
   double duration = 0;
   char* ts_str = NULL;
   char* user = NULL;
   char* home = NULL;
   char* fpath = "test_del_file.txt";
   FILE* f = NULL;
   char* dir = "test_link_at_dir";

   duration = pgmoneta_compute_duration(start, end);
   MCTF_ASSERT(duration > 5.4 && duration < 5.6, cleanup, "compute_duration failed");

   ts_str = pgmoneta_get_timestamp_string(start, end, &seconds);
   MCTF_ASSERT_PTR_NONNULL(ts_str, cleanup, "get_timestamp_string failed");
   MCTF_ASSERT(seconds > 5.4 && seconds < 5.6, cleanup, "get_timestamp_string seconds mismatch");
   free(ts_str);
   ts_str = NULL;

   // System / User

   user = pgmoneta_get_user_name();
   MCTF_ASSERT_PTR_NONNULL(user, cleanup, "get_user_name failed");

   home = pgmoneta_get_home_directory();
   MCTF_ASSERT_PTR_NONNULL(home, cleanup, "get_home_directory failed");
   free(home);
   home = NULL;

   // File Extended

   f = fopen(fpath, "w");
   if (f)
   {
      fprintf(f, "12345");
      fflush(f);
      fclose(f);
      f = NULL;
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_get_file_size(fpath), 5, cleanup, "get_file_size failed");

   // pgmoneta_delete_file(char* file, struct workers* workers)

   MCTF_ASSERT_INT_EQ(pgmoneta_delete_file(fpath, NULL), 0, cleanup, "delete_file failed");
   MCTF_ASSERT(!pgmoneta_exists(fpath), cleanup, "file should be deleted");

   // Create temp dir for symlink test

   pgmoneta_mkdir(dir);
   pgmoneta_delete_directory(dir);

cleanup:
   if (ts_str != NULL)
   {
      free(ts_str);
      ts_str = NULL;
   }
   if (home != NULL)
   {
      free(home);
      home = NULL;
   }
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   if (pgmoneta_exists(dir))
   {
      pgmoneta_delete_directory(dir);
   }
   if (pgmoneta_exists(fpath))
   {
      pgmoneta_delete_file(fpath, NULL);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_missing_server)
{
   char* s = NULL;
   int server = 0;
   char* id = "20231026120000";
   struct main_configuration* config = NULL;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   s = pgmoneta_get_server_summary(server);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_summary failed");
   free(s);
   s = NULL;

   // Inject wal_shipping config for testing

   strcpy(config->common.servers[server].wal_shipping, "/tmp/wal_ship");

   s = pgmoneta_get_server_wal_shipping(server);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_wal_shipping failed");
   free(s);
   s = NULL;

   s = pgmoneta_get_server_wal_shipping_wal(server);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_wal_shipping_wal failed");
   free(s);
   s = NULL;

   s = pgmoneta_get_server_workspace(server);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_workspace failed");
   // Setup workspace for delete test

   pgmoneta_mkdir(s);

   // Check deletion

   MCTF_ASSERT_INT_EQ(pgmoneta_delete_server_workspace(server, NULL), 0, cleanup, "delete_server_workspace failed");
   MCTF_ASSERT(!pgmoneta_exists(s), cleanup, "workspace should be deleted");
   free(s);
   s = NULL;

   // Identifiers

   s = pgmoneta_get_server_backup_identifier(server, id);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_backup_identifier failed");
   free(s);
   s = NULL;

   s = pgmoneta_get_server_extra_identifier(server, id);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_extra_identifier failed");
   free(s);
   s = NULL;

   s = pgmoneta_get_server_backup_identifier_data(server, id);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_backup_identifier_data failed");
   free(s);
   s = NULL;

   s = pgmoneta_get_server_backup_identifier_data_wal(server, id);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_backup_identifier_data_wal failed");
   free(s);
   s = NULL;

   s = pgmoneta_get_server_backup_identifier_tablespace(server, id, "tbs");
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "get_server_backup_identifier_tablespace failed");
   free(s);
   s = NULL;

cleanup:
   if (s != NULL)
   {
      free(s);
      s = NULL;
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_utils_missing_server_configuration)
{
   void* saved_shmem = NULL;

   pgmoneta_test_setup();
   saved_shmem = shmem;
   shmem = NULL;

   MCTF_ASSERT_PTR_NULL(pgmoneta_get_server_summary(0), cleanup, "get_server_summary should return NULL without config");
   MCTF_ASSERT_PTR_NULL(pgmoneta_get_server_wal_shipping(0), cleanup, "get_server_wal_shipping should return NULL without config");
   MCTF_ASSERT_PTR_NULL(pgmoneta_get_server_wal_shipping_wal(0), cleanup, "get_server_wal_shipping_wal should return NULL without config");
   MCTF_ASSERT_PTR_NULL(pgmoneta_get_server_workspace(0), cleanup, "get_server_workspace should return NULL without config");

cleanup:
   shmem = saved_shmem;
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_utils_missing_wal)
{
   char* dir = NULL;
   char* file1 = NULL;
   char* file2 = NULL;
   char* invalid_file = NULL;
   char* to_dir = NULL;
   char* check_file = NULL;
   struct deque* files = NULL;
   FILE* f = NULL;

   dir = pgmoneta_append(NULL, "test_wal_dir");
   MCTF_ASSERT_PTR_NONNULL(dir, cleanup, "append dir failed");
   pgmoneta_mkdir(dir);

   // Create dummy WAL files (24 chars hex)

   file1 = pgmoneta_append(NULL, dir);
   MCTF_ASSERT_PTR_NONNULL(file1, cleanup, "append file1 base failed");
   file1 = pgmoneta_append(file1, "/000000010000000000000001");
   MCTF_ASSERT_PTR_NONNULL(file1, cleanup, "append file1 failed");
   file2 = pgmoneta_append(NULL, dir);
   MCTF_ASSERT_PTR_NONNULL(file2, cleanup, "append file2 base failed");
   file2 = pgmoneta_append(file2, "/000000010000000000000002");
   MCTF_ASSERT_PTR_NONNULL(file2, cleanup, "append file2 failed");
   invalid_file = pgmoneta_append(NULL, dir);
   MCTF_ASSERT_PTR_NONNULL(invalid_file, cleanup, "append invalid_file base failed");
   invalid_file = pgmoneta_append(invalid_file, "/00000001000000000000000G");
   MCTF_ASSERT_PTR_NONNULL(invalid_file, cleanup, "append invalid_file failed");

   f = fopen(file1, "w");
   if (f)
   {
      fflush(f);
      fclose(f);
      f = NULL;
   }
   f = fopen(file2, "w");
   if (f)
   {
      fflush(f);
      fclose(f);
      f = NULL;
   }
   f = fopen(invalid_file, "w");
   if (f)
   {
      fflush(f);
      fclose(f);
      f = NULL;
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_get_wal_files(dir, &files), 0, cleanup, "get_wal_files failed");
   MCTF_ASSERT_PTR_NONNULL(files, cleanup, "files deque is null");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_size(files), 2, cleanup, "files size should exclude non-hex WAL names");
   pgmoneta_deque_destroy(files);
   files = NULL;

   // number_of_wal_files

   MCTF_ASSERT_INT_EQ(pgmoneta_number_of_wal_files(dir, "000000000000000000000000", NULL), 2, cleanup, "number_of_wal_files failed");

   // copy_wal_files

   to_dir = pgmoneta_append(NULL, "test_wal_dir_copy");
   MCTF_ASSERT_PTR_NONNULL(to_dir, cleanup, "append to_dir failed");
   pgmoneta_mkdir(to_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_copy_wal_files(-1, dir, to_dir, "000000000000000000000000", NULL), 0, cleanup, "copy_wal_files failed");
   check_file = pgmoneta_append(NULL, to_dir);
   MCTF_ASSERT_PTR_NONNULL(check_file, cleanup, "append check_file base failed");
   check_file = pgmoneta_append(check_file, "/000000010000000000000001");
   MCTF_ASSERT_PTR_NONNULL(check_file, cleanup, "append check_file failed");
   MCTF_ASSERT(pgmoneta_exists(check_file), cleanup, "copied WAL file should exist");

cleanup:
   if (f != NULL)
   {
      fclose(f);
      f = NULL;
   }
   if (files != NULL)
   {
      pgmoneta_deque_destroy(files);
      files = NULL;
   }
   if (to_dir != NULL && pgmoneta_exists(to_dir))
   {
      pgmoneta_delete_directory(to_dir);
   }
   if (dir != NULL)
   {
      pgmoneta_delete_directory(dir);
   }
   if (dir != NULL)
   {
      free(dir);
      dir = NULL;
   }
   if (file1 != NULL)
   {
      free(file1);
      file1 = NULL;
   }
   if (file2 != NULL)
   {
      free(file2);
      file2 = NULL;
   }
   if (invalid_file != NULL)
   {
      free(invalid_file);
      invalid_file = NULL;
   }
   if (to_dir != NULL)
   {
      free(to_dir);
      to_dir = NULL;
   }
   if (check_file != NULL)
   {
      free(check_file);
      check_file = NULL;
   }
   if (pgmoneta_exists(dir))
   {
      pgmoneta_delete_directory(dir);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_missing_misc)
{
   // pgmoneta_extract_message_from_data
   // Construct a raw message buffer: Type (1 byte) + Length (4 bytes) + Data
   // Actually extract_message_from_data receives `data`
   // Check declaration: pgmoneta_extract_message_from_data(char type, void* data, size_t data_size, struct message** extracted)
   // Usually `data` is the payload.

   char buffer[1024];
   int len = 8; // 4 bytes for length field itself + 4 bytes content
   int nlen = 0;
   struct message* extracted = NULL;
   char arg0[32];
   char* argv[] = {arg0, NULL};
   struct main_configuration* config = NULL;

   memset(buffer, 0, 1024);
   // Format: Type(1) + Length(4) + Content
   buffer[0] = 'Q';
   nlen = htonl(len);
   memcpy(buffer + 1, &nlen, 4);
   memcpy(buffer + 1 + 4, "TEST", 4);

   MCTF_ASSERT_INT_EQ(pgmoneta_extract_message_from_data('Q', buffer, 9, &extracted), 0, cleanup, "extract_message_from_data failed");
   MCTF_ASSERT_PTR_NONNULL(extracted, cleanup, "extracted message is null");
   MCTF_ASSERT_INT_EQ(extracted->kind, 'Q', cleanup, "extracted message kind mismatch");
   MCTF_ASSERT_INT_EQ(extracted->length, 9, cleanup, "extracted message length mismatch");

   pgmoneta_free_message(extracted);
   extracted = NULL;

   pgmoneta_test_setup();
   config = (struct main_configuration*)shmem;
   if (config != NULL)
   {
      unsigned int original_update_process_title = config->update_process_title;
      config->update_process_title = UPDATE_PROCESS_TITLE_NEVER;
      strcpy(arg0, "pgmoneta");
      pgmoneta_set_proc_title(1, argv, "test", "title");
      config->update_process_title = original_update_process_title;
      config = NULL;
   }
   pgmoneta_test_teardown();

cleanup:
   if (extracted != NULL)
   {
      pgmoneta_free_message(extracted);
      extracted = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_set_proc_title_strict)
{
#if defined(__linux__) || defined(__APPLE__)
   struct main_configuration* config = NULL;
   unsigned int original = UPDATE_PROCESS_TITLE_VERBOSE;
   char area[512];
   char* argv[2];
   char* title = "pgmoneta: test/strict";
   size_t length = strlen(title);
   int nonzero = 0;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");
   original = config->update_process_title;

   /* A command line longer than the 256 byte title buffer */
   memset(area, 'x', sizeof(area) - 1);
   area[sizeof(area) - 1] = '\0';
   argv[0] = area;
   argv[1] = NULL;

   config->update_process_title = UPDATE_PROCESS_TITLE_STRICT;
   pgmoneta_set_proc_title(1, argv, "test", "strict");

   MCTF_ASSERT_STR_EQ(area, title, cleanup, "process title mismatch");
   for (size_t i = length; i < sizeof(area); i++)
   {
      if (area[i] != '\0')
      {
         nonzero++;
      }
   }
   MCTF_ASSERT_INT_EQ(nonzero, 0, cleanup, "bytes after the process title are not cleared");

cleanup:
   if (config != NULL)
   {
      config->update_process_title = original;
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
#else
   MCTF_SKIP("the process title is only written over argv on Linux and macOS");
#endif
}

MCTF_TEST(test_utils_set_proc_title_verbose)
{
#if defined(__linux__) || defined(__APPLE__)
   struct main_configuration* config = NULL;
   unsigned int original = UPDATE_PROCESS_TITLE_VERBOSE;
   char area[512];
   char* argv[2];
   char* title = "pgmoneta: test/verbose";
   size_t length = strlen(title);
   int nonzero = 0;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");
   original = config->update_process_title;

   /* Same size as in test_utils_set_proc_title_strict, as the initial length is only measured once */
   memset(area, 'x', sizeof(area) - 1);
   area[sizeof(area) - 1] = '\0';
   argv[0] = area;
   argv[1] = NULL;

   config->update_process_title = UPDATE_PROCESS_TITLE_VERBOSE;

   /* A short title must not become the limit for the next one */
   pgmoneta_set_proc_title(1, argv, "test", NULL);
   MCTF_ASSERT_STR_EQ(area, "pgmoneta: test", cleanup, "process title mismatch");

   /* The whole initial area is still cleared for the next title */
   memset(area, 'x', sizeof(area) - 1);
   pgmoneta_set_proc_title(1, argv, "test", "verbose");

   MCTF_ASSERT_STR_EQ(area, title, cleanup, "process title mismatch");
   for (size_t i = length; i < sizeof(area); i++)
   {
      if (area[i] != '\0')
      {
         nonzero++;
      }
   }
   MCTF_ASSERT_INT_EQ(nonzero, 0, cleanup, "bytes after the process title are not cleared");

cleanup:
   if (config != NULL)
   {
      config->update_process_title = original;
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
#else
   MCTF_SKIP("the process title is only written over argv on Linux and macOS");
#endif
}

MCTF_TEST(test_utils_delete_directory_null)
{
   MCTF_ASSERT_INT_EQ(pgmoneta_delete_directory(NULL), 1, cleanup, "delete_directory(NULL) should fail safely");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_utils_direct_io)
{
   void* ptr = NULL;
   void* ptr2 = NULL;
   size_t block_size = 0;
   bool direct_io_result = false;

   /* Test aligned allocation with 4096 alignment */
   ptr = pgmoneta_allocate_aligned(8192, 4096);
   MCTF_ASSERT_PTR_NONNULL(ptr, cleanup, "pgmoneta_allocate_aligned(8192, 4096) failed");
   MCTF_ASSERT(((uintptr_t)ptr % 4096) == 0, cleanup, "memory not aligned to 4096");

   memset(ptr, 'A', 8192);
   MCTF_ASSERT(((char*)ptr)[0] == 'A', cleanup, "memory content mismatch at 0");
   MCTF_ASSERT(((char*)ptr)[8191] == 'A', cleanup, "memory content mismatch at end");

   pgmoneta_free_aligned(ptr);
   ptr = NULL;

   /* Test aligned allocation with 512 alignment */
   ptr2 = pgmoneta_allocate_aligned(4096, 512);
   MCTF_ASSERT_PTR_NONNULL(ptr2, cleanup, "pgmoneta_allocate_aligned(4096, 512) failed");
   MCTF_ASSERT(((uintptr_t)ptr2 % 512) == 0, cleanup, "memory not aligned to 512");

   pgmoneta_free_aligned(ptr2);
   ptr2 = NULL;

   /* Test block size detection on root */
   block_size = pgmoneta_get_block_size("/");
   MCTF_ASSERT(block_size > 0, cleanup, "block size for / is 0");

   /* Test block size detection on /tmp */
   block_size = pgmoneta_get_block_size("/tmp");
   MCTF_ASSERT(block_size > 0, cleanup, "block size for /tmp is 0");

   /* Test block size with NULL path returns default */
   block_size = pgmoneta_get_block_size(NULL);
   MCTF_ASSERT(block_size == 4096, cleanup, "block size for NULL should be 4096");

   /* Test block size on non-existent path returns default */
   block_size = pgmoneta_get_block_size("/nonexistent/path/that/does/not/exist");
   MCTF_ASSERT(block_size == 4096, cleanup, "block size for non-existent path should be 4096");

   /* Test free_aligned with NULL is safe */
   pgmoneta_free_aligned(NULL);

#if defined(__linux__)
   /* Test O_DIRECT support check - result depends on filesystem */
   direct_io_result = pgmoneta_direct_io_supported("/tmp");
   /* We don't assert the result since it depends on the filesystem,
    * but we verify the function runs without crashing */
   (void)direct_io_result;

   /* Test with NULL path should return false */
   direct_io_result = pgmoneta_direct_io_supported(NULL);
   MCTF_ASSERT(direct_io_result == false, cleanup, "direct_io_supported(NULL) should be false");

   /* Test with non-existent path should return false */
   direct_io_result = pgmoneta_direct_io_supported("/nonexistent/path");
   MCTF_ASSERT(direct_io_result == false, cleanup, "direct_io_supported on non-existent path should be false");
#endif

cleanup:
   pgmoneta_free_aligned(ptr);
   pgmoneta_free_aligned(ptr2);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_cleanse)
{
   char data[10];
   memset(data, 'A', 10);

   pgmoneta_cleanse(data, 10);

   for (int i = 0; i < 10; i++)
   {
      MCTF_ASSERT(data[i] == 0, cleanup, "pgmoneta_cleanse failed to zero memory");
   }

   /* Test NULL and zero size - should not crash */
   pgmoneta_cleanse(NULL, 10);
   pgmoneta_cleanse(data, 0);

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_parse_lsn)
{
   uint64_t lsn = 0;

   lsn = pgmoneta_lsn_from_string("0/16B0938");
   MCTF_ASSERT_INT_EQ(lsn, 23791928, cleanup, "lsn mismatch 1");

   lsn = pgmoneta_lsn_from_string("1/0");
   MCTF_ASSERT_INT_EQ(lsn, 4294967296, cleanup, "lsn mismatch 2");

   lsn = pgmoneta_lsn_from_string("0/0");
   MCTF_ASSERT_INT_EQ(lsn, 0, cleanup, "lsn mismatch 3");

   lsn = pgmoneta_lsn_from_string("invalid");
   MCTF_ASSERT_INT_EQ(lsn, 0, cleanup, "lsn mismatch 4");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_lsn_parsers_reject_malformed_input)
{
   char* invalid[] = {NULL, "", "1", "/1", "1/", "1//2", "1/2/3", "1/2junk",
                      "100000000/0", "0/100000000", "FFFFFFFFF/1", "1/FFFFFFFFF",
                      "-1/0", "0/-1", "+1/0", "0/+1", " 1/2", "1/ 2", "1/2 ", "0x1/2"};
   uint64_t value;

   for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
   {
      value = UINT64_MAX;
      MCTF_ASSERT_INT_EQ(pgmoneta_string_to_lsn(invalid[i], &value), 1, cleanup, "malformed LSN accepted");
      MCTF_ASSERT(value == 0, cleanup, "failure output not reset");
      MCTF_ASSERT(pgmoneta_lsn_from_string(invalid[i]) == 0, cleanup, "legacy parser accepted malformed LSN");
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_string_to_lsn("1/2", NULL), 1, cleanup, "NULL output accepted");
cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_lsn_parsers_valid_limits)
{
   char* inputs[] = {"0/0", "1/2", "FFFFFFFF/FFFFFFFF", "ffffffff/ffffffff", "aBcD/eF01", "00000001/00000002"};
   uint64_t expected[] = {0, UINT64_C(0x100000002), UINT64_MAX, UINT64_MAX, UINT64_C(0xABCD0000EF01), UINT64_C(0x100000002)};
   uint64_t value;
   char* formatted = NULL;

   for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_string_to_lsn(inputs[i], &value), 0, cleanup, "valid LSN rejected");
      MCTF_ASSERT(value == expected[i], cleanup, "parsed LSN changed");
      MCTF_ASSERT(pgmoneta_lsn_from_string(inputs[i]) == value, cleanup, "parsers disagree");
      formatted = pgmoneta_lsn_to_string(value);
      MCTF_ASSERT_PTR_NONNULL(formatted, cleanup, "formatting failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_string_to_lsn(formatted, &value), 0, cleanup, "roundtrip rejected");
      MCTF_ASSERT(value == expected[i], cleanup, "roundtrip changed");
      free(formatted);
      formatted = NULL;
   }
cleanup:
   free(formatted);
   MCTF_FINISH();
}

MCTF_TEST(test_parse_timestamp)
{
   time_t ts = 0;
   struct tm tm_val;

   ts = pgmoneta_timestamp_from_string("2025-12-23 02:00:00");
   MCTF_ASSERT(ts != 0, cleanup, "timestamp parsing failed");
   MCTF_ASSERT(ts != -1, cleanup, "timestamp parsing error");

   localtime_r(&ts, &tm_val);
   MCTF_ASSERT_INT_EQ(tm_val.tm_year + 1900, 2025, cleanup, "year mismatch");
   MCTF_ASSERT_INT_EQ(tm_val.tm_mon + 1, 12, cleanup, "month mismatch");
   MCTF_ASSERT_INT_EQ(tm_val.tm_mday, 23, cleanup, "day mismatch");
   MCTF_ASSERT_INT_EQ(tm_val.tm_hour, 2, cleanup, "hour mismatch");
   MCTF_ASSERT_INT_EQ(tm_val.tm_min, 0, cleanup, "minute mismatch");
   MCTF_ASSERT_INT_EQ(tm_val.tm_sec, 0, cleanup, "second mismatch");

   ts = pgmoneta_timestamp_from_string("invalid");
   MCTF_ASSERT_INT_EQ(ts, 0, cleanup, "invalid timestamp should return 0");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_count_files)
{
   char template[] = "/tmp/pgmoneta_test_count_XXXXXX";
   char* tmpdir = mkdtemp(template);
   char subdir[256];
   char filepath[256];
   int count;

   pgmoneta_test_setup();

   MCTF_ASSERT_PTR_NONNULL(tmpdir, cleanup, "mkdtemp failed");

   pgmoneta_snprintf(subdir, sizeof(subdir), "%s/sub1", tmpdir);
   mkdir(subdir, 0700);

   pgmoneta_snprintf(subdir, sizeof(subdir), "%s/sub2", tmpdir);
   mkdir(subdir, 0700);

   pgmoneta_snprintf(filepath, sizeof(filepath), "%s/file1.txt", tmpdir);
   fclose(fopen(filepath, "w"));

   pgmoneta_snprintf(filepath, sizeof(filepath), "%s/file2.txt", tmpdir);
   fclose(fopen(filepath, "w"));

   pgmoneta_snprintf(filepath, sizeof(filepath), "%s/sub1/file3.txt", tmpdir);
   fclose(fopen(filepath, "w"));

   pgmoneta_snprintf(filepath, sizeof(filepath), "%s/sub2/file4.txt", tmpdir);
   fclose(fopen(filepath, "w"));

   pgmoneta_snprintf(filepath, sizeof(filepath), "%s/sub2/file5.txt", tmpdir);
   fclose(fopen(filepath, "w"));

   count = pgmoneta_count_files(tmpdir);
   MCTF_ASSERT_INT_EQ(count, 5, cleanup, "expected 5 files");

   MCTF_ASSERT_INT_EQ(pgmoneta_count_files(NULL), 0, cleanup, "NULL should return 0");

cleanup:
   if (tmpdir != NULL)
   {
      pgmoneta_delete_directory(tmpdir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_utils_append_numbers)
{
   char* s = NULL;

   /* The largest value of each type is the corner case: it needs every digit
      the buffer can hold, so a size argument that is one short truncates it
      silently rather than overflowing. */
   s = pgmoneta_append_int(NULL, INT_MIN);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_int returned NULL");
   MCTF_ASSERT_STR_EQ(s, "-2147483648", cleanup, "append_int truncated INT_MIN");
   free(s);
   s = NULL;

   s = pgmoneta_append_int(NULL, INT_MAX);
   MCTF_ASSERT_STR_EQ(s, "2147483647", cleanup, "append_int wrong for INT_MAX");
   free(s);
   s = NULL;

   s = pgmoneta_append_int(NULL, 0);
   MCTF_ASSERT_STR_EQ(s, "0", cleanup, "append_int wrong for 0");
   free(s);
   s = NULL;

   s = pgmoneta_append_ulong(NULL, ULONG_MAX);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_ulong returned NULL");
   MCTF_ASSERT_STR_EQ(s, "18446744073709551615", cleanup, "append_ulong truncated ULONG_MAX");
   free(s);
   s = NULL;

   s = pgmoneta_append_ulong(NULL, 0UL);
   MCTF_ASSERT_STR_EQ(s, "0", cleanup, "append_ulong wrong for 0");
   free(s);
   s = NULL;

   /* Appending onto an existing string must concatenate, not replace */
   s = pgmoneta_append_int(NULL, 42);
   s = pgmoneta_append_int(s, 7);
   MCTF_ASSERT_STR_EQ(s, "427", cleanup, "append_int did not concatenate");
   free(s);
   s = NULL;

   s = pgmoneta_append(NULL, "n=");
   s = pgmoneta_append_ulong(s, ULONG_MAX);
   MCTF_ASSERT_STR_EQ(s, "n=18446744073709551615", cleanup, "append_ulong did not concatenate");
   free(s);
   s = NULL;

cleanup:
   free(s);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_append_null_handling)
{
   char* s = NULL;

   /* A NULL original is the empty string, and a NULL addition is a no-op */
   s = pgmoneta_append(NULL, "abc");
   MCTF_ASSERT_STR_EQ(s, "abc", cleanup, "append onto NULL failed");

   s = pgmoneta_append(s, NULL);
   MCTF_ASSERT_STR_EQ(s, "abc", cleanup, "append of NULL changed the string");

   s = pgmoneta_append_char(s, 'd');
   MCTF_ASSERT_STR_EQ(s, "abcd", cleanup, "append_char failed");

cleanup:
   free(s);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_format_and_append_long)
{
   char* s = NULL;
   char big[512];

   /* Longer than any fixed buffer the helpers used to rely on */
   memset(&big[0], 'x', sizeof(big) - 1);
   big[sizeof(big) - 1] = '\0';

   s = pgmoneta_format_and_append(NULL, "%s", &big[0]);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "format_and_append returned NULL");
   MCTF_ASSERT_INT_EQ((int)strlen(s), (int)sizeof(big) - 1, cleanup, "format_and_append truncated");

   s = pgmoneta_format_and_append(s, "|%d", INT_MIN);
   MCTF_ASSERT_INT_EQ((int)strlen(s), (int)sizeof(big) - 1 + 12, cleanup, "format_and_append appended wrong length");

cleanup:
   free(s);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_append_bool)
{
   char* s = NULL;

   /* append_bool has no numeric-width corner case, but false was never
      exercised anywhere in the suite before this. */
   s = pgmoneta_append_bool(NULL, false);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_bool returned NULL for false");
   MCTF_ASSERT_STR_EQ(s, "false", cleanup, "append_bool wrong for false");
   free(s);
   s = NULL;

   s = pgmoneta_append_bool(NULL, true);
   MCTF_ASSERT_STR_EQ(s, "true", cleanup, "append_bool wrong for true");
   free(s);
   s = NULL;

   /* Concatenation, the same corner case already covered for int/ulong. */
   s = pgmoneta_append_bool(NULL, true);
   s = pgmoneta_append_char(s, ' ');
   s = pgmoneta_append_bool(s, false);
   MCTF_ASSERT_STR_EQ(s, "true false", cleanup, "append_bool did not concatenate");

cleanup:
   free(s);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_append_ullong)
{
   char* s = NULL;

   /* Same class of bug as the append_ulong / append_double corner cases
      above: format_and_append sizes its buffer from vsnprintf(NULL, 0, ...),
      so the boundary worth pinning is the widest value the type can hold. */
   s = pgmoneta_append_ullong(NULL, 0ULL);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_ullong returned NULL");
   MCTF_ASSERT_STR_EQ(s, "0", cleanup, "append_ullong wrong for 0");
   free(s);
   s = NULL;

   s = pgmoneta_append_ullong(NULL, ULLONG_MAX);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_ullong returned NULL for ULLONG_MAX");
   MCTF_ASSERT_STR_EQ(s, "18446744073709551615", cleanup, "append_ullong truncated ULLONG_MAX");
   free(s);
   s = NULL;

   s = pgmoneta_append_ullong(NULL, 1ULL);
   s = pgmoneta_append_ullong(s, ULLONG_MAX);
   MCTF_ASSERT_STR_EQ(s, "118446744073709551615", cleanup, "append_ullong did not concatenate");

cleanup:
   free(s);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_append_double_special_values)
{
   char* s = NULL;

   /* format_and_append sizes its buffer with vsnprintf(NULL, 0, ...) before
      formatting. NAN and INFINITY are the one input class where a naive
      length precomputation could plausibly disagree with the C library
      between the sizing pass and the write pass (glibc's printf writes
      "nan"/"inf" for both, but that is a library guarantee worth pinning
      with a test rather than assuming). */
   s = pgmoneta_append_double(NULL, NAN);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_double returned NULL for NAN");
   MCTF_ASSERT(strstr(s, "nan") != NULL, cleanup, "append_double did not format NAN as nan");
   free(s);
   s = NULL;

   s = pgmoneta_append_double(NULL, INFINITY);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_double returned NULL for INFINITY");
   MCTF_ASSERT(strstr(s, "inf") != NULL, cleanup, "append_double did not format INFINITY as inf");
   free(s);
   s = NULL;

   s = pgmoneta_append_double(NULL, -INFINITY);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_double returned NULL for -INFINITY");
   MCTF_ASSERT(strstr(s, "-inf") != NULL, cleanup, "append_double did not format -INFINITY as -inf");
   free(s);
   s = NULL;

   s = pgmoneta_append_double(NULL, -1e19);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_double returned NULL for -1e19");
   MCTF_ASSERT_STR_EQ(s, "-10000000000000000000.000000", cleanup, "append_double wrong for -1e19");

cleanup:
   free(s);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_append_double)
{
   char* s = NULL;

   /* %lf writes the whole integer part, so a large double needs far more
      room than any small fixed buffer: 1e19 alone is 20 digits before the
      six decimals. */
   s = pgmoneta_append_double(NULL, 1e19);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_double returned NULL");
   MCTF_ASSERT_STR_EQ(s, "10000000000000000000.000000", cleanup, "append_double truncated 1e19");
   free(s);
   s = NULL;

   s = pgmoneta_append_double(NULL, 0.5);
   MCTF_ASSERT_STR_EQ(s, "0.500000", cleanup, "append_double wrong for 0.5");
   free(s);
   s = NULL;

   s = pgmoneta_append_double_precision(NULL, 1e19, 2);
   MCTF_ASSERT_PTR_NONNULL(s, cleanup, "append_double_precision returned NULL");
   MCTF_ASSERT_STR_EQ(s, "10000000000000000000.00", cleanup, "append_double_precision truncated 1e19");
   free(s);
   s = NULL;

   s = pgmoneta_append_double_precision(NULL, 3.14159, 3);
   MCTF_ASSERT_STR_EQ(s, "3.142", cleanup, "append_double_precision wrong for 3.14159");
   free(s);
   s = NULL;

cleanup:
   free(s);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_copy_string)
{
   char* src = "hello";
   char* dest = NULL;

   MCTF_ASSERT(pgmoneta_copy_string(src, &dest) == 0, cleanup, "copy_string basic failed");
   MCTF_ASSERT_PTR_NONNULL(dest, cleanup, "dest should not be NULL");
   MCTF_ASSERT_STR_EQ(dest, "hello", cleanup, "copy_string content mismatch");
   MCTF_ASSERT(dest != src, cleanup, "dest must not alias the source pointer");
   free(dest);
   dest = NULL;

   MCTF_ASSERT(pgmoneta_copy_string("", &dest) == 0, cleanup, "copy_string empty failed");
   MCTF_ASSERT_PTR_NONNULL(dest, cleanup, "dest should not be NULL for empty string");
   MCTF_ASSERT_STR_EQ(dest, "", cleanup, "copy_string empty content mismatch");
   free(dest);
   dest = NULL;

   MCTF_ASSERT(pgmoneta_copy_string(NULL, &dest) != 0, cleanup, "copy_string NULL should return non-zero");
   MCTF_ASSERT_PTR_NULL(dest, cleanup, "dest should remain NULL for NULL input");

   MCTF_ASSERT(pgmoneta_copy_string("hello", NULL) != 0, cleanup, "copy_string NULL to should return non-zero");
   MCTF_ASSERT(pgmoneta_copy_string(NULL, NULL) != 0, cleanup, "copy_string both NULL should return non-zero");

cleanup:
   if (dest != NULL)
   {
      free(dest);
      dest = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_extract_username_database_without_database)
{
   struct message* msg = NULL;
   char* username = NULL;
   char* database = NULL;
   char* appname = NULL;
   int res = 0;
   void* p = NULL;

   msg = (struct message*)malloc(sizeof(struct message));
   MCTF_ASSERT_PTR_NONNULL(msg, cleanup, "malloc message failed");
   msg->kind = 0;
   msg->data = calloc(1, 1024);
   MCTF_ASSERT_PTR_NONNULL(msg->data, cleanup, "calloc msg->data failed");
   p = msg->data;

   /* Startup packet with user but no database key: [Length][Protocol][Key][Val]... */
   pgmoneta_write_int32(p, 0);
   p += 4;
   pgmoneta_write_int32(p, 196608);
   p += 4;
   pgmoneta_write_string(p, "user");
   p += 5;
   pgmoneta_write_string(p, "test");
   p += 5;
   pgmoneta_write_byte(p, 0);
   p += 1;

   msg->length = (char*)p - (char*)msg->data;

   res = pgmoneta_extract_username_database(msg, &username, &database, &appname);
   MCTF_ASSERT_INT_EQ(res, 0, cleanup, "extract_username_database failed");
   MCTF_ASSERT_PTR_NONNULL(username, cleanup, "username is null");
   MCTF_ASSERT_PTR_NONNULL(database, cleanup, "database is null");
   MCTF_ASSERT_STR_EQ(username, "test", cleanup, "username mismatch");
   MCTF_ASSERT_STR_EQ(database, "test", cleanup, "database mismatch");
   MCTF_ASSERT(database != username, cleanup, "database must not alias username");
   MCTF_ASSERT_PTR_NULL(appname, cleanup, "appname should be null");

   /* Free exactly once each: double-free here aborts under ASan */
   free(username);
   username = NULL;
   free(database);
   database = NULL;

cleanup:
   if (username != NULL)
   {
      free(username);
      username = NULL;
   }
   if (database != NULL)
   {
      free(database);
      database = NULL;
   }
   if (appname != NULL)
   {
      free(appname);
      appname = NULL;
   }
   if (msg != NULL)
   {
      if (msg->data != NULL)
      {
         free(msg->data);
         msg->data = NULL;
      }
      free(msg);
      msg = NULL;
   }
   MCTF_FINISH();
}

/* Both username and database missing must log + return 1 with NULL outs.
 * NEGATIVE because pgmoneta_log_error emits an ERROR line (see doc/TEST.md). */
MCTF_TEST_NEGATIVE(test_utils_extract_username_database_missing_both)
{
   struct message* msg = NULL;
   char* username = NULL;
   char* database = NULL;
   char* appname = NULL;
   int res = 0;
   void* p = NULL;

   msg = (struct message*)malloc(sizeof(struct message));
   MCTF_ASSERT_PTR_NONNULL(msg, cleanup, "malloc message failed");
   msg->kind = 0;
   msg->data = calloc(1, 1024);
   MCTF_ASSERT_PTR_NONNULL(msg->data, cleanup, "calloc msg->data failed");
   p = msg->data;

   /* Startup packet with neither user nor database: only application_name */
   pgmoneta_write_int32(p, 0);
   p += 4;
   pgmoneta_write_int32(p, 196608);
   p += 4;
   pgmoneta_write_string(p, "application_name");
   p += 17;
   pgmoneta_write_string(p, "myapp");
   p += 6;
   pgmoneta_write_byte(p, 0);
   p += 1;

   msg->length = (char*)p - (char*)msg->data;

   res = pgmoneta_extract_username_database(msg, &username, &database, &appname);
   MCTF_ASSERT_INT_EQ(res, 1, cleanup, "extract should fail when both username and database are missing");
   MCTF_ASSERT_PTR_NULL(username, cleanup, "username should be NULL on error");
   MCTF_ASSERT_PTR_NULL(database, cleanup, "database should be NULL on error");
   MCTF_ASSERT_PTR_NULL(appname, cleanup, "appname should be NULL on error");

cleanup:
   if (username != NULL)
   {
      free(username);
      username = NULL;
   }
   if (database != NULL)
   {
      free(database);
      database = NULL;
   }
   if (appname != NULL)
   {
      free(appname);
      appname = NULL;
   }
   if (msg != NULL)
   {
      if (msg->data != NULL)
      {
         free(msg->data);
         msg->data = NULL;
      }
      free(msg);
      msg = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_utils_extract_username_database_missing_value)
{
   struct message* msg = NULL;
   char* username = NULL;
   char* database = NULL;
   char* appname = NULL;
   int res = 0;
   void* p = NULL;

   msg = (struct message*)calloc(1, sizeof(struct message));
   MCTF_ASSERT_PTR_NONNULL(msg, cleanup, "message allocation failed");
   msg->data = calloc(1, 14);
   MCTF_ASSERT_PTR_NONNULL(msg->data, cleanup, "message data allocation failed");
   p = msg->data;

   /* A startup packet with a user key but no value, followed by its terminator. */
   pgmoneta_write_int32(p, 14);
   p += 4;
   pgmoneta_write_int32(p, 196608);
   p += 4;
   pgmoneta_write_string(p, "user");
   p += 5;
   pgmoneta_write_byte(p, 0);
   p += 1;
   msg->length = (char*)p - (char*)msg->data;

   res = pgmoneta_extract_username_database(msg, &username, &database, &appname);
   MCTF_ASSERT_INT_EQ(res, 1, cleanup, "incomplete startup parameter should be rejected");
   MCTF_ASSERT_PTR_NULL(username, cleanup, "username should remain NULL");
   MCTF_ASSERT_PTR_NULL(database, cleanup, "database should remain NULL");
   MCTF_ASSERT_PTR_NULL(appname, cleanup, "appname should remain NULL");

cleanup:
   free(username);
   free(database);
   free(appname);
   if (msg != NULL)
   {
      free(msg->data);
      free(msg);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_utils_copy_directory_exclusions)
{
   char base[] = "test_copy_dir_excl";
   char src[] = "test_copy_dir_excl/src";
   char sub[] = "test_copy_dir_excl/src/sub";
   char dst[] = "test_copy_dir_excl/dst";
   char* files[] = {"test_copy_dir_excl/src/sub/first.txt", "test_copy_dir_excl/src/mid.txt",
                    "test_copy_dir_excl/src/last.txt", "test_copy_dir_excl/src/keep.txt", NULL};
   char* excluded[] = {"test_copy_dir_excl/src/sub/first.txt", "test_copy_dir_excl/src/mid.txt",
                       "test_copy_dir_excl/src/last.txt", NULL};
   FILE* f = NULL;

   pgmoneta_delete_directory(base);
   pgmoneta_mkdir(base);
   pgmoneta_mkdir(src);
   pgmoneta_mkdir(sub);

   for (int i = 0; files[i] != NULL; i++)
   {
      f = fopen(files[i], "w");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "could not create %s", files[i]);
      fprintf(f, "data");
      fclose(f);
      f = NULL;
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_copy_directory(-1, "test_copy_dir_excl/src/", dst, excluded, NULL), 0, cleanup, "copy_directory failed");
   MCTF_ASSERT(pgmoneta_exists("test_copy_dir_excl/dst/keep.txt"), cleanup, "keep.txt should be copied");
   MCTF_ASSERT(!pgmoneta_exists("test_copy_dir_excl/dst/sub/first.txt"), cleanup, "first.txt should be excluded");
   MCTF_ASSERT(!pgmoneta_exists("test_copy_dir_excl/dst/mid.txt"), cleanup, "mid.txt should be excluded");
   MCTF_ASSERT(!pgmoneta_exists("test_copy_dir_excl/dst/last.txt"), cleanup, "last.txt should be excluded");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   pgmoneta_delete_directory(base);
   MCTF_FINISH();
}

MCTF_TEST(test_utils_split_null_and_empty)
{
   char** results = NULL;
   int count = 42;

   MCTF_ASSERT(pgmoneta_split(NULL, &results, &count, ',') != 0, cleanup, "split with NULL string should fail");
   MCTF_ASSERT_PTR_NULL(results, cleanup, "results should be NULL on NULL string");
   MCTF_ASSERT_INT_EQ(count, 0, cleanup, "count should be 0 on NULL string");

   count = 42;
   MCTF_ASSERT(pgmoneta_split("a,b", NULL, &count, ',') != 0, cleanup, "split with NULL results should fail");
   MCTF_ASSERT_INT_EQ(count, 0, cleanup, "count should be 0 on NULL results");

   MCTF_ASSERT(pgmoneta_split("a,b", &results, NULL, ',') != 0, cleanup, "split with NULL count should fail");
   MCTF_ASSERT_PTR_NULL(results, cleanup, "results should be NULL on NULL count");

   count = 42;
   MCTF_ASSERT_INT_EQ(pgmoneta_split("", &results, &count, ','), 0, cleanup, "split on empty string should succeed");
   MCTF_ASSERT_INT_EQ(count, 0, cleanup, "empty string split count should be 0");
   MCTF_ASSERT_PTR_NONNULL(results, cleanup, "empty string split results should not be NULL");
   MCTF_ASSERT_PTR_NULL(results[0], cleanup, "empty string split results[0] should be NULL");

cleanup:
   if (results != NULL)
   {
      free(results);
      results = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_management_read_json_bounds)
{
   int sv[2] = {-1, -1};
   uint8_t compression = 0;
   uint8_t encryption = 0;
   struct json* json = NULL;
   unsigned char wrap_payload[8] = {
      MANAGEMENT_COMPRESSION_NONE,
      MANAGEMENT_ENCRYPTION_NONE,
      0xFF, 0xFF, 0xFF, 0xFF,
      '{', '}'};
   unsigned char oversize_payload[8] = {
      MANAGEMENT_COMPRESSION_NONE,
      MANAGEMENT_ENCRYPTION_NONE,
      0xFE, 0xFF, 0xFF, 0xFF,
      '{', '}'};
   unsigned char empty_comp_payload[6] = {
      MANAGEMENT_COMPRESSION_GZIP,
      MANAGEMENT_ENCRYPTION_NONE,
      0x00, 0x00, 0x00, 0x00};

   MCTF_ASSERT(pgmoneta_management_read_json(NULL, -1, NULL, NULL, NULL) != 0, cleanup, "NULL json pointer must fail");

   MCTF_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, cleanup, "socketpair failed");
   MCTF_ASSERT(write(sv[1], wrap_payload, sizeof(wrap_payload)) == (ssize_t)sizeof(wrap_payload), cleanup, "write wrap_payload failed");
   close(sv[1]);
   sv[1] = -1;
   MCTF_ASSERT(pgmoneta_management_read_json(NULL, sv[0], &compression, &encryption, &json) != 0, cleanup, "UINT32_MAX string length must fail");
   MCTF_ASSERT_PTR_NULL(json, cleanup, "json must remain NULL on UINT32_MAX length error");
   close(sv[0]);
   sv[0] = -1;

   MCTF_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, cleanup, "oversize socketpair failed");
   MCTF_ASSERT(write(sv[1], oversize_payload, sizeof(oversize_payload)) == (ssize_t)sizeof(oversize_payload), cleanup, "write oversize_payload failed");
   close(sv[1]);
   sv[1] = -1;
   MCTF_ASSERT(pgmoneta_management_read_json(NULL, sv[0], &compression, &encryption, &json) != 0, cleanup, "oversized string length must fail");
   MCTF_ASSERT_PTR_NULL(json, cleanup, "json must remain NULL on oversized length error");
   close(sv[0]);
   sv[0] = -1;

   MCTF_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, cleanup, "second socketpair failed");
   MCTF_ASSERT(write(sv[1], empty_comp_payload, sizeof(empty_comp_payload)) == (ssize_t)sizeof(empty_comp_payload), cleanup, "write empty_comp_payload failed");
   close(sv[1]);
   sv[1] = -1;
   MCTF_ASSERT(pgmoneta_management_read_json(NULL, sv[0], &compression, &encryption, &json) != 0, cleanup, "empty compressed payload must fail");
   MCTF_ASSERT_PTR_NULL(json, cleanup, "json must remain NULL on empty compressed payload");

cleanup:
   if (sv[0] >= 0)
   {
      close(sv[0]);
   }
   if (sv[1] >= 0)
   {
      close(sv[1]);
   }
   pgmoneta_json_destroy(json);
   MCTF_FINISH();
}

MCTF_TEST(test_extract_message_logs_notice_response)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   int saved_log_type = 0;
   int saved_log_level = 0;
   char saved_log_path[MAX_PATH];
   char log_path[MAX_PATH];
   int log_fd = -1;
   bool unlink_log = false;
   unsigned char stream_buf[64];
   size_t n_len = 0;
   size_t total_len = 0;
   struct message stream_msg;
   struct message* extracted = NULL;
   FILE* lf = NULL;
   char log_buf[4096];
   size_t read_bytes = 0;
   char* first = NULL;
   char* second = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shmem configuration unavailable");

   saved_log_type = config->common.log_type;
   saved_log_level = config->common.log_level;
   memcpy(saved_log_path, config->common.log_path, sizeof(saved_log_path));

   memset(log_path, 0, sizeof(log_path));
   pgmoneta_snprintf(log_path, sizeof(log_path), "%s/pgmoneta_notice_log_XXXXXX", TEST_BASE_DIR);

   log_fd = mkstemp(log_path);
   MCTF_ASSERT(log_fd != -1, cleanup, "mkstemp failed for notice log");
   close(log_fd);
   log_fd = -1;
   unlink_log = true;

   pgmoneta_stop_logging();
   config->common.log_type = PGMONETA_LOGGING_TYPE_FILE;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_WARN;
   pgmoneta_snprintf(config->common.log_path, sizeof(config->common.log_path), "%s", log_path);
   MCTF_ASSERT_INT_EQ(pgmoneta_start_logging(), 0, cleanup, "pgmoneta_start_logging failed");

   /* Build NoticeResponse ('N'): 'M' "test notice\0" + 'C' "00000\0" + '\0' */
   memset(stream_buf, 0, sizeof(stream_buf));
   stream_buf[0] = 'N';
   size_t pos = 5;
   stream_buf[pos++] = 'M';
   memcpy(stream_buf + pos, "test notice", 12);
   pos += 12;
   stream_buf[pos++] = 'C';
   memcpy(stream_buf + pos, "00000", 6);
   pos += 6;
   stream_buf[pos++] = '\0';
   n_len = pos - 1;
   pgmoneta_write_int32(stream_buf + 1, (int32_t)n_len);

   /* Append ReadyForQuery ('Z') */
   stream_buf[pos] = 'Z';
   pgmoneta_write_int32(stream_buf + pos + 1, 5);
   stream_buf[pos + 5] = 'I';
   total_len = pos + 6;

   memset(&stream_msg, 0, sizeof(stream_msg));
   stream_msg.kind = 'N';
   stream_msg.length = (ssize_t)total_len;
   stream_msg.data = stream_buf;

   MCTF_ASSERT_INT_EQ(pgmoneta_extract_message('Z', &stream_msg, &extracted), 0, cleanup,
                      "pgmoneta_extract_message('Z') failed");
   MCTF_ASSERT_PTR_NONNULL(extracted, cleanup, "extracted message is NULL");
   MCTF_ASSERT_INT_EQ(extracted->kind, 'Z', cleanup, "expected ReadyForQuery kind");
   pgmoneta_free_message(extracted);
   extracted = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_extract_message_from_data('Z', stream_buf, total_len, &extracted), 0, cleanup,
                      "pgmoneta_extract_message_from_data('Z') failed");
   MCTF_ASSERT_PTR_NONNULL(extracted, cleanup, "extracted message from data is NULL");
   MCTF_ASSERT_INT_EQ(extracted->kind, 'Z', cleanup, "expected ReadyForQuery kind from data");
   pgmoneta_free_message(extracted);
   extracted = NULL;

   /* Truncated NoticeResponse must not read past data_size */
   MCTF_ASSERT_INT_EQ(pgmoneta_extract_message_from_data('Z', stream_buf, 6, &extracted), 1, cleanup,
                      "truncated NoticeResponse should fail cleanly");
   MCTF_ASSERT_PTR_NULL(extracted, cleanup, "extracted should remain NULL on truncated data");

   pgmoneta_stop_logging();

   lf = fopen(log_path, "r");
   MCTF_ASSERT_PTR_NONNULL(lf, cleanup, "failed to open temp log file");
   read_bytes = fread(log_buf, 1, sizeof(log_buf) - 1, lf);
   fclose(lf);
   lf = NULL;
   log_buf[read_bytes] = '\0';

   first = strstr(log_buf, "Notice response message: test notice (SQLSTATE code: 00000)");
   MCTF_ASSERT_PTR_NONNULL(first, cleanup, "NoticeResponse was not logged during pgmoneta_extract_message");
   second = strstr(first + 1, "Notice response message: test notice (SQLSTATE code: 00000)");
   MCTF_ASSERT_PTR_NONNULL(second, cleanup, "NoticeResponse was not logged during pgmoneta_extract_message_from_data");

cleanup:
   pgmoneta_free_message(extracted);
   if (lf != NULL)
   {
      fclose(lf);
   }
   if (log_fd != -1)
   {
      close(log_fd);
   }
   pgmoneta_stop_logging();
   if (config != NULL)
   {
      config->common.log_type = saved_log_type;
      config->common.log_level = saved_log_level;
      memcpy(config->common.log_path, saved_log_path, sizeof(saved_log_path));
      pgmoneta_start_logging();
   }
   if (unlink_log)
   {
      unlink(log_path);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_query_execute_logs_notice_once)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   int saved_log_type = 0;
   int saved_log_level = 0;
   char saved_log_path[MAX_PATH];
   char log_path[MAX_PATH];
   int log_fd = -1;
   bool unlink_log = false;
   int sv[2] = {-1, -1};
   unsigned char reply_buf[96];
   size_t n_len = 0;
   size_t c_len = 0;
   size_t total_len = 0;
   struct message* query_msg = NULL;
   struct query_response* resp = NULL;
   FILE* lf = NULL;
   char log_buf[4096];
   size_t read_bytes = 0;
   char* first = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shmem configuration is NULL");

   saved_log_type = config->common.log_type;
   saved_log_level = config->common.log_level;
   memcpy(saved_log_path, config->common.log_path, sizeof(saved_log_path));

   pgmoneta_snprintf(log_path, sizeof(log_path), "%s/pgmoneta-query-notice-XXXXXX", TEST_BASE_DIR);
   log_fd = mkstemp(log_path);
   MCTF_ASSERT(log_fd != -1, cleanup, "failed to create temp log file");
   close(log_fd);
   log_fd = -1;
   unlink_log = true;

   pgmoneta_stop_logging();
   config->common.log_type = PGMONETA_LOGGING_TYPE_FILE;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_INFO;
   pgmoneta_snprintf(config->common.log_path, sizeof(config->common.log_path), "%s", log_path);
   MCTF_ASSERT_INT_EQ(pgmoneta_start_logging(), 0, cleanup, "failed to start file logging");

   /* Build NoticeResponse ('N') + CommandComplete ('C') + ReadyForQuery ('Z') */
   memset(reply_buf, 0, sizeof(reply_buf));
   n_len = 4 + 2 + sizeof("test notice") + 2 + sizeof("00000") + 1;
   reply_buf[0] = 'N';
   pgmoneta_write_int32(reply_buf + 1, (int32_t)n_len);
   reply_buf[5] = 'M';
   memcpy(reply_buf + 6, "test notice", sizeof("test notice"));
   reply_buf[6 + sizeof("test notice")] = 'C';
   memcpy(reply_buf + 6 + sizeof("test notice") + 1, "00000", sizeof("00000"));
   reply_buf[1 + n_len - 1] = '\0';
   total_len = 1 + n_len;

   c_len = 4 + sizeof("SELECT 1");
   reply_buf[total_len] = 'C';
   pgmoneta_write_int32(reply_buf + total_len + 1, (int32_t)c_len);
   memcpy(reply_buf + total_len + 5, "SELECT 1", sizeof("SELECT 1"));
   total_len += 1 + c_len;

   reply_buf[total_len] = 'Z';
   pgmoneta_write_int32(reply_buf + total_len + 1, 5);
   reply_buf[total_len + 5] = 'I';
   total_len += 6;

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0, cleanup, "socketpair failed");
   MCTF_ASSERT(write(sv[1], reply_buf, total_len) == (ssize_t)total_len, cleanup, "write reply_buf failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_create_query_message("SELECT 1", &query_msg), MESSAGE_STATUS_OK, cleanup,
                      "pgmoneta_create_query_message failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_query_execute(NULL, sv[0], query_msg, &resp), 0, cleanup,
                      "pgmoneta_query_execute failed");

   pgmoneta_stop_logging();

   lf = fopen(log_path, "r");
   MCTF_ASSERT_PTR_NONNULL(lf, cleanup, "failed to open temp log file");
   read_bytes = fread(log_buf, 1, sizeof(log_buf) - 1, lf);
   fclose(lf);
   lf = NULL;
   log_buf[read_bytes] = '\0';

   first = strstr(log_buf, "Notice response message: test notice (SQLSTATE code: 00000)");
   MCTF_ASSERT_PTR_NONNULL(first, cleanup, "NoticeResponse was not logged");
   MCTF_ASSERT_PTR_NULL(strstr(first + 1, "Notice response message: test notice (SQLSTATE code: 00000)"), cleanup,
                        "NoticeResponse must be logged only once per query reply");

cleanup:
   pgmoneta_free_message(query_msg);
   pgmoneta_free_query_response(resp);
   if (sv[0] >= 0)
   {
      close(sv[0]);
   }
   if (sv[1] >= 0)
   {
      close(sv[1]);
   }
   if (lf != NULL)
   {
      fclose(lf);
   }
   if (log_fd != -1)
   {
      close(log_fd);
   }
   pgmoneta_stop_logging();
   if (config != NULL)
   {
      config->common.log_type = saved_log_type;
      config->common.log_level = saved_log_level;
      memcpy(config->common.log_path, saved_log_path, sizeof(saved_log_path));
      pgmoneta_start_logging();
   }
   if (unlink_log)
   {
      unlink(log_path);
   }
   MCTF_FINISH();
}

static int
get_status_workspace_free_space(struct main_configuration* config, uint64_t* workspace_free_space)
{
   int sv[2] = {-1, -1};
   pid_t child = -1;
   int status = 0;
   struct timeval timeout = {.tv_sec = 10, .tv_usec = 0};
   struct json* reply = NULL;
   struct json* response = NULL;
   struct json* servers = NULL;
   struct json_iterator* iter = NULL;
   struct json* server_js = NULL;
   int ret = 1;

   *workspace_free_space = 0;

   if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
   {
      return 1;
   }

   fflush(NULL);
   child = fork();
   if (child == 0)
   {
      struct json* payload = NULL;
      struct json* request = NULL;

      close(sv[0]);
      shmem = config;
      alarm(10);

      if (pgmoneta_management_create_header(MANAGEMENT_STATUS, MANAGEMENT_COMPRESSION_NONE,
                                            MANAGEMENT_ENCRYPTION_NONE, MANAGEMENT_OUTPUT_FORMAT_JSON,
                                            false, &payload) ||
          pgmoneta_management_create_request(payload, &request))
      {
         pgmoneta_json_destroy(payload);
         close(sv[1]);
         _exit(1);
      }

      pgmoneta_status(NULL, sv[1], MANAGEMENT_COMPRESSION_NONE, MANAGEMENT_ENCRYPTION_NONE, payload);
      _exit(1);
   }

   close(sv[1]);
   sv[1] = -1;
   if (child < 0)
   {
      close(sv[0]);
      return 1;
   }

   setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

   if (pgmoneta_management_read_json(NULL, sv[0], NULL, NULL, &reply) != 0)
   {
      goto cleanup;
   }

   close(sv[0]);
   sv[0] = -1;

   while (waitpid(child, &status, 0) < 0)
   {
      if (errno != EINTR)
      {
         child = -1;
         goto cleanup;
      }
   }
   child = -1;

   if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
   {
      goto cleanup;
   }

   response = (struct json*)pgmoneta_json_get(reply, MANAGEMENT_CATEGORY_RESPONSE);
   servers = response != NULL ? (struct json*)pgmoneta_json_get(response, MANAGEMENT_ARGUMENT_SERVERS) : NULL;
   if (servers == NULL || pgmoneta_json_iterator_create(servers, &iter) != 0)
   {
      goto cleanup;
   }

   if (pgmoneta_json_iterator_next(iter))
   {
      server_js = (struct json*)pgmoneta_value_data(iter->value);
      if (server_js != NULL && pgmoneta_json_contains_key(server_js, MANAGEMENT_ARGUMENT_WORKSPACE_FREE_SPACE))
      {
         *workspace_free_space = (uint64_t)pgmoneta_json_get(server_js, MANAGEMENT_ARGUMENT_WORKSPACE_FREE_SPACE);
         ret = 0;
      }
   }

cleanup:
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_json_destroy(reply);
   if (sv[0] >= 0)
   {
      close(sv[0]);
   }
   if (sv[1] >= 0)
   {
      close(sv[1]);
   }
   if (child > 0)
   {
      kill(child, SIGKILL);
      while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
      {
      }
   }
   return ret;
}

static bool
free_space_close(uint64_t actual, uint64_t expected)
{
   uint64_t diff = actual > expected ? actual - expected : expected - actual;
   uint64_t tolerance = expected / 10;

   return diff <= tolerance;
}

MCTF_TEST(test_status_workspace_free_space)
{
   void* config_shmem = NULL;
   struct main_configuration* config = NULL;
   char root_template[] = "/tmp/pgmoneta-status-XXXXXX";
   char* root = NULL;
   char base_dir[MAX_PATH];
   char empty_ws[MAX_PATH];
   char populated_ws[MAX_PATH];
   char populated_file[MAX_PATH];
   char missing_ws[MAX_PATH];
   char log_path[MAX_PATH];
   FILE* f = NULL;
   uint64_t reported = 0;
   uint64_t expected = 0;
   uint64_t dir_size = 0;

   root = mkdtemp(root_template);
   MCTF_ASSERT_PTR_NONNULL(root, cleanup, "mkdtemp failed");

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/base", root);
   pgmoneta_snprintf(empty_ws, sizeof(empty_ws), "%s/ws_empty", root);
   pgmoneta_snprintf(populated_ws, sizeof(populated_ws), "%s/ws_populated", root);
   pgmoneta_snprintf(populated_file, sizeof(populated_file), "%s/data", populated_ws);
   pgmoneta_snprintf(missing_ws, sizeof(missing_ws), "%s/ws_missing", root);
   pgmoneta_snprintf(log_path, sizeof(log_path), "%s/pgmoneta.log", root);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(base_dir), 0, cleanup, "failed to create base_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(empty_ws), 0, cleanup, "failed to create empty workspace");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(populated_ws), 0, cleanup, "failed to create populated workspace");

   f = fopen(populated_file, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "failed to create workspace file");
   MCTF_ASSERT(fwrite("x", 1, 1, f) == 1, cleanup, "failed to write workspace file");
   fclose(f);
   f = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &config_shmem),
                      0, cleanup, "configuration allocation failed");
   config = (struct main_configuration*)config_shmem;

   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);
   config->common.log_type = PGMONETA_LOGGING_TYPE_FILE;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_FATAL;
   pgmoneta_snprintf(config->common.log_path, sizeof(config->common.log_path), "%s", log_path);
   config->common.number_of_servers = 1;
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");

   /* Empty existing workspace: must report available filesystem bytes, not 0 */
   pgmoneta_snprintf(config->common.servers[0].workspace, sizeof(config->common.servers[0].workspace), "%s", empty_ws);
   expected = pgmoneta_free_space(empty_ws);
   MCTF_ASSERT(expected > 0, cleanup, "expected free space should be > 0");
   MCTF_ASSERT_INT_EQ(get_status_workspace_free_space(config, &reported), 0, cleanup,
                      "pgmoneta_status failed for empty workspace");
   MCTF_ASSERT(reported > 0, cleanup, "WorkspaceFreeSpace must be > 0 for existing empty workspace");
   MCTF_ASSERT(free_space_close(reported, expected), cleanup,
               "WorkspaceFreeSpace must match available filesystem space for empty workspace");

   /* Populated workspace: must report available filesystem bytes, not directory size */
   pgmoneta_snprintf(config->common.servers[0].workspace, sizeof(config->common.servers[0].workspace), "%s", populated_ws);
   expected = pgmoneta_free_space(populated_ws);
   dir_size = pgmoneta_directory_size(populated_ws);
   MCTF_ASSERT(dir_size > 0, cleanup, "directory size should be > 0 for populated workspace");
   MCTF_ASSERT(expected > dir_size, cleanup, "expected free space should exceed 1-byte file directory size");
   MCTF_ASSERT_INT_EQ(get_status_workspace_free_space(config, &reported), 0, cleanup,
                      "pgmoneta_status failed for populated workspace");
   MCTF_ASSERT(reported > dir_size, cleanup, "WorkspaceFreeSpace must exceed directory size");
   MCTF_ASSERT(free_space_close(reported, expected), cleanup,
               "WorkspaceFreeSpace must match available filesystem space for populated workspace");

   /* Missing workspace: must report 0 without creating the directory */
   pgmoneta_snprintf(config->common.servers[0].workspace, sizeof(config->common.servers[0].workspace), "%s", missing_ws);
   MCTF_ASSERT_INT_EQ(get_status_workspace_free_space(config, &reported), 0, cleanup,
                      "pgmoneta_status failed for missing workspace");
   MCTF_ASSERT(reported == 0, cleanup, "WorkspaceFreeSpace must be 0 for missing workspace");
   MCTF_ASSERT(!pgmoneta_exists(missing_ws), cleanup, "pgmoneta_status must not create missing workspace");

   /* Unconfigured workspace: must report 0 */
   config->common.servers[0].workspace[0] = '\0';
   MCTF_ASSERT_INT_EQ(get_status_workspace_free_space(config, &reported), 0, cleanup,
                      "pgmoneta_status failed for unconfigured workspace");
   MCTF_ASSERT(reported == 0, cleanup, "WorkspaceFreeSpace must be 0 when workspace is not configured");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   if (config_shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(config_shmem, sizeof(struct main_configuration));
      config_shmem = NULL;
      config = NULL;
   }
   if (root != NULL)
   {
      pgmoneta_delete_directory(root);
   }
   MCTF_FINISH();
}
