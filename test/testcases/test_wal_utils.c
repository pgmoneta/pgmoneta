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

// pgmoneta

#include <shmem.h>
#include <pgmoneta.h>
#include <configuration.h>
#include <deque.h>
#include <logging.h>
#include <tsclient.h>
#include <tscommon.h>
#include <tswalutils.h>
#include <utils.h>
#include <value.h>
#include <walfile.h>
#include <walfile/pg_control.h>
#include <walfile/relpath.h>
#include <walfile/rmgr.h>
#include <walbridge/wal_store.h>
#include <mctf.h>

// system

#include <err.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>

static int compare_walfile(struct walfile* wf1, struct walfile* wf2);
static bool compare_long_page_headers(struct xlog_long_page_header_data* h1, struct xlog_long_page_header_data* h2);
static int compare_deque(struct deque* dq1, struct deque* dq2, int (*compare)(void*, void*));
static int compare_xlog_page_header(void* a, void* b);
static int compare_xlog_record(void* a, void* b);
static void destroy_walfile(struct walfile* wf);

static bool shmem_allocated = false;

MCTF_MODULE_SETUP(wal_utils)
{
   if (shmem == NULL)
   {
      pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem);
      memset(shmem, 0, sizeof(struct main_configuration));
      shmem_allocated = true;
   }
}

MCTF_MODULE_TEARDOWN(wal_utils)
{
   if (shmem_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
      shmem_allocated = false;
   }
}

MCTF_TEST(test_check_point_shutdown_v17)
{
   struct walfile* wf = NULL;
   struct walfile* read_wf = NULL;
   char* path = NULL;
   struct main_configuration* config = NULL;
   struct partial_xlog_record* test_partial_record = NULL;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   path = pgmoneta_append(path, TEST_BASE_DIR);
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to append TEST_BASE_DIR");

   path = pgmoneta_append(path, "/walfiles");
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to append /walfiles");

   if (access(path, F_OK) != 0)
   {
      MCTF_ASSERT(mkdir(path, 0700) == 0, cleanup, "failed to create walfiles directory");
   }

   path = pgmoneta_append(path, RANDOM_WALFILE_NAME);
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to append RANDOM_WALFILE_NAME");

   // 1. Prepare walfile structure

   wf = pgmoneta_test_generate_check_point_shutdown_v17();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "failed to generate walfile");

   // 2. Write this structure to disk

   MCTF_ASSERT(!pgmoneta_write_walfile(wf, 0, path), cleanup, "failed to write walfile to disk");

   // Initialize partial_record for reading

   test_partial_record = malloc(sizeof(struct partial_xlog_record));
   MCTF_ASSERT_PTR_NONNULL(test_partial_record, cleanup, "failed to allocate partial_record");

   test_partial_record->data_buffer_bytes_read = 0;
   test_partial_record->xlog_record_bytes_read = 0;
   test_partial_record->xlog_record = NULL;
   test_partial_record->data_buffer = NULL;

   // Set global partial_record for read operation

   partial_record = test_partial_record;

   // 3. Read the walfile from disk

   MCTF_ASSERT(!pgmoneta_read_walfile(0, path, &read_wf), cleanup, "failed to read walfile from disk");
   MCTF_ASSERT_PTR_NONNULL(read_wf, cleanup, "read walfile is null");

   // 4. Validate the read data against the original walfile structure

   MCTF_ASSERT(!compare_walfile(wf, read_wf), cleanup, "walfile comparison failed");

cleanup:
   destroy_walfile(wf);
   destroy_walfile(read_wf);

   if (test_partial_record != NULL)
   {
      if (test_partial_record->xlog_record != NULL)
      {
         free(test_partial_record->xlog_record);
      }
      if (test_partial_record->data_buffer != NULL)
      {
         free(test_partial_record->data_buffer);
      }
      free(test_partial_record);
      test_partial_record = NULL;
   }
   partial_record = NULL;

   if (path != NULL)
   {
      free(path);
      path = NULL;
   }

   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int
compare_walfile(struct walfile* wf1, struct walfile* wf2)
{
   if (wf1 == NULL || wf2 == NULL)
   {
      return 1;
   }

   if (wf1->long_phd == NULL || wf2->long_phd == NULL)
   {
      return 1;
   }

   if (wf1->long_phd->std.xlp_magic != wf2->long_phd->std.xlp_magic)
   {
      return 1;
   }

   if (!compare_long_page_headers(wf1->long_phd, wf2->long_phd))
   {
      return 1;
   }

   return compare_deque(wf1->records, wf2->records, compare_xlog_record);
}

static bool
compare_long_page_headers(struct xlog_long_page_header_data* h1, struct xlog_long_page_header_data* h2)
{
   if (h1 == NULL || h2 == NULL)
   {
      return (h1 == h2);
   }

   return (h1->std.xlp_magic == h2->std.xlp_magic &&
           h1->std.xlp_info == h2->std.xlp_info &&
           h1->std.xlp_tli == h2->std.xlp_tli &&
           h1->std.xlp_pageaddr == h2->std.xlp_pageaddr &&
           h1->xlp_seg_size == h2->xlp_seg_size &&
           h1->xlp_xlog_blcksz == h2->xlp_xlog_blcksz);
}

static int
compare_deque(struct deque* dq1, struct deque* dq2, int (*compare)(void*, void*))
{
   if (dq1 == NULL || dq2 == NULL)
   {
      return 1;
   }

   size_t size1 = pgmoneta_deque_size(dq1);
   size_t size2 = pgmoneta_deque_size(dq2);
   if (size1 != size2)
   {
      return 1;
   }

   struct deque_iterator* iter1 = NULL;
   struct deque_iterator* iter2 = NULL;

   if (pgmoneta_deque_iterator_create(dq1, &iter1) != 0)
   {
      return 1;
   }

   if (pgmoneta_deque_iterator_create(dq2, &iter2) != 0)
   {
      pgmoneta_deque_iterator_destroy(iter1);
      return 1;
   }

   while (pgmoneta_deque_iterator_next(iter1) && pgmoneta_deque_iterator_next(iter2))
   {
      uintptr_t data1 = iter1->value->data;
      uintptr_t data2 = iter2->value->data;

      if (compare((void*)data1, (void*)data2) != 0)
      {
         pgmoneta_deque_iterator_destroy(iter1);
         pgmoneta_deque_iterator_destroy(iter2);
         return 1;
      }
   }

   bool has_next1 = pgmoneta_deque_iterator_next(iter1);
   bool has_next2 = pgmoneta_deque_iterator_next(iter2);
   pgmoneta_deque_iterator_destroy(iter1);
   pgmoneta_deque_iterator_destroy(iter2);

   if (has_next1 || has_next2)
   {
      return 1;
   }

   return 0;
}

static int
compare_xlog_page_header(void* a, void* b)
{
   struct xlog_page_header_data* ph1 = (struct xlog_page_header_data*)a;
   struct xlog_page_header_data* ph2 = (struct xlog_page_header_data*)b;

   if (ph1 == NULL || ph2 == NULL)
   {
      return 1;
   }

   return (ph1->xlp_magic == ph2->xlp_magic &&
           ph1->xlp_info == ph2->xlp_info &&
           ph1->xlp_tli == ph2->xlp_tli &&
           ph1->xlp_pageaddr == ph2->xlp_pageaddr)
             ? 0
             : 1;
}

static int
compare_xlog_record(void* a, void* b)
{
   struct decoded_xlog_record* rec1 = (struct decoded_xlog_record*)a;
   struct decoded_xlog_record* rec2 = (struct decoded_xlog_record*)b;

   if (rec1 == NULL || rec2 == NULL)
   {
      return 1;
   }

   if (rec1->oversized != rec2->oversized)
   {
      return 1;
   }

   /* The writer stamps xl_crc, and the reader has already checked it, so a
    * record built in memory differs from its read-back copy only there. */
   struct xlog_record h1;
   struct xlog_record h2;
   memcpy(&h1, &rec1->header, sizeof(struct xlog_record));
   memcpy(&h2, &rec2->header, sizeof(struct xlog_record));
   h1.xl_crc = 0;
   h2.xl_crc = 0;
   if (memcmp(&h1, &h2, sizeof(struct xlog_record)) != 0)
   {
      return 1;
   }

   if (rec1->record_origin != rec2->record_origin)
   {
      return 1;
   }

   if (rec1->toplevel_xid != rec2->toplevel_xid)
   {
      return 1;
   }

   if (rec1->main_data_len != rec2->main_data_len)
   {
      return 1;
   }

   if (rec1->main_data_len > 0)
   {
      if (rec1->main_data == NULL || rec2->main_data == NULL)
      {
         return 1;
      }
      if (memcmp(rec1->main_data, rec2->main_data, rec1->main_data_len) != 0)
      {
         return 1;
      }
   }

   if (rec1->max_block_id != rec2->max_block_id)
   {
      return 1;
   }

   for (int i = 0; i <= rec1->max_block_id && i < XLR_MAX_BLOCK_ID + 1; i++)
   {
      if (rec1->blocks[i].in_use != rec2->blocks[i].in_use)
      {
         return 1;
      }

      if (rec1->blocks[i].in_use)
      {
         if (rec1->blocks[i].bimg_len != rec2->blocks[i].bimg_len)
         {
            return 1;
         }

         if (rec1->blocks[i].bimg_len > 0)
         {
            if (rec1->blocks[i].bkp_image == NULL || rec2->blocks[i].bkp_image == NULL)
            {
               return 1;
            }
            if (memcmp(rec1->blocks[i].bkp_image, rec2->blocks[i].bkp_image, rec1->blocks[i].bimg_len) != 0)
            {
               return 1;
            }
         }

         if (rec1->blocks[i].data_len != rec2->blocks[i].data_len)
         {
            return 1;
         }

         if (rec1->blocks[i].data_len > 0)
         {
            if (rec1->blocks[i].data == NULL || rec2->blocks[i].data == NULL)
            {
               return 1;
            }
            if (memcmp(rec1->blocks[i].data, rec2->blocks[i].data, rec1->blocks[i].data_len) != 0)
            {
               return 1;
            }
         }
      }
   }

   if (rec1->partial != rec2->partial)
   {
      return 1;
   }

   return 0;
}

static void
destroy_walfile(struct walfile* wf)
{
   if (wf == NULL)
   {
      return;
   }

   if (wf->long_phd != NULL)
   {
      free(wf->long_phd);
      wf->long_phd = NULL;
   }

   struct deque_iterator* iter = NULL;
   if (wf->page_headers != NULL)
   {
      if (pgmoneta_deque_iterator_create(wf->page_headers, &iter) == 0)
      {
         while (pgmoneta_deque_iterator_next(iter))
         {
            if (iter->value != NULL && iter->value->data != 0)
            {
               struct xlog_page_header_data* ph = (struct xlog_page_header_data*)iter->value->data;
               free(ph);
            }
         }
         pgmoneta_deque_iterator_destroy(iter);
      }
      pgmoneta_deque_destroy(wf->page_headers);
      wf->page_headers = NULL;
   }

   iter = NULL;
   if (wf->records != NULL)
   {
      if (pgmoneta_deque_iterator_create(wf->records, &iter) == 0)
      {
         while (pgmoneta_deque_iterator_next(iter))
         {
            if (iter->value != NULL && iter->value->data != 0)
            {
               struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;

               if (rec->main_data != NULL)
               {
                  free(rec->main_data);
                  rec->main_data = NULL;
               }

               for (int i = 0; i <= rec->max_block_id && i < XLR_MAX_BLOCK_ID + 1; i++)
               {
                  if (rec->blocks[i].in_use)
                  {
                     if (rec->blocks[i].bkp_image != NULL)
                     {
                        free(rec->blocks[i].bkp_image);
                        rec->blocks[i].bkp_image = NULL;
                     }

                     if (rec->blocks[i].data != NULL)
                     {
                        free(rec->blocks[i].data);
                        rec->blocks[i].data = NULL;
                     }
                  }
               }

               free(rec);
            }
         }
         pgmoneta_deque_iterator_destroy(iter);
      }
      pgmoneta_deque_destroy(wf->records);
      wf->records = NULL;
   }

   if (wf->xid_ts_map != NULL)
   {
      pgmoneta_xid_timestamp_map_destroy(wf->xid_ts_map);
      wf->xid_ts_map = NULL;
   }

   free(wf);
}

static char*
create_synthetic_wal_path(void)
{
   char* path = NULL;

   path = pgmoneta_append(path, TEST_BASE_DIR);
   if (path == NULL)
   {
      return NULL;
   }
   path = pgmoneta_append(path, "/walfiles");
   if (path == NULL)
   {
      return NULL;
   }

   if (access(path, F_OK) != 0)
   {
      if (mkdir(path, 0700) != 0)
      {
         free(path);
         return NULL;
      }
   }

   path = pgmoneta_append(path, "/000000010000000000000001");
   return path;
}

static int
write_synthetic_wal_record(const char* path, const uint8_t* rec_buf, size_t rec_len)
{
   struct xlog_long_page_header_data lphd;
   int fd = -1;
   int rc = 1;

   memset(&lphd, 0, sizeof(lphd));
   lphd.std.xlp_magic = WAL_MAGIC_V17;
   lphd.std.xlp_info = XLP_LONG_HEADER;
   lphd.std.xlp_tli = 1;
   lphd.std.xlp_pageaddr = 0;
   lphd.xlp_seg_size = DEFAULT_WAL_SEGZ_BYTES;
   lphd.xlp_xlog_blcksz = 8192;

   fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
   if (fd < 0)
   {
      goto cleanup;
   }
   if (write(fd, &lphd, SIZE_OF_XLOG_LONG_PHD) != (ssize_t)SIZE_OF_XLOG_LONG_PHD)
   {
      goto cleanup;
   }
   if (write(fd, rec_buf, rec_len) != (ssize_t)rec_len)
   {
      goto cleanup;
   }
   rc = 0;

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   return rc;
}

MCTF_TEST(test_wal_decode_valid_main_data)
{
   struct walfile* read_wf = NULL;
   char* path = NULL;
   struct partial_xlog_record* test_partial_record = NULL;
   struct partial_xlog_record* saved_partial_record = partial_record;
   uint8_t rec_buf[SIZE_OF_XLOG_RECORD + 9];
   struct xlog_record* rec = NULL;
   struct deque_iterator* iter = NULL;
   struct decoded_xlog_record* decoded = NULL;
   uint32_t len = 4u;
   uint8_t* p = NULL;

   pgmoneta_test_setup();

   path = create_synthetic_wal_path();
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to create synthetic WAL path");

   memset(rec_buf, 0, sizeof(rec_buf));
   rec = (struct xlog_record*)rec_buf;
   rec->xl_tot_len = sizeof(rec_buf);
   rec->xl_rmid = RM_XLOG_ID;
   rec->xl_info = XLOG_NOOP;
   p = rec_buf + SIZE_OF_XLOG_RECORD;
   *p++ = XLR_BLOCK_ID_DATA_LONG;
   memcpy(p, &len, sizeof(len));
   p += sizeof(len);
   memcpy(p, "abcd", 4);
   rec->xl_crc = pgmoneta_wal_store_compute_crc((const char*)rec_buf, rec->xl_tot_len);

   MCTF_ASSERT_INT_EQ(write_synthetic_wal_record(path, rec_buf, sizeof(rec_buf)), 0, cleanup, "failed to write valid WAL record");

   test_partial_record = calloc(1, sizeof(struct partial_xlog_record));
   MCTF_ASSERT_PTR_NONNULL(test_partial_record, cleanup, "failed to allocate partial_record");
   partial_record = test_partial_record;

   MCTF_ASSERT_INT_EQ(pgmoneta_read_walfile(0, path, &read_wf), 0, cleanup, "valid single main-data WAL record must succeed");
   MCTF_ASSERT_PTR_NONNULL(read_wf, cleanup, "read_wf must not be NULL");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(read_wf->records, &iter), 0, cleanup, "failed to create record iterator");
   MCTF_ASSERT(pgmoneta_deque_iterator_next(iter), cleanup, "expected one decoded WAL record");
   decoded = (struct decoded_xlog_record*)iter->value->data;
   MCTF_ASSERT_PTR_NONNULL(decoded, cleanup, "decoded record must not be NULL");
   MCTF_ASSERT_INT_EQ(decoded->main_data_len, 4u, cleanup, "main_data_len mismatch");
   MCTF_ASSERT_PTR_NONNULL(decoded->main_data, cleanup, "main_data must not be NULL");
   MCTF_ASSERT(memcmp(decoded->main_data, "abcd", 4) == 0, cleanup, "main_data payload mismatch");
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;

cleanup:
   pgmoneta_deque_iterator_destroy(iter);
   destroy_walfile(read_wf);
   if (test_partial_record != NULL)
   {
      free(test_partial_record->xlog_record);
      free(test_partial_record->data_buffer);
      free(test_partial_record);
   }
   partial_record = saved_partial_record;
   if (path != NULL)
   {
      unlink(path);
      free(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_wal_decode_duplicate_main_data)
{
   struct walfile* read_wf = NULL;
   char* path = NULL;
   struct partial_xlog_record* test_partial_record = NULL;
   struct partial_xlog_record* saved_partial_record = partial_record;
   uint8_t long_long[SIZE_OF_XLOG_RECORD + 22];
   uint8_t short_short[SIZE_OF_XLOG_RECORD + 16];
   uint8_t short_long[SIZE_OF_XLOG_RECORD + 19];
   uint8_t long_short[SIZE_OF_XLOG_RECORD + 19];
   struct xlog_record* rec = NULL;
   uint32_t l4 = 4u;
   uint32_t l8 = 8u;
   uint8_t* p = NULL;

   pgmoneta_test_setup();

   path = create_synthetic_wal_path();
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to create synthetic WAL path");

   test_partial_record = calloc(1, sizeof(struct partial_xlog_record));
   MCTF_ASSERT_PTR_NONNULL(test_partial_record, cleanup, "failed to allocate partial_record");
   partial_record = test_partial_record;

   /* Case 1: duplicate XLR_BLOCK_ID_DATA_LONG (4 + 8, 22 bytes after header) */
   memset(long_long, 0, sizeof(long_long));
   rec = (struct xlog_record*)long_long;
   rec->xl_tot_len = sizeof(long_long);
   rec->xl_rmid = RM_XLOG_ID;
   rec->xl_info = XLOG_NOOP;
   p = long_long + SIZE_OF_XLOG_RECORD;
   *p++ = XLR_BLOCK_ID_DATA_LONG;
   memcpy(p, &l4, sizeof(l4));
   p += sizeof(l4);
   *p++ = XLR_BLOCK_ID_DATA_LONG;
   memcpy(p, &l8, sizeof(l8));
   rec->xl_crc = pgmoneta_wal_store_compute_crc((const char*)long_long, rec->xl_tot_len);

   MCTF_ASSERT_INT_EQ(write_synthetic_wal_record(path, long_long, sizeof(long_long)), 0, cleanup, "failed to write long+long WAL");
   MCTF_ASSERT(pgmoneta_read_walfile(0, path, &read_wf) != 0, cleanup, "duplicate DATA_LONG must be rejected");
   destroy_walfile(read_wf);
   read_wf = NULL;
   free(test_partial_record->xlog_record);
   free(test_partial_record->data_buffer);
   memset(test_partial_record, 0, sizeof(struct partial_xlog_record));

   /* Case 2: duplicate XLR_BLOCK_ID_DATA_SHORT (4 + 8, 16 bytes after header) */
   memset(short_short, 0, sizeof(short_short));
   rec = (struct xlog_record*)short_short;
   rec->xl_tot_len = sizeof(short_short);
   rec->xl_rmid = RM_XLOG_ID;
   rec->xl_info = XLOG_NOOP;
   p = short_short + SIZE_OF_XLOG_RECORD;
   *p++ = XLR_BLOCK_ID_DATA_SHORT;
   *p++ = 4;
   *p++ = XLR_BLOCK_ID_DATA_SHORT;
   *p++ = 8;
   rec->xl_crc = pgmoneta_wal_store_compute_crc((const char*)short_short, rec->xl_tot_len);

   MCTF_ASSERT_INT_EQ(write_synthetic_wal_record(path, short_short, sizeof(short_short)), 0, cleanup, "failed to write short+short WAL");
   MCTF_ASSERT(pgmoneta_read_walfile(0, path, &read_wf) != 0, cleanup, "duplicate DATA_SHORT must be rejected");
   destroy_walfile(read_wf);
   read_wf = NULL;
   free(test_partial_record->xlog_record);
   free(test_partial_record->data_buffer);
   memset(test_partial_record, 0, sizeof(struct partial_xlog_record));

   /* Case 3: mixed DATA_SHORT (4) then DATA_LONG (8), 19 bytes after header */
   memset(short_long, 0, sizeof(short_long));
   rec = (struct xlog_record*)short_long;
   rec->xl_tot_len = sizeof(short_long);
   rec->xl_rmid = RM_XLOG_ID;
   rec->xl_info = XLOG_NOOP;
   p = short_long + SIZE_OF_XLOG_RECORD;
   *p++ = XLR_BLOCK_ID_DATA_SHORT;
   *p++ = 4;
   *p++ = XLR_BLOCK_ID_DATA_LONG;
   memcpy(p, &l8, sizeof(l8));
   rec->xl_crc = pgmoneta_wal_store_compute_crc((const char*)short_long, rec->xl_tot_len);

   MCTF_ASSERT_INT_EQ(write_synthetic_wal_record(path, short_long, sizeof(short_long)), 0, cleanup, "failed to write short+long WAL");
   MCTF_ASSERT(pgmoneta_read_walfile(0, path, &read_wf) != 0, cleanup, "DATA_SHORT followed by DATA_LONG must be rejected");
   destroy_walfile(read_wf);
   read_wf = NULL;
   free(test_partial_record->xlog_record);
   free(test_partial_record->data_buffer);
   memset(test_partial_record, 0, sizeof(struct partial_xlog_record));

   /* Case 4: mixed DATA_LONG (4) then DATA_SHORT (8), 19 bytes after header */
   memset(long_short, 0, sizeof(long_short));
   rec = (struct xlog_record*)long_short;
   rec->xl_tot_len = sizeof(long_short);
   rec->xl_rmid = RM_XLOG_ID;
   rec->xl_info = XLOG_NOOP;
   p = long_short + SIZE_OF_XLOG_RECORD;
   *p++ = XLR_BLOCK_ID_DATA_LONG;
   memcpy(p, &l4, sizeof(l4));
   p += sizeof(l4);
   *p++ = XLR_BLOCK_ID_DATA_SHORT;
   *p++ = 8;
   rec->xl_crc = pgmoneta_wal_store_compute_crc((const char*)long_short, rec->xl_tot_len);

   MCTF_ASSERT_INT_EQ(write_synthetic_wal_record(path, long_short, sizeof(long_short)), 0, cleanup, "failed to write long+short WAL");
   MCTF_ASSERT(pgmoneta_read_walfile(0, path, &read_wf) != 0, cleanup, "DATA_LONG followed by DATA_SHORT must be rejected");

cleanup:
   destroy_walfile(read_wf);
   if (test_partial_record != NULL)
   {
      free(test_partial_record->xlog_record);
      free(test_partial_record->data_buffer);
      free(test_partial_record);
   }
   partial_record = saved_partial_record;
   if (path != NULL)
   {
      unlink(path);
      free(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_wal_decode_datatotal_overflow)
{
   struct walfile* read_wf = NULL;
   char* path = NULL;
   struct partial_xlog_record* test_partial_record = NULL;
   struct partial_xlog_record* saved_partial_record = partial_record;
   uint8_t rec_buf[SIZE_OF_XLOG_RECORD + 14];
   uint8_t single_buf[SIZE_OF_XLOG_RECORD + 14];
   struct xlog_record* rec = NULL;
   uint32_t len1 = 5u;
   uint32_t len2 = 0xFFFFFFFFu;
   uint8_t* p = NULL;

   pgmoneta_test_setup();

   path = create_synthetic_wal_path();
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to create synthetic WAL path");

   test_partial_record = calloc(1, sizeof(struct partial_xlog_record));
   MCTF_ASSERT_PTR_NONNULL(test_partial_record, cleanup, "failed to allocate partial_record");
   partial_record = test_partial_record;

   /* Case 1: uint32_t datatotal wraparound (5 + 0xFFFFFFFF == 4 mod 2^32) */
   memset(rec_buf, 0, sizeof(rec_buf));
   rec = (struct xlog_record*)rec_buf;
   rec->xl_tot_len = sizeof(rec_buf);
   rec->xl_rmid = RM_XLOG_ID;
   rec->xl_info = XLOG_NOOP;
   p = rec_buf + SIZE_OF_XLOG_RECORD;
   *p++ = XLR_BLOCK_ID_DATA_LONG;
   memcpy(p, &len1, sizeof(len1));
   p += sizeof(len1);
   *p++ = XLR_BLOCK_ID_DATA_LONG;
   memcpy(p, &len2, sizeof(len2));
   rec->xl_crc = pgmoneta_wal_store_compute_crc((const char*)rec_buf, rec->xl_tot_len);

   MCTF_ASSERT_INT_EQ(write_synthetic_wal_record(path, rec_buf, sizeof(rec_buf)), 0, cleanup, "failed to write wrapped WAL");
   MCTF_ASSERT(pgmoneta_read_walfile(0, path, &read_wf) != 0, cleanup, "wrapped datatotal record must be rejected");
   destroy_walfile(read_wf);
   read_wf = NULL;
   free(test_partial_record->xlog_record);
   free(test_partial_record->data_buffer);
   memset(test_partial_record, 0, sizeof(struct partial_xlog_record));

   /* Case 2: single oversized DATA_LONG (0xFFFFFFFF) */
   memset(single_buf, 0, sizeof(single_buf));
   rec = (struct xlog_record*)single_buf;
   rec->xl_tot_len = sizeof(single_buf);
   rec->xl_rmid = RM_XLOG_ID;
   rec->xl_info = XLOG_NOOP;
   p = single_buf + SIZE_OF_XLOG_RECORD;
   *p++ = XLR_BLOCK_ID_DATA_LONG;
   memcpy(p, &len2, sizeof(len2));
   rec->xl_crc = pgmoneta_wal_store_compute_crc((const char*)single_buf, rec->xl_tot_len);

   MCTF_ASSERT_INT_EQ(write_synthetic_wal_record(path, single_buf, sizeof(single_buf)), 0, cleanup, "failed to write oversized WAL");
   MCTF_ASSERT(pgmoneta_read_walfile(0, path, &read_wf) != 0, cleanup, "oversized DATA_LONG record must be rejected");

cleanup:
   destroy_walfile(read_wf);
   if (test_partial_record != NULL)
   {
      free(test_partial_record->xlog_record);
      free(test_partial_record->data_buffer);
      free(test_partial_record);
   }
   partial_record = saved_partial_record;
   if (path != NULL)
   {
      unlink(path);
      free(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wal_encode_block_image_and_data)
{
   char* path = NULL;
   struct decoded_xlog_record orig;
   uint8_t image_buf[64];
   uint8_t data_buf[32];
   char main_buf[4] = {'m', 'a', 'i', 'n'};
   char* encoded = NULL;
   uint32_t tot_len = 0;
   struct walfile* read_wf = NULL;
   struct deque_iterator* iter = NULL;
   struct decoded_xlog_record* decoded = NULL;
   struct partial_xlog_record* test_partial_record = NULL;
   struct partial_xlog_record* saved_partial_record = partial_record;

   pgmoneta_test_setup();

   memset(&orig, 0, sizeof(orig));
   memset(image_buf, 0xAA, sizeof(image_buf));
   memset(data_buf, 0xBB, sizeof(data_buf));

   path = create_synthetic_wal_path();
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to create synthetic WAL path");

   orig.header.xl_xid = 42;
   orig.header.xl_rmid = RM_HEAP_ID;
   orig.header.xl_info = 0;
   orig.record_origin = INVALID_REP_ORIGIN_ID;
   orig.toplevel_xid = INVALID_TRANSACTION_ID;
   orig.max_block_id = 0;
   orig.blocks[0].in_use = true;
   orig.blocks[0].forknum = MAIN_FORKNUM;
   orig.blocks[0].flags = MAIN_FORKNUM | BKPBLOCK_HAS_IMAGE | BKPBLOCK_HAS_DATA;
   orig.blocks[0].has_image = true;
   orig.blocks[0].bimg_len = sizeof(image_buf);
   orig.blocks[0].hole_offset = 32;
   orig.blocks[0].hole_length = 8192 - sizeof(image_buf);
   orig.blocks[0].bimg_info = BKPIMAGE_HAS_HOLE;
   orig.blocks[0].bkp_image = (char*)image_buf;
   orig.blocks[0].has_data = true;
   orig.blocks[0].data_len = sizeof(data_buf);
   orig.blocks[0].data = (char*)data_buf;
   orig.blocks[0].rlocator.spcOid = 1663;
   orig.blocks[0].rlocator.dbOid = 16384;
   orig.blocks[0].rlocator.relNumber = 16385;
   orig.blocks[0].blkno = 7;
   orig.main_data_len = sizeof(main_buf);
   orig.main_data = main_buf;

   encoded = pgmoneta_wal_encode_xlog_record(&orig, WAL_MAGIC_V17, NULL);
   MCTF_ASSERT_PTR_NONNULL(encoded, cleanup, "failed to encode WAL record");

   tot_len = ((struct xlog_record*)encoded)->xl_tot_len;
   ((struct xlog_record*)encoded)->xl_crc = pgmoneta_wal_store_compute_crc(encoded, tot_len);

   MCTF_ASSERT_INT_EQ(write_synthetic_wal_record(path, (const uint8_t*)encoded, tot_len), 0, cleanup, "failed to write synthetic WAL record");

   test_partial_record = calloc(1, sizeof(struct partial_xlog_record));
   MCTF_ASSERT_PTR_NONNULL(test_partial_record, cleanup, "failed to allocate partial_record");
   partial_record = test_partial_record;

   MCTF_ASSERT_INT_EQ(pgmoneta_read_walfile(0, path, &read_wf), 0, cleanup, "failed to read encoded WAL record");
   MCTF_ASSERT_PTR_NONNULL(read_wf, cleanup, "read_wf is NULL");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(read_wf->records, &iter), 0, cleanup, "failed to create record iterator");
   MCTF_ASSERT(pgmoneta_deque_iterator_next(iter), cleanup, "expected one decoded WAL record");

   decoded = (struct decoded_xlog_record*)iter->value->data;
   MCTF_ASSERT_PTR_NONNULL(decoded, cleanup, "decoded record is NULL");
   MCTF_ASSERT_INT_EQ(decoded->max_block_id, 0, cleanup, "max_block_id mismatch");
   MCTF_ASSERT(decoded->blocks[0].in_use, cleanup, "block 0 should be in use");
   MCTF_ASSERT(decoded->blocks[0].has_image, cleanup, "block 0 should have backup image");
   MCTF_ASSERT_INT_EQ(decoded->blocks[0].bimg_len, (int)sizeof(image_buf), cleanup, "bimg_len mismatch");
   MCTF_ASSERT_PTR_NONNULL(decoded->blocks[0].bkp_image, cleanup, "bkp_image is NULL");
   MCTF_ASSERT(memcmp(decoded->blocks[0].bkp_image, image_buf, sizeof(image_buf)) == 0, cleanup, "bkp_image payload corrupted");
   MCTF_ASSERT(decoded->blocks[0].has_data, cleanup, "block 0 should have block data");
   MCTF_ASSERT_INT_EQ(decoded->blocks[0].data_len, (int)sizeof(data_buf), cleanup, "data_len mismatch");
   MCTF_ASSERT_PTR_NONNULL(decoded->blocks[0].data, cleanup, "block data is NULL");
   MCTF_ASSERT(memcmp(decoded->blocks[0].data, data_buf, sizeof(data_buf)) == 0, cleanup, "block data payload corrupted");
   MCTF_ASSERT_INT_EQ((int)decoded->main_data_len, (int)sizeof(main_buf), cleanup, "main_data_len mismatch");
   MCTF_ASSERT(memcmp(decoded->main_data, main_buf, sizeof(main_buf)) == 0, cleanup, "main_data payload mismatch");

cleanup:
   pgmoneta_deque_iterator_destroy(iter);
   destroy_walfile(read_wf);
   free(encoded);
   if (test_partial_record != NULL)
   {
      free(test_partial_record->xlog_record);
      free(test_partial_record->data_buffer);
      free(test_partial_record);
   }
   partial_record = saved_partial_record;
   if (path != NULL)
   {
      unlink(path);
      free(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wal_encode_skips_unused_block_slot)
{
   char* path = NULL;
   struct decoded_xlog_record orig;
   char blk0_data[8] = {'b', 'l', 'k', '0', 'd', 'a', 't', 'a'};
   char stale_data[16];
   char blk2_data[8] = {'b', 'l', 'k', '2', 'd', 'a', 't', 'a'};
   char* encoded = NULL;
   uint32_t tot_len = 0;
   struct walfile* read_wf = NULL;
   struct deque_iterator* iter = NULL;
   struct decoded_xlog_record* decoded = NULL;
   struct partial_xlog_record* test_partial_record = NULL;
   struct partial_xlog_record* saved_partial_record = partial_record;

   pgmoneta_test_setup();

   memset(&orig, 0, sizeof(orig));
   memset(stale_data, 0xCC, sizeof(stale_data));

   path = create_synthetic_wal_path();
   MCTF_ASSERT_PTR_NONNULL(path, cleanup, "failed to create synthetic WAL path");

   orig.header.xl_xid = 99;
   orig.header.xl_rmid = RM_HEAP_ID;
   orig.header.xl_info = 0;
   orig.record_origin = INVALID_REP_ORIGIN_ID;
   orig.toplevel_xid = INVALID_TRANSACTION_ID;
   orig.max_block_id = 2;

   orig.blocks[0].in_use = true;
   orig.blocks[0].forknum = MAIN_FORKNUM;
   orig.blocks[0].flags = MAIN_FORKNUM | BKPBLOCK_HAS_DATA;
   orig.blocks[0].has_data = true;
   orig.blocks[0].data_len = sizeof(blk0_data);
   orig.blocks[0].data = blk0_data;
   orig.blocks[0].rlocator.spcOid = 1663;
   orig.blocks[0].rlocator.dbOid = 16384;
   orig.blocks[0].rlocator.relNumber = 16385;
   orig.blocks[0].blkno = 1;

   orig.blocks[1].in_use = false;
   orig.blocks[1].has_data = true;
   orig.blocks[1].data_len = sizeof(stale_data);
   orig.blocks[1].data = stale_data;

   orig.blocks[2].in_use = true;
   orig.blocks[2].forknum = MAIN_FORKNUM;
   orig.blocks[2].flags = MAIN_FORKNUM | BKPBLOCK_HAS_DATA;
   orig.blocks[2].has_data = true;
   orig.blocks[2].data_len = sizeof(blk2_data);
   orig.blocks[2].data = blk2_data;
   orig.blocks[2].rlocator.spcOid = 1663;
   orig.blocks[2].rlocator.dbOid = 16384;
   orig.blocks[2].rlocator.relNumber = 16385;
   orig.blocks[2].blkno = 2;

   encoded = pgmoneta_wal_encode_xlog_record(&orig, WAL_MAGIC_V17, NULL);
   MCTF_ASSERT_PTR_NONNULL(encoded, cleanup, "failed to encode sparse WAL record");

   tot_len = ((struct xlog_record*)encoded)->xl_tot_len;
   ((struct xlog_record*)encoded)->xl_crc = pgmoneta_wal_store_compute_crc(encoded, tot_len);

   MCTF_ASSERT_INT_EQ(write_synthetic_wal_record(path, (const uint8_t*)encoded, tot_len), 0, cleanup, "failed to write sparse WAL record");

   test_partial_record = calloc(1, sizeof(struct partial_xlog_record));
   MCTF_ASSERT_PTR_NONNULL(test_partial_record, cleanup, "failed to allocate partial_record");
   partial_record = test_partial_record;

   MCTF_ASSERT_INT_EQ(pgmoneta_read_walfile(0, path, &read_wf), 0, cleanup, "failed to read sparse WAL record");
   MCTF_ASSERT_PTR_NONNULL(read_wf, cleanup, "read_wf is NULL");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(read_wf->records, &iter), 0, cleanup, "failed to create record iterator");
   MCTF_ASSERT(pgmoneta_deque_iterator_next(iter), cleanup, "expected one decoded WAL record");

   decoded = (struct decoded_xlog_record*)iter->value->data;
   MCTF_ASSERT_PTR_NONNULL(decoded, cleanup, "decoded record is NULL");
   MCTF_ASSERT_INT_EQ(decoded->max_block_id, 2, cleanup, "max_block_id mismatch");
   MCTF_ASSERT(decoded->blocks[0].in_use, cleanup, "block 0 should be in use");
   MCTF_ASSERT(!decoded->blocks[1].in_use, cleanup, "block 1 should not be in use");
   MCTF_ASSERT(decoded->blocks[2].in_use, cleanup, "block 2 should be in use");
   MCTF_ASSERT(memcmp(decoded->blocks[0].data, blk0_data, sizeof(blk0_data)) == 0, cleanup, "block 0 data mismatch");
   MCTF_ASSERT(memcmp(decoded->blocks[2].data, blk2_data, sizeof(blk2_data)) == 0, cleanup, "block 2 data mismatch");

cleanup:
   pgmoneta_deque_iterator_destroy(iter);
   destroy_walfile(read_wf);
   free(encoded);
   if (test_partial_record != NULL)
   {
      free(test_partial_record->xlog_record);
      free(test_partial_record->data_buffer);
      free(test_partial_record);
   }
   partial_record = saved_partial_record;
   if (path != NULL)
   {
      unlink(path);
      free(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wal_tablespace_version_directory)
{
   struct server* saved_server_config = server_config;
   struct server srv;
   char* version_dir = NULL;
   char* version_dir_18 = NULL;
   char* version_dir_19 = NULL;
   char* rel_path = NULL;
   char* unsupported_dir = NULL;

   pgmoneta_test_setup();

   memset(&srv, 0, sizeof(srv));
   srv.version = 16;
   server_config = &srv;

   version_dir = pgmoneta_wal_get_tablespace_version_directory();
   MCTF_ASSERT_PTR_NONNULL(version_dir, cleanup, "tablespace version directory should not be NULL");
   MCTF_ASSERT_STR_EQ(version_dir, "PG_16_202307071", cleanup, "unexpected tablespace version directory");

   rel_path = pgmoneta_wal_get_relation_path(16384, 16385, 16386, INVALID_BACKEND_ID, MAIN_FORKNUM);
   MCTF_ASSERT_PTR_NONNULL(rel_path, cleanup, "custom tablespace relation path should not be NULL");
   MCTF_ASSERT_STR_EQ(rel_path, "pg_tblspc/16385/PG_16_202307071/16384/16386", cleanup,
                      "unexpected custom tablespace relation path");

   srv.version = 18;
   version_dir_18 = pgmoneta_wal_get_tablespace_version_directory();
   MCTF_ASSERT_PTR_NONNULL(version_dir_18, cleanup, "tablespace version directory for 18 should not be NULL");
   MCTF_ASSERT_STR_EQ(version_dir_18, "PG_18_202506291", cleanup, "unexpected tablespace version directory for 18");

   srv.version = 19;
   version_dir_19 = pgmoneta_wal_get_tablespace_version_directory();
   MCTF_ASSERT_PTR_NONNULL(version_dir_19, cleanup, "tablespace version directory for 19 should not be NULL");
   MCTF_ASSERT_STR_EQ(version_dir_19, "PG_19_202610061", cleanup, "unexpected tablespace version directory for 19");

   srv.version = 99;
   unsupported_dir = pgmoneta_wal_get_tablespace_version_directory();
   MCTF_ASSERT_PTR_NULL(unsupported_dir, cleanup, "unsupported version should return NULL");

cleanup:
   server_config = saved_server_config;
   free(version_dir);
   free(version_dir_18);
   free(version_dir_19);
   free(rel_path);
   free(unsupported_dir);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int
touch_test_file(const char* dir, const char* name)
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

MCTF_TEST(test_wal_find_streaming_start)
{
   char dir_template[MAX_PATH];
   char* test_dir = NULL;
   uint32_t timeline = 0;
   uint32_t high32 = 0;
   uint32_t low32 = 0;
   int segsize = 16 * 1024 * 1024;

   pgmoneta_test_setup();

   pgmoneta_snprintf(dir_template, sizeof(dir_template), "%s/pgmoneta-wal-start-XXXXXX", pgmoneta_get_tmpdir());
   test_dir = mkdtemp(dir_template);
   MCTF_ASSERT_PTR_NONNULL(test_dir, cleanup, "failed to create temp WAL directory");

   /* Non-WAL and .history files alone should yield timeline 0 */
   MCTF_ASSERT_INT_EQ(touch_test_file(test_dir, "walbridge.lsnmap"), 0, cleanup, "failed to create walbridge.lsnmap");
   MCTF_ASSERT_INT_EQ(touch_test_file(test_dir, "000000010000000000000001.history"), 0, cleanup,
                      "failed to create history file");
   MCTF_ASSERT_INT_EQ(touch_test_file(test_dir, "000000010000000000000009.tmp"), 0, cleanup,
                      "failed to create .tmp file");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(test_dir, segsize, &timeline, &high32, &low32), 0, cleanup,
                      "find_streaming_start failed on non-WAL files");
   MCTF_ASSERT_INT_EQ(timeline, 0, cleanup, "expected timeline 0 when only non-WAL files exist");
   MCTF_ASSERT_INT_EQ(high32, 0, cleanup, "expected high32 0 when only non-WAL files exist");
   MCTF_ASSERT_INT_EQ(low32, 0, cleanup, "expected low32 0 when only non-WAL files exist");

   /* A .partial segment with no completed counterpart should resume at that segment */
   MCTF_ASSERT_INT_EQ(touch_test_file(test_dir, "000000010000000000000005.partial"), 0, cleanup,
                      "failed to create .partial segment");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(test_dir, segsize, &timeline, &high32, &low32), 0, cleanup,
                      "find_streaming_start failed on .partial");
   MCTF_ASSERT_INT_EQ(timeline, 1, cleanup, "expected timeline 1 for .partial segment");
   MCTF_ASSERT_INT_EQ(high32, 0, cleanup, "expected high32 0 for .partial segment");
   MCTF_ASSERT_INT_EQ(low32, (uint32_t)(5 * segsize), cleanup, "expected low32 at segment 5 for .partial");

   /* Completed segment (e.g. .lz4) for the same segment must beat .partial and advance */
   MCTF_ASSERT_INT_EQ(touch_test_file(test_dir, "000000010000000000000005.lz4"), 0, cleanup,
                      "failed to create completed .lz4 segment");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(test_dir, segsize, &timeline, &high32, &low32), 0, cleanup,
                      "find_streaming_start failed when completed + .partial exist");
   MCTF_ASSERT_INT_EQ(timeline, 1, cleanup, "expected timeline 1 when completed segment exists");
   MCTF_ASSERT_INT_EQ(high32, 0, cleanup, "expected high32 0 when completed segment exists");
   MCTF_ASSERT_INT_EQ(low32, (uint32_t)(6 * segsize), cleanup, "expected low32 to advance to segment 6");

cleanup:
   if (test_dir != NULL)
   {
      pgmoneta_delete_directory(test_dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wal_find_streaming_start_large_dir)
{
   char dir_template[MAX_PATH];
   char* test_dir = NULL;
   char filename[64];
   uint32_t timeline = 0;
   uint32_t high32 = 0;
   uint32_t low32 = 0;
   int segsize = 16 * 1024 * 1024;
   uint32_t segs_per_id = (uint32_t)(0x100000000ULL / (uint64_t)segsize);

   pgmoneta_test_setup();

   pgmoneta_snprintf(dir_template, sizeof(dir_template), "%s/pgmoneta-wal-large-XXXXXX", pgmoneta_get_tmpdir());
   test_dir = mkdtemp(dir_template);
   MCTF_ASSERT_PTR_NONNULL(test_dir, cleanup, "failed to create temp WAL directory");

   for (uint32_t i = 0; i < 10000; i++)
   {
      pgmoneta_snprintf(filename, sizeof(filename), "%08X%08X%08X",
                        1U, i / segs_per_id, i % segs_per_id);
      MCTF_ASSERT_INT_EQ(touch_test_file(test_dir, filename), 0, cleanup, "failed to create WAL file");
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(test_dir, segsize, &timeline, &high32, &low32), 0, cleanup,
                      "find_streaming_start failed on 10000-segment directory");
   MCTF_ASSERT_INT_EQ(timeline, 1, cleanup, "expected timeline 1");
   MCTF_ASSERT_INT_EQ(high32, 9999U / segs_per_id, cleanup, "expected high32 for segment 9999");
   MCTF_ASSERT_INT_EQ(low32, ((9999U % segs_per_id) + 1U) * (uint32_t)segsize, cleanup,
                      "expected low32 to advance past segment 9999");

cleanup:
   if (test_dir != NULL)
   {
      pgmoneta_delete_directory(test_dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
