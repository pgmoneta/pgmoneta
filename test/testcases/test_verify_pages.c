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
#include <aes.h>
#include <compression.h>
#include <extraction.h>
#include <info.h>
#include <json.h>
#include <management.h>
#include <mctf.h>
#include <pagechecksum.h>
#include <security.h>
#include <tsclient.h>
#include <tsclient_helpers.h>
#include <tscommon.h>
#include <utils.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BLOCK_SIZE    8192
#define SHA512_LENGTH 128

/* pg_database: a mapped catalog, so its file name is the same in every cluster,
 * and it always has a first page in use. */
#define RELATION "global/1262"

/*
 * Give the first page of RELATION in a stored backup the LSN lsn, leaving its
 * stored checksum as it was so the page no longer verifies, and put the file
 * back the way the backup stores it, with its manifest hash updated so the
 * verify gets past the hash to the page checksums.
 */
static int
set_page_lsn(struct backup* backup, uint64_t lsn)
{
   char* stored = NULL;
   char* plain = NULL;
   char* packed = NULL;
   char* data = NULL;
   char* manifest = NULL;
   char* hash = NULL;
   char* content = NULL;
   char* row = NULL;
   const char* suffix = NULL;
   char page[BLOCK_SIZE];
   uint32_t xlogid = (uint32_t)(lsn >> 32);
   uint32_t xrecoff = (uint32_t)lsn;
   uint16_t upper = 0;
   long size = 0;
   FILE* f = NULL;
   int ret = 1;

   stored = pgmoneta_append(stored, RELATION);
   if (COMPRESSION_ALGORITHM(backup->compression) != COMPRESSION_ALG_NONE)
   {
      if (pgmoneta_compression_get_suffix(backup->compression, &suffix) || suffix == NULL)
      {
         goto done;
      }
      stored = pgmoneta_append(stored, suffix);
   }
   if (backup->encryption != ENCRYPTION_NONE)
   {
      stored = pgmoneta_append(stored, ".aes");
   }

   if (pgmoneta_extract_backup_file(PRIMARY_SERVER, NULL, backup->label, stored, NULL, &plain))
   {
      goto done;
   }

   f = fopen(plain, "r+b");
   if (f == NULL || fread(page, 1, BLOCK_SIZE, f) != BLOCK_SIZE)
   {
      goto done;
   }

   memcpy(&upper, page + 14, sizeof(upper));
   memcpy(page, &xlogid, sizeof(xlogid));
   memcpy(page + sizeof(xlogid), &xrecoff, sizeof(xrecoff));

   if (upper == 0 || pgmoneta_page_verify(page, BLOCK_SIZE, 0, 0, NULL, NULL))
   {
      goto done;
   }

   if (fseek(f, 0, SEEK_SET) || fwrite(page, 1, BLOCK_SIZE, f) != BLOCK_SIZE)
   {
      goto done;
   }
   fclose(f);
   f = NULL;

   if (pgmoneta_create_sha512_file(plain, &hash) || strlen(hash) != SHA512_LENGTH)
   {
      goto done;
   }

   packed = pgmoneta_append(packed, plain);
   if (suffix != NULL)
   {
      packed = pgmoneta_append(packed, suffix);
      if (pgmoneta_compress_file(plain, packed, backup->compression, NULL))
      {
         goto done;
      }
   }
   if (backup->encryption != ENCRYPTION_NONE)
   {
      char* encrypted = NULL;

      encrypted = pgmoneta_append(encrypted, packed);
      encrypted = pgmoneta_append(encrypted, ".aes");
      if (pgmoneta_encrypt_file(packed, encrypted, NULL))
      {
         free(encrypted);
         goto done;
      }
      free(packed);
      packed = encrypted;
   }

   data = pgmoneta_get_server_backup_identifier_data(PRIMARY_SERVER, backup->label);
   data = pgmoneta_append(data, stored);
   if (pgmoneta_copy_file(packed, data, NULL))
   {
      goto done;
   }

   /* The hash is a fixed length, so the manifest row is updated in place. */
   manifest = pgmoneta_get_server_backup_identifier(PRIMARY_SERVER, backup->label);
   manifest = pgmoneta_append(manifest, "backup.manifest");

   f = fopen(manifest, "r+b");
   if (f == NULL || fseek(f, 0, SEEK_END) || (size = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET))
   {
      goto done;
   }

   content = (char*)calloc(1, (size_t)size + 1);
   if (content == NULL || fread(content, 1, (size_t)size, f) != (size_t)size)
   {
      goto done;
   }

   row = strstr(content, "\n" RELATION ",");
   if (row == NULL || (size_t)(row - content) + strlen("\n" RELATION ",") + SHA512_LENGTH > (size_t)size)
   {
      goto done;
   }

   if (fseek(f, (long)(row - content) + (long)strlen("\n" RELATION ","), SEEK_SET) ||
       fwrite(hash, 1, SHA512_LENGTH, f) != SHA512_LENGTH)
   {
      goto done;
   }

   ret = 0;

done:
   if (f != NULL)
   {
      fclose(f);
   }
   if (plain != NULL)
   {
      unlink(plain);
   }
   if (packed != NULL)
   {
      unlink(packed);
   }
   free(stored);
   free(plain);
   free(packed);
   free(data);
   free(manifest);
   free(hash);
   free(content);

   return ret;
}

/*
 * The verify workflow must skip a page written at or after the start of the
 * backup, as PostgreSQL does, and still report one written before it. Both
 * pages fail their checksum, so only the backup's start LSN tells them apart.
 */
MCTF_TEST_NEGATIVE(test_verify_pages_start_lsn)
{
   struct json* list_response = NULL;
   struct json* b0 = NULL;
   struct backup* backup = NULL;
   char* backup_dir = NULL;
   char* label = NULL;
   uint64_t start_lsn = 0;
   char va[MAX_PATH];
   char vb[MAX_PATH];

   memset(va, 0, sizeof(va));
   memset(vb, 0, sizeof(vb));

   pgmoneta_test_setup();

   MCTF_ASSERT(pgmoneta_test_add_backup() == 0, cleanup, "backup failed");

   MCTF_ASSERT(pgmoneta_tsclient_list_backup("primary", NULL, &list_response, 0) == 0, cleanup,
               "list backup failed");
   b0 = pgmoneta_tsclient_get_backup(list_response, 0);
   MCTF_ASSERT_PTR_NONNULL(b0, cleanup, "backup null");
   label = strdup(pgmoneta_tsclient_get_backup_label(b0));
   MCTF_ASSERT_PTR_NONNULL(label, cleanup, "backup label null");

   backup_dir = pgmoneta_get_server_backup(PRIMARY_SERVER);
   MCTF_ASSERT(pgmoneta_load_info(backup_dir, label, &backup) == 0 && backup != NULL, cleanup,
               "could not load backup.info");
   start_lsn = pgmoneta_get_lsn(backup->start_lsn_hi32, backup->start_lsn_lo32);
   MCTF_ASSERT(start_lsn > 0, cleanup, "the backup has no start LSN");

   MCTF_ASSERT(set_page_lsn(backup, start_lsn - 1) == 0, cleanup,
               "could not change the page in the backup");
   snprintf(va, sizeof(va), "/tmp/pgmoneta-vpages-a-%d", (int)getpid());
   MCTF_ASSERT(pgmoneta_tsclient_verify("primary", label, va, NULL, NULL,
                                        MANAGEMENT_ERROR_VERIFY_ERROR) == 0,
               cleanup, "a page older than the backup with a bad checksum was not reported");
   pgmoneta_delete_directory(va);

   MCTF_ASSERT(set_page_lsn(backup, start_lsn) == 0, cleanup,
               "could not change the page in the backup");
   snprintf(vb, sizeof(vb), "/tmp/pgmoneta-vpages-b-%d", (int)getpid());
   MCTF_ASSERT(pgmoneta_tsclient_verify("primary", label, vb, NULL, NULL, 0) == 0, cleanup,
               "a page at the start LSN of the backup was reported corrupt");
   pgmoneta_delete_directory(vb);

cleanup:
   free(label);
   free(backup);
   free(backup_dir);
   if (list_response != NULL)
   {
      pgmoneta_json_destroy(list_response);
   }

   /* The backup was changed on purpose; leave a clean store for the next test. */
   pgmoneta_test_basedir_cleanup();

   MCTF_FINISH();
}
