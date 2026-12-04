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

#include <art.h>
#include <brt.h>
#include <info.h>
#include <tscommon.h>
#include <mctf.h>
#include <utils.h>
#include <walfile/wal_reader.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static void relation_fork_init(int spcoid, int dboid, int relnum, enum fork_number forknum, struct rel_file_locator* r, enum fork_number* frk);
static int consecutive_mark_block_modified(block_ref_table* brt, struct rel_file_locator* rlocator, enum fork_number frk, block_number blkno, int n);
static int brt_write(block_ref_table* brt);
static int brt_read(block_ref_table** brt);
static char* get_backup_summary_path();

MCTF_TEST(test_pgmoneta_write_multiple_chunks_multiple_representations)
{
   block_ref_table* brt = NULL;
   struct rel_file_locator rlocator;
   enum fork_number frk;

   pgmoneta_test_setup();

   // This test will create a block reference table with multiple chunks
   // and switch from bitmap representation to array representation
   pgmoneta_brt_create_empty(&brt);
   MCTF_ASSERT_PTR_NONNULL(brt, cleanup, "BRT creation failed");

   // Create a relation fork locator
   relation_fork_init(1663, 234, 345, MAIN_FORKNUM, &rlocator, &frk);

   MCTF_ASSERT(!consecutive_mark_block_modified(brt, &rlocator, frk, 0x123, MAX_ENTRIES_PER_CHUNK + 10), cleanup, "Mark modified failed 1");
   MCTF_ASSERT(!consecutive_mark_block_modified(brt, &rlocator, frk, 3 * BLOCKS_PER_CHUNK + 0x123, 1000), cleanup, "Mark modified failed 2");

   // Write to file to switch representation

   MCTF_ASSERT(!brt_write(brt), cleanup, "BRT write failed");

cleanup:
   pgmoneta_brt_destroy(brt);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_read_chunks)
{
   int size = 4096;
   int nblocks = 0;
   block_number start_blk = 0;
   block_number stop_blk = size;
   block_ref_table* brt = NULL;
   block_number blocks[size];
   struct rel_file_locator rlocator;
   enum fork_number frk;
   block_ref_table_entry* entry = NULL;

   pgmoneta_test_setup();

   // Create a relation fork locator
   relation_fork_init(1663, 234, 345, MAIN_FORKNUM, &rlocator, &frk);

   // Setup: Create and write the BRT (mimicking the write test) so we have something to read
   pgmoneta_brt_create_empty(&brt);
   consecutive_mark_block_modified(brt, &rlocator, frk, 0x123, MAX_ENTRIES_PER_CHUNK + 10);
   consecutive_mark_block_modified(brt, &rlocator, frk, 3 * BLOCKS_PER_CHUNK + 0x123, 1000);
   brt_write(brt);
   pgmoneta_brt_destroy(brt);
   brt = NULL;

   MCTF_ASSERT(!brt_read(&brt), cleanup, "BRT read failed");

   // Check if the blocks are correctly read
   entry = pgmoneta_brt_get_entry(brt, &rlocator, frk, NULL);
   MCTF_ASSERT_PTR_NONNULL(entry, cleanup, "Entry not found in block reference table");

   MCTF_ASSERT(!pgmoneta_brt_entry_get_blocks(entry, start_blk, stop_blk, blocks, size, &nblocks), cleanup, "Get blocks failed");
   MCTF_ASSERT(nblocks > 0, cleanup, "No blocks found in the specified range");

cleanup:
   pgmoneta_brt_destroy(brt);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_brt_get_blocks_stop_beyond_nchunks)
{
   int nblocks = 0;
   int expected = MAX_ENTRIES_PER_CHUNK + 10;
   block_number first = 15 * BLOCKS_PER_CHUNK;
   block_ref_table* brt = NULL;
   block_number* blocks = NULL;
   struct rel_file_locator rlocator;
   enum fork_number frk;
   block_ref_table_entry* entry = NULL;

   pgmoneta_test_setup();

   pgmoneta_brt_create_empty(&brt);
   MCTF_ASSERT_PTR_NONNULL(brt, cleanup, "BRT creation failed");

   relation_fork_init(1663, 234, 345, MAIN_FORKNUM, &rlocator, &frk);

   /* Promote the last allocated chunk (chunk 15 of nchunks == 16) to bitmap representation */
   MCTF_ASSERT(!consecutive_mark_block_modified(brt, &rlocator, frk, first, expected), cleanup, "Mark modified failed");

   entry = pgmoneta_brt_get_entry(brt, &rlocator, frk, NULL);
   MCTF_ASSERT_PTR_NONNULL(entry, cleanup, "Entry not found in block reference table");

   blocks = calloc(BLOCKS_PER_CHUNK, sizeof(block_number));
   MCTF_ASSERT_PTR_NONNULL(blocks, cleanup, "Allocation failed");

   MCTF_ASSERT(!pgmoneta_brt_entry_get_blocks(entry, first, 16 * BLOCKS_PER_CHUNK + 100, blocks, BLOCKS_PER_CHUNK, &nblocks), cleanup, "Get blocks failed");
   MCTF_ASSERT_INT_EQ(nblocks, expected, cleanup, "Unexpected block count for stop_blkno beyond nchunks");
   MCTF_ASSERT_INT_EQ(blocks[0], first, cleanup, "Unexpected first block");
   MCTF_ASSERT_INT_EQ(blocks[nblocks - 1], first + expected - 1, cleanup, "Unexpected last block");

   nblocks = 0;
   MCTF_ASSERT(!pgmoneta_brt_entry_get_blocks(entry, first, InvalidBlockNumber, blocks, BLOCKS_PER_CHUNK, &nblocks), cleanup, "Get blocks with InvalidBlockNumber failed");
   MCTF_ASSERT_INT_EQ(nblocks, expected, cleanup, "Unexpected block count for InvalidBlockNumber");

cleanup:
   free(blocks);
   pgmoneta_brt_destroy(brt);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_brt_read_across_buffer_boundary)
{
   int nblocks = 0;
   int base_count = MAX_ENTRIES_PER_CHUNK + 1;
   uint32_t nchunks = 10;
   block_ref_table* brt = NULL;
   block_ref_table* read_brt = NULL;
   block_ref_table* brt_many = NULL;
   block_ref_table* read_many = NULL;
   block_number* blocks = NULL;
   struct rel_file_locator rlocator;
   enum fork_number frk;
   block_ref_table_entry* entry = NULL;
   char* path = NULL;

   pgmoneta_test_setup();

   path = get_backup_summary_path();
   path = pgmoneta_append(path, "tmp.summary");

   /* Part 1: single relation with 10 bitmap chunks (~81 KB > 64 KB buffer) */
   MCTF_ASSERT(!pgmoneta_brt_create_empty(&brt), cleanup, "BRT creation failed");
   relation_fork_init(1663, 234, 345, MAIN_FORKNUM, &rlocator, &frk);

   for (uint32_t c = 0; c < nchunks; c++)
   {
      MCTF_ASSERT(!consecutive_mark_block_modified(brt, &rlocator, frk, c * BLOCKS_PER_CHUNK, base_count),
                  cleanup, "Mark modified failed");
   }
   /* Ensure chunk 6's final bit is set while chunk 7's tail stays 0 */
   MCTF_ASSERT(!pgmoneta_brt_mark_block_modified(brt, &rlocator, frk, 6 * BLOCKS_PER_CHUNK + BLOCKS_PER_CHUNK - 1),
               cleanup, "Mark tail block failed");

   MCTF_ASSERT(!brt_write(brt), cleanup, "BRT write failed");
   pgmoneta_brt_destroy(brt);
   brt = NULL;

   MCTF_ASSERT(!brt_read(&read_brt), cleanup, "BRT read failed");
   entry = pgmoneta_brt_get_entry(read_brt, &rlocator, frk, NULL);
   MCTF_ASSERT_PTR_NONNULL(entry, cleanup, "Entry not found after BRT read");

   blocks = calloc(BLOCKS_PER_CHUNK, sizeof(block_number));
   MCTF_ASSERT_PTR_NONNULL(blocks, cleanup, "Allocation failed");

   for (uint32_t c = 0; c < nchunks; c++)
   {
      int expected_count = (c == 6) ? base_count + 1 : base_count;
      block_number start_blk = c * BLOCKS_PER_CHUNK;
      block_number stop_blk = (c + 1) * BLOCKS_PER_CHUNK;

      nblocks = 0;
      MCTF_ASSERT(!pgmoneta_brt_entry_get_blocks(entry, start_blk, stop_blk, blocks, BLOCKS_PER_CHUNK, &nblocks),
                  cleanup, "Get blocks failed");
      MCTF_ASSERT_INT_EQ(nblocks, expected_count, cleanup, "Chunk block count mismatch across 64 KB boundary");
      MCTF_ASSERT_INT_EQ(blocks[0], start_blk, cleanup, "Chunk first block mismatch across 64 KB boundary");
      if (c != 6)
      {
         MCTF_ASSERT_INT_EQ(blocks[nblocks - 1], start_blk + base_count - 1, cleanup,
                            "Chunk last block mismatch across 64 KB boundary");
      }
      else
      {
         MCTF_ASSERT_INT_EQ(blocks[nblocks - 1], start_blk + BLOCKS_PER_CHUNK - 1, cleanup,
                            "Chunk 6 tail block mismatch");
      }
   }

   /* Part 2: 2500 relations (~70 KB > 64 KB) so serialized relation headers cross the buffer boundary */
   MCTF_ASSERT(!pgmoneta_brt_create_empty(&brt_many), cleanup, "Multi-relation BRT creation failed");
   for (uint32_t i = 1; i <= 2500; i++)
   {
      relation_fork_init(1663, 234, (int)i, MAIN_FORKNUM, &rlocator, &frk);
      MCTF_ASSERT(!pgmoneta_brt_mark_block_modified(brt_many, &rlocator, frk, i % 100),
                  cleanup, "Mark modified failed for multi-relation BRT");
   }

   MCTF_ASSERT(!brt_write(brt_many), cleanup, "Multi-relation BRT write failed");
   pgmoneta_brt_destroy(brt_many);
   brt_many = NULL;

   MCTF_ASSERT(!brt_read(&read_many), cleanup, "Multi-relation BRT read failed");
   MCTF_ASSERT_INT_EQ((int)read_many->table->size, 2500, cleanup, "Multi-relation BRT entry count mismatch");

   for (uint32_t i = 1; i <= 2500; i++)
   {
      relation_fork_init(1663, 234, (int)i, MAIN_FORKNUM, &rlocator, &frk);
      entry = pgmoneta_brt_get_entry(read_many, &rlocator, frk, NULL);
      MCTF_ASSERT_PTR_NONNULL(entry, cleanup, "Relation entry missing after BRT read");

      nblocks = 0;
      MCTF_ASSERT(!pgmoneta_brt_entry_get_blocks(entry, 0, BLOCKS_PER_CHUNK, blocks, BLOCKS_PER_CHUNK, &nblocks),
                  cleanup, "Get blocks failed for multi-relation BRT");
      MCTF_ASSERT_INT_EQ(nblocks, 1, cleanup, "Unexpected block count for relation entry");
      MCTF_ASSERT_INT_EQ(blocks[0], i % 100, cleanup, "Unexpected block number for relation entry");
   }

cleanup:
   free(blocks);
   pgmoneta_brt_destroy(brt);
   pgmoneta_brt_destroy(read_brt);
   pgmoneta_brt_destroy(brt_many);
   pgmoneta_brt_destroy(read_many);
   if (path != NULL)
   {
      remove(path);
      free(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_brt_read_truncated_file)
{
   block_ref_table* brt = NULL;
   block_ref_table* read_brt = NULL;
   struct rel_file_locator rlocator;
   enum fork_number frk;
   char* path = NULL;

   pgmoneta_test_setup();

   path = get_backup_summary_path();
   path = pgmoneta_append(path, "tmp.summary");

   MCTF_ASSERT(!pgmoneta_brt_create_empty(&brt), cleanup, "BRT creation failed");
   relation_fork_init(1663, 234, 345, MAIN_FORKNUM, &rlocator, &frk);
   MCTF_ASSERT(!consecutive_mark_block_modified(brt, &rlocator, frk, 0, 4), cleanup, "Mark modified failed");
   MCTF_ASSERT(!brt_write(brt), cleanup, "BRT write failed");
   pgmoneta_brt_destroy(brt);
   brt = NULL;

   /* Truncate mid-entry after magic header */
   MCTF_ASSERT_INT_EQ(truncate(path, (off_t)(sizeof(uint32_t) + 8)), 0, cleanup, "truncate failed");
   MCTF_ASSERT(pgmoneta_brt_read(path, &read_brt) != 0, cleanup, "Truncated entry BRT read should fail");
   MCTF_ASSERT_PTR_NULL(read_brt, cleanup, "Failed BRT read should keep output NULL");

   /* Rebuild and truncate mid-chunk data */
   MCTF_ASSERT(!pgmoneta_brt_create_empty(&brt), cleanup, "BRT creation failed");
   MCTF_ASSERT(!consecutive_mark_block_modified(brt, &rlocator, frk, 0, 4), cleanup, "Mark modified failed");
   MCTF_ASSERT(!brt_write(brt), cleanup, "BRT write failed");
   pgmoneta_brt_destroy(brt);
   brt = NULL;

   MCTF_ASSERT_INT_EQ(truncate(path, (off_t)(sizeof(uint32_t) + sizeof(block_ref_table_serialized_entry) + sizeof(uint16_t) + 2)),
                      0, cleanup, "truncate mid-chunk failed");
   MCTF_ASSERT(pgmoneta_brt_read(path, &read_brt) != 0, cleanup, "Truncated chunk BRT read should fail");
   MCTF_ASSERT_PTR_NULL(read_brt, cleanup, "Failed BRT read should keep output NULL");

cleanup:
   pgmoneta_brt_destroy(brt);
   pgmoneta_brt_destroy(read_brt);
   if (path != NULL)
   {
      remove(path);
      free(path);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static void
relation_fork_init(int spcoid, int dboid, int relnum, enum fork_number forknum, struct rel_file_locator* r, enum fork_number* frk)
{
   struct rel_file_locator rlocator;
   rlocator.spcOid = spcoid;
   rlocator.dbOid = dboid;
   rlocator.relNumber = relnum;

   *r = rlocator;
   *frk = forknum;
}

static int
consecutive_mark_block_modified(block_ref_table* brt, struct rel_file_locator* rlocator, enum fork_number frk, block_number blkno, int n)
{
   for (int i = 0; i < n; i++)
   {
      if (pgmoneta_brt_mark_block_modified(brt, rlocator, frk, blkno + i))
      {
         return 1;
      }
   }
   return 0;
}

static int
brt_write(block_ref_table* brt)
{
   char* r = NULL;
   int ret;

   r = get_backup_summary_path();
   r = pgmoneta_append(r, "tmp.summary");

   ret = pgmoneta_brt_write(brt, r);

   free(r);
   return ret;
}

static int
brt_read(block_ref_table** brt)
{
   char* r = NULL;
   int ret;

   r = get_backup_summary_path();
   r = pgmoneta_append(r, "tmp.summary");

   ret = pgmoneta_brt_read(r, brt);
   free(r);
   return ret;
}

static char*
get_backup_summary_path()
{
   return pgmoneta_get_server(PRIMARY_SERVER);
}