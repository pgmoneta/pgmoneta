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
 *
 */

#include <pgmoneta.h>
#include <art.h>
#include <compression.h>
#include <bzip2_compression.h>
#include <gzip_compression.h>
#include <lz4_compression.h>
#include <zstandard_compression.h>
#include <configuration.h>
#include <fault_inject.h>
#include <shmem.h>
#include <stream.h>
#include <tsclient.h>
#include <tscommon.h>
#include <mctf.h>
#include <bzlib.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>
#include <utils.h>
#include <workflow.h>
#include <workflow_funcs.h>
#include <tsclient_helpers.h>

#include <lz4frame.h>

/* Server-Side Compression Tests */

#define SERVER_ZSTD_AES "\ncompression = server-zstd\nencryption = aes\n"

static int
inject_pgmoneta_compression_encryption(const char* path, const char* injection)
{
   FILE* in = NULL;
   FILE* out = NULL;
   char* content = NULL;
   char* new_content = NULL;
   char* compression_line = NULL;
   char* compression_end = NULL;
   long size = 0;
   size_t prefix_len = 0;
   size_t suffix_len = 0;
   const char* needle = "\ncompression = zstd\n";
   int ret = 1;

   in = fopen(path, "r");
   if (in == NULL)
   {
      goto cleanup;
   }

   if (fseek(in, 0, SEEK_END) != 0)
   {
      goto cleanup;
   }

   size = ftell(in);
   if (size < 0)
   {
      goto cleanup;
   }

   if (fseek(in, 0, SEEK_SET) != 0)
   {
      goto cleanup;
   }

   content = calloc((size_t)size + 1, 1);
   if (content == NULL)
   {
      goto cleanup;
   }

   if (fread(content, 1, (size_t)size, in) != (size_t)size)
   {
      goto cleanup;
   }

   compression_line = strstr(content, needle);
   if (compression_line == NULL)
   {
      goto cleanup;
   }

   compression_end = compression_line + strlen(needle);

   prefix_len = (size_t)(compression_line - content);
   suffix_len = (size_t)size - (size_t)(compression_end - content);

   new_content = calloc((size_t)size + strlen(injection) + 1, 1);
   if (new_content == NULL)
   {
      goto cleanup;
   }

   memcpy(new_content, content, prefix_len);
   memcpy(new_content + prefix_len, injection, strlen(injection));
   memcpy(new_content + prefix_len + strlen(injection), compression_end, suffix_len);

   out = fopen(path, "w");
   if (out == NULL)
   {
      goto cleanup;
   }

   if (fwrite(new_content, 1, prefix_len + strlen(injection) + suffix_len, out) !=
       prefix_len + strlen(injection) + suffix_len)
   {
      goto cleanup;
   }

   ret = 0;

cleanup:
   if (out != NULL)
   {
      fclose(out);
   }
   if (in != NULL)
   {
      fclose(in);
   }
   free(new_content);
   free(content);
   return ret;
}

static bool
has_repeated_zstd_compression_or_encryption_suffix(const char* file_name)
{
   char stripped[1024];
   int zstd_count = 0;
   int aes_count = 0;

   if (file_name == NULL)
   {
      return false;
   }

   size_t len = strlen(file_name);
   if (len >= sizeof(stripped))
   {
      len = sizeof(stripped) - 1;
   }
   memcpy(stripped, file_name, len);
   stripped[len] = '\0';

   while (pgmoneta_ends_with(stripped, ".zstd") || pgmoneta_ends_with(stripped, ".aes"))
   {
      if (pgmoneta_ends_with(stripped, ".aes"))
      {
         char* dot = strrchr(stripped, '.');
         if (dot)
         {
            *dot = '\0';
         }
         aes_count++;
      }
      else if (pgmoneta_ends_with(stripped, ".zstd"))
      {
         char* dot = strrchr(stripped, '.');
         if (dot)
         {
            *dot = '\0';
         }
         zstd_count++;
      }

      if (zstd_count > 1 || aes_count > 1)
      {
         return true;
      }
   }

   return false;
}

static int
check_no_double_compression(const char* path)
{
   DIR* dir = NULL;
   struct dirent* entry = NULL;
   char entry_path[MAX_PATH];

   if (!(dir = opendir(path)))
   {
      return 1;
   }

   while ((entry = readdir(dir)) != NULL)
   {
      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
      {
         continue;
      }

      if (entry->d_type != DT_REG)
      {
         continue;
      }

      pgmoneta_snprintf(entry_path, sizeof(entry_path), "%s/%s", path, entry->d_name);

      if (has_repeated_zstd_compression_or_encryption_suffix(entry->d_name))
      {
         goto error;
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

MCTF_TEST(test_pgmoneta_server_zstd_backup_restore)
{
   char* pg_version_str = NULL;
   int pg_version = 0;
   struct main_configuration* config = NULL;

   pgmoneta_test_setup();

   /* wal_compression = zstd was introduced in PostgreSQL 15. */
   pg_version_str = getenv("TEST_PG_VERSION");
   if (pg_version_str != NULL && strlen(pg_version_str) > 0)
   {
      pg_version = atoi(pg_version_str);
   }
   if (pg_version < 15)
   {
      MCTF_SKIP("server-zstd WAL compression requires PostgreSQL 15+; TEST_PG_VERSION=%s",
                pg_version_str != NULL ? pg_version_str : "(unset)");
   }

   config = (struct main_configuration*)shmem;

   /* Inject settings in the [pgmoneta] section to avoid [primary] parse errors. */
   MCTF_ASSERT(inject_pgmoneta_compression_encryption(config->common.configuration_path, SERVER_ZSTD_AES) == 0,
               cleanup,
               "failed to update pgmoneta.conf for server-zstd + aes: %s",
               config->common.configuration_path);

   MCTF_ASSERT(pgmoneta_tsclient_reload(0) == 0, cleanup,
               "failed to reload pgmoneta after updating pgmoneta.conf");

   /* Set server online before backup */
   MCTF_ASSERT(pgmoneta_tsclient_mode("primary", "online", 0) == 0,
               cleanup, "failed to set server online before backup");

   /* Full backup with server-zstd + AES */
   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", NULL, false, NULL, 0) == 0,
               cleanup, "backup with server-zstd compression and AES encryption failed");

   /* Restore newest backup */
   MCTF_ASSERT(pgmoneta_tsclient_restore("primary", "newest", "current", false, 0) == 0,
               cleanup, "restore of server-zstd compressed backup failed");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

static int
server_lz4_backup_restore(const char* injection, bool incremental)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (inject_pgmoneta_compression_encryption(config->common.configuration_path, injection))
   {
      return 1;
   }

   if (pgmoneta_tsclient_reload(0) ||
       pgmoneta_tsclient_mode("primary", "online", 0) ||
       pgmoneta_tsclient_backup("primary", NULL, false, NULL, 0))
   {
      return 1;
   }

   if (incremental && pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0))
   {
      return 1;
   }

   return pgmoneta_tsclient_restore("primary", "newest", "current", false, 0);
}

static int
test_pg_version(void)
{
   char* pg_version_str = getenv("TEST_PG_VERSION");

   if (pg_version_str == NULL || strlen(pg_version_str) == 0)
   {
      return 0;
   }

   return atoi(pg_version_str);
}

MCTF_TEST(test_pgmoneta_server_lz4_backup_restore)
{
   pgmoneta_test_setup();

   if (test_pg_version() < 15)
   {
      MCTF_SKIP("server-side backup compression requires PostgreSQL 15+");
   }

   MCTF_ASSERT(server_lz4_backup_restore("\ncompression = server-lz4\n", false) == 0,
               cleanup, "backup and restore with server-lz4 failed");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_server_lz4_aes_backup_restore)
{
   pgmoneta_test_setup();

   if (test_pg_version() < 15)
   {
      MCTF_SKIP("server-side backup compression requires PostgreSQL 15+");
   }

   MCTF_ASSERT(server_lz4_backup_restore("\ncompression = server-lz4\nencryption = aes\n", false) == 0,
               cleanup, "backup and restore with server-lz4 and aes failed");

cleanup:
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_server_lz4_incremental_backup_restore)
{
   struct json* response = NULL;
   struct json* b1 = NULL;

   pgmoneta_test_setup();

   /* PostgreSQL 14-16 incrementals are read through pgmoneta_ext, not received as a server archive */
   if (test_pg_version() < 17)
   {
      MCTF_SKIP("server-side incremental archives require PostgreSQL 17+");
   }

   MCTF_ASSERT(server_lz4_backup_restore("\ncompression = server-lz4\n", true) == 0,
               cleanup, "incremental backup and restore with server-lz4 failed");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response, 0), cleanup, "list backup failed");
   b1 = pgmoneta_tsclient_get_backup(response, 1);
   MCTF_ASSERT_PTR_NONNULL(b1, cleanup, "backup 1 null");
   MCTF_ASSERT_STR_EQ(pgmoneta_tsclient_get_backup_type(b1), "INCREMENTAL", cleanup, "backup 1 type mismatch");

cleanup:
   if (response != NULL)
   {
      pgmoneta_json_destroy(response);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_compression_is_compressed)
{
   MCTF_ASSERT(pgmoneta_is_compressed("file.zstd"), cleanup, "is_compressed zstd failed");
   MCTF_ASSERT(pgmoneta_is_compressed("file.lz4"), cleanup, "is_compressed lz4 failed");
   MCTF_ASSERT(pgmoneta_is_compressed("file.bz2"), cleanup, "is_compressed bz2 failed");
   MCTF_ASSERT(pgmoneta_is_compressed("file.gz"), cleanup, "is_compressed gz failed");
   MCTF_ASSERT(!pgmoneta_is_compressed("file.txt"), cleanup, "is_compressed negative failed");
   MCTF_ASSERT(!pgmoneta_is_compressed(NULL), cleanup, "is_compressed NULL failed");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_not_double_compression_full_backup)
{
   char* pg_version_str = NULL;
   int pg_version = 0;
   struct main_configuration* config = NULL;
   struct json* response = NULL;
   struct json* b0 = NULL;
   char* label = NULL;
   char* data_dir = NULL;

   pgmoneta_test_setup();

   /* wal_compression = zstd was introduced in PostgreSQL 15. */
   pg_version_str = getenv("TEST_PG_VERSION");
   if (pg_version_str != NULL && strlen(pg_version_str) > 0)
   {
      pg_version = atoi(pg_version_str);
   }
   if (pg_version < 15)
   {
      MCTF_SKIP("server-zstd WAL compression requires PostgreSQL 15+; TEST_PG_VERSION=%s",
                pg_version_str != NULL ? pg_version_str : "(unset)");
   }

   config = (struct main_configuration*)shmem;

   /* Inject settings in the [pgmoneta] section to avoid [primary] parse errors. */
   MCTF_ASSERT(inject_pgmoneta_compression_encryption(config->common.configuration_path, SERVER_ZSTD_AES) == 0,
               cleanup,
               "failed to update pgmoneta.conf for server-zstd + aes: %s",
               config->common.configuration_path);

   MCTF_ASSERT(pgmoneta_tsclient_reload(0) == 0, cleanup,
               "failed to reload pgmoneta after updating pgmoneta.conf");

   /* Set server online before backup */
   MCTF_ASSERT(pgmoneta_tsclient_mode("primary", "online", 0) == 0,
               cleanup, "failed to set server online before backup");

   /* Full backup with server-zstd + AES */
   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", NULL, false, NULL, 0) == 0,
               cleanup, "backup with server-zstd compression and AES encryption failed");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response, 0), cleanup, "list backup failed");
   b0 = pgmoneta_tsclient_get_backup(response, 0);
   MCTF_ASSERT_PTR_NONNULL(b0, cleanup, "backup 0 null");
   MCTF_ASSERT_STR_EQ(pgmoneta_tsclient_get_backup_type(b0), "FULL", cleanup, "backup 0 type mismatch");

   label = pgmoneta_tsclient_get_backup_label(b0);
   MCTF_ASSERT_PTR_NONNULL(label, cleanup, "label null");

   data_dir = pgmoneta_get_server_backup_identifier_data(PRIMARY_SERVER, label);
   MCTF_ASSERT_PTR_NONNULL(data_dir, cleanup, "data_dir null");

   MCTF_ASSERT(check_no_double_compression(data_dir) == 0,
               cleanup, "Double compression detected in %s", data_dir);

cleanup:
   free(data_dir);
   if (response != NULL)
   {
      pgmoneta_json_destroy(response);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_not_double_compression_incremental_backup)
{
   char* pg_version_str = NULL;
   int pg_version = 0;
   struct main_configuration* config = NULL;
   struct json* response = NULL;
   struct json* b1 = NULL;
   char* label = NULL;
   char* data_dir = NULL;

   pgmoneta_test_setup();

   /* wal_compression = zstd was introduced in PostgreSQL 15. */
   pg_version_str = getenv("TEST_PG_VERSION");
   if (pg_version_str != NULL && strlen(pg_version_str) > 0)
   {
      pg_version = atoi(pg_version_str);
   }
   if (pg_version < 15)
   {
      MCTF_SKIP("server-zstd WAL compression requires PostgreSQL 15+; TEST_PG_VERSION=%s",
                pg_version_str != NULL ? pg_version_str : "(unset)");
   }

   config = (struct main_configuration*)shmem;

   /* Inject settings in the [pgmoneta] section to avoid [primary] parse errors. */
   MCTF_ASSERT(inject_pgmoneta_compression_encryption(config->common.configuration_path, SERVER_ZSTD_AES) == 0,
               cleanup,
               "failed to update pgmoneta.conf for server-zstd + aes: %s",
               config->common.configuration_path);

   MCTF_ASSERT(pgmoneta_tsclient_reload(0) == 0, cleanup,
               "failed to reload pgmoneta after updating pgmoneta.conf");

   /* Set server online before backup */
   MCTF_ASSERT(pgmoneta_tsclient_mode("primary", "online", 0) == 0,
               cleanup, "failed to set server online before backup");

   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", NULL, false, NULL, 0) == 0,
               cleanup, "backup with server-zstd compression and AES encryption failed");
   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0) == 0,
               cleanup, "backup with server-zstd compression and AES encryption failed");

   MCTF_ASSERT(!pgmoneta_tsclient_list_backup("primary", NULL, &response, 0), cleanup, "list backup failed");
   b1 = pgmoneta_tsclient_get_backup(response, 1);
   MCTF_ASSERT_PTR_NONNULL(b1, cleanup, "backup 1 null");
   MCTF_ASSERT_STR_EQ(pgmoneta_tsclient_get_backup_type(b1), "INCREMENTAL", cleanup, "backup 1 type mismatch");

   label = pgmoneta_tsclient_get_backup_label(b1);
   MCTF_ASSERT_PTR_NONNULL(label, cleanup, "label null");

   data_dir = pgmoneta_get_server_backup_identifier_data(PRIMARY_SERVER, label);
   MCTF_ASSERT_PTR_NONNULL(data_dir, cleanup, "data_dir null");

   MCTF_ASSERT(check_no_double_compression(data_dir) == 0,
               cleanup, "Double compression detected in %s", data_dir);

cleanup:
   free(data_dir);
   if (response != NULL)
   {
      pgmoneta_json_destroy(response);
   }
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_not_double_compression_wal_files)
{
   char* pg_version_str = NULL;
   int pg_version = 0;
   struct main_configuration* config = NULL;
   char* wal_dir = NULL;

   pgmoneta_test_setup();

   /* wal_compression = zstd was introduced in PostgreSQL 15. */
   pg_version_str = getenv("TEST_PG_VERSION");
   if (pg_version_str != NULL && strlen(pg_version_str) > 0)
   {
      pg_version = atoi(pg_version_str);
   }
   if (pg_version < 15)
   {
      MCTF_SKIP("server-zstd WAL compression requires PostgreSQL 15+; TEST_PG_VERSION=%s",
                pg_version_str != NULL ? pg_version_str : "(unset)");
   }

   config = (struct main_configuration*)shmem;

   /* Inject settings in the [pgmoneta] section to avoid [primary] parse errors. */
   MCTF_ASSERT(inject_pgmoneta_compression_encryption(config->common.configuration_path, SERVER_ZSTD_AES) == 0,
               cleanup,
               "failed to update pgmoneta.conf for server-zstd + aes: %s",
               config->common.configuration_path);

   MCTF_ASSERT(pgmoneta_tsclient_reload(0) == 0, cleanup,
               "failed to reload pgmoneta after updating pgmoneta.conf");

   /* Set server online before backup */
   MCTF_ASSERT(pgmoneta_tsclient_mode("primary", "online", 0) == 0,
               cleanup, "failed to set server online before backup");

   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", NULL, false, NULL, 0) == 0,
               cleanup, "backup with server-zstd compression and AES encryption failed");
   MCTF_ASSERT(pgmoneta_tsclient_backup("primary", "newest", false, NULL, 0) == 0,
               cleanup, "backup with server-zstd compression and AES encryption failed");

   wal_dir = pgmoneta_get_server_wal(PRIMARY_SERVER);
   MCTF_ASSERT_PTR_NONNULL(wal_dir, cleanup, "wal_dir null");

   MCTF_ASSERT(check_no_double_compression(wal_dir) == 0,
               cleanup, "Double compression detected in %s", wal_dir);

cleanup:
   free(wal_dir);
   pgmoneta_test_basedir_cleanup();
   MCTF_FINISH();
}

MCTF_TEST(test_compression_lz4_empty_block)
{
   /* what a backup stores for an empty file: block size 1, then an empty LZ4 block */
   unsigned char empty_file[] = {0x01, 0x00, 0x00, 0x00, 0x00};
   char* lz4 = "test_lz4_empty_block.lz4";
   char* path = "test_lz4_empty_block";
   FILE* f = NULL;

   f = fopen(lz4, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "could not create %s", lz4);
   MCTF_ASSERT(fwrite(empty_file, 1, sizeof(empty_file), f) == sizeof(empty_file), cleanup, "write failed");
   fclose(f);
   f = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_lz4d_file(lz4, path), 0, cleanup, "decompressing an empty block failed");
   MCTF_ASSERT(pgmoneta_exists(path), cleanup, "decompressed file missing");
   MCTF_ASSERT_INT_EQ(pgmoneta_get_file_size(path), 0, cleanup, "decompressed file should be empty");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   remove(path);
   remove(lz4);
   MCTF_FINISH();
}

static int
write_test_input(char* path, char* data, size_t size)
{
   FILE* f = fopen(path, "wb");

   if (f == NULL)
   {
      return 1;
   }
   if (fwrite(data, 1, size, f) != size)
   {
      fclose(f);
      return 1;
   }
   return fclose(f) != 0;
}

/* decodes an LZ4 block file like the restore does, with chunk bytes of input per call */
static int
lz4_block_decode(char* src, size_t src_size, size_t chunk, unsigned char* expected, size_t expected_size)
{
   struct compressor* decompressor = NULL;
   char out[65536];
   size_t pos = 0;
   size_t total = 0;
   size_t n = 0;
   size_t produced = 0;
   bool last = false;
   bool finished = false;
   int ret = 1;

   if (pgmoneta_compressor_create(COMPRESSION_CLIENT_LZ4, &decompressor))
   {
      goto done;
   }

   do
   {
      n = MIN(chunk, src_size - pos);
      last = pos + n == src_size;
      pgmoneta_compressor_prepare(decompressor, src + pos, n, last);
      finished = false;
      while (!finished)
      {
         if (decompressor->decompress(decompressor, out, sizeof(out), &produced, &finished))
         {
            goto done;
         }
         if (total + produced > expected_size || memcmp(out, expected + total, produced) != 0)
         {
            goto done;
         }
         total += produced;
      }
      pos += n;
   }
   while (!last);

   ret = total == expected_size ? 0 : 1;

done:
   pgmoneta_compressor_destroy(decompressor);
   return ret;
}

MCTF_TEST(test_compression_lz4_stream_decode_file)
{
   /* a file written by pgmoneta_lz4c_file() with an odd number of 4096 byte blocks and a short last one */
   char* input = "test_lz4_stream_decode";
   char* lz4 = "test_lz4_stream_decode.lz4";
   unsigned char* data = NULL;
   char* compressed = NULL;
   FILE* f = NULL;
   size_t size = 0;
   size_t csize = 0;
   uint32_t seed = 1844;

   data = malloc(13 * 4096);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "allocation failed");

   /* a random 6000 byte pattern repeated, so a block matches data from two blocks back */
   for (size_t i = 0; i < 13 * 4096; i++)
   {
      seed = seed * 1103515245 + 12345;
      data[i] = i < 6000 ? (unsigned char)('a' + ((seed >> 16) % 26)) : data[i - 6000];
   }

   for (int blocks = 3; blocks <= 12; blocks++)
   {
      size = (size_t)(blocks - 1) * 4096 + 1234;

      MCTF_ASSERT_INT_EQ(write_test_input(input, (char*)data, size), 0, cleanup, "could not write %s", input);
      MCTF_ASSERT_INT_EQ(pgmoneta_lz4c_file(input, lz4), 0, cleanup, "lz4 compression failed");

      csize = (size_t)pgmoneta_get_file_size(lz4);
      compressed = malloc(csize);
      MCTF_ASSERT_PTR_NONNULL(compressed, cleanup, "allocation failed");
      f = fopen(lz4, "rb");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "could not open %s", lz4);
      MCTF_ASSERT(fread(compressed, 1, csize, f) == csize, cleanup, "could not read %s", lz4);
      fclose(f);
      f = NULL;

      MCTF_ASSERT_INT_EQ(lz4_block_decode(compressed, csize, BUFFER_SIZE, data, size), 0, cleanup,
                         "streaming decode of a %d block file failed", blocks);
      MCTF_ASSERT_INT_EQ(lz4_block_decode(compressed, csize, 4093, data, size), 0, cleanup,
                         "streaming decode of a %d block file in 4093 byte pieces failed", blocks);

      free(compressed);
      compressed = NULL;
      remove(lz4);
   }

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   free(compressed);
   free(data);
   remove(input);
   remove(lz4);
   MCTF_FINISH();
}

MCTF_TEST(test_compression_zstd_zst_suffix)
{
   /* pgmoneta-muse decompresses pgBackRest files, which end in .zst */
   char* input = "test_zstd_zst_suffix";
   char* expected = "test_zstd_zst_suffix.expected";
   char* zst = "test_zstd_zst_suffix.zst";
   char* output = "test_zstd_zst_suffix.out";
   char data[] = "pgBackRest names its zstd files .zst";

   MCTF_ASSERT_INT_EQ(write_test_input(input, data, sizeof(data)), 0, cleanup, "could not write %s", input);
   MCTF_ASSERT_INT_EQ(write_test_input(expected, data, sizeof(data)), 0, cleanup, "could not write %s", expected);
   MCTF_ASSERT_INT_EQ(pgmoneta_zstandardc_file(input, zst), 0, cleanup, "zstd compression failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_decompress_file(zst, output, COMPRESSION_CLIENT_ZSTD, NULL), 0, cleanup,
                      "decompressing a .zst file failed");
   MCTF_ASSERT(pgmoneta_compare_files(expected, output), cleanup, "decompressed file differs");

cleanup:
   remove(input);
   remove(expected);
   remove(zst);
   remove(output);
   MCTF_FINISH();
}

MCTF_TEST(test_compress_directory_skips_symlinked_directories)
{
   /* like a backup's data/pg_tblspc/<oid> -> tblspc_<name>/, the link target
    * must only be compressed when the walk reaches it directly */
   char* root = "test_compress_symlink";
   char* target = "test_compress_symlink_target";

   pgmoneta_delete_directory(root);
   pgmoneta_delete_directory(target);

   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(root), 0, cleanup, "could not create %s", root);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(target), 0, cleanup, "could not create %s", target);
   MCTF_ASSERT_INT_EQ(write_test_input("test_compress_symlink/file", "data", 4), 0, cleanup, "could not write file");
   MCTF_ASSERT_INT_EQ(write_test_input("test_compress_symlink_target/file", "data", 4), 0, cleanup, "could not write file");
   MCTF_ASSERT_INT_EQ(pgmoneta_symlink_file("test_compress_symlink/link", "../test_compress_symlink_target/"), 0,
                      cleanup, "could not create symlink");

   MCTF_ASSERT_INT_EQ(pgmoneta_compress_directory(-1, root, COMPRESSION_SERVER_LZ4, NULL, NULL), 0,
                      cleanup, "compressing %s failed", root);

   MCTF_ASSERT(pgmoneta_exists("test_compress_symlink/file.lz4"), cleanup, "file in the walked directory was not compressed");
   MCTF_ASSERT(pgmoneta_exists("test_compress_symlink_target/file"), cleanup, "file behind the symlink was compressed");
   MCTF_ASSERT(!pgmoneta_exists("test_compress_symlink_target/file.lz4"), cleanup, "file behind the symlink was compressed");

cleanup:
   pgmoneta_delete_directory(root);
   pgmoneta_delete_directory(target);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_compression_failed_final_write)
{
   struct
   {
      char* name;
      int (*compress)(char* from, char* to);
   } methods[] = {
      {"lz4", pgmoneta_lz4c_file},
      {"zstd", pgmoneta_zstandardc_file},
      {"bzip2", pgmoneta_bzip2_file},
      {"gzip", pgmoneta_gzip_file},
   };
   char* input = "test_failed_final_write";
   char* output = "test_failed_final_write.out";
   static char data[30000];
   struct rlimit orig;
   void (*old_handler)(int) = SIG_ERR;
   size_t size = 0;

   /* incompressible input, so the output spans several stdio buffers */
   for (size_t i = 0; i < sizeof(data); i++)
   {
      data[i] = (char)(rand() & 0xff);
   }

   PGMONETA_FAULT_BEGIN(orig, old_handler);

   for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++)
   {
      /* compress once to learn the output size, then re-create the input that
       * a successful compression would have deleted */
      MCTF_ASSERT_INT_EQ(write_test_input(input, data, sizeof(data)), 0, cleanup, "could not write %s", input);
      MCTF_ASSERT_INT_EQ(methods[i].compress(input, output), 0, cleanup, "%s: compression failed", methods[i].name);
      size = pgmoneta_get_file_size(output);
      remove(output);
      MCTF_ASSERT_INT_EQ(write_test_input(input, data, sizeof(data)), 0, cleanup, "could not write %s", input);

      PGMONETA_ASSERT_TRUNCATED_WRITE_FAILS(orig, size, methods[i].compress(input, output),
                                            input, output, methods[i].name);
      remove(input);
   }

cleanup:
   PGMONETA_FAULT_END(orig, old_handler);
   remove(input);
   remove(output);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_compression_failed_final_write_decompress)
{
   struct
   {
      char* name;
      char* compressed;
      int (*compress)(char* from, char* to);
      int (*decompress)(char* from, char* to);
   } methods[] = {
      {"lz4", "test_failed_final_write.lz4", pgmoneta_lz4c_file, pgmoneta_lz4d_file},
      {"zstd", "test_failed_final_write.zstd", pgmoneta_zstandardc_file, pgmoneta_zstandardd_file},
      {"bzip2", "test_failed_final_write.bz2", pgmoneta_bzip2_file, pgmoneta_bunzip2_file},
      {"gzip", "test_failed_final_write.gz", pgmoneta_gzip_file, pgmoneta_gunzip_file},
   };
   char* input = "test_failed_final_write";
   char* output = "test_failed_final_write.out";
   char* compressed = NULL;
   static char data[30000];
   struct rlimit orig;
   void (*old_handler)(int) = SIG_ERR;

   for (size_t i = 0; i < sizeof(data); i++)
   {
      data[i] = (char)(rand() & 0xff);
   }

   PGMONETA_FAULT_BEGIN(orig, old_handler);

   for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++)
   {
      compressed = methods[i].compressed;
      MCTF_ASSERT_INT_EQ(write_test_input(input, data, sizeof(data)), 0, cleanup, "could not write %s", input);
      MCTF_ASSERT_INT_EQ(methods[i].compress(input, compressed), 0, cleanup, "%s: compression failed", methods[i].name);

      /* the decompressed output is `sizeof(data)`; decompression keeps its source */
      PGMONETA_ASSERT_TRUNCATED_WRITE_FAILS(orig, sizeof(data), methods[i].decompress(compressed, output),
                                            compressed, output, methods[i].name);
      remove(compressed);
      compressed = NULL;
   }

cleanup:
   PGMONETA_FAULT_END(orig, old_handler);
   if (compressed != NULL)
   {
      remove(compressed);
   }
   remove(input);
   remove(output);
   MCTF_FINISH();
}

#define LZ4_FRAME_DECODED  0
#define LZ4_FRAME_ERROR    1
#define LZ4_FRAME_MISMATCH 2

static unsigned char*
lz4_frame_test_data(size_t size)
{
   unsigned char* data = malloc(size > 0 ? size : 1);
   uint32_t seed = 1399;

   if (data == NULL)
   {
      return NULL;
   }

   /* alternate runs that do and don't compress, so the frame has both kinds of block */
   for (size_t i = 0; i < size; i++)
   {
      seed = seed * 1103515245 + 12345;
      data[i] = (i / 4096) % 2 == 0 ? (unsigned char)(seed >> 16) : 'p';
   }

   return data;
}

static char*
lz4_frames(unsigned char* data, size_t size, LZ4F_preferences_t* prefs, int count, size_t* frames_size)
{
   size_t bound = LZ4F_compressFrameBound(size, prefs);
   size_t frame_size = 0;
   char* frames = malloc(bound * count);

   if (frames == NULL)
   {
      return NULL;
   }

   frame_size = LZ4F_compressFrame(frames, bound, data, size, prefs);
   if (LZ4F_isError(frame_size))
   {
      free(frames);
      return NULL;
   }

   for (int i = 1; i < count; i++)
   {
      memcpy(frames + i * frame_size, frames, frame_size);
   }

   *frames_size = frame_size * count;
   return frames;
}

/* drives the decompressor like restore_stream_cb() does, with chunk bytes of input per call */
static int
lz4_frame_decode(char* src, size_t src_size, size_t chunk, size_t out_capacity, unsigned char* expected, size_t expected_size)
{
   struct compressor* decompressor = NULL;
   char* out = NULL;
   size_t pos = 0;
   size_t total = 0;
   size_t n = 0;
   size_t produced = 0;
   bool last = false;
   bool finished = false;
   int ret = LZ4_FRAME_ERROR;

   out = malloc(out_capacity);
   if (out == NULL || pgmoneta_lz4_frame_decompressor_create(&decompressor))
   {
      goto done;
   }

   do
   {
      n = MIN(chunk, src_size - pos);
      last = pos + n == src_size;
      pgmoneta_compressor_prepare(decompressor, src + pos, n, last);
      finished = false;
      while (!finished)
      {
         if (decompressor->decompress(decompressor, out, out_capacity, &produced, &finished))
         {
            goto done;
         }
         if (total + produced > expected_size || memcmp(out, expected + total, produced) != 0)
         {
            ret = LZ4_FRAME_MISMATCH;
            goto done;
         }
         total += produced;
      }
      pos += n;
   }
   while (!last);

   ret = total == expected_size ? LZ4_FRAME_DECODED : LZ4_FRAME_MISMATCH;

done:
   pgmoneta_compressor_destroy(decompressor);
   free(out);
   return ret;
}

MCTF_TEST(test_compression_lz4_frame_decode)
{
   size_t size = 4 * 1024 * 1024 + 123;
   unsigned char* data = NULL;
   unsigned char* twice = NULL;
   char* frames = NULL;
   size_t frames_size = 0;

   data = lz4_frame_test_data(size);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "allocation failed");

   frames = lz4_frames(data, size, NULL, 1, &frames_size);
   MCTF_ASSERT_PTR_NONNULL(frames, cleanup, "could not create an LZ4 frame");

   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size, BUFFER_SIZE, BUFFER_SIZE, data, size), LZ4_FRAME_DECODED,
                      cleanup, "decoding in streamer sized pieces failed");
   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size, 4093, 65536, data, size), LZ4_FRAME_DECODED,
                      cleanup, "decoding in 4093 byte pieces failed");
   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size, 4093, 1000, data, size), LZ4_FRAME_DECODED,
                      cleanup, "decoding into a small output buffer failed");
   free(frames);
   frames = NULL;

   /* frames back to back are decoded one after the other, like lz4 -d does */
   twice = malloc(2 * size);
   MCTF_ASSERT_PTR_NONNULL(twice, cleanup, "allocation failed");
   memcpy(twice, data, size);
   memcpy(twice + size, data, size);
   frames = lz4_frames(data, size, NULL, 2, &frames_size);
   MCTF_ASSERT_PTR_NONNULL(frames, cleanup, "could not create LZ4 frames");
   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size, BUFFER_SIZE, BUFFER_SIZE, twice, 2 * size), LZ4_FRAME_DECODED,
                      cleanup, "decoding two frames failed");

cleanup:
   free(frames);
   free(twice);
   free(data);
   MCTF_FINISH();
}

MCTF_TEST(test_compression_lz4_frame_decode_checksums)
{
   size_t size = 300 * 1024;
   unsigned char* data = NULL;
   char* frames = NULL;
   size_t frames_size = 0;
   LZ4F_preferences_t prefs;

   data = lz4_frame_test_data(size);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "allocation failed");

   memset(&prefs, 0, sizeof(prefs));
   prefs.frameInfo.blockSizeID = LZ4F_max256KB;
   prefs.frameInfo.blockMode = LZ4F_blockIndependent;
   prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
   prefs.frameInfo.blockChecksumFlag = LZ4F_blockChecksumEnabled;
   prefs.frameInfo.contentSize = size;
   prefs.compressionLevel = 12;

   frames = lz4_frames(data, size, &prefs, 1, &frames_size);
   MCTF_ASSERT_PTR_NONNULL(frames, cleanup, "could not create an LZ4 frame");

   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size, 1, 65536, data, size), LZ4_FRAME_DECODED,
                      cleanup, "decoding one byte at a time failed");

cleanup:
   free(frames);
   free(data);
   MCTF_FINISH();
}

MCTF_TEST(test_compression_lz4_frame_decode_empty)
{
   unsigned char data[1] = {0};
   char* frames = NULL;
   size_t frames_size = 0;

   frames = lz4_frames(data, 0, NULL, 1, &frames_size);
   MCTF_ASSERT_PTR_NONNULL(frames, cleanup, "could not create an empty LZ4 frame");

   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size, BUFFER_SIZE, BUFFER_SIZE, data, 0), LZ4_FRAME_DECODED,
                      cleanup, "decoding an empty frame failed");

cleanup:
   free(frames);
   MCTF_FINISH();
}

MCTF_TEST(test_compression_lz4_frame_decode_fills_output)
{
   /* the frame ends exactly when the output buffer is full, so the caller asks once more without input */
   unsigned char data[65536];
   char* frames = NULL;
   size_t frames_size = 0;

   memset(data, 'p', sizeof(data));

   frames = lz4_frames(data, sizeof(data), NULL, 1, &frames_size);
   MCTF_ASSERT_PTR_NONNULL(frames, cleanup, "could not create an LZ4 frame");

   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size, frames_size, sizeof(data), data, sizeof(data)), LZ4_FRAME_DECODED,
                      cleanup, "decoding a frame that fills the output buffer failed");

cleanup:
   free(frames);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_compression_lz4_frame_decode_invalid)
{
   size_t size = 300 * 1024;
   unsigned char* data = NULL;
   char* frames = NULL;
   size_t frames_size = 0;
   LZ4F_preferences_t prefs;
   /* an empty file in pgmoneta's own lz4 block format */
   char block_format[] = {0x01, 0x00, 0x00, 0x00, 0x00};

   data = lz4_frame_test_data(size);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "allocation failed");

   frames = lz4_frames(data, size, NULL, 1, &frames_size);
   MCTF_ASSERT_PTR_NONNULL(frames, cleanup, "could not create an LZ4 frame");

   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size - 4, BUFFER_SIZE, BUFFER_SIZE, data, size), LZ4_FRAME_ERROR,
                      cleanup, "a frame without its end mark was accepted");
   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size / 2, BUFFER_SIZE, BUFFER_SIZE, data, size), LZ4_FRAME_ERROR,
                      cleanup, "a frame cut in a block was accepted");
   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, 0, BUFFER_SIZE, BUFFER_SIZE, data, size), LZ4_FRAME_ERROR,
                      cleanup, "input without a frame was accepted");
   MCTF_ASSERT_INT_EQ(lz4_frame_decode(block_format, sizeof(block_format), BUFFER_SIZE, BUFFER_SIZE, data, 0), LZ4_FRAME_ERROR,
                      cleanup, "pgmoneta's lz4 block format was accepted as a frame");
   free(frames);
   frames = NULL;

   memset(&prefs, 0, sizeof(prefs));
   prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
   frames = lz4_frames(data, size, &prefs, 1, &frames_size);
   MCTF_ASSERT_PTR_NONNULL(frames, cleanup, "could not create an LZ4 frame");
   frames[frames_size - 2] ^= 0xFF;
   MCTF_ASSERT_INT_EQ(lz4_frame_decode(frames, frames_size, BUFFER_SIZE, BUFFER_SIZE, data, size), LZ4_FRAME_ERROR,
                      cleanup, "a frame with a wrong content checksum was accepted");

cleanup:
   free(frames);
   free(data);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_compression_gunzip_string_truncated_and_empty)
{
   unsigned char truncated_hdr[] = {0x1f, 0x8b, 0x08, 0x00};
   unsigned char* gz = NULL;
   size_t gz_size = 0;
   char* out = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_gzip_string(NULL, &gz, &gz_size), 1, cleanup, "NULL input string to gzip must fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_gzip_string("test", NULL, &gz_size), 1, cleanup, "NULL output buffer pointer to gzip must fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_gzip_string("test", &gz, NULL), 1, cleanup, "NULL buffer size pointer to gzip must fail");

   MCTF_ASSERT_INT_EQ(pgmoneta_gunzip_string(NULL, 0, &out), 1, cleanup, "NULL buffer must fail");
   MCTF_ASSERT_PTR_NULL(out, cleanup, "out should remain NULL on NULL buffer");

   MCTF_ASSERT_INT_EQ(pgmoneta_gunzip_string(truncated_hdr, 0, &out), 1, cleanup, "zero-length input must fail");
   MCTF_ASSERT_PTR_NULL(out, cleanup, "out should remain NULL on zero-length input");

   MCTF_ASSERT_INT_EQ(pgmoneta_gunzip_string(truncated_hdr, sizeof(truncated_hdr), &out), 1, cleanup, "truncated gzip header must fail");
   MCTF_ASSERT_PTR_NULL(out, cleanup, "out should remain NULL on truncated gzip header");

   MCTF_ASSERT_INT_EQ(pgmoneta_gzip_string("hello pgmoneta", &gz, &gz_size), 0, cleanup, "gzip compression should succeed");
   MCTF_ASSERT_PTR_NONNULL(gz, cleanup, "compressed buffer should be allocated");
   MCTF_ASSERT(gz_size > 2, cleanup, "compressed size should exceed 2 bytes");

   MCTF_ASSERT_INT_EQ(pgmoneta_gunzip_string(gz, gz_size - 2, &out), 1, cleanup, "truncated gzip stream must fail");
   MCTF_ASSERT_PTR_NULL(out, cleanup, "out should remain NULL on truncated gzip stream");

   MCTF_ASSERT_INT_EQ(pgmoneta_gunzip_string(gz, gz_size, &out), 0, cleanup, "valid gzip stream should decompress");
   MCTF_ASSERT_PTR_NONNULL(out, cleanup, "decompressed string should be set");
   MCTF_ASSERT_STR_EQ(out, "hello pgmoneta", cleanup, "decompressed payload should match");

cleanup:
   free(out);
   free(gz);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_zstd_string_null_and_invalid)
{
   unsigned char* compressed = (unsigned char*)0x1;
   size_t compressed_size = 99;
   char* decompressed = (char*)0x1;
   unsigned char invalid_buf[8] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};

   MCTF_ASSERT_INT_EQ(pgmoneta_zstdc_string(NULL, &compressed, &compressed_size), 1, cleanup,
                      "NULL input should fail");
   MCTF_ASSERT_PTR_NULL(compressed, cleanup, "compressed should be NULL on NULL input");
   MCTF_ASSERT_INT_EQ(compressed_size, 0, cleanup, "compressed_size should be 0 on NULL input");
   MCTF_ASSERT_INT_EQ(pgmoneta_zstdc_string("hello", NULL, &compressed_size), 1, cleanup,
                      "NULL buffer should fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_zstdc_string("hello", &compressed, NULL), 1, cleanup,
                      "NULL buffer_size should fail");

   MCTF_ASSERT_INT_EQ(pgmoneta_zstdd_string(NULL, 8, &decompressed), 1, cleanup,
                      "NULL compressed_buffer should fail");
   MCTF_ASSERT_PTR_NULL(decompressed, cleanup, "decompressed should be NULL on NULL compressed_buffer");
   decompressed = (char*)0x1;
   MCTF_ASSERT_INT_EQ(pgmoneta_zstdd_string(invalid_buf, 0, &decompressed), 1, cleanup,
                      "zero compressed_size should fail");
   MCTF_ASSERT_PTR_NULL(decompressed, cleanup, "decompressed should be NULL on zero compressed_size");
   MCTF_ASSERT_INT_EQ(pgmoneta_zstdd_string(invalid_buf, 8, NULL), 1, cleanup,
                      "NULL output_string should fail");

   decompressed = (char*)0x1;
   MCTF_ASSERT_INT_EQ(pgmoneta_zstdd_string(invalid_buf, sizeof(invalid_buf), &decompressed), 1, cleanup,
                      "invalid ZSTD frame should fail");
   MCTF_ASSERT_PTR_NULL(decompressed, cleanup, "decompressed should be NULL on failure");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_lz4_string_null_and_invalid)
{
   unsigned char* compressed = (unsigned char*)0x1;
   size_t compressed_size = 99;
   char* decompressed = (char*)0x1;
   unsigned char invalid_buf[8] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};

   MCTF_ASSERT_INT_EQ(pgmoneta_lz4c_string(NULL, &compressed, &compressed_size), 1, cleanup,
                      "NULL input should fail");
   MCTF_ASSERT_PTR_NULL(compressed, cleanup, "compressed should be NULL on NULL input");
   MCTF_ASSERT_INT_EQ(compressed_size, 0, cleanup, "compressed_size should be 0 on NULL input");
   MCTF_ASSERT_INT_EQ(pgmoneta_lz4c_string("hello", NULL, &compressed_size), 1, cleanup,
                      "NULL buffer should fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_lz4c_string("hello", &compressed, NULL), 1, cleanup,
                      "NULL buffer_size should fail");

   MCTF_ASSERT_INT_EQ(pgmoneta_lz4d_string(NULL, 8, &decompressed), 1, cleanup,
                      "NULL compressed_buffer should fail");
   MCTF_ASSERT_PTR_NULL(decompressed, cleanup, "decompressed should be NULL on NULL compressed_buffer");
   decompressed = (char*)0x1;
   MCTF_ASSERT_INT_EQ(pgmoneta_lz4d_string(invalid_buf, 0, &decompressed), 1, cleanup,
                      "zero compressed_size should fail");
   MCTF_ASSERT_PTR_NULL(decompressed, cleanup, "decompressed should be NULL on zero compressed_size");
   MCTF_ASSERT_INT_EQ(pgmoneta_lz4d_string(invalid_buf, 8, NULL), 1, cleanup,
                      "NULL output_string should fail");

   decompressed = (char*)0x1;
   MCTF_ASSERT_INT_EQ(pgmoneta_lz4d_string(invalid_buf, sizeof(invalid_buf), &decompressed), 1, cleanup,
                      "invalid LZ4 frame should fail");
   MCTF_ASSERT_PTR_NULL(decompressed, cleanup, "decompressed should be NULL on failure");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_bzip2_string_null_and_invalid)
{
   unsigned char* compressed = (unsigned char*)0x1;
   size_t compressed_size = 99;
   char* decompressed = (char*)0x1;
   unsigned char invalid_buf[8] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};

   MCTF_ASSERT_INT_EQ(pgmoneta_bzip2_string(NULL, &compressed, &compressed_size), 1, cleanup,
                      "NULL input should fail");
   MCTF_ASSERT_PTR_NULL(compressed, cleanup, "compressed should be NULL on NULL input");
   MCTF_ASSERT_INT_EQ(compressed_size, 0, cleanup, "compressed_size should be 0 on NULL input");
   MCTF_ASSERT_INT_EQ(pgmoneta_bzip2_string("hello", NULL, &compressed_size), 1, cleanup,
                      "NULL buffer should fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_bzip2_string("hello", &compressed, NULL), 1, cleanup,
                      "NULL buffer_size should fail");

   MCTF_ASSERT_INT_EQ(pgmoneta_bunzip2_string(NULL, 8, &decompressed), 1, cleanup,
                      "NULL compressed_buffer should fail");
   MCTF_ASSERT_PTR_NULL(decompressed, cleanup, "decompressed should be NULL on NULL compressed_buffer");
   decompressed = (char*)0x1;
   MCTF_ASSERT_INT_EQ(pgmoneta_bunzip2_string(invalid_buf, 0, &decompressed), 1, cleanup,
                      "zero compressed_size should fail");
   MCTF_ASSERT_PTR_NULL(decompressed, cleanup, "decompressed should be NULL on zero compressed_size");
   MCTF_ASSERT_INT_EQ(pgmoneta_bunzip2_string(invalid_buf, 8, NULL), 1, cleanup,
                      "NULL output_string should fail");

   decompressed = (char*)0x1;
   MCTF_ASSERT_INT_EQ(pgmoneta_bunzip2_string(invalid_buf, sizeof(invalid_buf), &decompressed), 1, cleanup,
                      "invalid BZIP2 buffer should fail");
   MCTF_ASSERT_PTR_NULL(decompressed, cleanup, "decompressed should be NULL on failure");

cleanup:
   MCTF_FINISH();
}

#define ZSTD_STREAM_DECODED  0
#define ZSTD_STREAM_ERROR    1
#define ZSTD_STREAM_MISMATCH 2

static int
zstd_stream_encode(const char* src, size_t src_size, size_t chunk, size_t out_capacity,
                   char** compressed_out, size_t* compressed_size_out)
{
   struct compressor* c = NULL;
   char* out = NULL;
   char* res = NULL;
   size_t res_size = 0;
   size_t res_cap = 0;
   size_t pos = 0;
   size_t n = 0;
   size_t produced = 0;
   bool last = false;
   bool finished = false;
   int ret = 1;

   *compressed_out = NULL;
   *compressed_size_out = 0;

   out = malloc(out_capacity);
   if (out == NULL || pgmoneta_zstd_compressor_create(&c))
   {
      goto done;
   }

   do
   {
      n = MIN(chunk, src_size - pos);
      last = (pos + n == src_size);
      pgmoneta_compressor_prepare(c, (void*)(src + pos), n, last);
      finished = false;
      while (!finished)
      {
         if (c->compress(c, out, out_capacity, &produced, &finished))
         {
            goto done;
         }
         if (produced > 0)
         {
            if (res_size + produced > res_cap)
            {
               size_t new_cap = res_cap == 0 ? 4096 : res_cap;
               char* tmp = NULL;
               while (new_cap < res_size + produced)
               {
                  new_cap *= 2;
               }
               tmp = realloc(res, new_cap);
               if (tmp == NULL)
               {
                  goto done;
               }
               res = tmp;
               res_cap = new_cap;
            }
            memcpy(res + res_size, out, produced);
            res_size += produced;
         }
      }
      pos += n;
   }
   while (!last);

   *compressed_out = res;
   *compressed_size_out = res_size;
   res = NULL;
   ret = 0;

done:
   pgmoneta_compressor_destroy(c);
   free(out);
   free(res);
   return ret;
}

static int
zstd_stream_decode(const char* src, size_t src_size, size_t chunk, size_t out_capacity,
                   const char* expected, size_t expected_size, bool trailing_empty_last)
{
   struct compressor* d = NULL;
   char* out = NULL;
   size_t pos = 0;
   size_t total = 0;
   size_t n = 0;
   size_t produced = 0;
   bool last = false;
   bool finished = false;
   int ret = ZSTD_STREAM_ERROR;

   out = malloc(out_capacity);
   if (out == NULL || pgmoneta_zstd_compressor_create(&d))
   {
      goto done;
   }

   do
   {
      n = MIN(chunk, src_size - pos);
      last = !trailing_empty_last && (pos + n == src_size);
      pgmoneta_compressor_prepare(d, (void*)(src + pos), n, last);
      finished = false;
      while (!finished)
      {
         if (d->decompress(d, out, out_capacity, &produced, &finished))
         {
            goto done;
         }
         if (total + produced > expected_size ||
             (produced > 0 && memcmp(out, expected + total, produced) != 0))
         {
            ret = ZSTD_STREAM_MISMATCH;
            goto done;
         }
         total += produced;
      }
      pos += n;
   }
   while (pos < src_size);

   if (trailing_empty_last)
   {
      pgmoneta_compressor_prepare(d, (void*)src, 0, true);
      finished = false;
      while (!finished)
      {
         if (d->decompress(d, out, out_capacity, &produced, &finished))
         {
            goto done;
         }
         if (total + produced > expected_size ||
             (produced > 0 && memcmp(out, expected + total, produced) != 0))
         {
            ret = ZSTD_STREAM_MISMATCH;
            goto done;
         }
         total += produced;
      }
   }

   ret = total == expected_size ? ZSTD_STREAM_DECODED : ZSTD_STREAM_MISMATCH;

done:
   pgmoneta_compressor_destroy(d);
   free(out);
   return ret;
}

MCTF_TEST(test_compression_zstd_stream_decode)
{
   size_t size = 64 * 1024 + 137;
   char* data = NULL;
   char* compressed = NULL;
   size_t compressed_size = 0;

   pgmoneta_test_setup();

   data = malloc(size);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "allocation failed");
   for (size_t i = 0; i < size; i++)
   {
      data[i] = (char)('A' + (i % 26));
   }

   MCTF_ASSERT_INT_EQ(zstd_stream_encode(data, size, 4096, 4096, &compressed, &compressed_size), 0,
                      cleanup, "streaming zstd encode failed");
   MCTF_ASSERT(compressed_size > 0, cleanup, "compressed size should be > 0");

   /* Standard streamer-sized chunks */
   MCTF_ASSERT_INT_EQ(zstd_stream_decode(compressed, compressed_size, BUFFER_SIZE, BUFFER_SIZE,
                                         data, size, false),
                      ZSTD_STREAM_DECODED, cleanup, "zstd decode with BUFFER_SIZE failed");

   /* Small input chunks + tiny output buffer (fills output buffer multiple times) */
   MCTF_ASSERT_INT_EQ(zstd_stream_decode(compressed, compressed_size, 17, 64,
                                         data, size, false),
                      ZSTD_STREAM_DECODED, cleanup, "zstd decode with small chunks and output buffer failed");

   /* Trailing empty EOF chunk after complete frame */
   MCTF_ASSERT_INT_EQ(zstd_stream_decode(compressed, compressed_size, compressed_size, BUFFER_SIZE,
                                         data, size, true),
                      ZSTD_STREAM_DECODED, cleanup, "zstd decode with trailing empty last_chunk failed");

   free(compressed);
   compressed = NULL;
   compressed_size = 0;

   /* Empty payload compressed as a valid ZSTD frame */
   MCTF_ASSERT_INT_EQ(zstd_stream_encode("", 0, 1, 1024, &compressed, &compressed_size), 0,
                      cleanup, "encoding empty zstd frame failed");
   MCTF_ASSERT_INT_EQ(zstd_stream_decode(compressed, compressed_size, BUFFER_SIZE, BUFFER_SIZE,
                                         "", 0, false),
                      ZSTD_STREAM_DECODED, cleanup, "decoding empty zstd frame failed");

cleanup:
   free(compressed);
   free(data);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_compression_zstd_stream_decode_truncated)
{
   char payload[4096];
   char* compressed = NULL;
   size_t compressed_size = 0;
   struct compressor* d = NULL;
   char out[64];
   size_t produced = 0;
   bool finished = false;

   pgmoneta_test_setup();

   for (size_t i = 0; i < sizeof(payload); i++)
   {
      payload[i] = (char)('a' + (i % 26));
   }

   MCTF_ASSERT_INT_EQ(zstd_stream_encode(payload, sizeof(payload), 1024, 1024, &compressed, &compressed_size), 0,
                      cleanup, "zstd encode failed");
   MCTF_ASSERT(compressed_size > 8, cleanup, "compressed stream unexpectedly small");

   /* Truncated just before frame end / checksum */
   MCTF_ASSERT_INT_EQ(zstd_stream_decode(compressed, compressed_size - 4, BUFFER_SIZE, BUFFER_SIZE,
                                         payload, sizeof(payload), false),
                      ZSTD_STREAM_ERROR, cleanup, "truncated zstd frame (size - 4) must fail instead of hanging");

   /* Cut in the middle of the frame */
   MCTF_ASSERT_INT_EQ(zstd_stream_decode(compressed, compressed_size / 2, 13, 64,
                                         payload, sizeof(payload), false),
                      ZSTD_STREAM_ERROR, cleanup, "truncated zstd frame (half) must fail instead of hanging");

   /* Empty input (0 bytes, last_chunk = true) with no complete frame */
   MCTF_ASSERT_INT_EQ(zstd_stream_decode("", 0, BUFFER_SIZE, BUFFER_SIZE,
                                         payload, sizeof(payload), false),
                      ZSTD_STREAM_ERROR, cleanup, "empty input with last_chunk must fail");

   /* NULL parameter guards */
   MCTF_ASSERT_INT_EQ(pgmoneta_zstd_compressor_create(&d), 0, cleanup, "compressor create failed");
   pgmoneta_compressor_prepare(d, NULL, 10, true);
   MCTF_ASSERT_INT_EQ(d->decompress(d, out, sizeof(out), &produced, &finished), 1,
                      cleanup, "NULL in_buf with non-zero in_size must fail");
   MCTF_ASSERT(finished, cleanup, "finished must be true on error");
   MCTF_ASSERT_INT_EQ(produced, 0, cleanup, "produced must be 0 on error");

cleanup:
   pgmoneta_compressor_destroy(d);
   free(compressed);
   MCTF_FINISH();
}

MCTF_TEST(test_bzip2_string_roundtrip)
{
   char input[4097];
   char output[4097];
   unsigned char* compressed = NULL;
   size_t compressed_size = 0;
   unsigned int output_size;
   size_t lengths[] = {0, 1, 99, 100, 101, sizeof(input) - 1};

   for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++)
   {
      for (size_t j = 0; j < lengths[i]; j++)
      {
         input[j] = (char)(1 + (j * 73 + j / 7) % 127);
      }
      input[lengths[i]] = '\0';
      MCTF_ASSERT_INT_EQ(pgmoneta_bzip2_string(input, &compressed, &compressed_size), 0, cleanup, "compression failed");
      MCTF_ASSERT_PTR_NONNULL(compressed, cleanup, "missing compressed data");
      MCTF_ASSERT(compressed_size > 0 && compressed_size <= UINT_MAX, cleanup, "invalid compressed size");
      output_size = sizeof(output);
      MCTF_ASSERT_INT_EQ(BZ2_bzBuffToBuffDecompress(output, &output_size, (char*)compressed, (unsigned int)compressed_size, 0, 0), BZ_OK, cleanup, "decompression failed");
      MCTF_ASSERT_INT_EQ(output_size, lengths[i], cleanup, "roundtrip length changed");
      MCTF_ASSERT(memcmp(input, output, lengths[i]) == 0, cleanup, "roundtrip contents changed");
      free(compressed);
      compressed = NULL;
   }
cleanup:
   free(compressed);
   MCTF_FINISH();
}

MCTF_TEST(test_zstd_string_roundtrip)
{
   char input[4097];
   unsigned char* compressed = NULL;
   size_t compressed_size = 0;
   char* output = NULL;
   size_t lengths[] = {0, 1, 99, 100, 101, sizeof(input) - 1};

   for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++)
   {
      for (size_t j = 0; j < lengths[i]; j++)
      {
         input[j] = (char)(1 + (j * 73 + j / 7) % 127);
      }
      input[lengths[i]] = '\0';

      /* compress */
      MCTF_ASSERT_INT_EQ(pgmoneta_zstdc_string(input, &compressed, &compressed_size), 0, cleanup, "compression failed");
      MCTF_ASSERT_PTR_NONNULL(compressed, cleanup, "missing compressed data");
      MCTF_ASSERT(compressed_size > 0, cleanup, "invalid compressed size");

      /* decompress with pgmoneta's own function */
      MCTF_ASSERT_INT_EQ(pgmoneta_zstdd_string(compressed, compressed_size, &output), 0, cleanup, "decompression failed");
      MCTF_ASSERT_PTR_NONNULL(output, cleanup, "missing decompressed data");

      /* same length and same contents as the original */
      MCTF_ASSERT_INT_EQ(strlen(output), lengths[i], cleanup, "roundtrip length changed");
      MCTF_ASSERT(memcmp(input, output, lengths[i]) == 0, cleanup, "roundtrip contents changed");

      /* free before the next size */
      free(compressed);
      compressed = NULL;
      free(output);
      output = NULL;
   }

cleanup:
   free(compressed);
   free(output);
   MCTF_FINISH();
}

MCTF_TEST(test_lz4_string_roundtrip)
{
   char input[4097];
   unsigned char* compressed = NULL;
   size_t compressed_size = 0;
   char* output = NULL;
   size_t lengths[] = {0, 1, 99, 100, 101, sizeof(input) - 1};

   for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++)
   {
      for (size_t j = 0; j < lengths[i]; j++)
      {
         input[j] = (char)(1 + (j * 73 + j / 7) % 127);
      }
      input[lengths[i]] = '\0';

      /* compress */
      MCTF_ASSERT_INT_EQ(pgmoneta_lz4c_string(input, &compressed, &compressed_size), 0, cleanup, "compression failed");
      MCTF_ASSERT_PTR_NONNULL(compressed, cleanup, "missing compressed data");
      MCTF_ASSERT(compressed_size > 0, cleanup, "invalid compressed size");

      /* decompress with pgmoneta's own function */
      MCTF_ASSERT_INT_EQ(pgmoneta_lz4d_string(compressed, compressed_size, &output), 0, cleanup, "decompression failed");
      MCTF_ASSERT_PTR_NONNULL(output, cleanup, "missing decompressed data");

      /* same length and same contents as the original */
      MCTF_ASSERT_INT_EQ(strlen(output), lengths[i], cleanup, "roundtrip length changed");
      MCTF_ASSERT(memcmp(input, output, lengths[i]) == 0, cleanup, "roundtrip contents changed");

      /* free before the next size */
      free(compressed);
      compressed = NULL;
      free(output);
      output = NULL;
   }

cleanup:
   free(compressed);
   free(output);
   MCTF_FINISH();
}

MCTF_TEST(test_compression_bzip2_string_roundtrip_and_expansion)
{
   unsigned char* bz = NULL;
   size_t bz_size = 0;
   char* out = NULL;
   char* large_string = NULL;
   size_t large_len = 65536;
   const char* pattern = "{\"server\":\"primary\",\"action\":\"backup\",\"status\":\"ok\"}\n";
   size_t pattern_len = strlen(pattern);
   size_t pos = 0;

   /* Normal round-trip */
   MCTF_ASSERT_INT_EQ(pgmoneta_bzip2_string("Hello pgmoneta bzip2 compression", &bz, &bz_size), 0, cleanup, "bzip2 compression failed");
   MCTF_ASSERT_PTR_NONNULL(bz, cleanup, "compressed buffer is NULL");
   MCTF_ASSERT(bz_size > 0, cleanup, "compressed size must be positive");

   MCTF_ASSERT_INT_EQ(pgmoneta_bunzip2_string(bz, bz_size, &out), 0, cleanup, "bunzip2 decompression failed");
   MCTF_ASSERT_PTR_NONNULL(out, cleanup, "decompressed output is NULL");
   MCTF_ASSERT_STR_EQ(out, "Hello pgmoneta bzip2 compression", cleanup, "decompressed string mismatch");
   free(out);
   out = NULL;
   free(bz);
   bz = NULL;

   /* High compression ratio requiring buffer expansion (ratio > 20x) */
   large_string = malloc(large_len + 1);
   MCTF_ASSERT_PTR_NONNULL(large_string, cleanup, "allocation for large test string failed");
   while (pos + pattern_len <= large_len)
   {
      memcpy(large_string + pos, pattern, pattern_len);
      pos += pattern_len;
   }
   large_string[pos] = '\0';

   MCTF_ASSERT_INT_EQ(pgmoneta_bzip2_string(large_string, &bz, &bz_size), 0, cleanup, "bzip2 compression of large payload failed");
   MCTF_ASSERT_PTR_NONNULL(bz, cleanup, "compressed buffer is NULL");
   /* Compression ratio should be high: 64KB repetitive text compresses to < 1KB */
   MCTF_ASSERT(bz_size * 20 < pos, cleanup, "compression ratio must exceed 20:1 to test buffer expansion");

   MCTF_ASSERT_INT_EQ(pgmoneta_bunzip2_string(bz, bz_size, &out), 0, cleanup, "bunzip2 on high-ratio stream failed");
   MCTF_ASSERT_PTR_NONNULL(out, cleanup, "decompressed output is NULL");
   MCTF_ASSERT_STR_EQ(out, large_string, cleanup, "high-ratio decompressed content mismatch");

cleanup:
   free(out);
   free(bz);
   free(large_string);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_compression_bzip2_string_invalid_and_null)
{
   char* out = NULL;
   unsigned char invalid_buf[4] = {0x00, 0x01, 0x02, 0x03};

   /* Parameter validation */
   MCTF_ASSERT_INT_EQ(pgmoneta_bunzip2_string(NULL, 0, &out), 1, cleanup, "NULL buffer must fail");
   MCTF_ASSERT_PTR_NULL(out, cleanup, "out should remain NULL on NULL buffer");

   MCTF_ASSERT_INT_EQ(pgmoneta_bunzip2_string((unsigned char*)"BZh9", 0, &out), 1, cleanup, "zero-length input must fail");
   MCTF_ASSERT_PTR_NULL(out, cleanup, "out should remain NULL on zero-length input");

   /* Invalid compressed stream */
   MCTF_ASSERT_INT_EQ(pgmoneta_bunzip2_string(invalid_buf, sizeof(invalid_buf), &out), 1, cleanup, "corrupted bzip2 stream must fail");
   MCTF_ASSERT_PTR_NULL(out, cleanup, "out should remain NULL on corrupted stream");

cleanup:
   free(out);
   MCTF_FINISH();
}

MCTF_TEST(test_archive_compression_saves_backup_info)
{
   static const struct
   {
      const char* suffix;
      struct workflow* (*create)(bool);
   } cases[] = {
      {".gz", pgmoneta_create_gzip},
      {".bz2", pgmoneta_create_bzip2},
   };
   char base_dir[MAX_PATH] = {0};
   char backup_dir[MAX_PATH] = {0};
   char server_backup[MAX_PATH] = {0};
   char backup_base[MAX_PATH] = {0};
   char tarfile[MAX_PATH] = {0};
   char compressed[MAX_PATH] = {0};
   char info_file[MAX_PATH] = {0};
   const char* label = "20260101000000";
   struct workflow* wf = NULL;
   struct art* nodes = NULL;
   struct backup* backup = NULL;
   FILE* f = NULL;
   bool shmem_allocated = false;
   bool config_saved = false;

   pgmoneta_test_setup();

   if (shmem == NULL)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem), 0,
                         cleanup, "failed to create shared memory");
      shmem_allocated = true;
   }
   else
   {
      pgmoneta_test_config_save();
      config_saved = true;
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_test_load_conf(TEST_CONF_DIR "/progress/02.conf"), 0, cleanup,
                      "failed to load test configuration");

   pgmoneta_snprintf(base_dir, sizeof(base_dir), "%s/archive_compression_%d", pgmoneta_get_tmpdir(), getpid());
   pgmoneta_snprintf(backup_dir, sizeof(backup_dir), "%s/backup", base_dir);
   pgmoneta_snprintf(server_backup, sizeof(server_backup), "%s/", backup_dir);
   pgmoneta_snprintf(backup_base, sizeof(backup_base), "%s%s", server_backup, label);
   pgmoneta_snprintf(tarfile, sizeof(tarfile), "%s/archive-primary-%s.tar", base_dir, label);
   pgmoneta_snprintf(info_file, sizeof(info_file), "%s/backup.info", backup_base);

   pgmoneta_delete_directory(base_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(base_dir), 0, cleanup, "failed to create %s", base_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(backup_dir), 0, cleanup, "failed to create %s", backup_dir);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(backup_base), 0, cleanup, "failed to create %s", backup_base);

   for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
   {
      pgmoneta_snprintf(compressed, sizeof(compressed), "%s%s", tarfile, cases[i].suffix);
      remove(compressed);
      remove(info_file);

      f = fopen(tarfile, "w");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "failed to create %s", tarfile);
      fputs("archive payload", f);
      fclose(f);
      f = NULL;

      backup = calloc(1, sizeof(struct backup));
      MCTF_ASSERT_PTR_NONNULL(backup, cleanup, "failed to allocate backup");
      pgmoneta_snprintf(backup->label, sizeof(backup->label), "%s", label);
      backup->valid = VALID_TRUE;

      MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&nodes), 0, cleanup, "failed to create art");
      MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)0, ValueInt32), 0, cleanup,
                         "failed to insert server id");
      MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)label, ValueString), 0, cleanup,
                         "failed to insert label");
      MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_BACKUP, (uintptr_t)backup, ValueMem), 0, cleanup,
                         "failed to insert backup");
      backup = NULL;
      MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_BACKUP_BASE, (uintptr_t)backup_base, ValueString), 0,
                         cleanup, "failed to insert backup base");
      MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_SERVER_BACKUP, (uintptr_t)server_backup, ValueString), 0,
                         cleanup, "failed to insert server backup");
      MCTF_ASSERT_INT_EQ(pgmoneta_art_insert(nodes, NODE_TARGET_FILE, (uintptr_t)tarfile, ValueString), 0,
                         cleanup, "failed to insert target file");

      wf = cases[i].create(true);
      MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "failed to create compression workflow");
      MCTF_ASSERT_INT_EQ(wf->execute(wf->name(), nodes), 0, cleanup,
                         "archive compression failed for %s", cases[i].suffix);

      MCTF_ASSERT(pgmoneta_exists(compressed), cleanup, "compressed archive missing: %s", compressed);
      MCTF_ASSERT(pgmoneta_exists(info_file), cleanup, "backup.info was not saved");

      free(wf);
      wf = NULL;
      pgmoneta_art_destroy(nodes);
      nodes = NULL;
   }

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   free(backup);
   free(wf);
   pgmoneta_art_destroy(nodes);
   if (base_dir[0] != '\0')
   {
      pgmoneta_delete_directory(base_dir);
   }
   if (shmem_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
   }
   else if (config_saved)
   {
      pgmoneta_test_config_restore();
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_lz4_stream_truncated)
{
   char payload[1024];
   unsigned char* compressed = NULL;
   size_t compressed_size = 0;
   size_t compressed_cap = 0;
   struct compressor* c = NULL;
   struct compressor* d1 = NULL;
   struct compressor* d2 = NULL;
   char out[1024];
   size_t produced = 0;
   bool finished = false;

   pgmoneta_test_setup();

   for (size_t i = 0; i < sizeof(payload); i++)
   {
      payload[i] = (char)('a' + (i % 26));
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_lz4_compressor_create(&c), 0, cleanup, "lz4 compressor create failed");
   pgmoneta_compressor_prepare(c, payload, sizeof(payload), true);

   compressed_cap = 2048;
   compressed = malloc(compressed_cap);
   MCTF_ASSERT_PTR_NONNULL(compressed, cleanup, "failed to allocate compressed buffer");

   while (!finished)
   {
      if (compressed_size == compressed_cap)
      {
         unsigned char* tmp = realloc(compressed, compressed_cap * 2);
         MCTF_ASSERT_PTR_NONNULL(tmp, cleanup, "failed to grow compressed buffer");
         compressed = tmp;
         compressed_cap *= 2;
      }
      MCTF_ASSERT_INT_EQ(c->compress(c, compressed + compressed_size, compressed_cap - compressed_size, &produced, &finished),
                         0, cleanup, "lz4 compress failed");
      compressed_size += produced;
   }
   MCTF_ASSERT(compressed_size > 8, cleanup, "compressed stream unexpectedly small");

   /* Single-chunk truncated mid-block with last_chunk = true must fail */
   MCTF_ASSERT_INT_EQ(pgmoneta_lz4_compressor_create(&d1), 0, cleanup, "lz4 decompressor create failed");
   pgmoneta_compressor_prepare(d1, compressed, compressed_size - 1, true);
   finished = false;
   MCTF_ASSERT_INT_EQ(d1->decompress(d1, out, sizeof(out), &produced, &finished), 1,
                      cleanup, "truncated lz4 block in single chunk must fail");
   MCTF_ASSERT(finished, cleanup, "finished must be true on error");

   /* Multi-chunk entering LZ4_NEED_DATA then ending mid-block must fail */
   MCTF_ASSERT_INT_EQ(pgmoneta_lz4_compressor_create(&d2), 0, cleanup, "lz4 decompressor create failed");
   pgmoneta_compressor_prepare(d2, compressed, 6, false);
   finished = false;
   MCTF_ASSERT_INT_EQ(d2->decompress(d2, out, sizeof(out), &produced, &finished), 0,
                      cleanup, "partial lz4 block with last_chunk = false should request more data");
   MCTF_ASSERT(finished, cleanup, "finished must be true after consuming partial input");

   pgmoneta_compressor_prepare(d2, compressed + 6, 1, true);
   finished = false;
   MCTF_ASSERT_INT_EQ(d2->decompress(d2, out, sizeof(out), &produced, &finished), 1,
                      cleanup, "truncated lz4 block in LZ4_NEED_DATA with last_chunk = true must fail");
   MCTF_ASSERT(finished, cleanup, "finished must be true on error");

cleanup:
   pgmoneta_compressor_destroy(d2);
   pgmoneta_compressor_destroy(d1);
   pgmoneta_compressor_destroy(c);
   free(compressed);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
