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

/* pgmoneta */
#include <pgmoneta.h>
#include <deque.h>
#include <walfile/pg_control.h>
#include <utils.h>
#include <value.h>
#include <tsclient.h>

/* system */
#include <err.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/types.h>

/* WAL record types */
#define WAL_CHECKPOINT_SHUTDOWN 0
#define WAL_CHECKPOINT_ONLINE   1
#define WAL_COMMIT_TS_TRUNCATE  2
#define WAL_HEAP2_PRUNE         3
#define WAL_END_OF_RECOVERY     4

/* Long Header random values */
#define RANDOM_PAGEADDR    0x0000000017000000
#define RANDOM_MAGIC       0xD116
#define RANDOM_INFO        0x0007
#define RANDOM_TLI         1
#define RANDOM_SEG_SIZE    16777216
#define RANDOM_XLOG_BLCKSZ 8192
#define RANDOM_REMLEN      0

/* Random values for CheckPoint Shutdown v17 */
#define RANDOM_REDO                 0x123456789ABCDEF0ULL
#define RANDOM_THIS_TLI             1
#define RANDOM_PREV_TLI             1
#define RANDOM_FULL_PAGE_WRITES     true
#define RANDOM_WAL_LEVEL            2
#define RANDOM_NEXT_XID             42
#define RANDOM_NEXT_OID             100
#define RANDOM_NEXT_MULTI           200
#define RANDOM_NEXT_MULTI_OFFSET    300
#define RANDOM_OLDEST_XID           400
#define RANDOM_OLDEST_XID_DB        500
#define RANDOM_OLDEST_MULTI         600
#define RANDOM_OLDEST_MULTI_DB      700
#define RANDOM_TIME                 800
#define RANDOM_OLDEST_COMMIT_TS_XID 900
#define RANDOM_NEWEST_COMMIT_TS_XID 1000
#define RANDOM_OLDEST_ACTIVE_XID    1100

/* Random values for decoded_xlog_record */
#define RANDOM_MAIN_DATA_LEN sizeof(struct check_point_v17)
#define RANDOM_MAX_BLOCK_ID  -1
#define RANDOM_OVERSIZED     false
#define RANDOM_RECORD_ORIGIN INVALID_REP_ORIGIN_ID
#define RANDOM_TOPLEVEL_XID  INVALID_TRANSACTION_ID
#define RANDOM_PARTIAL       false

/* Random values for usage inside tests */
#define RANDOM_WALFILE_NAME "/00000001000000000000001D"

struct walfile*
pgmoneta_test_generate_check_point_shutdown_v17(void);

/**
 * Generate a WAL file with 3 records: CHECKPOINT_SHUTDOWN, HEAP INSERT, HEAP DELETE.
 * The INSERT has XID 100, the DELETE has XID 200.
 * @return The generated walfile, or NULL on failure
 */
struct walfile*
pgmoneta_test_generate_mixed_heap_wal_v17(void);

/**
 * The record that follows the filtered DELETE in
 * pgmoneta_test_generate_walfilter_conflict_wal_v17()
 */
enum walfilter_later_record {
   WALFILTER_LATER_NONE,        /**< HEAP INSERT on another block */
   WALFILTER_LATER_PRUNE_SAME,  /**< Heap2 PRUNE that removes the deleted tuple */
   WALFILTER_LATER_PRUNE_OTHER, /**< Heap2 PRUNE of another tuple on the same block */
   WALFILTER_LATER_IMAGE,       /**< HEAP INSERT with a full-page image of the block */
   WALFILTER_LATER_BTREE_NEWER, /**< B-tree DELETE with conflict horizon = the deleting XID */
   WALFILTER_LATER_BTREE_OLDER, /**< B-tree DELETE with an older conflict horizon */
};

/**
 * Generate a WAL file with CHECKPOINT_SHUTDOWN, a HEAP DELETE by XID 200 of
 * offset 3 on block 7 of relation 1663/5/16384, and one later record.
 * @param later The later record
 * @return The generated walfile, or NULL on failure
 */
struct walfile*
pgmoneta_test_generate_walfilter_conflict_wal_v17(enum walfilter_later_record later);

/**
 * Generate a WAL file containing non-user Heap/DELETE transactions
 * (partition move, speculative abort, and system catalog delete)
 * alongside a real user Heap/DELETE transaction.
 * @return The generated walfile, or NULL on failure
 */
struct walfile*
pgmoneta_test_generate_walfilter_nonuser_delete_wal_v17(void);

/**
 * Generate a PostgreSQL 19 WAL file with CHECKPOINT_SHUTDOWN record.
 * Uses the official PostgreSQL 19 WAL magic number (0xD122) and XLP flags.
 * @return The generated walfile, or NULL on failure
 */
struct walfile*
pgmoneta_test_generate_check_point_shutdown_v19(void);

/**
 * Generate a PostgreSQL 19 WAL file with 3 records: CHECKPOINT_SHUTDOWN, HEAP INSERT, HEAP DELETE.
 * The INSERT has XID 100, the DELETE has XID 200.
 * Uses the official PostgreSQL 19 WAL magic number (0xD122) and XLP flags.
 * @return The generated walfile, or NULL on failure
 */
struct walfile*
pgmoneta_test_generate_mixed_heap_wal_v19(void);
