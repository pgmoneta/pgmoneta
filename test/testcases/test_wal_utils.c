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

   free(wf->raw);
   wf->raw = NULL;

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
