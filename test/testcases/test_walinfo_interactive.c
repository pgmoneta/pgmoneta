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

#include <wal_interactive.h>
#include <configuration.h>
#include <utils.h>
#include <walfile/wal_reader.h>
#include <string.h>

#include <mctf.h>
#include <tscommon.h>
#include <tswalutils.h>

MCTF_TEST(test_partial_record_metadata_is_unavailable)
{
   struct decoded_xlog_record record;
   struct wal_record_ui row;

   /* Other decoded fields remain unavailable for partial records. */
   memset(&record, 0xA5, sizeof(record));
   record.partial = true;
   record.lsn = UINT64_C(0x100000000);
   memset(&row, 0xA5, sizeof(row));
   pgmoneta_wal_init_partial_record(&row, &record, UINT64_C(0x100000000));

   MCTF_ASSERT(row.partial && !row.verified && !row.marked, cleanup, "invalid partial row flags");
   MCTF_ASSERT(row.record == &record, cleanup, "record identity lost");
   MCTF_ASSERT_STR_EQ(row.rmgr, "Partial", cleanup, "partial label missing");
   MCTF_ASSERT_STR_EQ(row.hex_data, "Unavailable", cleanup, "partial data must not be decoded");
   MCTF_ASSERT_STR_EQ(row.verification_status, "Unavailable", cleanup, "partial verification status");
   MCTF_ASSERT(row.start_lsn == UINT64_C(0x100000000) && row.end_lsn == 0 && row.xid == 0 &&
                  row.rec_len == 0 && row.tot_len == 0,
               cleanup, "stale metadata retained");
   MCTF_ASSERT(!pgmoneta_wal_relation_token_matches(&row, "123"), cleanup, "partial relation matched");
   MCTF_ASSERT(strstr(row.description, "Beginning of segment") != NULL, cleanup, "leading description missing");

   record.lsn += 8192;
   pgmoneta_wal_init_partial_record(&row, NULL, record.lsn);
   MCTF_ASSERT(row.start_lsn == record.lsn, cleanup, "trailing LSN replaced with segment start");
   MCTF_ASSERT(strstr(row.description, "End of segment") != NULL, cleanup, "trailing description missing");
   MCTF_ASSERT(strstr(row.description, "next segment") != NULL, cleanup, "continuation direction missing");
   MCTF_ASSERT(row.end_lsn == 0 && row.xid == 0 && row.tot_len == 0, cleanup, "trailing decoded fields read");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_partial_records_are_not_verified_or_matched_by_unknown_fields)
{
   struct wal_record_ui rows[3] = {0};
   struct wal_interactive_model state = {0};
   struct decoded_xlog_record partial = {0};

   partial.partial = true;
   state.records = rows;
   state.record_count = 3;
   pgmoneta_wal_init_partial_record(&rows[0], &partial, 0);
   pgmoneta_snprintf(rows[1].rmgr, sizeof(rows[1].rmgr), "Heap");
   pgmoneta_wal_init_partial_record(&rows[2], &partial, 0);

   pgmoneta_wal_interactive_verify(&state);
   MCTF_ASSERT(!rows[0].verified && rows[1].verified && !rows[2].verified,
               cleanup, "verification must skip partial records");

   state.filters.has_xid = true;
   pgmoneta_snprintf(state.filters.xid_csv, sizeof(state.filters.xid_csv), "0");
   pgmoneta_wal_apply_filters(&state);
   MCTF_ASSERT_INT_EQ(state.record_count, 1, cleanup, "partial rows matched XID zero");
   MCTF_ASSERT_STR_EQ(state.records[0].rmgr, "Heap", cleanup, "complete row lost");

cleanup:
   pgmoneta_art_destroy(state.lsn_art);
   MCTF_FINISH();
}

MCTF_TEST(test_interactive_load_preserves_continuation_position)
{
   struct walfile* source = NULL;
   struct deque_iterator* iter = NULL;
   struct wal_interactive_model state = {0};
   struct partial_xlog_record* saved_partial = partial_record;
   void* saved_shmem = shmem;
   char directory[MAX_PATH] = {0};
   char path[MAX_PATH] = {0};
   bool directory_created = false;

   pgmoneta_test_setup();
   partial_record = NULL;
   shmem = calloc(1, sizeof(struct walinfo_configuration));
   MCTF_ASSERT_PTR_NONNULL(shmem, cleanup, "configuration allocation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_init_walinfo_configuration(shmem), 0, cleanup, "configuration init failed");
   pgmoneta_snprintf(directory, sizeof(directory), "%s/walinfo-partial-XXXXXX", pgmoneta_get_tmpdir());
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(directory), cleanup, "temporary directory creation failed");
   directory_created = true;
   pgmoneta_snprintf(path, sizeof(path), "%s%s", directory, RANDOM_WALFILE_NAME);

   source = pgmoneta_test_generate_mixed_heap_wal_v17();
   MCTF_ASSERT_PTR_NONNULL(source, cleanup, "fixture creation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(source->records, &iter), 0, cleanup,
                      "iterator creation failed");
   MCTF_ASSERT(pgmoneta_deque_iterator_next(iter), cleanup, "checkpoint missing");
   /* Treat the first record's bytes as continuation from an unavailable segment. */
   source->long_phd->std.xlp_info |= XLP_FIRST_IS_CONTRECORD;
   source->long_phd->std.xlp_rem_len =
      ((struct decoded_xlog_record*)iter->value->data)->header.xl_tot_len;
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_write_walfile(source, 0, path), 0, cleanup, "fixture write failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_interactive_load_records(&state, path), 0, cleanup, "UI load failed");
   MCTF_ASSERT_INT_EQ(state.record_count, 3, cleanup, "continuation placeholder was dropped");
   MCTF_ASSERT(state.records[0].partial, cleanup, "first row must be partial");
   MCTF_ASSERT(state.records[0].start_lsn == source->long_phd->std.xlp_pageaddr, cleanup, "segment start LSN missing");
   MCTF_ASSERT_INT_EQ(state.records[1].xid, 100, cleanup, "INSERT shifted to the wrong row");
   MCTF_ASSERT_INT_EQ(state.records[2].xid, 200, cleanup, "DELETE shifted to the wrong row");

   /* A continuation filling the page reaches the reader's page-header EOF case. */
   source->long_phd->std.xlp_rem_len = source->long_phd->xlp_xlog_blcksz - SIZE_OF_XLOG_LONG_PHD;
   MCTF_ASSERT_INT_EQ(pgmoneta_write_walfile(source, 0, path), 0, cleanup, "EOF fixture write failed");
   MCTF_ASSERT_INT_EQ(truncate(path, source->long_phd->xlp_xlog_blcksz), 0, cleanup, "EOF fixture truncate failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_interactive_load_records(&state, path), 0, cleanup, "EOF UI load failed");
   MCTF_ASSERT_INT_EQ(state.record_count, 1, cleanup, "truncated file has a spurious trailing placeholder");
   MCTF_ASSERT(state.records[0].partial, cleanup, "leading placeholder missing");

   /* Reload into the same allocation and check that the partial flag is cleared. */
   source->long_phd->std.xlp_info &= ~XLP_FIRST_IS_CONTRECORD;
   source->long_phd->std.xlp_rem_len = 0;
   MCTF_ASSERT_INT_EQ(pgmoneta_write_walfile(source, 0, path), 0, cleanup, "complete fixture write failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_interactive_load_records(&state, path), 0, cleanup, "UI reload failed");
   MCTF_ASSERT_INT_EQ(state.record_count, 3, cleanup, "complete record count changed");
   MCTF_ASSERT(!state.records[0].partial, cleanup, "stale partial flag after reload");
   MCTF_ASSERT(strstr(state.records[0].description, "CHECKPOINT_SHUTDOWN") != NULL,
               cleanup, "complete record description changed");

   /* A leading continuation fills a 1 MiB segment up to the record at its tail. */
   const size_t segment_size = 1024 * 1024;
   const size_t block_size = 8192;
   const size_t tails[] = {0, 8, 32};
   for (size_t i = 0; i < sizeof(tails) / sizeof(tails[0]); i++)
   {
      size_t tail = tails[i];
      char page[8192];
      struct xlog_long_page_header_data header = *source->long_phd;
      struct xlog_record record = {.xl_tot_len = 64};
      size_t offset = segment_size - tail;
      size_t page_count = segment_size / block_size;
      uint32_t remaining = offset - SIZE_OF_XLOG_LONG_PHD - (page_count - 1) * SIZE_OF_XLOG_SHORT_PHD;

      header.xlp_seg_size = segment_size;
      header.xlp_xlog_blcksz = block_size;
      header.std.xlp_info |= XLP_FIRST_IS_CONTRECORD;
      header.std.xlp_pageaddr = UINT64_C(0x1D) * segment_size;
      header.std.xlp_rem_len = remaining;

      FILE* file = fopen(path, "wb");
      MCTF_ASSERT_PTR_NONNULL(file, cleanup, "boundary fixture open failed");
      size_t written = 0;
      for (size_t page_index = 0; page_index < page_count; page_index++)
      {
         memset(page, 0, sizeof(page));
         if (page_index == 0)
         {
            memcpy(page, &header, SIZE_OF_XLOG_LONG_PHD);
            remaining -= block_size - SIZE_OF_XLOG_LONG_PHD;
         }
         else
         {
            struct xlog_page_header_data short_header = header.std;
            short_header.xlp_info &= ~XLP_LONG_HEADER;
            short_header.xlp_pageaddr += page_index * block_size;
            short_header.xlp_rem_len = remaining;
            memcpy(page, &short_header, SIZE_OF_XLOG_SHORT_PHD);
            remaining -= MIN(remaining, block_size - SIZE_OF_XLOG_SHORT_PHD);
         }

         if (page_index == page_count - 1 && tail != 0)
         {
            memcpy(page + block_size - tail, &record, MIN(tail, SIZE_OF_XLOG_RECORD));
         }
         written += fwrite(page, 1, sizeof(page), file);
      }
      int closed = fclose(file);
      MCTF_ASSERT(written == segment_size && closed == 0, cleanup, "boundary fixture write failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_interactive_load_records(&state, path), 0, cleanup, "boundary UI load failed");
      MCTF_ASSERT(state.record_count == (tail == 0 ? 1 : 2), cleanup, "incorrect boundary placeholder count");
      MCTF_ASSERT_INT_EQ(pgmoneta_deque_size(state.wf->records), 1, cleanup,
                         "non-interactive record stream contains a trailing placeholder");
      if (tail != 0)
      {
         MCTF_ASSERT(state.records[1].partial, cleanup, "missing split record");
         MCTF_ASSERT(state.records[1].start_lsn == header.std.xlp_pageaddr + offset,
                     cleanup, "wrong split record LSN");
         MCTF_ASSERT(strstr(state.records[1].description, "next segment") != NULL,
                     cleanup, "wrong split record direction");
      }
   }

cleanup:
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_destroy_walfile(source);
   pgmoneta_destroy_walfile(state.wf);
   pgmoneta_art_destroy(state.lsn_art);
   free(state.records);
   if (directory_created)
   {
      pgmoneta_delete_directory(directory);
   }
   free(shmem);
   shmem = saved_shmem;
   pgmoneta_test_teardown();
   partial_record = saved_partial;
   MCTF_FINISH();
}
